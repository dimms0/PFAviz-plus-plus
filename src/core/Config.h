// PFAviz++ configuration. Same settings as the original (minus input, learn, labels and library),
// plus the Performance tab. Stored as UTF-8 INI in %APPDATA%\PFAviz++\config.ini.
#pragma once

#include <atomic>
#include <map>
#include <mutex>
#include <string>
#include <vector>

class IniFile;

#define APPNAME L"PFAviz++"
#define CLASSNAME L"PFAvizPP"
#define GFXCLASSNAME L"PFAvizPPGfx"
#define POSNCLASSNAME L"PFAvizPPPosCtrl"
#define MINWIDTH 640
#define MINHEIGHT 469

namespace PlayMode { enum State { Intro = 0, Splash = 1, Play = 160 }; }

struct VisualSettings
{
    void LoadDefaultValues();
    void Load( const IniFile &ini );
    void Save( IniFile &ini ) const;

    // All = the 88 piano keys (the original's "Show all 88 keys"); All128 = every MIDI key (the default)
    enum KeysShown { All, Song, Custom, All128, All256 } eKeysShown;
    int iFirstKey, iLastKey;
    bool bAlwaysShowControls;
    // The stats box's lines (Visual > Statistics...); uStats has bit 1 << Stat for each one shown, and
    // aStatOrder lists them all top to bottom. New lines are added at the end, so saved bits stay put.
    enum Stat { StatTime, StatFPS, StatRetired, StatNotes, StatNPS, StatPolyphony, StatSent, StatSkipped, StatCollapsed, StatLag,
                StatSkipping, StatOtherMs, StatNotesMs, StatSceneMs, StatPresentMs,
                StatDecoded, StatDecoderBusy, StatSenderBusy, StatRing, StatSendCost, StatTempo, StatVoices, StatSynthCpu, StatCC,
                StatMaxNPS, StatMaxPoly, StatCount };
    static constexpr unsigned NoteStats = 7u << StatNotes | 3u << StatMaxNPS;      // counted while a song loads (Song::noteStats)
    static constexpr unsigned PipelineStats = 31u << StatDecoded;
    static constexpr unsigned VoiceStats = 3u << StatVoices;    // asked of the synth (KDMAPI)
    static constexpr unsigned SynthStats = 31u << StatSent | PipelineStats | VoiceStats;  // need playback
    static constexpr unsigned FrameStats = 15u << StatOtherMs;  // frame time parts, live only
    // StatRetired: the original's "Score: N/A" line, removed (its bit and place kept so saved settings stay put)
    static constexpr unsigned AllStats = ( ( 1u << StatCount ) - 1 ) & ~( 1u << StatRetired );
    // The lines for troubleshooting playback, listed and drawn only with bAdvancedStats: what is sent, the
    // pipeline and the frame time (not the audio buffer, degrading, the skip threshold, voices or synth CPU)
    static constexpr unsigned AdvancedStats = 15u << StatSent | PipelineStats | FrameStats;
    // The lines drawn: uStats, less the advanced ones unless they are on
    unsigned ShownStats() const { return uStats & AllStats & ( bAdvancedStats ? ~0u : ~AdvancedStats ); }
    // The Statistics dialog's sections, each line's section, its label in the stats box and its name
    enum StatSection { SectionGeneral, SectionNotes, SectionSynth, SectionPipeline, SectionFrame, SectionCount };
    static const wchar_t *const SectionNames[SectionCount];
    static const int StatSections[StatCount];
    static const wchar_t *const StatLabels[StatCount];
    static const wchar_t *const StatNames[StatCount];
    static const unsigned char DefaultStatOrder[StatCount];
    unsigned uStats;
    bool bAdvancedStats;        // the advanced lines (AdvancedStats) can be chosen and are drawn
    unsigned char aStatOrder[StatCount];
    static const int MaxColors = 128;
    unsigned int colors[MaxColors], iBkgColor;     // the track colors: the first iColorCount are used
    unsigned int iBarColor;     // the keyboard's red bar
    int iColorCount;
    // The user's saved palettes (Visual tab: chosen, they replace the track colors), each its colours in order
    struct Palette { std::wstring sName; std::vector< unsigned > vColors; };
    std::vector< Palette > vPalettes;
    bool bBkgImage;             // the background image is shown
    std::wstring sBkgImage;     // its file, drawn over iBkgColor
    int iBkgFit;                // Renderer::ImageFit
    int iBkgOpacity;            // percent
    unsigned uClean;            // Clean flags (visual/Scene.h): the original's rounding quirks left out
    bool bHideLines;            // no key dividers or measure lines over the background
    bool bTickBased;            // notes placed by tick, not time (FastEngine::SetTickBased)
    bool bLoopColors;           // the track colors repeat (channel n gets colors[n % iColorCount]); off: random after them
    bool bUniqueColors;         // (not looping) the random colours each different, from each other and the track colours (Util::UniqueColors)
    bool bEdo31Keys;            // the 256-key view in the 31-EDO layout (31 keys an octave; Scene.cpp)
    bool bStatsScaled;          // the stats box's size is as at 1080p, scaled with the picture's height (off: pixels)
    int iStatsCX, iStatsCY;     // the box's size: its height over its lines sets the line height and font; the
                                // width is the least, widened to fit the text
    bool bStatsFontSet;         // the font's size set instead (iStatsFontPx), the height following it
    int iStatsFontPx;           // its height, pixels (scaled as the box is with bStatsScaled)
    bool bStatsPfaSize;         // the original's size: 156 wide, unscaled, its height by the lines shown
                                // (StatsDefaultCY), following them; iStatsCX/CY and bStatsScaled unused
                                // (bStatsFontSet wins)
    int iStatsCorner;           // StatsCorner bits: where the box sits (0: top right)
    std::wstring sStatsFont;    // the box's font (the original's: Tahoma)
    bool bStatsBackground;      // the box's translucent black background
    bool bStatsShadow;          // the text's shadow
    // The graphs of notes per second, polyphony and tempo over time (on in View > Graphs; set in
    // Visual > Graphs...)
    bool bGraph;
    struct GraphSettings
    {
        enum Series { NPS, Polyphony, Tempo, SeriesCount };
        bool abShow[SeriesCount];       // drawn
        bool abLine[SeriesCount];       // as a line (off: filled)
        bool abRight[SeriesCount];      // its text at the right (off: the left)
        unsigned aColor[SeriesCount];   // its colour (a COLORREF)
        int aiPlace[SeriesCount];       // its place top to bottom, 0 first, in any corner (in one box: its
                                        // text's place); each place held by one
        bool bZero;                     // the bottom at zero (off: at the lowest value shown)
        int iCorner;                    // StatsCorner bits (with the stats box there: next to it)
        int iSpanMs;                    // the time shown, ms (at least the counts' 1 ms bin)
        int iCX, iCY;                   // a box's size, pixels as at 1080p
        int iFontPx;                    // the text's height, pixels as at 1080p
        int iGrowMs, iShrinkMs;         // how quickly a scale follows its values up and down: the time to
                                        // get most of the way there (0: at once), ms of song time
        bool bScale;                    // a vertical scale: values at the left, lines across at them
        bool bMaxLine;                  // a line across at the highest value shown, with it written
        unsigned uMaxColor;             // its colour (a COLORREF)
        void Fix();                     // places not each held once: back to the series' order
    } graph;
    enum StatsCorner { StatsLeft = 1, StatsBottom = 2 };    // bottom: on the keyboard's red bar
    static const int StatsCXMin = 20, StatsCXMax = 3840, StatsCYMin = 8, StatsCYMax = 2160, StatsFontMin = 4, StatsFontMax = 400;
    // The original's box: 156 pixels wide, 16 a line and 3 above and below
    static int StatsDefaultCY( unsigned uStats ) { return 6 + 16 * std::max( 1, __builtin_popcount( uStats & AllStats ) ); }
};

struct AudioSettings
{
    void LoadDefaultValues();
    void Load( const IniFile &ini );
    void Save( IniFile &ini ) const;

    void LoadMIDIDevices();
    std::vector< std::wstring > vMIDIOutDevices;
    // MIDI ports (meta FF 21): each one's WinMM device, chosen by name (empty: none; port 0's empty: the
    // last device), and its index in vMIDIOutDevices (-1: none, or not there)
    static const int Ports = 16;
    int aiPortDevice[Ports];
    std::wstring asPortDesired[Ports];
    void ResolvePorts();

};

struct VideoSettings
{
    void LoadDefaultValues();
    void Load( const IniFile &ini );
    void Save( IniFile &ini ) const;

    bool bLimitFPS;
};

struct ControlsSettings
{
    void LoadDefaultValues();
    void Load( const IniFile &ini );
    void Save( IniFile &ini ) const;

    double dFwdBackSecs, dSpeedUpPct;
    double dNSpeedUpPct;        // Shift+Up/Down: the note speed's step
    bool bStartPaused;          // a song is paused at its start once it has loaded
};

// Offline video rendering (Performance > Render video...): rendered off-screen and piped to ffmpeg
struct ExportSettings
{
    void LoadDefaultValues();
    void Load( const IniFile &ini );
    void Save( IniFile &ini ) const;

    std::wstring sOutFile;
    bool bUseWindowSize;        // the graphics window's size instead of iWidth x iHeight
    int iWidth, iHeight;
    int iFPS;                   // 1-240
    int iCRF;                   // quality, 0-51 (x264's CRF scale, mapped onto each encoder's own; 0: lossless in software H.264 and HEVC)
    int iPreset;                // index into Presets (mapped onto each encoder's own speed levels)
    int iCodec, iBackend, iContainer;   // what is encoded (Codec), by which encoder (Backend), into which file format
    bool bShowStats;            // the top-right stats area
    bool bAudio;                // sAudioFile is muxed in (off: a silent video; the file is kept for next time)
    std::wstring sAudioFile;    // anything ffmpeg reads: WAV up to 64-bit float, FLAC up to 24-bit, ...
    int iAudioOffsetMs;         // the file starts at the song's 0 s mark, moved by this much (positive: later; -60 s to +60 s)
    bool bEndAtAudio;           // the video ends when its audio does (never before the song's last event); else
    int iEndMs;                 // ... this long after the song's last event (0 to 60 s), the audio fading out over the
                                // last of it (a second at most)
    static const wchar_t *const Presets[];
    static const int PresetCount;
    enum Codec { H264, Hevc, Av1, ProRes, Ffv1, CodecCount };
    enum Backend { Software, Nvenc, Amf, Qsv, BackendCount };
    enum Container { Mp4, Mkv, Mov, Avi, ContainerCount };
    static const wchar_t *const Codecs[CodecCount], *const Backends[BackendCount], *const Containers[ContainerCount], *const Extensions[ContainerCount];
    static bool HasBackend( int iCodec, int iBackend );     // ProRes and FFV1 are software only
    static bool Holds( int iContainer, int iCodec );        // the file format can store the codec
    static const wchar_t *EncoderName( int iCodec, int iBackend );     // ffmpeg's name for the encoder
    static bool Is420( int iCodec ) { return iCodec <= Av1; }   // encoded as 4:2:0 (the rest from RGB frames)
    // A frame side's limits: 65536 is the most any ffmpeg encoder takes (each one's own limit is found by
    // trying it, VideoExport.cpp); 4:2:0 and 4:2:2 need even sizes
    static const int MaxSide = 65536;
};

struct PerformanceSettings
{
    void LoadDefaultValues();
    void Load( const IniFile &ini );
    void Save( IniFile &ini ) const;

    int iWorkerThreads;         // loading and drawing (and video rendering); 0 = auto
    int iPlaybackThreads;       // the most threads decoding playback; 0 = auto
    bool bPreferKDMAPI;
    bool bTuning31;
    bool bTuning31PitchBend;
    bool bKdmapiLongSends;      // KDMAPI: each batch goes out as one long message of raw MIDI bytes (off: one call an event)
    bool bPreferMaestro;        // the Maestro output (over bPreferKDMAPI)
    bool bMaestroLongSends;     // Maestro: each batch goes out as one long message per port
    bool bMaestroRemoveLatency; // Maestro: events scheduled its latency earlier, so they are heard at their times
    int iMaestroMaxPorts;       // Maestro: the most ports it is opened with, 1-16
    bool bMaestroAutoPorts;     // Maestro: opened with the song's ports (up to iMaestroMaxPorts), else always the max
    bool bMaestroMergePorts;    // Maestro: opened with 1 port, every MIDI port's events sent to it (over the two above)
    bool bVelocitySkip;         // skip quiet note-ons while the output lags (off: every event is sent)
    bool bVelocityFloor;        // always skip note-ons quieter than iMinVelocity
    int iMinVelocity;
    bool bCollapseStacks;       // one voice per channel, key and tick (PlaybackDecoder::Params::bCollapse)
    bool bSendLimit;            // the send budget, iMaxSendsPerSec messages per second
    int iMaxSendsPerSec;
    bool bCompactVisual;
    int iBlockCacheMB;
    bool bLodCache;             // the fast renderer's LOD cache (DESIGN.md 8.11)
    bool bEndOpenNotes;         // layered compressed files: notes without a note-off last until the song's end (Song::bEndOpenNotes); on by default
    bool bExactTempo;           // exact tempo timing (TempoMap::bExact); on by default, off: the original's rounding per tempo segment
    bool bGpuInstancing;        // notes drawn by Renderer::DrawNoteInstances (not pixel-exact), off by default
    bool bDedup;                // identical tracks, and repeats in layered compressed files, loaded once (song/Dedup.h); off by default
    bool bDedupAssume;          // with it: the rest of a layer taken as repeats of its first tile when its size fits (on by default)
    bool bShowLoadStats;        // the loading window stays open with the statistics once a file has loaded (off by default)
    bool bFullLoadStats;        // the loading window's full statistics (off: a summary, while loading and after)
};

class PlaybackSettings
{
public:
    void LoadDefaultValues();
    void Load( const IniFile &ini );
    void Save( IniFile &ini ) const;

    void ToggleMute( bool bUpdateGUI = false ) { SetMute( !m_bMute, bUpdateGUI ); }
    void TogglePaused( bool bUpdateGUI = false ) { SetPaused( !m_bPaused, bUpdateGUI ); }
    void SetPosition( int iPosition );

    // Set accessors optionally update the GUI, as in the original.
    void SetPlayMode( PlayMode::State ePlayMode, bool bUpdateGUI = false );
    void SetPlayable( bool bPlayable, bool bUpdateGUI = false );
    void SetPaused( bool bPaused, bool bUpdateGUI = false );
    void SetStopped( bool bUpdateGUI = false );
    // The valid ranges (wider than the sliders, which keep theirs: typed in the boxes or reached with the keys):
    // playback speed 0.001% to 100,000%; note speed, the seconds a third of the view spans, 0.00005 to 1000
    // (shown as a multiple of the default 0.06: 1,200x to 0.00006x)
    static constexpr double SpeedMin = 1e-5, SpeedMax = 1000.0, NSpeedMin = 5e-5, NSpeedMax = 1000.0;
    void SetSpeed( double dSpeed, bool bUpdateGUI = false );
    void SetNSpeed( double dNSpeed, bool bUpdateGUI = false );
    void SetVolume( double dVolume, bool bUpdateGUI = false );
    void SetMute( bool bMute, bool bUpdateGUI = false );

    PlayMode::State GetPlayMode() const { return m_ePlayMode; }
    bool GetPlayable() const { return m_bPlayable; }
    bool GetPaused() const { return m_bPaused; }
    bool GetMute() const { return m_bMute; }
    double GetSpeed() const { return m_dSpeed; }
    double GetNSpeed() const { return m_dNSpeed; }
    double GetVolume() const { return m_dVolume; }

private:
    PlayMode::State m_ePlayMode;
    bool m_bPlayable, m_bPaused, m_bMute;
    double m_dSpeed, m_dNSpeed, m_dVolume;
};

class ViewSettings
{
public:
    void LoadDefaultValues();
    void Load( const IniFile &ini );
    void Save( IniFile &ini ) const;

    void ToggleControls( bool bUpdateGUI = false ) { SetControls( !m_bControls, bUpdateGUI ); }
    void ToggleKeyboard( bool bUpdateGUI = false ) { SetKeyboard( !m_bKeyboard, bUpdateGUI ); }
    void ToggleOnTop( bool bUpdateGUI = false ) { SetOnTop( !m_bOnTop, bUpdateGUI ); }
    void ToggleFullScreen( bool bUpdateGUI = false ) { SetFullScreen( !m_bFullScreen, bUpdateGUI ); }

    void SetMainPos( int iMainLeft, int iMainTop ) { m_iMainLeft = iMainLeft; m_iMainTop = iMainTop; }
    void SetMainSize( int iMainWidth, int iMainHeight ) { m_iMainWidth = iMainWidth; m_iMainHeight = iMainHeight; }
    void SetOffsetX( float f ) { m_fOffsetX = f; }
    void SetOffsetY( float f ) { m_fOffsetY = f; }
    void SetZoomX( float f ) { m_fZoomX = f; }
    void SetControls( bool b, bool bUpdateGUI = false );
    void SetKeyboard( bool b, bool bUpdateGUI = false );
    void SetOnTop( bool b, bool bUpdateGUI = false );
    void SetFullScreen( bool b, bool bUpdateGUI = false );
    void SetZoomMove( bool b, bool bUpdateGUI = false );
    // The other windows' places (the app's dialogs, by their titles): where each was last, for next time
    // A window's place: its top left, and its size when it can be resized (cx 0: none kept). Locked, as
    // windows of other threads keep theirs too
    struct Place { long x, y, cx = 0, cy = 0; };
    bool GetPlace( const std::wstring &sTitle, Place &pt ) const;
    void SetPlace( const std::wstring &sTitle, Place pt );

    int GetMainLeft() const { return m_iMainLeft; }
    int GetMainTop() const { return m_iMainTop; }
    int GetMainWidth() const { return m_iMainWidth; }
    int GetMainHeight() const { return m_iMainHeight; }
    float GetOffsetX() const { return m_fOffsetX; }
    float GetOffsetY() const { return m_fOffsetY; }
    float GetZoomX() const { return m_fZoomX; }
    bool GetControls() const { return m_bControls; }
    bool GetKeyboard() const { return m_bKeyboard; }
    bool GetOnTop() const { return m_bOnTop; }
    bool GetFullScreen() const { return m_bFullScreen; }
    bool GetZoomMove() const { return m_bZoomMove; }

private:
    bool m_bControls, m_bKeyboard, m_bOnTop, m_bFullScreen, m_bZoomMove;
    float m_fOffsetX, m_fOffsetY, m_fZoomX;
    int m_iMainLeft, m_iMainTop, m_iMainWidth, m_iMainHeight;
    std::map< std::wstring, Place > m_mPlaces;
    static std::mutex &PlacesLock();
};

class Config
{
public:
    static Config &GetConfig();
    static std::wstring GetFolder();   // %APPDATA%\PFAviz++ (created on demand)

    void LoadDefaultValues();
    void LoadConfigValues();
    // bIfChanged: only when the settings differ from the last save (the main window's periodic save,
    // so settings are kept even when the program does not end normally)
    bool SaveConfigValues( bool bIfChanged = false );
    void LoadMIDIDevices() { std::lock_guard< std::mutex > lock( m_mxAudio ); m_AudioSettings.LoadMIDIDevices(); }
    // The audio settings change on the UI thread and are read by the game and playback threads
    // (MidiOutputs): those readers hold this, and so do the two writers above and below
    std::mutex &AudioMutex() { return m_mxAudio; }

    const VisualSettings &GetVisualSettings() const { return m_VisualSettings; }
    const AudioSettings &GetAudioSettings() const { return m_AudioSettings; }
    AudioSettings CopyAudioSettings() { std::lock_guard< std::mutex > lock( m_mxAudio ); return m_AudioSettings; }
    const VideoSettings &GetVideoSettings() const { return m_VideoSettings; }
    const ControlsSettings &GetControlsSettings() const { return m_ControlsSettings; }
    const PerformanceSettings &GetPerformanceSettings() const { return m_PerformanceSettings; }
    const ExportSettings &GetExportSettings() const { return m_ExportSettings; }
    PlaybackSettings &GetPlaybackSettings() { return m_PlaybackSettings; }
    ViewSettings &GetViewSettings() { return m_ViewSettings; }

    // The game thread reads the visual settings every frame: their string (the background image's file)
    // only through GetBkgImage, under the lock this takes, when VisualGen has changed
    void SetVisualSettings( const VisualSettings &s ) { std::lock_guard< std::mutex > lock( m_mxVisual ); m_VisualSettings = s; m_uVisualGen++; }
    std::wstring GetBkgImage() const    // empty when none is shown
    {
        std::lock_guard< std::mutex > lock( m_mxVisual );
        return m_VisualSettings.bBkgImage ? m_VisualSettings.sBkgImage : std::wstring();
    }
    unsigned VisualGen() const { return m_uVisualGen.load(); }
    void SetAudioSettings( const AudioSettings &s ) { std::lock_guard< std::mutex > lock( m_mxAudio ); m_AudioSettings = s; }
    void SetVideoSettings( const VideoSettings &s ) { m_VideoSettings = s; }
    void SetControlsSettings( const ControlsSettings &s ) { m_ControlsSettings = s; }
    void SetPerformanceSettings( const PerformanceSettings &s ) { m_PerformanceSettings = s; }
    void SetExportSettings( const ExportSettings &s ) { m_ExportSettings = s; }

private:
    IniFile Settings() const;               // this program's settings as keys
    void RememberSaved();                   // m_pMine and m_sSaved from the settings now
    Config();
    Config( const Config & ) = delete;
    Config &operator=( const Config & ) = delete;

    VisualSettings m_VisualSettings;
    mutable std::mutex m_mxVisual;
    std::atomic< unsigned > m_uVisualGen{ 0 };
    std::mutex m_mxAudio;
    std::string m_sSaved;                   // this program's settings as last loaded or saved (SaveConfigValues)
    IniFile *m_pMine = nullptr;             // the same, as keys: what it changes is what differs from these
    AudioSettings m_AudioSettings;
    VideoSettings m_VideoSettings;
    ControlsSettings m_ControlsSettings;
    PerformanceSettings m_PerformanceSettings;
    ExportSettings m_ExportSettings;
    PlaybackSettings m_PlaybackSettings;
    ViewSettings m_ViewSettings;
};
