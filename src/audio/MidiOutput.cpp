#include "audio/MidiOutput.h"
#include "audio/PitchBendTuning.h"
#include "audio/ScaleTuning.h"
#include "audio/Tuning31.h"

#include <avrt.h>
#include <mmsystem.h>

#include <algorithm>
#include <atomic>
#include <climits>
#include <condition_variable>
#include <mutex>
#include <thread>

#include "core/Config.h"

#define MAESTRO_NO_PROTOTYPES
#include "audio/maestro.h"

namespace {
// A sent SysEx's header until the synth marks it done (at most a second: one
// that never does is not waited on forever)
void WaitDone(const MIDIHDR &hdr, bool bSent) {
  for (int i = 0; bSent && i < 1000 && !(hdr.dwFlags & MHDR_DONE); i++)
    Sleep(1);
}

//-------------------------------------------------------------------------
// WinMM
//-------------------------------------------------------------------------

class WinMMOutput : public MidiOutput {
public:
  bool Open(int iDev) {
    MIDIOUTCAPSW moc;
    m_sName = midiOutGetDevCapsW(iDev, &moc, sizeof(moc)) == MMSYSERR_NOERROR
                  ? moc.szPname
                  : L"MIDI output";
    return midiOutOpen(&m_h, iDev, 0, 0, CALLBACK_NULL) == MMSYSERR_NOERROR;
  }
  ~WinMMOutput() override {
    if (m_h) {
      midiOutReset(m_h);
      midiOutClose(m_h);
    }
  }
  void Send(uint32_t uMsg) override { midiOutShortMsg(m_h, uMsg); }
  bool SendSysEx(const uint8_t *pData, size_t n, uint32_t) override {
    MIDIHDR hdr = {};
    hdr.lpData = (LPSTR)pData;
    hdr.dwBufferLength = (DWORD)n;
    if (midiOutPrepareHeader(m_h, &hdr, sizeof(hdr)) != MMSYSERR_NOERROR)
      return false;
    MMRESULT result = midiOutLongMsg(m_h, &hdr, sizeof(hdr));
    WaitDone(hdr, result == MMSYSERR_NOERROR);
    midiOutUnprepareHeader(m_h, &hdr, sizeof(hdr));
    return result == MMSYSERR_NOERROR;
  }
  void SetVolume(double dVolume) override {
    DWORD dw = static_cast<DWORD>(0xFFFF * dVolume + 0.5);
    midiOutSetVolume(m_h, dw | (dw << 16));
  }
  const std::wstring &Name() const override { return m_sName; }

private:
  HMIDIOUT m_h = nullptr;
  std::wstring m_sName;
};

//-------------------------------------------------------------------------
// KDMAPI (OmniMIDI.dll, loaded from System32 or the program folder only)
//-------------------------------------------------------------------------

struct Kdmapi {
  typedef BOOL(WINAPI *PFN_BOOL)();
  typedef VOID(WINAPI *PFN_SEND)(DWORD);
  typedef UINT(WINAPI *PFN_LONG)(MIDIHDR *,
                                 UINT); // the header and its size, as midiOut*
  typedef unsigned long long(
      WINAPI *PFN_VOICES)(); // 64 bits: Maestro returns one (OmniMIDI's 32 are
                             // the low half)
  typedef float(WINAPI *PFN_RENDERTIME)();
  HMODULE hMod = nullptr;
  PFN_BOOL pIsAvailable = nullptr, pInit = nullptr, pTerminate = nullptr;
  PFN_SEND pSend = nullptr;
  PFN_LONG pLong = nullptr, pPrepare = nullptr, pUnprepare = nullptr;
  PFN_VOICES pActiveVoices = nullptr;
  PFN_RENDERTIME pRenderingTime = nullptr;
  bool bAvailable = false;

  // Loaded once, on first use from any thread (thread-safe static
  // initialisation)
  static Kdmapi &Get() {
    static Kdmapi k = Load();
    return k;
  }

private:
  static Kdmapi Load() {
    Kdmapi k;
    k.hMod = LoadLibraryExW(L"OmniMIDI.dll", nullptr,
                            LOAD_LIBRARY_SEARCH_SYSTEM32 |
                                LOAD_LIBRARY_SEARCH_APPLICATION_DIR);
    if (k.hMod) {
      k.pIsAvailable = (PFN_BOOL)GetProcAddress(k.hMod, "IsKDMAPIAvailable");
      k.pInit = (PFN_BOOL)GetProcAddress(k.hMod, "InitializeKDMAPIStream");
      k.pTerminate = (PFN_BOOL)GetProcAddress(k.hMod, "TerminateKDMAPIStream");
      k.pSend = (PFN_SEND)GetProcAddress(k.hMod, "SendDirectData");
      k.pLong = (PFN_LONG)GetProcAddress(k.hMod, "SendDirectLongData");
      k.pPrepare = (PFN_LONG)GetProcAddress(k.hMod, "PrepareLongData");
      k.pUnprepare = (PFN_LONG)GetProcAddress(k.hMod, "UnprepareLongData");
      k.pActiveVoices = (PFN_VOICES)GetProcAddress(k.hMod, "GetVoiceCount");
      if (!k.pActiveVoices)
        k.pActiveVoices = (PFN_VOICES)GetProcAddress(k.hMod, "GetActiveVoices");
      k.pRenderingTime =
          (PFN_RENDERTIME)GetProcAddress(k.hMod, "GetRenderingTime");
      k.bAvailable = k.pInit && k.pTerminate && k.pSend &&
                     (!k.pIsAvailable || k.pIsAvailable());
    }
    return k;
  }
};

std::atomic<bool> g_bKdmapiLong{false};
std::atomic<uint64_t> g_llLongMessages{0}, g_llLongBytes{0};
std::atomic<size_t> g_iLongLargest{0};

class KdmapiOutput : public MidiOutput {
public:
  bool Open() {
    Kdmapi &k = Kdmapi::Get();
    if (!k.bAvailable || !k.pInit())
      return false;
    m_pSend = k.pSend;
    m_bOpen = true;
    return true;
  }
  ~KdmapiOutput() override {
    if (m_bOpen) {
      AllNotesOff();
      Kdmapi::Get().pTerminate();
    }
  }
  void Send(uint32_t uMsg) override { m_pSend(uMsg); }
  // Long sends: a batch (one of the sender's slices, at most
  // PlaybackEngine::SliceMsgs events) goes out as one long message of its
  // channel messages, raw bytes with running status, however long (Maestro
  // takes any size; past about 1 KB a longer one costs no less an event, and
  // gathering batches would only hold late events back). Anything else goes
  // short, in its place
  void SendBatch(const uint32_t *pMsgs, size_t n) override {
    Kdmapi::PFN_SEND pSend = m_pSend;
    if (!g_bKdmapiLong.load(std::memory_order_relaxed) || m_bLongFailed) {
      for (size_t i = 0; i < n; i++)
        pSend(pMsgs[i]);
      return;
    }
    if (m_vLong.size() < n * 3)
      m_vLong.resize(n * 3);
    uint8_t *pLong = m_vLong.data();
    size_t iLen = 0;
    unsigned uRun = 0; // the running status
    // (a long message not taken: its events are lost, once; short sends after)
    auto SendGathered = [&]() {
      if (iLen)
        SendLongBuffer(iLen);
      iLen = 0;
      uRun = 0;
    };
    for (size_t i = 0; i < n; i++) {
      uint32_t m = pMsgs[i];
      unsigned st = m & 0xFF;
      if (st < 0x80 || st >= 0xF0) {
        SendGathered();
        pSend(m);
        continue;
      }
      if (m_bLongFailed) {
        pSend(m);
        continue;
      }
      bool bTwo = (st & 0xE0) ==
                  0xC0; // program change and channel pressure: one data byte
      if (st != uRun) {
        pLong[iLen++] = (uint8_t)st;
        uRun = st;
      }
      pLong[iLen++] = (uint8_t)((m >> 8) & 0x7F);
      if (!bTwo)
        pLong[iLen++] = (uint8_t)((m >> 16) & 0x7F);
    }
    SendGathered();
  }
  const std::wstring &Name() const override {
    static const std::wstring s = MidiOutputs::KdmapiName();
    return s;
  }
  bool IsKdmapi() const override { return true; }
  bool SendSysEx(const uint8_t *pData, size_t n, uint32_t) override {
    Kdmapi &k = Kdmapi::Get();
    if (!k.pLong || !k.pPrepare || !k.pUnprepare)
      return false;
    MIDIHDR hdr = {};
    hdr.lpData = (LPSTR)pData;
    hdr.dwBufferLength = (DWORD)n;
    if (k.pPrepare(&hdr, sizeof(hdr)) != MMSYSERR_NOERROR)
      return false;
    UINT result = k.pLong(&hdr, sizeof(hdr));
    WaitDone(hdr, result == MMSYSERR_NOERROR);
    k.pUnprepare(&hdr, sizeof(hdr));
    return result == MMSYSERR_NOERROR;
  }

private:
  Kdmapi::PFN_SEND m_pSend = nullptr;
  bool m_bOpen = false;
  bool m_bLongFailed = false; // a long message failed or never completed: short
                              // sends from then on
  std::vector<uint8_t>
      m_vLong; // the long message being made (grows to the largest batch's)

  bool SendLongBuffer(size_t len) {
    Kdmapi &k = Kdmapi::Get();
    if (!k.pLong || !k.pPrepare || !k.pUnprepare) {
      m_bLongFailed = true;
      return false;
    }
    MIDIHDR hdr = {};
    hdr.lpData = (LPSTR)m_vLong.data();
    hdr.dwBufferLength = hdr.dwBytesRecorded = (DWORD)len;
    if (k.pPrepare(&hdr, sizeof(hdr)) != MMSYSERR_NOERROR) {
      m_bLongFailed = true;
      return false;
    }
    bool bSent = k.pLong(&hdr, sizeof(hdr)) == MMSYSERR_NOERROR;
    if (bSent) {
      g_llLongMessages.fetch_add(1, std::memory_order_relaxed);
      g_llLongBytes.fetch_add(len, std::memory_order_relaxed);
      if (len > g_iLongLargest.load(std::memory_order_relaxed))
        g_iLongLargest.store(len, std::memory_order_relaxed);
    }
    // Done at once by the synths tried; a short spin, then up to 50 ms before
    // giving long sends up
    long long llEnd = 0;
    for (int i = 0; bSent && !(hdr.dwFlags & MHDR_DONE); i++) {
      if (i < 4096) {
        YieldProcessor();
        continue;
      }
      LARGE_INTEGER t, f;
      QueryPerformanceCounter(&t);
      QueryPerformanceFrequency(&f);
      long long llNow = t.QuadPart * 1000 / f.QuadPart;
      if (!llEnd)
        llEnd = llNow + 50;
      if (llNow > llEnd) {
        m_bLongFailed = true;
        break;
      }
      Sleep(0);
    }
    for (int i = 0;
         i < 50 && k.pUnprepare(&hdr, sizeof(hdr)) == MIDIERR_STILLPLAYING; i++)
      Sleep(1);
    if (!bSent)
      m_bLongFailed = true;
    return bSent;
  }
};

//-------------------------------------------------------------------------
// Maestro (maestro.dll, loaded from System32 or the program folder only)
//-------------------------------------------------------------------------

struct Maestro {
  const MaestroCoreV1 *pCore = nullptr;
  const MaestroRealtimeV1 *pRt = nullptr;
  bool bFound = false; // the DLL loaded (pRt: and has the interfaces used)
  // The engine open (one at most: the shared one) for the stats and settings,
  // on other threads than the sender's; opened and closed under mx (close must
  // not run with another call on it)
  std::mutex mx;
  MaestroRealtime *pInst = nullptr;
  std::wstring sError; // why the last open failed

  // Loaded once, on first use from any thread (thread-safe static
  // initialisation)
  static Maestro &Get() {
    static Maestro m;
    return m;
  }

private:
  Maestro() {
    HMODULE hMod = LoadLibraryExW(L"maestro.dll", nullptr,
                                  LOAD_LIBRARY_SEARCH_SYSTEM32 |
                                      LOAD_LIBRARY_SEARCH_APPLICATION_DIR);
    if (!hMod)
      return;
    bFound = true;
    MaestroGetInterfaceFn pGet =
        (MaestroGetInterfaceFn)GetProcAddress(hMod, "maestro_get_interface");
    if (!pGet)
      return;
    pCore = (const MaestroCoreV1 *)pGet(MAESTRO_CORE_V1);
    pRt = (const MaestroRealtimeV1 *)pGet(MAESTRO_REALTIME_V1);
    if (!pCore)
      pRt = nullptr;
  }
};

std::atomic<bool> g_bMaestroLong{false}, g_bMaestroNoLatency{true};
// The engine's latency (timestamp to audible), read again after it opens and
// when it reports its settings changed or it started again (0 until audio
// starts, so read until it is not)
std::atomic<bool> g_bMaestroRefresh{false};
// The engine started again (a settings change rebuilds it): its controllers and
// programs are lost
std::atomic<bool> g_bMaestroRestarted{false};
std::atomic<uint32_t> g_uMaestroLatencyUs{0};
const long long MaestroLookaheadUs = 50000;

std::wstring FromUtf8(const char *s) {
  int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
  std::wstring w(n > 0 ? n - 1 : 0, L'\0');
  if (n > 1)
    MultiByteToWideChar(CP_UTF8, 0, s, -1, w.data(), n);
  return w;
}

// (any thread: only flags)
void MAESTRO_CALL OnMaestroNotify(void *, MaestroNotify what) {
  if (what == MAESTRO_NOTIFY_SETTINGS_CHANGED ||
      what == MAESTRO_NOTIFY_ENGINE_STARTED)
    g_bMaestroRefresh.store(true, std::memory_order_relaxed);
  if (what == MAESTRO_NOTIFY_ENGINE_STARTED)
    g_bMaestroRestarted.store(true, std::memory_order_relaxed);
}

// Opens an engine of uPorts ports for PFAviz++'s profile into m.pInst (m.mx
// held)
MaestroRealtime *OpenMaestroLocked(Maestro &m, uint32_t uPorts) {
  MaestroAppInfo app = {sizeof app};
  app.app_id = "io.github.dimms0.pfaviz-plus-plus";
  app.app_name = "PFAviz++";
  MaestroRealtimeParams params = {sizeof params};
  params.num_ports = uPorts;
  params.notify = OnMaestroNotify;
  MaestroRealtime *p = nullptr;
  if (m.pRt->open(&app, &params, &p) != MAESTRO_OK) {
    m.sError = FromUtf8(m.pCore->last_error());
    return nullptr;
  }
  m.sError.clear();
  return p;
}

class MaestroOutput : public MidiOutput {
public:
  bool Open(uint32_t uPorts) {
    Maestro &m = Maestro::Get();
    if (!m.pRt)
      return false;
    {
      std::lock_guard<std::mutex> lock(m.mx);
      if (m.pInst)
        return false; // (one at a time: the shared one is closed before another
                      // opens)
      m_pInst = m.pInst = OpenMaestroLocked(m, uPorts);
    }
    if (!m_pInst)
      return false;
    m_pRt = m.pRt;
    m_uPorts = uPorts;
    LARGE_INTEGER li;
    QueryPerformanceFrequency(&li);
    m_llQpcFreq = li.QuadPart;
    m_bMerge = Config::GetConfig().GetPerformanceSettings().bMaestroMergePorts;
    g_uMaestroLatencyUs.store(0, std::memory_order_relaxed);
    g_bMaestroRefresh.store(true, std::memory_order_relaxed);
    Refresh();
    return true;
  }
  ~MaestroOutput() override {
    if (!m_pInst)
      return;
    Maestro &m = Maestro::Get();
    std::lock_guard<std::mutex> lock(m.mx);
    m.pInst = nullptr;
    m_pRt->close(m_pInst);
  }
  void SetSendTime(long long llAtUs) override {
    if (g_bMaestroRefresh.load(std::memory_order_relaxed))
      Refresh();
    if (llAtUs && g_bMaestroNoLatency.load(std::memory_order_relaxed))
      llAtUs -= g_uMaestroLatencyUs.load(std::memory_order_relaxed);
    // Maestro's clock is QPC ticks on Windows, Timer's too: converted
    // directly, so the timestamp is exact whenever the sender gets to it (a
    // past one plays at once)
    m_at = llAtUs > 0 ? (MaestroTime)(llAtUs / 1000000 * m_llQpcFreq +
                                      llAtUs % 1000000 * m_llQpcFreq / 1000000)
                      : MAESTRO_TIME_NOW;
  }
  // A port past the engine's is dropped
  void Send(uint32_t uMsg) override {
    uint32_t uPort = m_bMerge ? 0 : uMsg >> 24;
    if (uPort < m_uPorts)
      m_pRt->send_short(m_pInst, (uint8_t)uPort, uMsg & 0xFFFFFF, m_at);
  }
  // Long sends: each port's channel messages of the batch as one long message,
  // raw bytes with running status (each port's in its order; anything else goes
  // short, in its place)
  void SendBatch(const uint32_t *pMsgs, size_t n) override {
    if (!g_bMaestroLong.load(std::memory_order_relaxed)) {
      for (size_t i = 0; i < n; i++)
        Send(pMsgs[i]);
      return;
    }
    uint8_t aRun[16] = {}; // each port's running status
    auto SendGathered = [&](uint32_t p) {
      if (!m_avLong[p].empty())
        m_pRt->send_long(m_pInst, (uint8_t)p, m_avLong[p].data(),
                         m_avLong[p].size(), m_at);
      m_avLong[p].clear();
      aRun[p] = 0;
    };
    for (size_t i = 0; i < n; i++) {
      uint32_t m = pMsgs[i], p = m_bMerge ? 0 : m >> 24;
      if (p >= m_uPorts)
        continue;
      uint8_t st = (uint8_t)m;
      if (st < 0x80 || st >= 0xF0) {
        SendGathered(p);
        Send(m);
        continue;
      }
      std::vector<uint8_t> &v = m_avLong[p];
      if (st != aRun[p]) {
        v.push_back(st);
        aRun[p] = st;
      }
      v.push_back((uint8_t)((m >> 8) & 0x7F));
      if ((st & 0xE0) != 0xC0)
        v.push_back((uint8_t)((m >> 16) & 0x7F)); // (program change, channel
                                                  // pressure: one data byte)
    }
    for (uint32_t p = 0; p < m_uPorts; p++)
      SendGathered(p);
  }
  // A port past the engine's is dropped
  bool SendSysEx(const uint8_t *pData, size_t n, uint32_t uPort) override {
    if (m_bMerge)
      uPort = 0;
    return uPort < m_uPorts &&
           m_pRt->send_long(m_pInst, (uint8_t)uPort, pData, n, m_at) ==
               MAESTRO_OK;
  }
  // Every port silenced now (what is scheduled is kept), and its sustain off
  void AllNotesOff() override {
    m_pRt->notes_off(m_pInst);
    for (uint32_t p = 0; p < m_uPorts; p++)
      for (uint32_t ch = 0; ch < 16; ch++)
        m_pRt->send_short(m_pInst, (uint8_t)p, 0xB0 | ch | (0x40 << 8),
                          MAESTRO_TIME_NOW);
  }
  void DropQueued() override { m_pRt->reset(m_pInst); }
  const std::wstring &Name() const override {
    static const std::wstring s = MidiOutputs::MaestroName();
    return s;
  }

private:
  const MaestroRealtimeV1 *m_pRt = nullptr;
  MaestroRealtime *m_pInst = nullptr;
  uint32_t m_uPorts = 1; // the engine's (it may give fewer than asked)
  bool m_bMerge = false;  // every port's events sent to port 0
  MaestroTime m_at = MAESTRO_TIME_NOW;
  long long m_llQpcFreq = 1;
  std::vector<uint8_t> m_avLong[16]; // each port's long message being made

  // The ports and latency read again (sender thread: get_info may block, but
  // only after a change)
  void Refresh() {
    MaestroRealtimeInfo info = {sizeof info};
    if (m_pRt->get_info(m_pInst, &info) == MAESTRO_OK && info.num_ports)
      m_uPorts = std::min<uint32_t>(info.num_ports, 16);
    MaestroRealtimeStats st = {sizeof st};
    if (m_pRt->get_stats(m_pInst, &st) == MAESTRO_OK && st.latency_us) {
      g_uMaestroLatencyUs.store(st.latency_us, std::memory_order_relaxed);
      g_bMaestroRefresh.store(false, std::memory_order_relaxed);
    }
  }
};

} // namespace

bool MidiOutputs::KdmapiAvailable() { return Kdmapi::Get().bAvailable; }
void MidiOutputs::SetKdmapiLongSends(bool bOn) {
  g_bKdmapiLong.store(bOn, std::memory_order_relaxed);
}

void MidiOutputs::KdmapiLongCounts(uint64_t &llMessages, uint64_t &llBytes,
                                   size_t &iLargest) {
  llMessages = g_llLongMessages.load(std::memory_order_relaxed);
  llBytes = g_llLongBytes.load(std::memory_order_relaxed);
  iLargest = g_iLongLargest.exchange(0, std::memory_order_relaxed);
}

std::wstring MidiOutputs::KdmapiName() { return L"KDMAPI (OmniMIDI)"; }

bool MidiOutputs::KdmapiActiveVoices(unsigned &uVoices) {
  Kdmapi &k = Kdmapi::Get();
  if (!k.bAvailable || !k.pActiveVoices)
    return false;
  uVoices = (unsigned)std::min<unsigned long long>(k.pActiveVoices(), UINT_MAX);
  return true;
}

bool MidiOutputs::KdmapiRenderingTime(float &fPercent) {
  Kdmapi &k = Kdmapi::Get();
  if (!k.bAvailable || !k.pRenderingTime)
    return false;
  fPercent = k.pRenderingTime();
  return true;
}

std::wstring MidiOutputs::KdmapiStatus() {
  Kdmapi &k = Kdmapi::Get();
  // (a KDMAPI synth installs its OmniMIDI.dll, the name the interface began
  // with)
  if (!k.hMod)
    return L"Not available: no KDMAPI synth was found (its OmniMIDI.dll, in "
           L"System32 or next to PFAviz++.exe).";
  if (!k.bAvailable)
    return L"Not available: a KDMAPI synth was found (OmniMIDI.dll) but does "
           L"not report KDMAPI as available.";
  return L"Available.";
}

std::unique_ptr<MidiOutput> MidiOutputs::OpenKdmapi() {
  auto p = std::make_unique<KdmapiOutput>();
  if (!p->Open())
    return nullptr;
  return p;
}

bool MidiOutputs::MaestroAvailable() { return Maestro::Get().pRt != nullptr; }
std::wstring MidiOutputs::MaestroName() { return L"Maestro"; }

std::wstring MidiOutputs::MaestroStatus() {
  Maestro &m = Maestro::Get();
  if (!m.bFound)
    return L"Not available: Maestro was not found (its maestro.dll, in "
           L"System32 or next to PFAviz++.exe).";
  if (!m.pRt)
    return L"Not available: the Maestro installed is too old (it has no "
           L"maestro.realtime/1).";
  std::lock_guard<std::mutex> lock(m.mx);
  if (!m.sError.empty())
    return L"Available, but it could not be opened: " + m.sError;
  return L"Available.";
}

void MidiOutputs::SetMaestroOptions(bool bLongSends, bool bRemoveLatency) {
  g_bMaestroLong.store(bLongSends, std::memory_order_relaxed);
  g_bMaestroNoLatency.store(bRemoveLatency, std::memory_order_relaxed);
}

bool MidiOutputs::MaestroTakeRestarted() {
  return g_bMaestroRestarted.exchange(false, std::memory_order_relaxed);
}

long long MidiOutputs::MaestroLeadUs() {
  return MaestroLookaheadUs +
         (g_bMaestroNoLatency.load(std::memory_order_relaxed)
              ? g_uMaestroLatencyUs.load(std::memory_order_relaxed)
              : 0);
}

bool MidiOutputs::MaestroStats(unsigned &uVoices, float &fRenderTime) {
  // (the game thread's: not held up while the sender thread opens an engine)
  Maestro &m = Maestro::Get();
  std::unique_lock<std::mutex> lock(m.mx, std::try_to_lock);
  MaestroRealtimeStats st = {sizeof st};
  if (!lock.owns_lock())
    return false;
  if (!m.pInst || m.pRt->get_stats(m.pInst, &st) != MAESTRO_OK)
    return false;
  uVoices = (unsigned)std::min<uint64_t>(st.voice_count, UINT_MAX);
  fRenderTime = st.render_time;
  return true;
}

bool MidiOutputs::MaestroShowSettings() {
  Maestro &m = Maestro::Get();
  if (!m.pRt)
    return false;
  std::lock_guard<std::mutex> lock(m.mx);
  if (m.pInst)
    return m.pRt->show_settings(m.pInst) == MAESTRO_OK;
  // None open (another output in use): one opened for it
  MaestroRealtime *p = OpenMaestroLocked(m, 1);
  if (!p)
    return false;
  bool bOk = m.pRt->show_settings(p) == MAESTRO_OK;
  m.pRt->close(p);
  return bOk;
}

std::unique_ptr<MidiOutput> MidiOutputs::OpenWinMM(int iDevice) {
  if (iDevice < 0)
    return nullptr;
  auto p = std::make_unique<WinMMOutput>();
  if (!p->Open(iDevice))
    return nullptr;
  return p;
}

namespace {
// The configured devices stay open from their first use until the program ends
// or the setting changes: opening a synth (KDMAPI's InitializeKDMAPIStream, or
// a WinMM synth driver's midiOutOpen) loads its soundfonts again, which took
// seconds on every song. Each screen gets a handle to them instead; one screen
// uses them at a time (ChangeState waits for the old screen's audio to be
// released)
struct Shared {
  struct Dev {
    int iDevice;
    std::wstring sName;
    std::shared_ptr<MidiOutput> pOut;
  };
  std::mutex mx;
  std::shared_ptr<MidiOutput> pKdmapi;
  std::shared_ptr<MidiOutput> pMaestro;
  uint32_t uMaestroPorts = 0; // what it was opened with
  std::vector<Dev>
      vWinmm; // the WinMM devices open, each once however many ports use it
};
Shared &TheShared() {
  static Shared *p = new Shared;
  return *p;
} // (closed by CloseShared, never by exit)

class SharedOutput : public MidiOutput {
public:
  explicit SharedOutput(std::shared_ptr<MidiOutput> p) : m_pOut(std::move(p)) {}
  // Released: the synth is left as a fresh open would find it (sound off,
  // controllers, programs, banks, volume, pan and the pitch bend range at their
  // defaults) for whatever opens it next
  ~SharedOutput() override {
    m_pOut->AllNotesOff();
    m_pOut->DropQueued();
    uint32_t a[16 * 14];
    size_t n = 0;
    for (uint32_t ch = 0; ch < 16; ch++) {
      auto CC = [&](uint32_t cc, uint32_t v) {
        a[n++] = 0xB0 | ch | (cc << 8) | (v << 16);
      };
      CC(120, 0); // all sound off
      CC(121,
         0); // reset all controllers (pitch bend, modulation, expression...)
      CC(101, 0);
      CC(100, 0);
      CC(6, 2);
      CC(38, 0); // pitch bend range: 2 semitones
      CC(101, 127);
      CC(100, 127); // RPN null
      CC(7, 100);
      CC(10, 64);
      CC(0, 0);
      CC(32, 0);
      a[n++] = 0xC0 | ch; // program 0
    }
    m_pOut->SendBatch(a, n);
    m_pOut->Flush();
  }
  void Send(uint32_t uMsg) override { m_pOut->Send(uMsg); }
  void SendBatch(const uint32_t *pMsgs, size_t n) override {
    m_pOut->SendBatch(pMsgs, n);
  }
  void Flush() override { m_pOut->Flush(); }
  bool SendSysEx(const uint8_t *pData, size_t n, uint32_t uPort) override {
    return m_pOut->SendSysEx(pData, n, uPort);
  }
  void SetVolume(double dVolume) override { m_pOut->SetVolume(dVolume); }
  void ResetPlaybackState() override { m_pOut->ResetPlaybackState(); }
  void SetSendTime(long long llAtUs) override { m_pOut->SetSendTime(llAtUs); }
  void DropQueued() override { m_pOut->DropQueued(); }
  void AllNotesOff() override { m_pOut->AllNotesOff(); }
  const std::wstring &Name() const override { return m_pOut->Name(); }
  bool IsKdmapi() const override { return m_pOut->IsKdmapi(); }

private:
  std::shared_ptr<MidiOutput> m_pOut;
};

std::wstring DeviceName(int iDevice) {
  MIDIOUTCAPSW moc;
  return iDevice >= 0 && midiOutGetDevCapsW(iDevice, &moc, sizeof(moc)) ==
                             MMSYSERR_NOERROR
             ? std::wstring(moc.szPname)
             : std::wstring();
}

// What OpenConfigured opens now: KDMAPI, or each port's WinMM device and its
// name (empty: none, or not there)
struct Plan {
  bool bKdmapi = false, bMaestro = false;
  int aDevice[AudioSettings::Ports];
  std::wstring aName[AudioSettings::Ports];
};
Plan ConfiguredPlan() {
  Config &config = Config::GetConfig();
  Plan plan;
  plan.bMaestro = config.GetPerformanceSettings().bPreferMaestro &&
                  MidiOutputs::MaestroAvailable();
  plan.bKdmapi = !plan.bMaestro &&
                 config.GetPerformanceSettings().bPreferKDMAPI &&
                 MidiOutputs::KdmapiAvailable();
  {
    std::lock_guard<std::mutex> lock(config.AudioMutex());
    for (int p = 0; p < AudioSettings::Ports; p++)
      plan.aDevice[p] = config.GetAudioSettings().aiPortDevice[p];
  }
  for (int p = 0; p < AudioSettings::Ports; p++)
    plan.aName[p] = DeviceName(plan.aDevice[p]);
  return plan;
}

// The name (port 0's device, else the first port's with one, and how many more)
// and key (every port's device) of an output of these ports' devices
void NameAndKey(const Plan &plan, std::wstring &sName, std::wstring &sKey) {
  if (plan.bKdmapi) {
    sName = sKey = MidiOutputs::KdmapiName();
    return;
  }
  if (plan.bMaestro) {
    // (its ports settings in the key: a change opens it again)
    const PerformanceSettings &cPerf =
        Config::GetConfig().GetPerformanceSettings();
    sName = MidiOutputs::MaestroName();
    sKey = sName + L"\n" + std::to_wstring(cPerf.iMaestroMaxPorts) +
           (cPerf.bMaestroAutoPorts ? L" auto" : L"") +
           (cPerf.bMaestroMergePorts ? L" merged" : L"");
    return;
  }
  sName.clear();
  sKey.clear();
  std::vector<std::wstring> vSeen;
  for (const std::wstring &s : plan.aName) {
    sKey += s + L"\n";
    if (!s.empty() && std::find(vSeen.begin(), vSeen.end(), s) == vSeen.end())
      vSeen.push_back(s);
  }
  if (vSeen.empty())
    return;
  sName = vSeen[0];
  if (vSeen.size() > 1)
    sName += L" (+" + std::to_wstring(vSeen.size() - 1) + L" more)";
}

// The ports' output (OpenConfigured): each message goes to its port's device
// (bits 24-30), without the port. One device sends on the caller's thread. With
// several, each has a thread of its own and holds at most one batch waiting
// while it sends the last, so a slow device holds the sender back (as one
// device did) instead of falling ever further behind
class PortsOutput : public MidiOutput {
public:
  // aOut[p]: port p's device, an index in vOuts (-1: none); bAll: every port's
  // events (16-127 too) to vOuts[0]; bKeepPort: (one device) the messages keep
  // their port (Maestro's ports)
  PortsOutput(std::vector<std::unique_ptr<MidiOutput>> vOuts, const int *aOut,
              bool bAll, std::wstring sName, std::wstring sKey,
              bool bKeepPort = false)
      : m_aDev(new Dev[vOuts.size()]), m_nDev(vOuts.size()), m_bAll(bAll),
        m_uMask(bKeepPort ? 0x7FFFFFFF : 0xFFFFFF), m_sName(std::move(sName)),
        m_sKey(std::move(sKey)) {
    std::copy(aOut, aOut + AudioSettings::Ports, m_aOut);
    for (size_t d = 0; d < m_nDev; d++)
      m_aDev[d].pOut = std::move(vOuts[d]);
    if (m_nDev > 1)
      for (size_t d = 0; d < m_nDev; d++)
        m_aDev[d].thread = std::thread(&PortsOutput::DevThread, &m_aDev[d]);
  }
  ~PortsOutput() override {
    // (each thread sends what it holds first)
    for (size_t d = 0; d < m_nDev; d++) {
      Dev &dev = m_aDev[d];
      {
        std::lock_guard<std::mutex> lock(dev.mx);
        dev.bStop = true;
      }
      dev.cv.notify_all();
      if (dev.thread.joinable())
        dev.thread.join();
    }
  }
  void Send(uint32_t uMsg) override { SendBatch(&uMsg, 1); }
  void SendBatch(const uint32_t *pMsgs, size_t n) override {
    if (m_nDev == 1) {
      m_vMsgs.clear();
      for (size_t i = 0; i < n; i++)
        if (m_bAll || PortDev(pMsgs[i]) == 0)
          m_vMsgs.push_back(pMsgs[i] & m_uMask);
      if (!m_vMsgs.empty())
        m_aDev[0].pOut->SendBatch(m_vMsgs.data(), m_vMsgs.size());
      return;
    }
    for (size_t i = 0; i < n; i++) {
      int d = PortDev(pMsgs[i]);
      if (d >= 0)
        m_aDev[d].vBuild.push_back(pMsgs[i] & 0xFFFFFF);
    }
    for (size_t d = 0; d < m_nDev; d++)
      Hand(m_aDev[d]);
  }
  void AllNotesOff() override {
    if (m_nDev == 1) {
      m_aDev[0].pOut->AllNotesOff();
      return;
    }
    for (size_t d = 0; d < m_nDev; d++) {
      Dev &dev = m_aDev[d];
      for (uint32_t ch = 0; ch < 16; ch++)
        dev.vBuild.push_back(0xB0 | ch | (0x7B << 8));
      for (uint32_t ch = 0; ch < 16; ch++)
        dev.vBuild.push_back(0xB0 | ch | (0x40 << 8));
      Hand(dev);
    }
  }
  // (the device threads' WinMM outputs hold nothing back)
  void Flush() override {
    if (m_nDev == 1)
      m_aDev[0].pOut->Flush();
  }
  // To its port's device, as SendBatch routes a message (its port kept for
  // Maestro's ports)
  bool SendSysEx(const uint8_t *pData, size_t n, uint32_t uPort) override {
    int d = PortDev(uPort << 24);
    if (m_nDev == 1)
      return (m_bAll || d == 0) &&
             m_aDev[0].pOut->SendSysEx(pData, n, ((uPort << 24) & m_uMask) >> 24);
    if (d < 0)
      return false;
    Drain();
    return m_aDev[d].pOut->SendSysEx(pData, n, 0);
  }
  void SetVolume(double dVolume) override {
    Drain();
    for (size_t d = 0; d < m_nDev; d++)
      m_aDev[d].pOut->SetVolume(dVolume);
  }
  void ResetPlaybackState() override {
    Drain();
    for (size_t d = 0; d < m_nDev; d++)
      m_aDev[d].pOut->ResetPlaybackState();
  }
  // (only Maestro, always the one device, uses these)
  void SetSendTime(long long llAtUs) override {
    m_aDev[0].pOut->SetSendTime(llAtUs);
  }
  void DropQueued() override { m_aDev[0].pOut->DropQueued(); }
  const std::wstring &Name() const override { return m_sName; }
  const std::wstring &Key() const override { return m_sKey; }
  bool IsKdmapi() const override { return m_aDev[0].pOut->IsKdmapi(); }

private:
  struct Dev {
    std::unique_ptr<MidiOutput> pOut;
    std::vector<uint32_t> vBuild; // the batch being split (the caller's)
    std::vector<uint32_t> vNext;  // the batch waiting for the thread
    bool bBusy = false, bStop = false;
    std::mutex mx;
    std::condition_variable cv;
    std::thread thread;
  };

  int PortDev(uint32_t uMsg) const {
    uint32_t p = uMsg >> 24;
    return p < (uint32_t)AudioSettings::Ports ? m_aOut[p] : -1;
  }

  // The batch split for dev to its thread, once the one before it is taken
  void Hand(Dev &dev) {
    if (dev.vBuild.empty())
      return;
    {
      std::unique_lock<std::mutex> lock(dev.mx);
      dev.cv.wait(lock, [&] { return dev.vNext.empty(); });
      dev.vNext.swap(dev.vBuild);
    }
    dev.cv.notify_all();
  }
  // Until every thread has sent all it was given (then the devices are the
  // caller's to use)
  void Drain() {
    if (m_nDev == 1)
      return;
    for (size_t d = 0; d < m_nDev; d++) {
      Dev &dev = m_aDev[d];
      std::unique_lock<std::mutex> lock(dev.mx);
      dev.cv.wait(lock, [&] { return dev.vNext.empty() && !dev.bBusy; });
    }
  }
  static void DevThread(Dev *pDev) {
    Dev &dev = *pDev;
    DWORD dwTask = 0;
    HANDLE hTask = AvSetMmThreadCharacteristicsW(L"Pro Audio", &dwTask);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    std::vector<uint32_t> v;
    std::unique_lock<std::mutex> lock(dev.mx);
    for (;;) {
      dev.cv.wait(lock, [&] { return dev.bStop || !dev.vNext.empty(); });
      if (dev.vNext.empty())
        break; // stopped, with nothing left to send
      v.swap(dev.vNext);
      dev.bBusy = true;
      lock.unlock();
      dev.cv.notify_all();
      dev.pOut->SendBatch(v.data(), v.size());
      v.clear();
      lock.lock();
      dev.bBusy = false;
      dev.cv.notify_all();
    }
    if (hTask)
      AvRevertMmThreadCharacteristics(hTask);
  }

  std::unique_ptr<Dev[]> m_aDev;
  size_t m_nDev;
  int m_aOut[AudioSettings::Ports];
  bool m_bAll;
  uint32_t m_uMask; // what of a message goes to a lone device
  std::wstring m_sName, m_sKey;
  std::vector<uint32_t> m_vMsgs; // one device: the batch without the ports
};
} // namespace

std::wstring MidiOutputs::ConfiguredName() {
  std::wstring sName, sKey;
  NameAndKey(ConfiguredPlan(), sName, sKey);
  return sName;
}

std::wstring MidiOutputs::ConfiguredKey() {
  std::wstring sName, sKey;
  NameAndKey(ConfiguredPlan(), sName, sKey);
  return sKey;
}

void MidiOutputs::CloseShared() {
  Shared &s = TheShared();
  std::lock_guard<std::mutex> lock(s.mx);
  s.pKdmapi.reset();
  s.pMaestro.reset();
  s.vWinmm.clear();
}

namespace {
// The ports Maestro opens with for a song using uPortMask's ports (0: none
// known, the max)
uint32_t MaestroPorts(uint32_t uPortMask) {
  const PerformanceSettings &cPerf =
      Config::GetConfig().GetPerformanceSettings();
  uint32_t uMax = (uint32_t)std::clamp(cPerf.iMaestroMaxPorts, 1, 16);
  if (cPerf.bMaestroMergePorts)
    return 1;
  uPortMask &= 0xFFFF;
  if (!cPerf.bMaestroAutoPorts || !uPortMask)
    return uMax;
  uint32_t uHigh = 1;
  while (uPortMask >> uHigh)
    uHigh++;
  return std::min(uHigh, uMax);
}
} // namespace

std::unique_ptr<MidiOutput> MidiOutputs::OpenConfigured(bool bTuning31,
                                                        bool bPitchBend,
                                                        uint32_t uPortMask) {
  Plan plan = ConfiguredPlan();
  std::vector<std::unique_ptr<MidiOutput>> vOuts;
  int aOut[AudioSettings::Ports];
  std::fill(aOut, aOut + AudioSettings::Ports, -1);
  {
    Shared &s = TheShared();
    std::lock_guard<std::mutex> lock(s.mx);
    if (plan.bMaestro) {
      s.pKdmapi.reset();
      s.vWinmm.clear();
      // Opened again for a song needing other ports (uPortMask 0: whatever is
      // open will do)
      uint32_t uPorts = MaestroPorts(uPortMask);
      if (s.pMaestro && uPortMask && s.uMaestroPorts != uPorts)
        s.pMaestro.reset();
      if (!s.pMaestro) {
        auto p = std::make_unique<MaestroOutput>();
        if (p->Open(uPorts)) {
          s.pMaestro = std::move(p);
          s.uMaestroPorts = uPorts;
        }
      }
      if (s.pMaestro)
        vOuts.push_back(std::make_unique<SharedOutput>(s.pMaestro));
      else
        plan.bMaestro = false; // (WinMM's devices instead)
    } else
      s.pMaestro.reset();
    if (plan.bKdmapi) {
      s.vWinmm.clear();
      if (!s.pKdmapi)
        s.pKdmapi = OpenKdmapi();
      if (s.pKdmapi)
        vOuts.push_back(std::make_unique<SharedOutput>(s.pKdmapi));
      else
        plan.bKdmapi = false;
    }
    if (!plan.bKdmapi && !plan.bMaestro) {
      s.pKdmapi.reset(); // (closed before WinMM devices open, as before: some
                         // synths are both)
      // A device is kept while a port still has it (by its index and name: the
      // list can change when devices come and go)
      auto Same = [&](const Shared::Dev &d, int p) {
        return d.iDevice == plan.aDevice[p] && d.sName == plan.aName[p];
      };
      s.vWinmm.erase(std::remove_if(s.vWinmm.begin(), s.vWinmm.end(),
                                    [&](const Shared::Dev &d) {
                                      for (int p = 0; p < AudioSettings::Ports;
                                           p++)
                                        if (Same(d, p))
                                          return false;
                                      return true;
                                    }),
                     s.vWinmm.end());
      std::vector<MidiOutput *> vUsed; // the shared device of each of vOuts
      for (int p = 0; p < AudioSettings::Ports; p++) {
        if (plan.aName[p].empty())
          continue;
        auto it =
            std::find_if(s.vWinmm.begin(), s.vWinmm.end(),
                         [&](const Shared::Dev &d) { return Same(d, p); });
        if (it == s.vWinmm.end()) {
          std::unique_ptr<MidiOutput> pNew = OpenWinMM(plan.aDevice[p]);
          if (!pNew) {
            plan.aName[p].clear();
            continue;
          }
          s.vWinmm.push_back({plan.aDevice[p], plan.aName[p], std::move(pNew)});
          it = s.vWinmm.end() - 1;
        }
        auto itUsed = std::find(vUsed.begin(), vUsed.end(), it->pOut.get());
        aOut[p] = (int)(itUsed - vUsed.begin());
        if (itUsed == vUsed.end()) {
          vUsed.push_back(it->pOut.get());
          vOuts.push_back(std::make_unique<SharedOutput>(it->pOut));
        }
      }
    }
  }
  if (vOuts.empty())
    return nullptr;
  // 31-EDO: each device tuned on its own
  if (bTuning31)
    for (auto &o : vOuts) {
      if (bPitchBend) {
        o = std::make_unique<PitchBendTunedOutput>(std::move(o));
        continue;
      }
      auto tuned = std::make_unique<ScaleTunedOutput>(std::move(o));
      if (!tuned->Init())
        return nullptr;
      o = std::move(tuned);
    }
  std::wstring sName, sKey;
  NameAndKey(plan, sName, sKey);
  // (31-EDO tunes each channel once: every port to Maestro's port 0, as KDMAPI)
  return std::make_unique<PortsOutput>(
      std::move(vOuts), aOut, plan.bKdmapi || plan.bMaestro, std::move(sName),
      std::move(sKey), plan.bMaestro && !bTuning31);
}
