// MIDI outputs: WinMM devices, KDMAPI (OmniMIDI and compatible synths) and Maestro, behind one interface.
// Only one thread may send to an output at a time (KDMAPI is not documented as thread-safe).
#pragma once

#include <windows.h>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

class MidiOutput
{
public:
    virtual ~MidiOutput() {}
    virtual void Send( uint32_t uMsg ) = 0;                     // status | data1 << 8 | data2 << 16
    virtual void SendBatch( const uint32_t *pMsgs, size_t n ) { for ( size_t i = 0; i < n; i++ ) Send( pMsgs[i] ); }
    virtual void Flush() {}                                     // sends anything an output holds back (none do now)
    // A SysEx (or any long message) to port uPort, after what was sent before it and at the send time
    virtual bool SendSysEx( const uint8_t *pData, size_t n, uint32_t uPort = 0 ) { return false; }
    virtual void SetVolume( double dVolume ) {}
    virtual void ResetPlaybackState() {}
    // Maestro schedules what it is sent: the sends that follow play at wall time llAtUs
    // (Timer::NowMicroSecs), less its latency when that is removed (0 or past: at once). Outputs that
    // play at once ignore it
    virtual void SetSendTime( long long llAtUs ) {}
    // Drops what is scheduled and not yet played, resetting the synth (Maestro's reset; others hold nothing)
    virtual void DropQueued() {}
    virtual const std::wstring &Name() const = 0;
    // What tells this output's devices apart from others (ConfiguredKey); the name, but for the ports' output
    virtual const std::wstring &Key() const { return Name(); }
    virtual bool IsKdmapi() const { return false; }

    // The original's AllNotesOff: All Notes Off and Sustain off on all 16 channels (of every device)
    virtual void AllNotesOff()
    {
        for ( uint32_t ch = 0; ch < 16; ch++ ) Send( 0xB0 | ch | ( 0x7B << 8 ) );  // All notes off
        for ( uint32_t ch = 0; ch < 16; ch++ ) Send( 0xB0 | ch | ( 0x40 << 8 ) );  // Sustain off
    }
};

// For an output that wraps another and turns each message into others (the 31-EDO outputs): while a
// batch runs, what it emits is gathered and goes to the wrapped output as one batch (so KDMAPI long
// sends still get batches); otherwise it goes straight through
class BatchOut
{
public:
    explicit BatchOut( const std::unique_ptr< MidiOutput > &pOut ) : m_pOut( pOut ) {}
    void Emit( uint32_t uMsg ) { if ( m_bRunning ) m_vMsgs.push_back( uMsg ); else m_pOut->Send( uMsg ); }
    template< class F > void Run( const uint32_t *pMsgs, size_t n, F fnSend )
    {
        m_vMsgs.clear();
        m_bRunning = true;
        for ( size_t i = 0; i < n; i++ ) fnSend( pMsgs[i] );
        m_bRunning = false;
        if ( !m_vMsgs.empty() ) m_pOut->SendBatch( m_vMsgs.data(), m_vMsgs.size() );
    }

private:
    const std::unique_ptr< MidiOutput > &m_pOut;
    std::vector< uint32_t > m_vMsgs;
    bool m_bRunning = false;
};

namespace MidiOutputs
{
    bool KdmapiAvailable();                       // OmniMIDI.dll loads and reports KDMAPI available
    std::wstring KdmapiName();
    std::wstring KdmapiStatus();                  // one line for the Audio tab
    // The synth's voice count (GetVoiceCount, or GetActiveVoices in some versions) and rendering time
    // (CPU busy, percent): only newer KDMAPI synths have them (false: this one does not)
    bool KdmapiActiveVoices( unsigned &uVoices );
    bool KdmapiRenderingTime( float &fPercent );
    std::unique_ptr< MidiOutput > OpenKdmapi();
    // KDMAPI sends each batch as one long message (SendDirectLongData) of raw MIDI bytes with running
    // status, however long, instead of a call per event (Performance tab; off by default). Read per batch
    void SetKdmapiLongSends( bool bOn );
    // What long sends sent so far: messages, their bytes, and the largest one since the last call
    void KdmapiLongCounts( uint64_t &llMessages, uint64_t &llBytes, size_t &iLargest );
    // Maestro (maestro.dll): an engine of its own with a port for each MIDI port, events scheduled ahead
    // with timestamps (PlaybackEngine sends them MaestroLeadUs early)
    bool MaestroAvailable();
    std::wstring MaestroName();
    std::wstring MaestroStatus();                 // one line for the Audio tab
    // Long sends (as KDMAPI's, a long message per port and batch) and latency removal; read per batch
    void SetMaestroOptions( bool bLongSends, bool bRemoveLatency );
    // How long before its time an event is sent: 50 ms, plus the engine's latency when that is removed
    long long MaestroLeadUs();
    // Whether the engine reported it started again since the last call (its synth state lost)
    bool MaestroTakeRestarted();
    // The open engine's voices and render load (100: the whole time budget); false: none open
    bool MaestroStats( unsigned &uVoices, float &fRenderTime );
    // Maestro's settings for PFAviz++'s profile (an engine opened for it when none is); false: failed
    bool MaestroShowSettings();
    std::unique_ptr< MidiOutput > OpenWinMM( int iDevice );
    // The devices chosen in the settings: Maestro when preferred and available (each port to its port,
    // up to the ports it was opened with: Performance settings' max, or with auto ports the song's
    // highest port in uPortMask plus one, capped at the max; uPortMask 0 takes the engine open, if one
    // is; with 31-EDO every port to port 0), else KDMAPI when preferred and available (every port's events to
    // it), else the WinMM device of each MIDI port (AudioSettings::Ports). Messages carry their port in
    // bits 24-30 (Song.h): a port with no device, or past 15, is not played on WinMM. With more than one
    // WinMM device, each sends from a thread of its own.
    // Each device stays open between uses (each returns a handle to it, which resets the channels when
    // released), so a synth loads its soundfonts once, not per song; it closes when the setting changes
    // or at CloseShared (the game thread's end)
    std::unique_ptr< MidiOutput > OpenConfigured( bool bTuning31 = false, bool bPitchBend = false, uint32_t uPortMask = 0 );
    void CloseShared();
    // The name OpenConfigured would open now (empty when nothing would open): port 0's device (else the
    // first port's with one), and how many more
    std::wstring ConfiguredName();
    // The devices OpenConfigured would open now, as its output's Key() gives them
    std::wstring ConfiguredKey();
}
