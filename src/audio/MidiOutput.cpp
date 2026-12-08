#include "audio/MidiOutput.h"
#include "audio/Tuning31.h"
#include "audio/PitchBendTuning.h"
#include "audio/ScaleTuning.h"

#include <mmsystem.h>
#include <avrt.h>

#include <algorithm>
#include <atomic>
#include <climits>
#include <condition_variable>
#include <mutex>
#include <thread>

#include "core/Config.h"

namespace
{
    // A sent SysEx's header until the synth marks it done (at most a second: one that never does is not
    // waited on forever)
    void WaitDone( const MIDIHDR &hdr, bool bSent )
    {
        for ( int i = 0; bSent && i < 1000 && !( hdr.dwFlags & MHDR_DONE ); i++ ) Sleep( 1 );
    }

    //-------------------------------------------------------------------------
    // WinMM
    //-------------------------------------------------------------------------

    class WinMMOutput : public MidiOutput
    {
    public:
        bool Open( int iDev )
        {
            MIDIOUTCAPSW moc;
            m_sName = midiOutGetDevCapsW( iDev, &moc, sizeof( moc ) ) == MMSYSERR_NOERROR ? moc.szPname : L"MIDI output";
            return midiOutOpen( &m_h, iDev, 0, 0, CALLBACK_NULL ) == MMSYSERR_NOERROR;
        }
        ~WinMMOutput() override
        {
            if ( m_h ) { midiOutReset( m_h ); midiOutClose( m_h ); }
        }
        void Send( uint32_t uMsg ) override { midiOutShortMsg( m_h, uMsg ); }
        bool SendSysEx( const uint8_t *pData, size_t n ) override
        {
            MIDIHDR hdr = {};
            hdr.lpData = (LPSTR)pData;
            hdr.dwBufferLength = (DWORD)n;
            if ( midiOutPrepareHeader( m_h, &hdr, sizeof( hdr ) ) != MMSYSERR_NOERROR ) return false;
            MMRESULT result = midiOutLongMsg( m_h, &hdr, sizeof( hdr ) );
            WaitDone( hdr, result == MMSYSERR_NOERROR );
            midiOutUnprepareHeader( m_h, &hdr, sizeof( hdr ) );
            return result == MMSYSERR_NOERROR;
        }
        void SetVolume( double dVolume ) override
        {
            DWORD dw = static_cast< DWORD >( 0xFFFF * dVolume + 0.5 );
            midiOutSetVolume( m_h, dw | ( dw << 16 ) );
        }
        const std::wstring &Name() const override { return m_sName; }

    private:
        HMIDIOUT m_h = nullptr;
        std::wstring m_sName;
    };

    //-------------------------------------------------------------------------
    // KDMAPI (OmniMIDI.dll, loaded from System32 or the program folder only)
    //-------------------------------------------------------------------------

    struct Kdmapi
    {
        typedef BOOL ( WINAPI *PFN_BOOL )();
        typedef VOID ( WINAPI *PFN_SEND )( DWORD );
        typedef UINT ( WINAPI *PFN_LONG )( MIDIHDR *, UINT );     // the header and its size, as midiOut*
        typedef unsigned long long ( WINAPI *PFN_VOICES )();     // 64 bits: Maestro returns one (OmniMIDI's 32 are the low half)
        typedef float ( WINAPI *PFN_RENDERTIME )();
        HMODULE hMod = nullptr;
        PFN_BOOL pIsAvailable = nullptr, pInit = nullptr, pTerminate = nullptr;
        PFN_SEND pSend = nullptr;
        PFN_LONG pLong = nullptr, pPrepare = nullptr, pUnprepare = nullptr;
        PFN_VOICES pActiveVoices = nullptr;
        PFN_RENDERTIME pRenderingTime = nullptr;
        bool bAvailable = false;

        // Loaded once, on first use from any thread (thread-safe static initialisation)
        static Kdmapi &Get()
        {
            static Kdmapi k = Load();
            return k;
        }

    private:
        static Kdmapi Load()
        {
            Kdmapi k;
            k.hMod = LoadLibraryExW( L"OmniMIDI.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32 | LOAD_LIBRARY_SEARCH_APPLICATION_DIR );
            if ( k.hMod )
            {
                k.pIsAvailable = ( PFN_BOOL )GetProcAddress( k.hMod, "IsKDMAPIAvailable" );
                k.pInit = ( PFN_BOOL )GetProcAddress( k.hMod, "InitializeKDMAPIStream" );
                k.pTerminate = ( PFN_BOOL )GetProcAddress( k.hMod, "TerminateKDMAPIStream" );
                k.pSend = ( PFN_SEND )GetProcAddress( k.hMod, "SendDirectData" );
                k.pLong = ( PFN_LONG )GetProcAddress( k.hMod, "SendDirectLongData" );
                k.pPrepare = ( PFN_LONG )GetProcAddress( k.hMod, "PrepareLongData" );
                k.pUnprepare = ( PFN_LONG )GetProcAddress( k.hMod, "UnprepareLongData" );
                k.pActiveVoices = ( PFN_VOICES )GetProcAddress( k.hMod, "GetVoiceCount" );
                if ( !k.pActiveVoices ) k.pActiveVoices = ( PFN_VOICES )GetProcAddress( k.hMod, "GetActiveVoices" );
                k.pRenderingTime = ( PFN_RENDERTIME )GetProcAddress( k.hMod, "GetRenderingTime" );
                k.bAvailable = k.pInit && k.pTerminate && k.pSend && ( !k.pIsAvailable || k.pIsAvailable() );
            }
            return k;
        }
    };

    std::atomic< bool > g_bKdmapiLong{ false };
    std::atomic< uint64_t > g_llLongMessages{ 0 }, g_llLongBytes{ 0 };
    std::atomic< size_t > g_iLongLargest{ 0 };

    class KdmapiOutput : public MidiOutput
    {
    public:
        bool Open()
        {
            Kdmapi &k = Kdmapi::Get();
            if ( !k.bAvailable || !k.pInit() ) return false;
            m_pSend = k.pSend;
            m_bOpen = true;
            return true;
        }
        ~KdmapiOutput() override
        {
            if ( m_bOpen ) { AllNotesOff(); Kdmapi::Get().pTerminate(); }
        }
        void Send( uint32_t uMsg ) override { m_pSend( uMsg ); }
        // Long sends: a batch (one of the sender's slices, at most PlaybackEngine::SliceMsgs events) goes
        // out as one long message of its channel messages, raw bytes with running status, however long
        // (Maestro takes any size; past about 1 KB a longer one costs no less an event, and gathering
        // batches would only hold late events back). Anything else goes short, in its place
        void SendBatch( const uint32_t *pMsgs, size_t n ) override
        {
            Kdmapi::PFN_SEND pSend = m_pSend;
            if ( !g_bKdmapiLong.load( std::memory_order_relaxed ) || m_bLongFailed )
            {
                for ( size_t i = 0; i < n; i++ ) pSend( pMsgs[i] );
                return;
            }
            if ( m_vLong.size() < n * 3 ) m_vLong.resize( n * 3 );
            uint8_t *pLong = m_vLong.data();
            size_t iLen = 0;
            unsigned uRun = 0;      // the running status
            // (a long message not taken: its events are lost, once; short sends after)
            auto SendGathered = [&]() { if ( iLen ) SendLongBuffer( iLen ); iLen = 0; uRun = 0; };
            for ( size_t i = 0; i < n; i++ )
            {
                uint32_t m = pMsgs[i];
                unsigned st = m & 0xFF;
                if ( st < 0x80 || st >= 0xF0 ) { SendGathered(); pSend( m ); continue; }
                if ( m_bLongFailed ) { pSend( m ); continue; }
                bool bTwo = ( st & 0xE0 ) == 0xC0;  // program change and channel pressure: one data byte
                if ( st != uRun ) { pLong[iLen++] = (uint8_t)st; uRun = st; }
                pLong[iLen++] = (uint8_t)( ( m >> 8 ) & 0x7F );
                if ( !bTwo ) pLong[iLen++] = (uint8_t)( ( m >> 16 ) & 0x7F );
            }
            SendGathered();
        }
        const std::wstring &Name() const override { static const std::wstring s = MidiOutputs::KdmapiName(); return s; }
        bool IsKdmapi() const override { return true; }
        bool SendSysEx( const uint8_t *pData, size_t n ) override
        {
            Kdmapi &k = Kdmapi::Get();
            if ( !k.pLong || !k.pPrepare || !k.pUnprepare ) return false;
            MIDIHDR hdr = {};
            hdr.lpData = (LPSTR)pData;
            hdr.dwBufferLength = (DWORD)n;
            if ( k.pPrepare( &hdr, sizeof( hdr ) ) != MMSYSERR_NOERROR ) return false;
            UINT result = k.pLong( &hdr, sizeof( hdr ) );
            WaitDone( hdr, result == MMSYSERR_NOERROR );
            k.pUnprepare( &hdr, sizeof( hdr ) );
            return result == MMSYSERR_NOERROR;
        }

    private:
        Kdmapi::PFN_SEND m_pSend = nullptr;
        bool m_bOpen = false;
        bool m_bLongFailed = false;             // a long message failed or never completed: short sends from then on
        std::vector< uint8_t > m_vLong;         // the long message being made (grows to the largest batch's)

        bool SendLongBuffer( size_t len )
        {
            Kdmapi &k = Kdmapi::Get();
            if ( !k.pLong || !k.pPrepare || !k.pUnprepare ) { m_bLongFailed = true; return false; }
            MIDIHDR hdr = {};
            hdr.lpData = (LPSTR)m_vLong.data();
            hdr.dwBufferLength = hdr.dwBytesRecorded = (DWORD)len;
            if ( k.pPrepare( &hdr, sizeof( hdr ) ) != MMSYSERR_NOERROR ) { m_bLongFailed = true; return false; }
            bool bSent = k.pLong( &hdr, sizeof( hdr ) ) == MMSYSERR_NOERROR;
            if ( bSent )
            {
                g_llLongMessages.fetch_add( 1, std::memory_order_relaxed );
                g_llLongBytes.fetch_add( len, std::memory_order_relaxed );
                if ( len > g_iLongLargest.load( std::memory_order_relaxed ) ) g_iLongLargest.store( len, std::memory_order_relaxed );
            }
            // Done at once by the synths tried; a short spin, then up to 50 ms before giving long sends up
            long long llEnd = 0;
            for ( int i = 0; bSent && !( hdr.dwFlags & MHDR_DONE ); i++ )
            {
                if ( i < 4096 ) { YieldProcessor(); continue; }
                LARGE_INTEGER t, f;
                QueryPerformanceCounter( &t );
                QueryPerformanceFrequency( &f );
                long long llNow = t.QuadPart * 1000 / f.QuadPart;
                if ( !llEnd ) llEnd = llNow + 50;
                if ( llNow > llEnd ) { m_bLongFailed = true; break; }
                Sleep( 0 );
            }
            for ( int i = 0; i < 50 && k.pUnprepare( &hdr, sizeof( hdr ) ) == MIDIERR_STILLPLAYING; i++ ) Sleep( 1 );
            if ( !bSent ) m_bLongFailed = true;
            return bSent;
        }
    };

}

bool MidiOutputs::KdmapiAvailable() { return Kdmapi::Get().bAvailable; }
void MidiOutputs::SetKdmapiLongSends( bool bOn )
{
    g_bKdmapiLong.store( bOn, std::memory_order_relaxed );
}

void MidiOutputs::KdmapiLongCounts( uint64_t &llMessages, uint64_t &llBytes, size_t &iLargest )
{
    llMessages = g_llLongMessages.load( std::memory_order_relaxed );
    llBytes = g_llLongBytes.load( std::memory_order_relaxed );
    iLargest = g_iLongLargest.exchange( 0, std::memory_order_relaxed );
}

std::wstring MidiOutputs::KdmapiName() { return L"KDMAPI (OmniMIDI)"; }

bool MidiOutputs::KdmapiActiveVoices( unsigned &uVoices )
{
    Kdmapi &k = Kdmapi::Get();
    if ( !k.bAvailable || !k.pActiveVoices ) return false;
    uVoices = (unsigned)std::min< unsigned long long >( k.pActiveVoices(), UINT_MAX );
    return true;
}

bool MidiOutputs::KdmapiRenderingTime( float &fPercent )
{
    Kdmapi &k = Kdmapi::Get();
    if ( !k.bAvailable || !k.pRenderingTime ) return false;
    fPercent = k.pRenderingTime();
    return true;
}

std::wstring MidiOutputs::KdmapiStatus()
{
    Kdmapi &k = Kdmapi::Get();
    // (a KDMAPI synth installs its OmniMIDI.dll, the name the interface began with)
    if ( !k.hMod ) return L"Not available: no KDMAPI synth was found (its OmniMIDI.dll, in System32 or next to PFAviz++.exe).";
    if ( !k.bAvailable ) return L"Not available: a KDMAPI synth was found (OmniMIDI.dll) but does not report KDMAPI as available.";
    return L"Available.";
}

std::unique_ptr< MidiOutput > MidiOutputs::OpenKdmapi()
{
    auto p = std::make_unique< KdmapiOutput >();
    if ( !p->Open() ) return nullptr;
    return p;
}

std::unique_ptr< MidiOutput > MidiOutputs::OpenWinMM( int iDevice )
{
    if ( iDevice < 0 ) return nullptr;
    auto p = std::make_unique< WinMMOutput >();
    if ( !p->Open( iDevice ) ) return nullptr;
    return p;
}

namespace
{
    // The configured devices stay open from their first use until the program ends or the setting changes:
    // opening a synth (KDMAPI's InitializeKDMAPIStream, or a WinMM synth driver's midiOutOpen) loads its
    // soundfonts again, which took seconds on every song. Each screen gets a handle to them instead; one
    // screen uses them at a time (ChangeState waits for the old screen's audio to be released)
    struct Shared
    {
        struct Dev { int iDevice; std::wstring sName; std::shared_ptr< MidiOutput > pOut; };
        std::mutex mx;
        std::shared_ptr< MidiOutput > pKdmapi;
        std::vector< Dev > vWinmm;          // the WinMM devices open, each once however many ports use it
    };
    Shared &TheShared() { static Shared *p = new Shared; return *p; }   // (closed by CloseShared, never by exit)

    class SharedOutput : public MidiOutput
    {
    public:
        explicit SharedOutput( std::shared_ptr< MidiOutput > p ) : m_pOut( std::move( p ) ) {}
        // Released: the synth is left as a fresh open would find it (sound off, controllers, programs,
        // banks, volume, pan and the pitch bend range at their defaults) for whatever opens it next
        ~SharedOutput() override
        {
            m_pOut->AllNotesOff();
            uint32_t a[16 * 14];
            size_t n = 0;
            for ( uint32_t ch = 0; ch < 16; ch++ )
            {
                auto CC = [&]( uint32_t cc, uint32_t v ) { a[n++] = 0xB0 | ch | ( cc << 8 ) | ( v << 16 ); };
                CC( 120, 0 );                           // all sound off
                CC( 121, 0 );                           // reset all controllers (pitch bend, modulation, expression...)
                CC( 101, 0 ); CC( 100, 0 ); CC( 6, 2 ); CC( 38, 0 );  // pitch bend range: 2 semitones
                CC( 101, 127 ); CC( 100, 127 );         // RPN null
                CC( 7, 100 ); CC( 10, 64 );
                CC( 0, 0 ); CC( 32, 0 );
                a[n++] = 0xC0 | ch;                     // program 0
            }
            m_pOut->SendBatch( a, n );
            m_pOut->Flush();
        }
        void Send( uint32_t uMsg ) override { m_pOut->Send( uMsg ); }
        void SendBatch( const uint32_t *pMsgs, size_t n ) override { m_pOut->SendBatch( pMsgs, n ); }
        void Flush() override { m_pOut->Flush(); }
        bool SendSysEx( const uint8_t *pData, size_t n ) override { return m_pOut->SendSysEx( pData, n ); }
        void SetVolume( double dVolume ) override { m_pOut->SetVolume( dVolume ); }
        void ResetPlaybackState() override { m_pOut->ResetPlaybackState(); }
        const std::wstring &Name() const override { return m_pOut->Name(); }
        bool IsKdmapi() const override { return m_pOut->IsKdmapi(); }

    private:
        std::shared_ptr< MidiOutput > m_pOut;
    };

    std::wstring DeviceName( int iDevice )
    {
        MIDIOUTCAPSW moc;
        return iDevice >= 0 && midiOutGetDevCapsW( iDevice, &moc, sizeof( moc ) ) == MMSYSERR_NOERROR ? std::wstring( moc.szPname ) : std::wstring();
    }

    // What OpenConfigured opens now: KDMAPI, or each port's WinMM device and its name (empty: none, or not there)
    struct Plan
    {
        bool bKdmapi = false;
        int aDevice[AudioSettings::Ports];
        std::wstring aName[AudioSettings::Ports];
    };
    Plan ConfiguredPlan()
    {
        Config &config = Config::GetConfig();
        Plan plan;
        plan.bKdmapi = config.GetPerformanceSettings().bPreferKDMAPI && MidiOutputs::KdmapiAvailable();
        {
            std::lock_guard< std::mutex > lock( config.AudioMutex() );
            for ( int p = 0; p < AudioSettings::Ports; p++ ) plan.aDevice[p] = config.GetAudioSettings().aiPortDevice[p];
        }
        for ( int p = 0; p < AudioSettings::Ports; p++ ) plan.aName[p] = DeviceName( plan.aDevice[p] );
        return plan;
    }

    // The name (port 0's device, else the first port's with one, and how many more) and key (every port's
    // device) of an output of these ports' devices
    void NameAndKey( const Plan &plan, std::wstring &sName, std::wstring &sKey )
    {
        if ( plan.bKdmapi ) { sName = sKey = MidiOutputs::KdmapiName(); return; }
        sName.clear();
        sKey.clear();
        std::vector< std::wstring > vSeen;
        for ( const std::wstring &s : plan.aName )
        {
            sKey += s + L"\n";
            if ( !s.empty() && std::find( vSeen.begin(), vSeen.end(), s ) == vSeen.end() ) vSeen.push_back( s );
        }
        if ( vSeen.empty() ) return;
        sName = vSeen[0];
        if ( vSeen.size() > 1 ) sName += L" (+" + std::to_wstring( vSeen.size() - 1 ) + L" more)";
    }

    // The ports' output (OpenConfigured): each message goes to its port's device (bits 24-30), without
    // the port. One device sends on the caller's thread. With several, each has a thread of its own and
    // holds at most one batch waiting while it sends the last, so a slow device holds the sender back (as
    // one device did) instead of falling ever further behind
    class PortsOutput : public MidiOutput
    {
    public:
        // aOut[p]: port p's device, an index in vOuts (-1: none); bAll: every port's events (16-127 too) to vOuts[0]
        PortsOutput( std::vector< std::unique_ptr< MidiOutput > > vOuts, const int *aOut, bool bAll, std::wstring sName, std::wstring sKey )
            : m_aDev( new Dev[vOuts.size()] ), m_nDev( vOuts.size() ), m_bAll( bAll ), m_sName( std::move( sName ) ), m_sKey( std::move( sKey ) )
        {
            std::copy( aOut, aOut + AudioSettings::Ports, m_aOut );
            for ( size_t d = 0; d < m_nDev; d++ ) m_aDev[d].pOut = std::move( vOuts[d] );
            if ( m_nDev > 1 )
                for ( size_t d = 0; d < m_nDev; d++ ) m_aDev[d].thread = std::thread( &PortsOutput::DevThread, &m_aDev[d] );
        }
        ~PortsOutput() override
        {
            // (each thread sends what it holds first)
            for ( size_t d = 0; d < m_nDev; d++ )
            {
                Dev &dev = m_aDev[d];
                { std::lock_guard< std::mutex > lock( dev.mx ); dev.bStop = true; }
                dev.cv.notify_all();
                if ( dev.thread.joinable() ) dev.thread.join();
            }
        }
        void Send( uint32_t uMsg ) override { SendBatch( &uMsg, 1 ); }
        void SendBatch( const uint32_t *pMsgs, size_t n ) override
        {
            if ( m_nDev == 1 )
            {
                m_vMsgs.clear();
                for ( size_t i = 0; i < n; i++ )
                    if ( m_bAll || PortDev( pMsgs[i] ) == 0 ) m_vMsgs.push_back( pMsgs[i] & 0xFFFFFF );
                if ( !m_vMsgs.empty() ) m_aDev[0].pOut->SendBatch( m_vMsgs.data(), m_vMsgs.size() );
                return;
            }
            for ( size_t i = 0; i < n; i++ )
            {
                int d = PortDev( pMsgs[i] );
                if ( d >= 0 ) m_aDev[d].vBuild.push_back( pMsgs[i] & 0xFFFFFF );
            }
            for ( size_t d = 0; d < m_nDev; d++ ) Hand( m_aDev[d] );
        }
        void AllNotesOff() override
        {
            if ( m_nDev == 1 ) { m_aDev[0].pOut->AllNotesOff(); return; }
            for ( size_t d = 0; d < m_nDev; d++ )
            {
                Dev &dev = m_aDev[d];
                for ( uint32_t ch = 0; ch < 16; ch++ ) dev.vBuild.push_back( 0xB0 | ch | ( 0x7B << 8 ) );
                for ( uint32_t ch = 0; ch < 16; ch++ ) dev.vBuild.push_back( 0xB0 | ch | ( 0x40 << 8 ) );
                Hand( dev );
            }
        }
        // (the device threads' WinMM outputs hold nothing back)
        void Flush() override { if ( m_nDev == 1 ) m_aDev[0].pOut->Flush(); }
        bool SendSysEx( const uint8_t *pData, size_t n ) override
        {
            Drain();
            bool bOk = true;
            for ( size_t d = 0; d < m_nDev; d++ ) bOk = m_aDev[d].pOut->SendSysEx( pData, n ) && bOk;
            return bOk;
        }
        void SetVolume( double dVolume ) override { Drain(); for ( size_t d = 0; d < m_nDev; d++ ) m_aDev[d].pOut->SetVolume( dVolume ); }
        void ResetPlaybackState() override { Drain(); for ( size_t d = 0; d < m_nDev; d++ ) m_aDev[d].pOut->ResetPlaybackState(); }
        const std::wstring &Name() const override { return m_sName; }
        const std::wstring &Key() const override { return m_sKey; }
        bool IsKdmapi() const override { return m_aDev[0].pOut->IsKdmapi(); }

    private:
        struct Dev
        {
            std::unique_ptr< MidiOutput > pOut;
            std::vector< uint32_t > vBuild;     // the batch being split (the caller's)
            std::vector< uint32_t > vNext;      // the batch waiting for the thread
            bool bBusy = false, bStop = false;
            std::mutex mx;
            std::condition_variable cv;
            std::thread thread;
        };

        int PortDev( uint32_t uMsg ) const { uint32_t p = uMsg >> 24; return p < (uint32_t)AudioSettings::Ports ? m_aOut[p] : -1; }

        // The batch split for dev to its thread, once the one before it is taken
        void Hand( Dev &dev )
        {
            if ( dev.vBuild.empty() ) return;
            {
                std::unique_lock< std::mutex > lock( dev.mx );
                dev.cv.wait( lock, [&] { return dev.vNext.empty(); } );
                dev.vNext.swap( dev.vBuild );
            }
            dev.cv.notify_all();
        }
        // Until every thread has sent all it was given (then the devices are the caller's to use)
        void Drain()
        {
            if ( m_nDev == 1 ) return;
            for ( size_t d = 0; d < m_nDev; d++ )
            {
                Dev &dev = m_aDev[d];
                std::unique_lock< std::mutex > lock( dev.mx );
                dev.cv.wait( lock, [&] { return dev.vNext.empty() && !dev.bBusy; } );
            }
        }
        static void DevThread( Dev *pDev )
        {
            Dev &dev = *pDev;
            DWORD dwTask = 0;
            HANDLE hTask = AvSetMmThreadCharacteristicsW( L"Pro Audio", &dwTask );
            SetThreadPriority( GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL );
            std::vector< uint32_t > v;
            std::unique_lock< std::mutex > lock( dev.mx );
            for ( ;; )
            {
                dev.cv.wait( lock, [&] { return dev.bStop || !dev.vNext.empty(); } );
                if ( dev.vNext.empty() ) break;     // stopped, with nothing left to send
                v.swap( dev.vNext );
                dev.bBusy = true;
                lock.unlock();
                dev.cv.notify_all();
                dev.pOut->SendBatch( v.data(), v.size() );
                v.clear();
                lock.lock();
                dev.bBusy = false;
                dev.cv.notify_all();
            }
            if ( hTask ) AvRevertMmThreadCharacteristics( hTask );
        }

        std::unique_ptr< Dev[] > m_aDev;
        size_t m_nDev;
        int m_aOut[AudioSettings::Ports];
        bool m_bAll;
        std::wstring m_sName, m_sKey;
        std::vector< uint32_t > m_vMsgs;        // one device: the batch without the ports
    };
}

std::wstring MidiOutputs::ConfiguredName()
{
    std::wstring sName, sKey;
    NameAndKey( ConfiguredPlan(), sName, sKey );
    return sName;
}

std::wstring MidiOutputs::ConfiguredKey()
{
    std::wstring sName, sKey;
    NameAndKey( ConfiguredPlan(), sName, sKey );
    return sKey;
}

void MidiOutputs::CloseShared()
{
    Shared &s = TheShared();
    std::lock_guard< std::mutex > lock( s.mx );
    s.pKdmapi.reset();
    s.vWinmm.clear();
}

std::unique_ptr< MidiOutput > MidiOutputs::OpenConfigured( bool bTuning31, bool bPitchBend )
{
    Plan plan = ConfiguredPlan();
    std::vector< std::unique_ptr< MidiOutput > > vOuts;
    int aOut[AudioSettings::Ports];
    std::fill( aOut, aOut + AudioSettings::Ports, -1 );
    {
        Shared &s = TheShared();
        std::lock_guard< std::mutex > lock( s.mx );
        if ( plan.bKdmapi )
        {
            s.vWinmm.clear();
            if ( !s.pKdmapi ) s.pKdmapi = OpenKdmapi();
            if ( s.pKdmapi ) vOuts.push_back( std::make_unique< SharedOutput >( s.pKdmapi ) );
            else plan.bKdmapi = false;
        }
        if ( !plan.bKdmapi )
        {
            s.pKdmapi.reset();      // (closed before WinMM devices open, as before: some synths are both)
            // A device is kept while a port still has it (by its index and name: the list can change when
            // devices come and go)
            auto Same = [&]( const Shared::Dev &d, int p ) { return d.iDevice == plan.aDevice[p] && d.sName == plan.aName[p]; };
            s.vWinmm.erase( std::remove_if( s.vWinmm.begin(), s.vWinmm.end(),
                                            [&]( const Shared::Dev &d ) {
                                                for ( int p = 0; p < AudioSettings::Ports; p++ ) if ( Same( d, p ) ) return false;
                                                return true;
                                            } ),
                            s.vWinmm.end() );
            std::vector< MidiOutput * > vUsed;     // the shared device of each of vOuts
            for ( int p = 0; p < AudioSettings::Ports; p++ )
            {
                if ( plan.aName[p].empty() ) continue;
                auto it = std::find_if( s.vWinmm.begin(), s.vWinmm.end(), [&]( const Shared::Dev &d ) { return Same( d, p ); } );
                if ( it == s.vWinmm.end() )
                {
                    std::unique_ptr< MidiOutput > pNew = OpenWinMM( plan.aDevice[p] );
                    if ( !pNew ) { plan.aName[p].clear(); continue; }
                    s.vWinmm.push_back( { plan.aDevice[p], plan.aName[p], std::move( pNew ) } );
                    it = s.vWinmm.end() - 1;
                }
                auto itUsed = std::find( vUsed.begin(), vUsed.end(), it->pOut.get() );
                aOut[p] = (int)( itUsed - vUsed.begin() );
                if ( itUsed == vUsed.end() )
                {
                    vUsed.push_back( it->pOut.get() );
                    vOuts.push_back( std::make_unique< SharedOutput >( it->pOut ) );
                }
            }
        }
    }
    if ( vOuts.empty() ) return nullptr;
    // 31-EDO: each device tuned on its own
    if ( bTuning31 )
        for ( auto &o : vOuts )
        {
            if ( bPitchBend ) { o = std::make_unique< PitchBendTunedOutput >( std::move( o ) ); continue; }
            auto tuned = std::make_unique< ScaleTunedOutput >( std::move( o ) );
            if ( !tuned->Init() ) return nullptr;
            o = std::move( tuned );
        }
    std::wstring sName, sKey;
    NameAndKey( plan, sName, sKey );
    return std::make_unique< PortsOutput >( std::move( vOuts ), aOut, plan.bKdmapi, std::move( sName ), std::move( sKey ) );
}
