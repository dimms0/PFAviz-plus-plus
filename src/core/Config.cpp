#include "core/Config.h"

#include <windows.h>
#include <mmsystem.h>
#include <shlobj.h>
#include <algorithm>

#include "app/MainWindow.h"
#include "core/Ini.h"
#include "core/Util.h"
#include "midi/Notes.h"

Config &Config::GetConfig()
{
    static Config instance;
    return instance;
}

Config::Config()
{
    LoadDefaultValues();
    LoadConfigValues();
}

std::wstring Config::GetFolder()
{
    // Developer switch PFAVIZ_CONFIGDIR=DIR: the config in an existing folder of its own (test runs)
    if ( const wchar_t *sDir = _wgetenv( L"PFAVIZ_CONFIGDIR" ) )
        return GetFileAttributesW( sDir ) != INVALID_FILE_ATTRIBUTES ? std::wstring( sDir ) : std::wstring();
    PWSTR pPath = nullptr;
    if ( FAILED( SHGetKnownFolderPath( FOLDERID_RoamingAppData, KF_FLAG_CREATE, nullptr, &pPath ) ) )
        return std::wstring();
    std::wstring sFolder = std::wstring( pPath ) + L"\\" APPNAME;
    CoTaskMemFree( pPath );
    if ( GetFileAttributesW( sFolder.c_str() ) == INVALID_FILE_ATTRIBUTES && !CreateDirectoryW( sFolder.c_str(), nullptr ) )
        return std::wstring();
    return sFolder;
}

void Config::LoadDefaultValues()
{
    m_VisualSettings.LoadDefaultValues();
    m_AudioSettings.LoadDefaultValues();
    m_VideoSettings.LoadDefaultValues();
    m_ControlsSettings.LoadDefaultValues();
    m_PerformanceSettings.LoadDefaultValues();
    m_ExportSettings.LoadDefaultValues();
    m_PlaybackSettings.LoadDefaultValues();
    m_ViewSettings.LoadDefaultValues();
}

// Several versions may share the config, even at once: an older one knows fewer settings, and one that
// rewrote the file from its own would lose the others'. So a save starts from the file as it is, and
// puts over it only the settings this program changed (others keep what another program saved, and
// the ones it does not know). Versions that rewrite it whole came out before this: every setting is
// also kept in config.all.ini, which they never touch, and loading reads that under config.ini (so
// what they changed counts, and what they dropped comes back).
namespace
{
    const wchar_t *const ConfigFile = L"\\config.ini", *const ConfigAllFile = L"\\config.all.ini";
    const std::set< std::string > WholeSections = { "Palettes" };   // lists: a count and its items

    bool LoadShared( const std::wstring &sFolder, IniFile &ini )
    {
        IniFile file;
        bool bAll = ini.Load( sFolder + ConfigAllFile ), bFile = file.Load( sFolder + ConfigFile );
        ini.Overlay( file );
        return bAll || bFile;
    }
}

IniFile Config::Settings() const
{
    IniFile ini;
    ini.SetInt( "General", "ConfigVersion", 5 );
    m_VisualSettings.Save( ini );
    m_AudioSettings.Save( ini );
    m_VideoSettings.Save( ini );
    m_ControlsSettings.Save( ini );
    m_PerformanceSettings.Save( ini );
    m_ExportSettings.Save( ini );
    m_PlaybackSettings.Save( ini );
    m_ViewSettings.Save( ini );
    return ini;
}

void Config::LoadConfigValues()
{
    std::wstring sFolder = GetFolder();
    if ( sFolder.empty() ) return;
    IniFile ini;
    if ( !LoadShared( sFolder, ini ) ) { RememberSaved(); return; }
    m_VisualSettings.Load( ini );
    m_AudioSettings.Load( ini );
    m_VideoSettings.Load( ini );
    m_ControlsSettings.Load( ini );
    m_PerformanceSettings.Load( ini );
    m_ExportSettings.Load( ini );
    m_PlaybackSettings.Load( ini );
    m_ViewSettings.Load( ini );
    // (remembered before the changes below, so a save writes them: only what changed is merged)
    RememberSaved();

    // Version 1 configs (before the preferences dialog existed) only ever saved the default
    // "all 88 keys"; the default is now all 128 keys
    if ( ini.GetInt( "General", "ConfigVersion", 1 ) < 2 && m_VisualSettings.eKeysShown == VisualSettings::All )
        m_VisualSettings.eKeysShown = VisualSettings::All128;
    // Version 2 configs saved LodCache=0 while the cache did not exist yet; it is on by default now
    if ( ini.GetInt( "General", "ConfigVersion", 1 ) < 3 ) m_PerformanceSettings.bLodCache = true;
    // Version 3 configs saved CleanDrawing=0 as the default, and the audio file's offset from its first
    // sound; clean drawing is on by default now, and the offset is from the song's start
    if ( ini.GetInt( "General", "ConfigVersion", 1 ) < 4 )
    {
        if ( m_VisualSettings.uClean == 0 ) m_VisualSettings.uClean = 7;
        m_ExportSettings.iAudioOffsetMs = 0;
    }
    // Version 4 configs saved the loading statistics shown after every load; now off
    if ( ini.GetInt( "General", "ConfigVersion", 1 ) < 5 ) m_PerformanceSettings.bShowLoadStats = false;
}

void Config::RememberSaved()
{
    if ( !m_pMine ) m_pMine = new IniFile;
    *m_pMine = Settings();
    m_sSaved = m_pMine->Text();
}

bool Config::SaveConfigValues( bool bIfChanged )
{
    std::wstring sFolder = GetFolder();
    if ( sFolder.empty() ) return false;
    IniFile mine = Settings();
    std::string sText = mine.Text();
    if ( bIfChanged && sText == m_sSaved ) return true;
    // The shared settings as they are now, this program's changes over them
    IniFile ini;
    LoadShared( sFolder, ini );
    if ( !m_pMine ) RememberSaved();
    ini.MergeChanges( mine, *m_pMine, WholeSections );
    ini.Set( "General", "ConfigVersion", mine.GetString( "General", "ConfigVersion" ) );
    if ( !ini.Save( sFolder + ConfigFile ) ) return false;
    ini.Save( sFolder + ConfigAllFile );
    *m_pMine = mine;
    m_sSaved = sText;
    return true;
}

//-----------------------------------------------------------------------------
// Visual
//-----------------------------------------------------------------------------

const wchar_t *const VisualSettings::SectionNames[SectionCount] = { L"General", L"Notes", L"Synth", L"Playback pipeline", L"Frame time" };
const int VisualSettings::StatSections[StatCount] = {
    SectionGeneral, SectionGeneral, SectionGeneral, SectionNotes, SectionNotes, SectionNotes,
    SectionSynth, SectionSynth, SectionSynth, SectionSynth, SectionSynth,
    SectionFrame, SectionFrame, SectionFrame, SectionFrame,
    SectionPipeline, SectionPipeline, SectionPipeline, SectionPipeline, SectionPipeline,
    SectionGeneral, SectionSynth, SectionSynth, SectionNotes, SectionNotes, SectionNotes };
const wchar_t *const VisualSettings::StatLabels[StatCount] = {
    L"Time:", L"FPS:", L"", L"Notes:", L"NPS:", L"Polyphony:",
    L"Sent/s:", L"Skipped/s:", L"Collapsed/s:", L"Lag:", L"Skipping:",
    L"Other ms:", L"Notes ms:", L"Scene ms:", L"Present ms:",
    L"Decoded/s:", L"Decoder busy:", L"Sender busy:", L"Ring:", L"Send cost:",
    L"Tempo:", L"Voices:", L"Synth CPU:", L"CC events:", L"Max NPS:", L"Max Poly:" };
const wchar_t *const VisualSettings::StatNames[StatCount] = {
    L"Time", L"Frame rate", L"", L"Notes passed", L"NPS", L"Polyphony",
    L"Messages sent", L"Skipped", L"Collapsed", L"Lag", L"Velocity skip threshold",
    L"Other (frame ms)", L"Notes (frame ms)", L"Scene (frame ms)", L"Present (frame ms)",
    L"Messages decoded", L"Decoder busy", L"Sender busy", L"Ring fill", L"Send cost",
    L"Tempo (BPM)", L"Synth voices (KDMAPI, Maestro)", L"Synth CPU (KDMAPI, Maestro)", L"CC events passed", L"Max NPS (so far)", L"Max Poly (so far)" };
// The order the lines had before they could be moved: general, notes, synth, pipeline, frame time
const unsigned char VisualSettings::DefaultStatOrder[StatCount] = {
    StatTime, StatFPS, StatRetired, StatTempo, StatNotes, StatNPS, StatMaxNPS, StatPolyphony, StatMaxPoly, StatCC,
    StatSent, StatSkipped, StatCollapsed, StatLag, StatSkipping, StatVoices, StatSynthCpu,
    StatDecoded, StatDecoderBusy, StatSenderBusy, StatRing, StatSendCost,
    StatOtherMs, StatNotesMs, StatSceneMs, StatPresentMs };

void VisualSettings::LoadDefaultValues()
{
    eKeysShown = All128;
    bAlwaysShowControls = false;
    uStats = ( 1u << StatTime ) | NoteStats;
    bAdvancedStats = false;
    std::copy( DefaultStatOrder, DefaultStatOrder + StatCount, aStatOrder );
    iFirstKey = Notes::A0;
    iLastKey = Notes::C8;

    iBkgColor = 0x00303030;
    iBarColor = 0x000D0A98;
    bBkgImage = false;
    sBkgImage.clear();
    iBkgFit = 2;    // Renderer::FitStretch: the whole image in the notes area
    iBkgOpacity = 100;
    uClean = 7;     // all of the Clean flags (visual/Scene.h)
    bHideLines = false;
    bTickBased = false;
    bLoopColors = false;
    bUniqueColors = false;
    bEdo31Keys = false;
    bStatsScaled = false;
    iStatsCX = 156;
    iStatsCY = StatsDefaultCY( uStats );
    iStatsCorner = 0;
    sStatsFont = L"Tahoma";
    bStatsBackground = true;
    bStatsShadow = true;
    bStatsFontSet = false;
    iStatsFontPx = 15;
    bStatsPfaSize = true;
    bGraph = false;
    for ( int i = 0; i < GraphSettings::SeriesCount; i++ ) { graph.abShow[i] = true; graph.abLine[i] = graph.abRight[i] = false; graph.aiPlace[i] = i; }
    graph.aColor[GraphSettings::NPS] = 0x00FFA050;
    graph.aColor[GraphSettings::Polyphony] = 0x0040B0FF;
    graph.aColor[GraphSettings::Tempo] = 0x0080E060;
    graph.bZero = true;
    graph.iCorner = StatsLeft;
    graph.iSpanMs = 1000;
    graph.iCX = 800;
    graph.iCY = 200;
    graph.iFontPx = 18;
    graph.iGrowMs = 60;
    graph.iShrinkMs = 60;
    graph.bScale = false;
    graph.bMaxLine = false;
    graph.uMaxColor = 0x0000FFFF;
    int R, G, B, S = 80, V = 100;
    const int iColors = 16;     // the original's 16, as it made them
    for ( int i = 10, count = 0; count < iColors; i = ( i + 7 ) % iColors, count++ )
    {
        Util::HSVtoRGB( 360 * i / iColors, S, V, R, G, B );
        colors[count] = RGB( R, G, B );
    }
    std::swap( colors[2], colors[4] );
    // The rest, for a longer palette: hues a golden angle apart, in two shades
    for ( int i = iColors; i < MaxColors; i++ )
    {
        Util::HSVtoRGB( (int)( i * 137.508 ) % 360, i % 2 ? 65 : 85, i % 2 ? 90 : 100, R, G, B );
        colors[i] = RGB( R, G, B );
    }
    iColorCount = iColors;
}

// "R,G,B", or hex: "#RRGGBB" or "#RGB"
static unsigned ParseRGB( const std::string &s, unsigned uDefault )
{
    int r, g, b;
    unsigned v;
    int n = 0;
    if ( sscanf( s.c_str(), " #%x%n", &v, &n ) == 1 && ( n == (int)s.size() || s.find_first_not_of( ' ', n ) == std::string::npos ) )
    {
        const size_t iDigits = s.find_last_not_of( ' ' ) - s.find( '#' );
        if ( iDigits == 3 ) v = ( v >> 8 & 0xF ) * 0x110000 + ( v >> 4 & 0xF ) * 0x1100 + ( v & 0xF ) * 0x11;
        else if ( iDigits != 6 ) return uDefault;
        r = v >> 16 & 0xFF; g = v >> 8 & 0xFF; b = v & 0xFF;
    }
    else if ( sscanf( s.c_str(), "%d,%d,%d", &r, &g, &b ) != 3 ) return uDefault;
    return ( ( r & 0xFF ) << 0 ) | ( ( g & 0xFF ) << 8 ) | ( ( b & 0xFF ) << 16 );
}

static std::string FormatRGB( unsigned c )
{
    char buf[32];
    snprintf( buf, sizeof( buf ), "%u,%u,%u", ( c >> 0 ) & 0xFF, ( c >> 8 ) & 0xFF, ( c >> 16 ) & 0xFF );
    return buf;
}

static const char *const GraphNames[VisualSettings::GraphSettings::SeriesCount] = { "NPS", "Polyphony", "Tempo" };

void VisualSettings::GraphSettings::Fix()
{
    unsigned uPlaces = 0;
    for ( int i = 0; i < SeriesCount; i++ ) if ( aiPlace[i] >= 0 && aiPlace[i] < SeriesCount ) uPlaces |= 1u << aiPlace[i];
    if ( uPlaces != ( 1u << SeriesCount ) - 1 ) for ( int i = 0; i < SeriesCount; i++ ) aiPlace[i] = i;
}

static std::string FormatHex( unsigned c )
{
    char buf[16];
    snprintf( buf, sizeof( buf ), "#%02X%02X%02X", c & 0xFF, ( c >> 8 ) & 0xFF, ( c >> 16 ) & 0xFF );
    return buf;
}

void VisualSettings::Load( const IniFile &ini )
{
    // The saved palettes: Name<i> and Colors<i> (hex, space-separated)
    vPalettes.clear();
    const int iPalettes = std::clamp( ini.GetInt( "Palettes", "Count", 0 ), 0, 1000 );
    for ( int i = 0; i < iPalettes; i++ )
    {
        Palette pal;
        pal.sName = Util::Utf8ToWide( ini.GetString( "Palettes", "Name" + std::to_string( i ) ) );
        std::string sColors = ini.GetString( "Palettes", "Colors" + std::to_string( i ) );
        for ( size_t iPos = 0; iPos < sColors.size() && (int)pal.vColors.size() < MaxColors; )
        {
            size_t iEnd = sColors.find( ' ', iPos );
            if ( iEnd == std::string::npos ) iEnd = sColors.size();
            if ( iEnd > iPos ) pal.vColors.push_back( ParseRGB( sColors.substr( iPos, iEnd - iPos ), 0 ) );
            iPos = iEnd + 1;
        }
        if ( !pal.sName.empty() && !pal.vColors.empty() ) vPalettes.push_back( pal );
    }
    eKeysShown = static_cast< KeysShown >( std::clamp( ini.GetInt( "Visual", "KeysShown", eKeysShown ), 0, 4 ) );
    bAlwaysShowControls = ini.GetBool( "Visual", "AlwaysShowControls", bAlwaysShowControls );
    if ( ini.Has( "Visual", "Stats" ) ) uStats = (unsigned)ini.GetInt( "Visual", "Stats", (int)uStats ) & AllStats;
    else
    {
        // A config from before the Statistics dialog: its separate stats box switches
        uStats = ( ini.GetBool( "Visual", "ShowTime", true ) ? 1u << StatTime : 0 ) | ( ini.GetBool( "Video", "ShowFPS", false ) ? 1u << StatFPS : 0 ) |
                 ( ini.GetBool( "Performance", "ExtraStats", true ) ? NoteStats : 0 ) |
                 ( ini.GetBool( "Performance", "ShowPlaybackStats", false ) ? ( SynthStats & ~VoiceStats ) | FrameStats : 0 );
    }
    // The order: the saved lines in their order, then any line it lacks in the default order
    {
        bool abSeen[StatCount] = {};
        int n = 0;
        std::string s = ini.GetString( "Visual", "StatOrder" );
        for ( size_t i = 0; i < s.size(); )
        {
            size_t j = s.find( ',', i );
            if ( j == std::string::npos ) j = s.size();
            int iStat = atoi( s.substr( i, j - i ).c_str() );
            if ( iStat >= 0 && iStat < StatCount && !abSeen[iStat] ) { abSeen[iStat] = true; aStatOrder[n++] = (unsigned char)iStat; }
            i = j + 1;
        }
        // (a line the config predates goes after the line before it in the default order, and is
        // shown when that one is: Max NPS under NPS, Max Poly under Polyphony)
        for ( int i = 0; i < StatCount; i++ )
        {
            const unsigned char uStat = DefaultStatOrder[i];
            if ( abSeen[uStat] ) continue;
            int iAt = n;
            if ( i > 0 && n > 0 )
                for ( int k = 0; k < n; k++ )
                    if ( aStatOrder[k] == DefaultStatOrder[i - 1] ) { iAt = k + 1; break; }
            for ( int k = n; k > iAt; k-- ) aStatOrder[k] = aStatOrder[k - 1];
            aStatOrder[iAt] = uStat;
            n++;
            abSeen[uStat] = true;
            if ( !s.empty() && i > 0 && ( uStats >> DefaultStatOrder[i - 1] ) & 1 ) uStats |= 1u << uStat;
        }
    }
    // (a config from before the switch: on when it shows any of those lines, so they stay)
    bAdvancedStats = ini.GetBool( "Visual", "AdvancedStats", ( uStats & AdvancedStats ) != 0 );
    iFirstKey = std::clamp( ini.GetInt( "Visual", "FirstKey", iFirstKey ), 0, 255 );
    iLastKey = std::clamp( ini.GetInt( "Visual", "LastKey", iLastKey ), 0, 255 );
    iColorCount = std::clamp( ini.GetInt( "Visual", "ColorCount", iColorCount ), 1, MaxColors );
    for ( int i = 0; i < MaxColors; i++ )
        colors[i] = ParseRGB( ini.GetString( "Visual", "Color" + std::to_string( i ) ), colors[i] );
    iBkgColor = ParseRGB( ini.GetString( "Visual", "BkgColor" ), iBkgColor );
    iBarColor = ParseRGB( ini.GetString( "Visual", "BarColor" ), iBarColor );
    sBkgImage = Util::Utf8ToWide( ini.GetString( "Visual", "BkgImage" ) );
    bBkgImage = ini.GetBool( "Visual", "BkgImageOn", !sBkgImage.empty() );   // a file chosen before the switch: on
    iBkgFit = std::clamp( ini.GetInt( "Visual", "BkgImageFit", iBkgFit ), 0, 4 );
    iBkgOpacity = std::clamp( ini.GetInt( "Visual", "BkgImageOpacity", iBkgOpacity ), 0, 100 );
    uClean = (unsigned)ini.GetInt( "Visual", "CleanDrawing", (int)uClean ) & 7;
    bHideLines = ini.GetBool( "Visual", "HideLines", bHideLines );
    bTickBased = ini.GetBool( "Visual", "TickBased", bTickBased );
    bLoopColors = ini.GetBool( "Visual", "LoopColors", bLoopColors );
    bUniqueColors = ini.GetBool( "Visual", "UniqueColors", bUniqueColors );
    bEdo31Keys = ini.GetBool( "Visual", "Edo31Keys", bEdo31Keys );
    bStatsScaled = ini.GetBool( "Visual", "StatsScaled", bStatsScaled );
    // (saved before as a percent of the original's box, at the lines then shown: its size in pixels)
    const int iOldSize = std::clamp( ini.GetInt( "Visual", "StatsSize", 100 ), 25, 400 );
    iStatsCX = std::clamp( ini.GetInt( "Visual", "StatsWidth", 156 * iOldSize / 100 ), StatsCXMin, StatsCXMax );
    iStatsCY = std::clamp( ini.GetInt( "Visual", "StatsHeight", StatsDefaultCY( uStats ) * iOldSize / 100 ), StatsCYMin, StatsCYMax );
    iStatsCorner = ini.GetInt( "Visual", "StatsCorner", iStatsCorner ) & 3;
    if ( ini.Has( "Visual", "StatsFont" ) ) sStatsFont = Util::Utf8ToWide( ini.GetString( "Visual", "StatsFont" ) );
    if ( sStatsFont.empty() || sStatsFont.size() >= LF_FACESIZE ) sStatsFont = L"Tahoma";
    bStatsBackground = ini.GetBool( "Visual", "StatsBackground", bStatsBackground );
    bStatsShadow = ini.GetBool( "Visual", "StatsShadow", bStatsShadow );
    bStatsFontSet = ini.GetBool( "Visual", "StatsFontSet", bStatsFontSet );
    iStatsFontPx = std::clamp( ini.GetInt( "Visual", "StatsFontPx", iStatsFontPx ), StatsFontMin, StatsFontMax );
    // (a height saved before this option: kept as set)
    bStatsPfaSize = ini.GetBool( "Visual", "StatsPfaSize", !ini.Has( "Visual", "StatsHeight" ) && !ini.Has( "Visual", "StatsSize" ) );
    if ( bStatsFontSet ) bStatsPfaSize = false;
    bGraph = ini.GetBool( "Visual", "Graph", bGraph );
    for ( int i = 0; i < GraphSettings::SeriesCount; i++ )
    {
        const std::string sName = GraphNames[i];
        graph.abShow[i] = ini.GetBool( "Graphs", "Show" + sName, graph.abShow[i] );
        graph.abLine[i] = ini.GetBool( "Graphs", "Line" + sName, graph.abLine[i] );
        graph.abRight[i] = ini.GetBool( "Graphs", "Right" + sName, graph.abRight[i] );
        graph.aiPlace[i] = ini.GetInt( "Graphs", "Place" + sName, graph.aiPlace[i] );
        graph.aColor[i] = ParseRGB( ini.GetString( "Graphs", "Color" + sName ), graph.aColor[i] );
    }
    graph.bZero = ini.GetBool( "Graphs", "Zero", graph.bZero );
    graph.iCorner = ini.GetInt( "Graphs", "Corner", graph.iCorner ) & 3;
    if ( ini.Has( "Graphs", "Seconds" ) ) graph.iSpanMs = ini.GetInt( "Graphs", "Seconds", 1 ) * 1000;    // (as saved before)
    graph.iSpanMs = std::clamp( ini.GetInt( "Graphs", "SpanMs", graph.iSpanMs ), 1, 600000 );
    graph.iCX = std::clamp( ini.GetInt( "Graphs", "Width", graph.iCX ), 60, 3840 );
    graph.iCY = std::clamp( ini.GetInt( "Graphs", "Height", graph.iCY ), 30, 2160 );
    graph.iFontPx = std::clamp( ini.GetInt( "Graphs", "FontSize", graph.iFontPx ), 6, 200 );
    graph.iGrowMs = std::clamp( ini.GetInt( "Graphs", "GrowMs", graph.iGrowMs ), 0, 10000 );
    graph.iShrinkMs = std::clamp( ini.GetInt( "Graphs", "ShrinkMs", graph.iShrinkMs ), 0, 10000 );
    graph.bScale = ini.GetBool( "Graphs", "Scale", graph.bScale );
    graph.bMaxLine = ini.GetBool( "Graphs", "MaxLine", graph.bMaxLine );
    graph.uMaxColor = ParseRGB( ini.GetString( "Graphs", "MaxColor" ), graph.uMaxColor );
    graph.Fix();
}

void VisualSettings::Save( IniFile &ini ) const
{
    ini.SetInt( "Palettes", "Count", (int)vPalettes.size() );
    for ( size_t i = 0; i < vPalettes.size(); i++ )
    {
        std::string sColors;
        for ( unsigned c : vPalettes[i].vColors ) sColors += ( sColors.empty() ? "" : " " ) + FormatHex( c );
        ini.Set( "Palettes", "Name" + std::to_string( i ), Util::WideToUtf8( vPalettes[i].sName ) );
        ini.Set( "Palettes", "Colors" + std::to_string( i ), sColors );
    }
    ini.SetInt( "Visual", "KeysShown", eKeysShown );
    ini.SetInt( "Visual", "AlwaysShowControls", bAlwaysShowControls );
    ini.SetInt( "Visual", "Stats", (int)uStats );
    ini.SetInt( "Visual", "AdvancedStats", bAdvancedStats );
    std::string sOrder;
    for ( int i = 0; i < StatCount; i++ ) sOrder += ( i ? "," : "" ) + std::to_string( aStatOrder[i] );
    ini.Set( "Visual", "StatOrder", sOrder );
    ini.SetInt( "Visual", "FirstKey", iFirstKey );
    ini.SetInt( "Visual", "LastKey", iLastKey );
    ini.SetInt( "Visual", "ColorCount", iColorCount );
    for ( int i = 0; i < std::max( iColorCount, 16 ); i++ )     // (at least the 16 of old, so a lower count keeps them)
        ini.Set( "Visual", "Color" + std::to_string( i ), FormatRGB( colors[i] ) );
    ini.Set( "Visual", "BkgColor", FormatRGB( iBkgColor ) );
    ini.Set( "Visual", "BarColor", FormatRGB( iBarColor ) );
    ini.SetInt( "Visual", "BkgImageOn", bBkgImage );
    ini.Set( "Visual", "BkgImage", Util::WideToUtf8( sBkgImage ) );
    ini.SetInt( "Visual", "BkgImageFit", iBkgFit );
    ini.SetInt( "Visual", "BkgImageOpacity", iBkgOpacity );
    ini.SetInt( "Visual", "CleanDrawing", uClean );
    ini.SetInt( "Visual", "HideLines", bHideLines );
    ini.SetInt( "Visual", "TickBased", bTickBased );
    ini.SetInt( "Visual", "LoopColors", bLoopColors );
    ini.SetInt( "Visual", "UniqueColors", bUniqueColors );
    ini.SetInt( "Visual", "Edo31Keys", bEdo31Keys );
    ini.SetInt( "Visual", "StatsScaled", bStatsScaled );
    ini.SetInt( "Visual", "StatsWidth", iStatsCX );
    ini.SetInt( "Visual", "StatsHeight", iStatsCY );
    ini.SetInt( "Visual", "StatsCorner", iStatsCorner );
    ini.Set( "Visual", "StatsFont", Util::WideToUtf8( sStatsFont ) );
    ini.SetInt( "Visual", "StatsBackground", bStatsBackground );
    ini.SetInt( "Visual", "StatsShadow", bStatsShadow );
    ini.SetInt( "Visual", "StatsFontSet", bStatsFontSet );
    ini.SetInt( "Visual", "StatsFontPx", iStatsFontPx );
    ini.SetInt( "Visual", "StatsPfaSize", bStatsPfaSize );
    ini.SetInt( "Visual", "Graph", bGraph );
    for ( int i = 0; i < GraphSettings::SeriesCount; i++ )
    {
        const std::string sName = GraphNames[i];
        ini.SetInt( "Graphs", "Show" + sName, graph.abShow[i] );
        ini.SetInt( "Graphs", "Line" + sName, graph.abLine[i] );
        ini.SetInt( "Graphs", "Right" + sName, graph.abRight[i] );
        ini.SetInt( "Graphs", "Place" + sName, graph.aiPlace[i] );
        ini.Set( "Graphs", "Color" + sName, FormatRGB( graph.aColor[i] ) );
    }
    ini.SetInt( "Graphs", "Zero", graph.bZero );
    ini.SetInt( "Graphs", "Corner", graph.iCorner );
    ini.SetInt( "Graphs", "SpanMs", graph.iSpanMs );
    ini.SetInt( "Graphs", "Width", graph.iCX );
    ini.SetInt( "Graphs", "Height", graph.iCY );
    ini.SetInt( "Graphs", "FontSize", graph.iFontPx );
    ini.SetInt( "Graphs", "GrowMs", graph.iGrowMs );
    ini.SetInt( "Graphs", "ShrinkMs", graph.iShrinkMs );
    ini.SetInt( "Graphs", "Scale", graph.bScale );
    ini.SetInt( "Graphs", "MaxLine", graph.bMaxLine );
    ini.Set( "Graphs", "MaxColor", FormatRGB( graph.uMaxColor ) );
}

//-----------------------------------------------------------------------------
// Audio
//-----------------------------------------------------------------------------

void AudioSettings::LoadDefaultValues()
{
    for ( std::wstring &d : asPortDesired ) d.clear();
    LoadMIDIDevices();
}

void AudioSettings::LoadMIDIDevices()
{
    vMIDIOutDevices.clear();
    int iNumOutDevs = midiOutGetNumDevs();
    for ( int i = 0; i < iNumOutDevs; i++ )
    {
        MIDIOUTCAPSW moc;
        midiOutGetDevCapsW( i, &moc, sizeof( moc ) );
        vMIDIOutDevices.push_back( moc.szPname );
    }
    ResolvePorts();
}

void AudioSettings::ResolvePorts()
{
    for ( int p = 0; p < Ports; p++ )
    {
        aiPortDevice[p] = -1;
        for ( size_t i = 0; i < vMIDIOutDevices.size() && !asPortDesired[p].empty(); i++ )
            if ( vMIDIOutDevices[i] == asPortDesired[p] ) { aiPortDevice[p] = (int)i; break; }
    }
    if ( asPortDesired[0].empty() ) aiPortDevice[0] = (int)vMIDIOutDevices.size() - 1;
}

// Port 0's device keeps the key the one device had
static std::string PortKey( int p ) { return p ? "MIDIOutDevicePort" + std::to_string( p ) : "MIDIOutDevice"; }

void AudioSettings::Load( const IniFile &ini )
{
    for ( int p = 0; p < Ports; p++ )
        if ( ini.Has( "Audio", PortKey( p ) ) ) asPortDesired[p] = Util::Utf8ToWide( ini.GetString( "Audio", PortKey( p ) ) );
    ResolvePorts();
}

void AudioSettings::Save( IniFile &ini ) const
{
    for ( int p = 0; p < Ports; p++ )
        if ( !asPortDesired[p].empty() ) ini.Set( "Audio", PortKey( p ), Util::WideToUtf8( asPortDesired[p] ) );
}

//-----------------------------------------------------------------------------
// Video, Controls, Performance
//-----------------------------------------------------------------------------

void VideoSettings::LoadDefaultValues()
{
    bLimitFPS = true;
}

void VideoSettings::Load( const IniFile &ini )
{
    bLimitFPS = ini.GetBool( "Video", "LimitFPS", bLimitFPS );
}

void VideoSettings::Save( IniFile &ini ) const
{
    ini.SetInt( "Video", "LimitFPS", bLimitFPS );
}

void ControlsSettings::LoadDefaultValues()
{
    dFwdBackSecs = 3.0;
    dSpeedUpPct = 10.0;
    dNSpeedUpPct = 10.0;
    bStartPaused = false;
}

void ControlsSettings::Load( const IniFile &ini )
{
    dFwdBackSecs = ini.GetDouble( "Controls", "FwdBackSecs", dFwdBackSecs );
    dSpeedUpPct = ini.GetDouble( "Controls", "SpeedUpPct", dSpeedUpPct );
    dNSpeedUpPct = ini.GetDouble( "Controls", "NoteSpeedUpPct", dNSpeedUpPct );
    bStartPaused = ini.GetBool( "Controls", "StartPaused", bStartPaused );
}

void ControlsSettings::Save( IniFile &ini ) const
{
    ini.SetDouble( "Controls", "FwdBackSecs", dFwdBackSecs );
    ini.SetDouble( "Controls", "SpeedUpPct", dSpeedUpPct );
    ini.SetDouble( "Controls", "NoteSpeedUpPct", dNSpeedUpPct );
    ini.SetInt( "Controls", "StartPaused", bStartPaused );
}

const wchar_t *const ExportSettings::Presets[] = { L"ultrafast", L"superfast", L"veryfast", L"faster", L"fast",
                                                   L"medium", L"slow", L"slower", L"veryslow" };
const int ExportSettings::PresetCount = sizeof( Presets ) / sizeof( Presets[0] );
const wchar_t *const ExportSettings::Codecs[CodecCount] = { L"H.264", L"HEVC (H.265)", L"AV1", L"ProRes 422 HQ", L"FFV1 (lossless RGB)" };
const wchar_t *const ExportSettings::Backends[BackendCount] = { L"Software (CPU)", L"NVIDIA NVENC", L"AMD AMF", L"Intel Quick Sync" };
const wchar_t *const ExportSettings::Containers[ContainerCount] = { L"MP4", L"MKV (Matroska)", L"MOV (QuickTime)", L"AVI" };
const wchar_t *const ExportSettings::Extensions[ContainerCount] = { L"mp4", L"mkv", L"mov", L"avi" };

bool ExportSettings::HasBackend( int iCodec, int iBackend )
{
    return iBackend == Software || iCodec == H264 || iCodec == Hevc || iCodec == Av1;
}

bool ExportSettings::Holds( int iContainer, int iCodec )
{
    switch ( iContainer )
    {
        case Mp4: return iCodec == H264 || iCodec == Hevc || iCodec == Av1;
        case Mov: return iCodec == H264 || iCodec == Hevc || iCodec == ProRes;
        case Avi: return iCodec == H264 || iCodec == Ffv1;
        default: return true;   // MKV
    }
}

const wchar_t *ExportSettings::EncoderName( int iCodec, int iBackend )
{
    static const wchar_t *const aNames[3][BackendCount] = {
        { L"libx264", L"h264_nvenc", L"h264_amf", L"h264_qsv" },
        { L"libx265", L"hevc_nvenc", L"hevc_amf", L"hevc_qsv" },
        { L"libsvtav1", L"av1_nvenc", L"av1_amf", L"av1_qsv" } };
    if ( iCodec == ProRes ) return L"prores_ks";
    if ( iCodec == Ffv1 ) return L"ffv1";
    return aNames[std::clamp( iCodec, 0, 2 )][std::clamp( iBackend, 0, BackendCount - 1 )];
}

void ExportSettings::LoadDefaultValues()
{
    sOutFile.clear();
    bUseWindowSize = false;
    iWidth = 1920;
    iHeight = 1080;
    iFPS = 60;
    iCRF = 20;
    iPreset = 2;    // veryfast
    iCodec = H264;
    iBackend = Software;
    iContainer = Mp4;
    bShowStats = true;
    bAudio = false;
    sAudioFile.clear();
    iAudioOffsetMs = 0;
    bEndAtAudio = false;
    iEndMs = 500;
}

void ExportSettings::Load( const IniFile &ini )
{
    sOutFile = Util::Utf8ToWide( ini.GetString( "Export", "OutFile" ) );
    bUseWindowSize = ini.GetBool( "Export", "UseWindowSize", bUseWindowSize );
    iWidth = std::clamp( ini.GetInt( "Export", "Width", iWidth ), 16, MaxSide );
    iHeight = std::clamp( ini.GetInt( "Export", "Height", iHeight ), 16, MaxSide );
    iFPS = std::clamp( ini.GetInt( "Export", "FPS", iFPS ), 1, 240 );
    iCRF = std::clamp( ini.GetInt( "Export", "CRF", iCRF ), 0, 51 );
    iPreset = std::clamp( ini.GetInt( "Export", "Preset", iPreset ), 0, PresetCount - 1 );
    if ( ini.Has( "Export", "Codec" ) )
    {
        iCodec = std::clamp( ini.GetInt( "Export", "Codec", iCodec ), 0, CodecCount - 1 );
        iBackend = std::clamp( ini.GetInt( "Export", "Backend", iBackend ), 0, BackendCount - 1 );
        iContainer = std::clamp( ini.GetInt( "Export", "Container", iContainer ), 0, ContainerCount - 1 );
    }
    else if ( ini.Has( "Export", "Encoder" ) )
    {
        // Before the codec, encoder and format were apart: x264, then NVENC, AMF and QSV, each H.264 then HEVC
        int e = std::clamp( ini.GetInt( "Export", "Encoder", 0 ), 0, 6 );
        iCodec = e && !( e & 1 ) ? Hevc : H264;
        iBackend = ( e + 1 ) / 2;
        size_t iDot = sOutFile.find_last_of( L'.' );
        iContainer = iDot != std::wstring::npos && _wcsicmp( sOutFile.c_str() + iDot, L".mkv" ) == 0 ? Mkv : Mp4;
    }
    if ( !HasBackend( iCodec, iBackend ) ) iBackend = Software;
    bShowStats = ini.GetBool( "Export", "ShowStats", bShowStats );
    sAudioFile = Util::Utf8ToWide( ini.GetString( "Export", "AudioFile" ) );
    bAudio = ini.GetBool( "Export", "Audio", !sAudioFile.empty() );     // before the switch: on when a file was set
    iAudioOffsetMs = std::clamp( ini.GetInt( "Export", "AudioOffsetMs", iAudioOffsetMs ), -60000, 60000 );
    bEndAtAudio = ini.GetBool( "Export", "EndAtAudio", bEndAtAudio );
    iEndMs = std::clamp( ini.GetInt( "Export", "EndMs", iEndMs ), 0, 60000 );
}

void ExportSettings::Save( IniFile &ini ) const
{
    if ( !sOutFile.empty() ) ini.Set( "Export", "OutFile", Util::WideToUtf8( sOutFile ) );
    ini.SetInt( "Export", "UseWindowSize", bUseWindowSize );
    ini.SetInt( "Export", "Width", iWidth );
    ini.SetInt( "Export", "Height", iHeight );
    ini.SetInt( "Export", "FPS", iFPS );
    ini.SetInt( "Export", "CRF", iCRF );
    ini.SetInt( "Export", "Preset", iPreset );
    ini.SetInt( "Export", "Codec", iCodec );
    ini.SetInt( "Export", "Backend", iBackend );
    ini.SetInt( "Export", "Container", iContainer );
    ini.SetInt( "Export", "ShowStats", bShowStats );
    ini.SetInt( "Export", "Audio", bAudio );
    ini.Set( "Export", "AudioFile", Util::WideToUtf8( sAudioFile ) );
    ini.SetInt( "Export", "AudioOffsetMs", iAudioOffsetMs );
    ini.SetInt( "Export", "EndAtAudio", bEndAtAudio );
    ini.SetInt( "Export", "EndMs", iEndMs );
}

void PerformanceSettings::LoadDefaultValues()
{
    iWorkerThreads = 0;
    iPlaybackThreads = 0;
    bPreferKDMAPI = true;
    bTuning31 = false;
    bTuning31PitchBend = false;
    bKdmapiLongSends = false;
    bPreferMaestro = false;
    bMaestroLongSends = false;
    bMaestroRemoveLatency = true;
    iMaestroMaxPorts = 16;
    bMaestroAutoPorts = true;
    bMaestroMergePorts = false;
    bVelocitySkip = false;
    bVelocityFloor = false;
    iMinVelocity = 20;
    bCollapseStacks = false;
    bEndOpenNotes = true;
    bExactTempo = true;
    bDedup = false;
    bDedupAssume = true;
    bSendLimit = false;
    iMaxSendsPerSec = 2000000;
    bCompactVisual = true;
    iBlockCacheMB = 64;
    bLodCache = true;
    bGpuInstancing = false;
    bShowLoadStats = false;
    bFullLoadStats = false;
}

void PerformanceSettings::Load( const IniFile &ini )
{
    iWorkerThreads = std::clamp( ini.GetInt( "Performance", "WorkerThreads", iWorkerThreads ), 0, 256 );
    // Playback used the worker threads setting before it had its own
    iPlaybackThreads = std::clamp( ini.GetInt( "Performance", "PlaybackThreads", iWorkerThreads ), 0, 256 );
    bPreferKDMAPI = ini.GetBool( "Performance", "PreferKDMAPI", bPreferKDMAPI );
    bTuning31 = ini.GetBool( "Performance", "Tuning31", bTuning31 );
    bTuning31PitchBend = ini.GetBool( "Performance", "Tuning31PitchBend", bTuning31PitchBend );
    bKdmapiLongSends = ini.GetBool( "Performance", "KdmapiLongSends", bKdmapiLongSends );
    bPreferMaestro = ini.GetBool( "Performance", "PreferMaestro", bPreferMaestro );
    bMaestroLongSends = ini.GetBool( "Performance", "MaestroLongSends", bMaestroLongSends );
    bMaestroRemoveLatency = ini.GetBool( "Performance", "MaestroRemoveLatency", bMaestroRemoveLatency );
    iMaestroMaxPorts = std::clamp( ini.GetInt( "Performance", "MaestroMaxPorts", iMaestroMaxPorts ), 1, 16 );
    bMaestroAutoPorts = ini.GetBool( "Performance", "MaestroAutoPorts", bMaestroAutoPorts );
    bMaestroMergePorts = ini.GetBool( "Performance", "MaestroMergePorts", bMaestroMergePorts );
    bVelocitySkip = ini.GetBool( "Performance", "VelocitySkip", bVelocitySkip );
    bVelocityFloor = ini.GetBool( "Performance", "VelocityFloor", bVelocityFloor );
    iMinVelocity = std::clamp( ini.GetInt( "Performance", "MinVelocity", iMinVelocity ), 1, 128 );
    bCollapseStacks = ini.GetBool( "Performance", "CollapseStacks", bCollapseStacks );
    bEndOpenNotes = ini.GetBool( "Performance", "EndOpenNotes", bEndOpenNotes );
    bExactTempo = ini.GetBool( "Performance", "ExactTempo", bExactTempo );
    bDedup = ini.GetBool( "Performance", "Dedup", bDedup );
    bDedupAssume = ini.GetBool( "Performance", "DedupAssume", bDedupAssume );
    bSendLimit = ini.GetBool( "Performance", "SendLimit", bSendLimit );
    iMaxSendsPerSec = std::clamp( ini.GetInt( "Performance", "MaxSendsPerSec", iMaxSendsPerSec ), 1000, 1000000000 );
    bCompactVisual = ini.GetBool( "Performance", "CompactVisual", bCompactVisual );
    iBlockCacheMB = std::clamp( ini.GetInt( "Performance", "BlockCacheMB", iBlockCacheMB ), 16, 65536 );
    bLodCache = ini.GetBool( "Performance", "LodCache", bLodCache );
    bGpuInstancing = ini.GetBool( "Performance", "GpuInstancing", bGpuInstancing );
    bShowLoadStats = ini.GetBool( "Performance", "ShowLoadStats", bShowLoadStats );
    bFullLoadStats = ini.GetBool( "Performance", "FullLoadStats", bFullLoadStats );
}

void PerformanceSettings::Save( IniFile &ini ) const
{
    ini.SetInt( "Performance", "WorkerThreads", iWorkerThreads );
    ini.SetInt( "Performance", "PlaybackThreads", iPlaybackThreads );
    ini.SetInt( "Performance", "PreferKDMAPI", bPreferKDMAPI );
    ini.SetInt( "Performance", "Tuning31", bTuning31 );
    ini.SetInt( "Performance", "Tuning31PitchBend", bTuning31PitchBend );
    ini.SetInt( "Performance", "KdmapiLongSends", bKdmapiLongSends );
    ini.SetInt( "Performance", "PreferMaestro", bPreferMaestro );
    ini.SetInt( "Performance", "MaestroLongSends", bMaestroLongSends );
    ini.SetInt( "Performance", "MaestroRemoveLatency", bMaestroRemoveLatency );
    ini.SetInt( "Performance", "MaestroMaxPorts", iMaestroMaxPorts );
    ini.SetInt( "Performance", "MaestroAutoPorts", bMaestroAutoPorts );
    ini.SetInt( "Performance", "MaestroMergePorts", bMaestroMergePorts );
    ini.SetInt( "Performance", "VelocitySkip", bVelocitySkip );
    ini.SetInt( "Performance", "VelocityFloor", bVelocityFloor );
    ini.SetInt( "Performance", "MinVelocity", iMinVelocity );
    ini.SetInt( "Performance", "CollapseStacks", bCollapseStacks );
    ini.SetInt( "Performance", "EndOpenNotes", bEndOpenNotes );
    ini.SetInt( "Performance", "ExactTempo", bExactTempo );
    ini.SetInt( "Performance", "Dedup", bDedup );
    ini.SetInt( "Performance", "DedupAssume", bDedupAssume );
    ini.SetInt( "Performance", "SendLimit", bSendLimit );
    ini.SetInt( "Performance", "MaxSendsPerSec", iMaxSendsPerSec );
    ini.SetInt( "Performance", "CompactVisual", bCompactVisual );
    ini.SetInt( "Performance", "BlockCacheMB", iBlockCacheMB );
    ini.SetInt( "Performance", "LodCache", bLodCache );
    ini.SetInt( "Performance", "GpuInstancing", bGpuInstancing );
    ini.SetInt( "Performance", "ShowLoadStats", bShowLoadStats );
    ini.SetInt( "Performance", "FullLoadStats", bFullLoadStats );
}

//-----------------------------------------------------------------------------
// Playback
//-----------------------------------------------------------------------------

void PlaybackSettings::LoadDefaultValues()
{
    m_ePlayMode = PlayMode::Splash;
    m_bMute = false;
    m_bPlayable = false;
    m_bPaused = true;
    m_dSpeed = 1.0;
    m_dNSpeed = 0.06;
    m_dVolume = 1.0;
}

void PlaybackSettings::Load( const IniFile &ini )
{
    m_bMute = ini.GetBool( "Playback", "Mute", m_bMute );
    m_dNSpeed = std::clamp( ini.GetDouble( "Playback", "NoteSpeed", m_dNSpeed ), NSpeedMin, NSpeedMax );
    m_dVolume = std::clamp( ini.GetDouble( "Playback", "Volume", m_dVolume ), 0.0, 1.0 );
}

void PlaybackSettings::Save( IniFile &ini ) const
{
    ini.SetInt( "Playback", "Mute", m_bMute );
    ini.SetDouble( "Playback", "Volume", m_dVolume );
    ini.SetDouble( "Playback", "NoteSpeed", m_dNSpeed );
}

void PlaybackSettings::SetPosition( int iPosition ) { ::SetPosition( iPosition ); }
void PlaybackSettings::SetPlayMode( PlayMode::State e, bool bUpdateGUI ) { if ( bUpdateGUI ) ::SetPlayMode( e ); m_ePlayMode = e; }
void PlaybackSettings::SetPlayable( bool b, bool bUpdateGUI ) { if ( bUpdateGUI ) ::SetPlayable( b ); m_bPlayable = b; }
void PlaybackSettings::SetPaused( bool b, bool bUpdateGUI ) { if ( bUpdateGUI ) ::SetPlayPauseStop( !b, b, false ); m_bPaused = b; }
void PlaybackSettings::SetStopped( bool bUpdateGUI ) { if ( bUpdateGUI ) ::SetPlayPauseStop( false, false, true ); m_bPaused = true; }
void PlaybackSettings::SetSpeed( double d, bool bUpdateGUI ) { d = std::clamp( d, SpeedMin, SpeedMax ); if ( bUpdateGUI ) ::SetSpeed( d ); m_dSpeed = d; }
void PlaybackSettings::SetNSpeed( double d, bool bUpdateGUI ) { d = std::clamp( d, NSpeedMin, NSpeedMax ); if ( bUpdateGUI ) ::SetNSpeed( d ); m_dNSpeed = d; }
void PlaybackSettings::SetVolume( double d, bool bUpdateGUI ) { if ( bUpdateGUI ) ::SetVolume( d ); m_dVolume = d; }
void PlaybackSettings::SetMute( bool b, bool bUpdateGUI ) { if ( bUpdateGUI ) ::SetMute( b ); m_bMute = b; }

//-----------------------------------------------------------------------------
// View
//-----------------------------------------------------------------------------

void ViewSettings::LoadDefaultValues()
{
    m_bControls = true;
    m_bKeyboard = true;
    m_bOnTop = false;
    m_bFullScreen = false;
    m_bZoomMove = false;
    m_fOffsetX = 0.0f;
    m_fOffsetY = 0.0f;
    m_fZoomX = 1.0f;
    m_iMainLeft = CW_USEDEFAULT;
    m_iMainTop = CW_USEDEFAULT;
    m_iMainWidth = 960;
    m_iMainHeight = 589;
}

void ViewSettings::Load( const IniFile &ini )
{
    m_bControls = ini.GetBool( "View", "Controls", m_bControls );
    m_bKeyboard = ini.GetBool( "View", "Keyboard", m_bKeyboard );
    m_bOnTop = ini.GetBool( "View", "OnTop", m_bOnTop );
    m_fOffsetX = (float)ini.GetDouble( "View", "OffsetX", m_fOffsetX );
    m_fOffsetY = (float)ini.GetDouble( "View", "OffsetY", m_fOffsetY );
    m_fZoomX = (float)ini.GetDouble( "View", "ZoomX", m_fZoomX );
    m_iMainLeft = ini.GetInt( "View", "MainLeft", m_iMainLeft );
    m_iMainTop = ini.GetInt( "View", "MainTop", m_iMainTop );
    m_iMainWidth = ini.GetInt( "View", "MainWidth", m_iMainWidth );
    m_iMainHeight = ini.GetInt( "View", "MainHeight", m_iMainHeight );
    std::lock_guard< std::mutex > lock( PlacesLock() );
    m_mPlaces.clear();
    for ( const auto &kv : ini.Section( "WindowPlaces" ) )
    {
        // x,y or x,y,width,height
        Place pt;
        const int n = sscanf( kv.second.c_str(), "%ld,%ld,%ld,%ld", &pt.x, &pt.y, &pt.cx, &pt.cy );
        if ( n < 4 || pt.cx <= 0 || pt.cy <= 0 ) pt.cx = pt.cy = 0;
        if ( n >= 2 ) m_mPlaces[Util::Utf8ToWide( kv.first )] = pt;
    }
}

std::mutex &ViewSettings::PlacesLock()
{
    static std::mutex m;
    return m;
}

void ViewSettings::SetPlace( const std::wstring &sTitle, Place pt )
{
    std::lock_guard< std::mutex > lock( PlacesLock() );
    m_mPlaces[sTitle] = pt;
}

bool ViewSettings::GetPlace( const std::wstring &sTitle, Place &pt ) const
{
    std::lock_guard< std::mutex > lock( PlacesLock() );
    auto it = m_mPlaces.find( sTitle );
    if ( it == m_mPlaces.end() ) return false;
    pt = it->second;
    return true;
}

void ViewSettings::Save( IniFile &ini ) const
{
    ini.SetInt( "View", "Controls", m_bControls );
    ini.SetInt( "View", "Keyboard", m_bKeyboard );
    ini.SetInt( "View", "OnTop", m_bOnTop );
    ini.SetDouble( "View", "OffsetX", m_fOffsetX );
    ini.SetDouble( "View", "OffsetY", m_fOffsetY );
    ini.SetDouble( "View", "ZoomX", m_fZoomX );
    ini.SetInt( "View", "MainLeft", m_iMainLeft );
    ini.SetInt( "View", "MainTop", m_iMainTop );
    ini.SetInt( "View", "MainWidth", m_iMainWidth );
    ini.SetInt( "View", "MainHeight", m_iMainHeight );
    std::lock_guard< std::mutex > lock( PlacesLock() );
    for ( const auto &kv : m_mPlaces )
    {
        std::string s = std::to_string( kv.second.x ) + "," + std::to_string( kv.second.y );
        if ( kv.second.cx > 0 ) s += "," + std::to_string( kv.second.cx ) + "," + std::to_string( kv.second.cy );
        ini.Set( "WindowPlaces", Util::WideToUtf8( kv.first ), s );
    }
}

void ViewSettings::SetControls( bool b, bool bUpdateGUI ) { m_bControls = b; if ( bUpdateGUI ) ::ShowControls( b ); }
void ViewSettings::SetKeyboard( bool b, bool bUpdateGUI ) { m_bKeyboard = b; if ( bUpdateGUI ) ::ShowKeyboard( b ); }
void ViewSettings::SetOnTop( bool b, bool bUpdateGUI ) { m_bOnTop = b; if ( bUpdateGUI ) ::SetOnTop( b ); }
void ViewSettings::SetFullScreen( bool b, bool bUpdateGUI ) { m_bFullScreen = b; if ( bUpdateGUI ) ::SetFullScreen( b ); }
void ViewSettings::SetZoomMove( bool b, bool bUpdateGUI ) { m_bZoomMove = b; if ( bUpdateGUI ) ::SetZoomMove( b ); }
