// The Preferences sheet, from the original ConfigProcs.cpp property pages: seven tabs by task (Notes &
// keys, Stats, Audio, Interface, Performance, Video rendering, Misc), each setting the parts of
// the settings it shows, with the rarer settings in dialogs of their own and the details in hover tips. Each page
// has Restore Defaults in the same place, and Apply lights only while a page differs from what it last
// applied. A page cut short to fit the screen scrolls.
#include "app/Preferences.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <colordlg.h>
#include <shobjidl.h>
#include <commctrl.h>
#include <commdlg.h>
#include <cstdio>
#include <cstdlib>
#include <cwctype>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "app/MainWindow.h"
#include "app/OnScreen.h"
#include "app/VideoExport.h"
#include "audio/MidiOutput.h"
#include "app/Tips.h"
#include "core/Config.h"
#include "core/Ini.h"
#include "core/ThreadPool.h"
#include "core/Util.h"
#include "app/LoadingDialog.h"
#include "midi/Notes.h"
#include "resource.h"
#include "song/Song.h"

namespace
{
    //-------------------------------------------------------------------------
    // Apply lights only while a page differs from what it showed when it was opened or last applied: its
    // state is each control's (check boxes, fields, lists, colour swatches) and the settings it keeps
    // outside them (g_aPageExtra), as text
    //-------------------------------------------------------------------------

    const int MaxPages = 12;
    typedef std::wstring ( *PageExtraFn )();
    PageExtraFn g_aPageExtra[MaxPages] = {};
    std::map< HWND, std::wstring > g_mPageBase;

    int PageIndex( HWND hWnd )
    {
        return (int)( INT_PTR )GetPropW( hWnd, L"PFAviz.Page" ) - 1;
    }

    std::wstring PageState( HWND hWnd )
    {
        std::wstring s;
        std::vector< wchar_t > buf( 4096 );
        for ( HWND h = GetWindow( hWnd, GW_CHILD ); h; h = GetWindow( h, GW_HWNDNEXT ) )
        {
            const int iId = GetDlgCtrlID( h );
            wchar_t sClass[32] = {};
            GetClassNameW( h, sClass, 32 );
            std::wstring t;
            if ( _wcsicmp( sClass, L"Button" ) == 0 )
            {
                const LONG lType = GetWindowLongW( h, GWL_STYLE ) & BS_TYPEMASK;
                if ( lType == BS_OWNERDRAW ) t = std::to_wstring( ( long long )GetWindowLongPtrW( h, GWLP_USERDATA ) );
                else if ( lType == BS_CHECKBOX || lType == BS_AUTOCHECKBOX || lType == BS_3STATE || lType == BS_AUTO3STATE ||
                          lType == BS_RADIOBUTTON || lType == BS_AUTORADIOBUTTON )
                    t = std::to_wstring( ( long long )SendMessageW( h, BM_GETCHECK, 0, 0 ) );
            }
            else if ( _wcsicmp( sClass, L"Edit" ) == 0 )
            {
                GetWindowTextW( h, buf.data(), (int)buf.size() );
                t = buf.data();
            }
            else if ( _wcsicmp( sClass, L"ComboBox" ) == 0 )
            {
                // (not the saved palettes' list: which one is chosen is not a setting; nor the ports' devices,
                // which apply as they are chosen, as the Audio tab's subtabs do)
                if ( iId == IDC_PALETTES || ( iId >= IDC_PORTDEV0 && iId < IDC_PORTDEV0 + AudioSettings::Ports ) ) continue;
                GetWindowTextW( h, buf.data(), (int)buf.size() );
                t = std::to_wstring( ( long long )SendMessageW( h, CB_GETCURSEL, 0, 0 ) ) + L"," + buf.data();
            }
            else if ( _wcsicmp( sClass, L"ListBox" ) == 0 )
            {
                t = std::to_wstring( ( long long )SendMessageW( h, LB_GETCURSEL, 0, 0 ) );
                for ( int i = 0, n = (int)SendMessageW( h, LB_GETCOUNT, 0, 0 ); i < n; i++ )
                {
                    const int iLen = (int)SendMessageW( h, LB_GETTEXTLEN, i, 0 );
                    if ( iLen < 0 || iLen >= (int)buf.size() ) continue;
                    SendMessageW( h, LB_GETTEXT, i, ( LPARAM )buf.data() );
                    t += L"|" + std::wstring( buf.data() );
                }
            }
            else continue;
            s += std::to_wstring( iId ) + L":" + t + L"\n";
        }
        const int i = PageIndex( hWnd );
        if ( i >= 0 && i < MaxPages && g_aPageExtra[i] ) s += g_aPageExtra[i]();
        return s;
    }

    // The page as it is now is what Apply leaves (opened, or applied)
    VOID Baseline( HWND hWnd )
    {
        g_mPageBase[hWnd] = PageState( hWnd );
        SendMessageW( GetParent( hWnd ), PSM_UNCHANGED, ( WPARAM )hWnd, 0 );
    }

    // Whether the page now differs from that (before its first baseline: still being filled in)
    bool PageDiffers( HWND hWnd )
    {
        auto it = g_mPageBase.find( hWnd );
        return it != g_mPageBase.end() && PageState( hWnd ) != it->second;
    }

    VOID Changed( HWND hWnd )
    {
        if ( g_mPageBase.find( hWnd ) == g_mPageBase.end() ) return;
        SendMessageW( GetParent( hWnd ), PageDiffers( hWnd ) ? PSM_CHANGED : PSM_UNCHANGED, ( WPARAM )hWnd, 0 );
    }

    // Settings as text, for the pages' states
    std::wstring Widen( const std::string &s ) { return std::wstring( s.begin(), s.end() ); }

    // A control's WM_COMMAND that is the user changing a setting: a check box or radio button
    // clicked, a list's choice, text typed. Not text the code puts in a field (only the focused one
    // is being typed in; an up-down's arrows: PageProc), a focus change, or a push button: one that
    // changes something calls Changed itself, one that opens a dialog only when it was changed there
    bool UserChange( WPARAM wParam, LPARAM lParam )
    {
        HWND hCtl = ( HWND )lParam;
        wchar_t sClass[32];
        if ( !hCtl || !GetClassNameW( hCtl, sClass, 32 ) ) return false;
        const WORD wCode = HIWORD( wParam );
        const bool bTyping = GetFocus() == hCtl || IsChild( hCtl, GetFocus() );
        // (the codes are each class's own: CBN_SELCHANGE and LBN_SELCHANGE are both 1)
        if ( _wcsicmp( sClass, L"Button" ) == 0 )
        {
            LONG lType = GetWindowLongW( hCtl, GWL_STYLE ) & BS_TYPEMASK;
            return wCode == BN_CLICKED && ( lType == BS_CHECKBOX || lType == BS_AUTOCHECKBOX || lType == BS_3STATE ||
                                            lType == BS_AUTO3STATE || lType == BS_RADIOBUTTON || lType == BS_AUTORADIOBUTTON );
        }
        if ( _wcsicmp( sClass, L"ComboBox" ) == 0 ) return wCode == CBN_SELCHANGE || ( wCode == CBN_EDITCHANGE && bTyping );
        if ( _wcsicmp( sClass, L"ListBox" ) == 0 ) return wCode == LBN_SELCHANGE;
        if ( _wcsicmp( sClass, L"Edit" ) == 0 ) return wCode == EN_CHANGE && bTyping;
        return false;
    }

    // A check box's state
    bool Checked( HWND hWnd, int iId ) { return IsDlgButtonChecked( hWnd, iId ) == BST_CHECKED; }
    VOID Check( HWND hWnd, int iId, bool b ) { CheckDlgButton( hWnd, iId, b ? BST_CHECKED : BST_UNCHECKED ); }

    // The page brought to the front (OK applies every page, so a value one cannot take may be on a page
    // not shown)
    VOID ShowPage( HWND hWnd )
    {
        HWND hSheet = GetParent( hWnd );
        if ( PropSheet_GetCurrentPageHwnd( hSheet ) == hWnd ) return;
        const int i = PropSheet_HwndToIndex( hSheet, hWnd );
        if ( i >= 0 ) PropSheet_SetCurSel( hSheet, nullptr, i );
    }

    // A value a page cannot take: its page shown, said, its field focused, and the sheet kept open
    BOOL Invalid( HWND hWnd, int iId, const wchar_t *sMsg )
    {
        ShowPage( hWnd );
        MessageBoxW( hWnd, sMsg, L"Error", MB_OK | MB_ICONEXCLAMATION );
        PostMessageW( hWnd, WM_NEXTDLGCTL, ( WPARAM )GetDlgItem( hWnd, iId ), TRUE );
        SetWindowLongPtrW( hWnd, DWLP_MSGRESULT, PSNRET_INVALID );
        return TRUE;
    }

    // A page's settings applied
    BOOL Applied( HWND hWnd )
    {
        SetWindowLongPtrW( hWnd, DWLP_MSGRESULT, PSNRET_NOERROR );
        return TRUE;
    }

    //-------------------------------------------------------------------------
    // Visual settings: what the Notes & keys, Stats and Misc pages share
    //-------------------------------------------------------------------------

    const int aKeyModeIds[5] = { IDC_SHOWALLKEYS, IDC_SHOWSONGKEYS, IDC_SHOWCUSTOMKEYS, IDC_SHOWALL128KEYS, IDC_SHOWALL256KEYS }; // by KeysShown

    VOID EnableCustomKeys( HWND hWnd, BOOL bEnable )
    {
        EnableWindow( GetDlgItem( hWnd, IDC_FIRSTKEY ), bEnable );
        EnableWindow( GetDlgItem( hWnd, IDC_THROUGH ), bEnable );
        EnableWindow( GetDlgItem( hWnd, IDC_LASTKEY ), bEnable );
    }

    // The stats box lines chosen in the Statistics dialog, and their order, saved with the Stats page
    struct StatsChoice
    {
        unsigned uStats = 0;
        unsigned char aOrder[VisualSettings::StatCount] = {};
        bool bAdvanced = false;         // (the dialog lists the advanced lines too)
    };

    // The lines the Statistics dialog lists and the box can show: every one but the retired one, the
    // advanced ones only with them on
    unsigned ListedStats( bool bAdvanced ) { return VisualSettings::AllStats & ( bAdvanced ? ~0u : ~VisualSettings::AdvancedStats ); }
    StatsChoice g_Stats;

    bool SameGraph( const VisualSettings::GraphSettings &a, const VisualSettings::GraphSettings &b )
    {
        const int n = VisualSettings::GraphSettings::SeriesCount;
        return std::equal( a.abShow, a.abShow + n, b.abShow ) && std::equal( a.abLine, a.abLine + n, b.abLine ) &&
               std::equal( a.abRight, a.abRight + n, b.abRight ) && std::equal( a.aColor, a.aColor + n, b.aColor ) &&
               std::equal( a.aiPlace, a.aiPlace + n, b.aiPlace ) && a.bZero == b.bZero && a.iCorner == b.iCorner && a.iSpanMs == b.iSpanMs && a.iCX == b.iCX && a.iCY == b.iCY &&
               a.iFontPx == b.iFontPx && a.iGrowMs == b.iGrowMs && a.iShrinkMs == b.iShrinkMs &&
               a.bScale == b.bScale && a.bMaxLine == b.bMaxLine && a.uMaxColor == b.uMaxColor;
    }

    // The graphs' settings, chosen in the Graphs dialog and saved with the Stats page
    VisualSettings::GraphSettings g_Graph;

    // The Clean flags (visual/Scene.h), set all on or off by the Clean drawing switch or each in its
    // Advanced dialog, and saved with the Notes & keys page. The switch shows partly checked for some of them.
    unsigned g_uClean = 7;

    VOID ShowClean( HWND hWnd )
    {
        CheckDlgButton( hWnd, IDC_CLEAN, g_uClean == 7 ? BST_CHECKED : g_uClean ? BST_INDETERMINATE : BST_UNCHECKED );
    }

    INT_PTR CALLBACK CleanAdvProc( HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam )
    {
        unsigned *pClean = ( unsigned * )GetWindowLongPtrW( hWnd, DWLP_USER );
        switch ( msg )
        {
            case WM_INITDIALOG:
                SetWindowLongPtrW( hWnd, DWLP_USER, lParam );
                pClean = ( unsigned * )lParam;
                for ( int i = 0; i < 3; i++ )
                    CheckDlgButton( hWnd, IDC_CLEAN_MINHEIGHT + i, ( *pClean >> i ) & 1 ? BST_CHECKED : BST_UNCHECKED );
                return TRUE;
            case WM_COMMAND:
                switch ( LOWORD( wParam ) )
                {
                    case IDOK:
                        *pClean = 0;
                        for ( int i = 0; i < 3; i++ )
                            if ( IsDlgButtonChecked( hWnd, IDC_CLEAN_MINHEIGHT + i ) == BST_CHECKED ) *pClean |= 1u << i;
                        EndDialog( hWnd, IDOK );
                        return TRUE;
                    case IDCANCEL:
                        EndDialog( hWnd, IDCANCEL );
                        return TRUE;
                }
                break;
        }
        return FALSE;
    }

    bool PickColor( HWND hWnd, COLORREF &cr );
    VOID DrawSwatch( LPDRAWITEMSTRUCT pdis );

    INT_PTR CALLBACK GraphProc( HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam )
    {
        typedef VisualSettings::GraphSettings GS;
        GS *p = ( GS * )GetWindowLongPtrW( hWnd, GWLP_USERDATA );
        static int s_aiPlace[GS::SeriesCount];     // the places shown (before a change: to swap with)
        // The controls as settings, and back
        auto Read = [&]( GS &g ) {
            for ( int i = 0; i < GS::SeriesCount; i++ )
            {
                g.abShow[i] = IsDlgButtonChecked( hWnd, IDC_GRAPH_SHOW0 + i ) == BST_CHECKED;
                g.abLine[i] = SendDlgItemMessageW( hWnd, IDC_GRAPH_STYLE0 + i, CB_GETCURSEL, 0, 0 ) == 1;
                g.abRight[i] = SendDlgItemMessageW( hWnd, IDC_GRAPH_ALIGN0 + i, CB_GETCURSEL, 0, 0 ) == 1;
                g.aiPlace[i] = (int)SendDlgItemMessageW( hWnd, IDC_GRAPH_PLACE0 + i, CB_GETCURSEL, 0, 0 );
                g.aColor[i] = ( unsigned )GetWindowLongPtrW( GetDlgItem( hWnd, IDC_GRAPH_COLOR0 + i ), GWLP_USERDATA );
            }
        };
        auto ShowStyles = [&]( const GS &g ) {
            for ( int i = 0; i < GS::SeriesCount; i++ )
            {
                SendDlgItemMessageW( hWnd, IDC_GRAPH_STYLE0 + i, CB_SETCURSEL, g.abLine[i], 0 );
                SendDlgItemMessageW( hWnd, IDC_GRAPH_PLACE0 + i, CB_SETCURSEL, g.aiPlace[i], 0 );
                EnableWindow( GetDlgItem( hWnd, IDC_GRAPH_STYLE0 + i ), g.abShow[i] );
                EnableWindow( GetDlgItem( hWnd, IDC_GRAPH_ALIGN0 + i ), g.abShow[i] );
            }
        };
        switch ( msg )
        {
            case WM_DRAWITEM:
            {
                const UINT uId = ( ( LPDRAWITEMSTRUCT )lParam )->CtlID;
                if ( ( uId < IDC_GRAPH_COLOR0 || uId >= IDC_GRAPH_COLOR0 + GS::SeriesCount ) && uId != IDC_GRAPH_MAXCOLOR ) return FALSE;
                DrawSwatch( ( LPDRAWITEMSTRUCT )lParam );
                return TRUE;
            }
            case WM_INITDIALOG:
            {
                p = ( GS * )lParam;
                SetWindowLongPtrW( hWnd, GWLP_USERDATA, lParam );
                for ( int i = 0; i < GS::SeriesCount; i++ ) s_aiPlace[i] = p->aiPlace[i];
                for ( int i = 0; i < GS::SeriesCount; i++ )
                {
                    CheckDlgButton( hWnd, IDC_GRAPH_SHOW0 + i, p->abShow[i] ? BST_CHECKED : BST_UNCHECKED );
                    SetWindowLongPtrW( GetDlgItem( hWnd, IDC_GRAPH_COLOR0 + i ), GWLP_USERDATA, p->aColor[i] );
                    for ( const wchar_t *s : { L"Filled", L"A line" } ) SendDlgItemMessageW( hWnd, IDC_GRAPH_STYLE0 + i, CB_ADDSTRING, 0, ( LPARAM )s );
                    for ( const wchar_t *s : { L"The left", L"The right" } ) SendDlgItemMessageW( hWnd, IDC_GRAPH_ALIGN0 + i, CB_ADDSTRING, 0, ( LPARAM )s );
                    SendDlgItemMessageW( hWnd, IDC_GRAPH_ALIGN0 + i, CB_SETCURSEL, p->abRight[i], 0 );
                    for ( const wchar_t *s : { L"1st (top)", L"2nd", L"3rd" } ) SendDlgItemMessageW( hWnd, IDC_GRAPH_PLACE0 + i, CB_ADDSTRING, 0, ( LPARAM )s );
                }
                ShowStyles( *p );
                for ( const wchar_t *s : { L"At zero", L"At the lowest value shown" } )
                    SendDlgItemMessageW( hWnd, IDC_GRAPH_BOTTOM, CB_ADDSTRING, 0, ( LPARAM )s );
                SendDlgItemMessageW( hWnd, IDC_GRAPH_BOTTOM, CB_SETCURSEL, p->bZero ? 0 : 1, 0 );
                // By VisualSettings::StatsCorner bits
                for ( const wchar_t *s : { L"Top right", L"Top left", L"Bottom right", L"Bottom left" } )
                    SendDlgItemMessageW( hWnd, IDC_GRAPH_CORNER, CB_ADDSTRING, 0, ( LPARAM )s );
                SendDlgItemMessageW( hWnd, IDC_GRAPH_CORNER, CB_SETCURSEL, p->iCorner, 0 );
                SetDlgItemInt( hWnd, IDC_GRAPH_SPAN, p->iSpanMs, FALSE );
                SetDlgItemInt( hWnd, IDC_GRAPH_CX, p->iCX, FALSE );
                SetDlgItemInt( hWnd, IDC_GRAPH_CY, p->iCY, FALSE );
                SetDlgItemInt( hWnd, IDC_GRAPH_FONT, p->iFontPx, FALSE );
                SetDlgItemInt( hWnd, IDC_GRAPH_GROW, p->iGrowMs, FALSE );
                SetDlgItemInt( hWnd, IDC_GRAPH_SHRINK, p->iShrinkMs, FALSE );
                CheckDlgButton( hWnd, IDC_GRAPH_SCALE, p->bScale ? BST_CHECKED : BST_UNCHECKED );
                CheckDlgButton( hWnd, IDC_GRAPH_MAXLINE, p->bMaxLine ? BST_CHECKED : BST_UNCHECKED );
                SetWindowLongPtrW( GetDlgItem( hWnd, IDC_GRAPH_MAXCOLOR ), GWLP_USERDATA, p->uMaxColor );
                return TRUE;
            }
            case WM_COMMAND:
            {
                const int iId = LOWORD( wParam );
                if ( ( iId >= IDC_GRAPH_COLOR0 && iId < IDC_GRAPH_COLOR0 + GS::SeriesCount ) || iId == IDC_GRAPH_MAXCOLOR )
                {
                    if ( HIWORD( wParam ) != BN_CLICKED ) return TRUE;
                    HWND hWndBtn = ( HWND )lParam;
                    COLORREF cr = ( COLORREF )GetWindowLongPtrW( hWndBtn, GWLP_USERDATA );
                    if ( !PickColor( hWnd, cr ) ) return TRUE;
                    SetWindowLongPtrW( hWndBtn, GWLP_USERDATA, cr );
                    InvalidateRect( hWndBtn, nullptr, FALSE );
                    return TRUE;
                }
                const bool bStyle = iId >= IDC_GRAPH_STYLE0 && iId < IDC_GRAPH_STYLE0 + GS::SeriesCount && HIWORD( wParam ) == CBN_SELCHANGE;
                const bool bShow = iId >= IDC_GRAPH_SHOW0 && iId < IDC_GRAPH_SHOW0 + GS::SeriesCount;
                const bool bPlace = iId >= IDC_GRAPH_PLACE0 && iId < IDC_GRAPH_PLACE0 + GS::SeriesCount && HIWORD( wParam ) == CBN_SELCHANGE;
                if ( bStyle || bShow || bPlace )
                {
                    GS g = *p;
                    Read( g );
                    // (a place just chosen: the one that had it takes this one's old place)
                    if ( bPlace )
                    {
                        const int iSet = iId - IDC_GRAPH_PLACE0;
                        for ( int i = 0; i < GS::SeriesCount; i++ )
                            if ( i != iSet && g.aiPlace[i] == g.aiPlace[iSet] ) g.aiPlace[i] = s_aiPlace[iSet];
                    }
                    for ( int i = 0; i < GS::SeriesCount; i++ ) s_aiPlace[i] = g.aiPlace[i];
                    g.Fix();
                    ShowStyles( g );
                    return TRUE;
                }
                if ( iId == IDOK )
                {
                    // (numbers out of range are brought into it)
                    auto Num = [&]( int iId, int iMin, int iMax, int iOld ) {
                        BOOL bOk;
                        UINT u = GetDlgItemInt( hWnd, iId, &bOk, FALSE );
                        return bOk ? std::clamp( (int)std::min( u, 10000000u ), iMin, iMax ) : iOld;
                    };
                    Read( *p );
                    p->bZero = SendDlgItemMessageW( hWnd, IDC_GRAPH_BOTTOM, CB_GETCURSEL, 0, 0 ) != 1;
                    p->iCorner = std::max( 0, (int)SendDlgItemMessageW( hWnd, IDC_GRAPH_CORNER, CB_GETCURSEL, 0, 0 ) );
                    p->iSpanMs = Num( IDC_GRAPH_SPAN, 1, 600000, p->iSpanMs );     // (1 ms: the counts' bin)
                    p->iCX = Num( IDC_GRAPH_CX, 60, 3840, p->iCX );
                    p->iCY = Num( IDC_GRAPH_CY, 30, 2160, p->iCY );
                    p->iFontPx = Num( IDC_GRAPH_FONT, 6, 200, p->iFontPx );
                    p->iGrowMs = Num( IDC_GRAPH_GROW, 0, 10000, p->iGrowMs );
                    p->iShrinkMs = Num( IDC_GRAPH_SHRINK, 0, 10000, p->iShrinkMs );
                    p->bScale = IsDlgButtonChecked( hWnd, IDC_GRAPH_SCALE ) == BST_CHECKED;
                    p->bMaxLine = IsDlgButtonChecked( hWnd, IDC_GRAPH_MAXLINE ) == BST_CHECKED;
                    p->uMaxColor = ( unsigned )GetWindowLongPtrW( GetDlgItem( hWnd, IDC_GRAPH_MAXCOLOR ), GWLP_USERDATA );
                    p->Fix();
                    EndDialog( hWnd, IDOK );
                }
                else if ( iId == IDCANCEL ) EndDialog( hWnd, IDCANCEL );
                return TRUE;
            }
        }
        return FALSE;
    }

    // The track colors being edited (the count is its edit box): a grid of every colour the palette can
    // hold, PaletteCols to a row, the used ones filled
    unsigned g_aPalette[VisualSettings::MaxColors];
    std::vector< VisualSettings::Palette > g_vPalettes;     // the saved ones, as edited (kept on Apply)

    VOID ShowPalettes( HWND hWnd, int iSelect )
    {
        HWND hCombo = GetDlgItem( hWnd, IDC_PALETTES );
        SendMessageW( hCombo, CB_RESETCONTENT, 0, 0 );
        for ( const VisualSettings::Palette &p : g_vPalettes ) SendMessageW( hCombo, CB_ADDSTRING, 0, ( LPARAM )p.sName.c_str() );
        SendMessageW( hCombo, CB_SETCURSEL, iSelect, 0 );
        EnableWindow( GetDlgItem( hWnd, IDC_PALETTES ), !g_vPalettes.empty() );
        EnableWindow( GetDlgItem( hWnd, IDC_PALETTEDELETE ), iSelect >= 0 );
    }

    // The palette editor's colours and count
    VOID ShowColors( HWND hWnd, const unsigned *pColors, int iCount )
    {
        iCount = std::clamp( iCount, 1, VisualSettings::MaxColors );
        std::copy( pColors, pColors + iCount, g_aPalette );
        SendDlgItemMessageW( hWnd, IDC_COLORCOUNTSPIN, UDM_SETPOS32, 0, iCount );
        InvalidateRect( GetDlgItem( hWnd, IDC_PALETTE ), nullptr, FALSE );
    }

    INT_PTR CALLBACK PaletteNameProc( HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam )
    {
        switch ( msg )
        {
            case WM_INITDIALOG:
                SetWindowLongPtrW( hWnd, GWLP_USERDATA, lParam );
                SetDlgItemTextW( hWnd, IDC_PALETTENAME, ( ( std::wstring * )lParam )->c_str() );
                SendDlgItemMessageW( hWnd, IDC_PALETTENAME, EM_SETSEL, 0, -1 );
                return TRUE;
            case WM_COMMAND:
                if ( LOWORD( wParam ) == IDOK )
                {
                    wchar_t s[256] = L"";
                    GetDlgItemTextW( hWnd, IDC_PALETTENAME, s, 256 );
                    std::wstring sName( s );
                    sName.erase( 0, sName.find_first_not_of( L' ' ) );
                    sName.erase( sName.find_last_not_of( L' ' ) + 1 );
                    if ( sName.empty() ) { MessageBeep( MB_ICONEXCLAMATION ); return TRUE; }
                    *( std::wstring * )GetWindowLongPtrW( hWnd, GWLP_USERDATA ) = sName;
                    EndDialog( hWnd, IDOK );
                }
                else if ( LOWORD( wParam ) == IDCANCEL ) EndDialog( hWnd, IDCANCEL );
                return TRUE;
        }
        return FALSE;
    }
    const int PaletteCols = 32, PaletteRows = VisualSettings::MaxColors / PaletteCols;
    int PaletteCount( HWND hWnd )
    {
        BOOL bOk = FALSE;
        int n = (int)GetDlgItemInt( hWnd, IDC_COLORCOUNT, &bOk, FALSE );
        return bOk ? std::clamp( n, 1, VisualSettings::MaxColors ) : 1;
    }
    RECT PaletteCell( const RECT &rc, int i )
    {
        int w = rc.right - rc.left, h = rc.bottom - rc.top, c = i % PaletteCols, r = i / PaletteCols;
        return { rc.left + w * c / PaletteCols, rc.top + h * r / PaletteRows, rc.left + w * ( c + 1 ) / PaletteCols, rc.top + h * ( r + 1 ) / PaletteRows };
    }

    // The stats box's size: set, its height by the font's size, or the original's (156 wide, its height by
    // the lines shown, unscaled: shown, greyed, in the size's boxes); the font's size or the original's,
    // one at a time. The height's box always shows the height the box is drawn at (by the font's size: as
    // MainScreen::StatsLayout makes it, its lines and padding from the font's)
    VOID ShowStatsSize( HWND hWnd )
    {
        const bool bFont = IsDlgButtonChecked( hWnd, IDC_STATSFONTSET ) == BST_CHECKED;
        const bool bPfa = IsDlgButtonChecked( hWnd, IDC_STATSPFASIZE ) == BST_CHECKED;
        const int iLines = std::max( 1, __builtin_popcount( g_Stats.uStats & ListedStats( IsDlgButtonChecked( hWnd, IDC_STATS_ADVANCED ) == BST_CHECKED ) ) );
        if ( bPfa )
        {
            SetDlgItemInt( hWnd, IDC_STATSSIZE, 156, FALSE );
            SetDlgItemInt( hWnd, IDC_STATSHEIGHT, (UINT)( 6 + 16 * iLines ), FALSE );
            CheckDlgButton( hWnd, IDC_STATSSCALED, BST_UNCHECKED );
        }
        else if ( bFont )
        {
            BOOL bOk = FALSE;
            const UINT uPx = GetDlgItemInt( hWnd, IDC_STATSFONTPX, &bOk, FALSE );
            if ( bOk && uPx >= (UINT)VisualSettings::StatsFontMin && uPx <= (UINT)VisualSettings::StatsFontMax )
            {
                const double k = uPx / 15.0;
                const int iLineCY = std::max( 1, (int)( k * 16.0 + 1e-9 ) ), iPadY = std::max( 1, (int)std::lround( 3.0 * k ) );
                SetDlgItemInt( hWnd, IDC_STATSHEIGHT, (UINT)( iPadY * 2 + iLineCY * iLines ), FALSE );
            }
        }
        for ( int iId : { IDC_STATSSIZE, IDC_STATSSCALED } ) EnableWindow( GetDlgItem( hWnd, iId ), !bPfa );
        EnableWindow( GetDlgItem( hWnd, IDC_STATSHEIGHT ), !bFont && !bPfa );
        EnableWindow( GetDlgItem( hWnd, IDC_STATSFONTPX ), bFont );
    }

    VOID ShowStatsCount( HWND hWnd )
    {
        wchar_t buf[64];
        const unsigned uListed = ListedStats( IsDlgButtonChecked( hWnd, IDC_STATS_ADVANCED ) == BST_CHECKED );
        int iShown = __builtin_popcount( g_Stats.uStats & uListed );
        if ( !iShown ) swprintf( buf, 64, L"Hidden (no lines)" );
        else swprintf( buf, 64, L"%d of %d lines", iShown, __builtin_popcount( uListed ) );
        SetDlgItemTextW( hWnd, IDC_STATSCOUNT, buf );
    }

    // Statistics...: a checked list of the lines in their order (moved with the buttons): every one but
    // the advanced ones unless they are on
    struct StatsDialog
    {
        StatsChoice *pOut;
        StatsChoice c;
        bool bFilling = false;
        std::vector< int > vPos;        // the list's rows: their lines' places in c.aOrder
        // Resizing: each control's place at the start, the client's size then, and the smallest window
        std::vector< std::pair< HWND, RECT > > vPlaces;
        SIZE szClient = {}, szMin = {};

        HWND List( HWND hWnd ) const { return GetDlgItem( hWnd, IDC_STATS_LIST ); }

        // The columns share the list's width (the line's name three fifths)
        void FitColumns( HWND hWnd ) const
        {
            HWND hList = List( hWnd );
            RECT rc;
            GetClientRect( hList, &rc );
            const int iWidth = rc.right - GetSystemMetrics( SM_CXVSCROLL );
            ListView_SetColumnWidth( hList, 0, iWidth * 3 / 5 );
            ListView_SetColumnWidth( hList, 1, iWidth - iWidth * 3 / 5 );
        }

        // The list takes the room gained; what is right of it moves right, what is under it (OK and
        // Cancel) moves down too
        void Layout( HWND hWnd, int cx, int cy ) const
        {
            const int dx = cx - szClient.cx, dy = cy - szClient.cy;
            HWND hList = List( hWnd );
            RECT rcList = {};
            for ( const auto &p : vPlaces ) if ( p.first == hList ) rcList = p.second;
            HDWP hdwp = BeginDeferWindowPos( (int)vPlaces.size() );
            for ( const auto &p : vPlaces )
            {
                RECT r = p.second;
                if ( p.first == hList ) { r.right += dx; r.bottom += dy; }
                else if ( r.top >= rcList.bottom ) OffsetRect( &r, dx, dy );
                else if ( r.left >= rcList.right ) OffsetRect( &r, dx, 0 );
                else continue;
                if ( hdwp ) hdwp = DeferWindowPos( hdwp, p.first, nullptr, r.left, r.top, r.right - r.left, r.bottom - r.top, SWP_NOZORDER | SWP_NOACTIVATE );
            }
            if ( hdwp ) EndDeferWindowPos( hdwp );
            FitColumns( hWnd );
            InvalidateRect( hWnd, nullptr, TRUE );
        }

        // The list from c, with item iSel selected
        void Fill( HWND hWnd, int iSel )
        {
            HWND hList = List( hWnd );
            bFilling = true;
            SendMessageW( hList, WM_SETREDRAW, FALSE, 0 );
            ListView_DeleteAllItems( hList );
            vPos.clear();
            const unsigned uListed = ListedStats( c.bAdvanced );
            for ( int i = 0; i < VisualSettings::StatCount; i++ )
                if ( ( uListed >> c.aOrder[i] ) & 1 ) vPos.push_back( i );
            for ( int i = 0; i < (int)vPos.size(); i++ )
            {
                int iStat = c.aOrder[vPos[i]];
                LVITEMW lvi = {};
                lvi.mask = LVIF_TEXT | LVIF_PARAM;
                lvi.iItem = i;
                lvi.pszText = const_cast< LPWSTR >( VisualSettings::StatNames[iStat] );
                lvi.lParam = iStat;
                ListView_InsertItem( hList, &lvi );
                ListView_SetItemText( hList, i, 1, const_cast< LPWSTR >( VisualSettings::SectionNames[VisualSettings::StatSections[iStat]] ) );
                ListView_SetCheckState( hList, i, ( c.uStats >> iStat ) & 1 );
            }
            if ( iSel >= 0 )
            {
                ListView_SetItemState( hList, iSel, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED );
                ListView_EnsureVisible( hList, iSel, FALSE );
            }
            SendMessageW( hList, WM_SETREDRAW, TRUE, 0 );
            bFilling = false;
        }

        void Move( HWND hWnd, int iDelta )
        {
            int i = ListView_GetNextItem( List( hWnd ), -1, LVNI_SELECTED );
            int j = i + iDelta;
            if ( i < 0 || j < 0 || j >= (int)vPos.size() ) return;
            std::swap( c.aOrder[vPos[i]], c.aOrder[vPos[j]] );
            Fill( hWnd, j );
        }
    };

    INT_PTR CALLBACK StatsProc( HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam )
    {
        StatsDialog *pDlg = reinterpret_cast< StatsDialog * >( GetWindowLongPtrW( hWnd, GWLP_USERDATA ) );
        switch ( msg )
        {
            case WM_INITDIALOG:
            {
                pDlg = new StatsDialog;
                pDlg->pOut = reinterpret_cast< StatsChoice * >( lParam );
                pDlg->c = *pDlg->pOut;
                SetWindowLongPtrW( hWnd, GWLP_USERDATA, ( LONG_PTR )pDlg );
                HWND hList = pDlg->List( hWnd );
                ListView_SetExtendedListViewStyle( hList, LVS_EX_CHECKBOXES | LVS_EX_FULLROWSELECT );
                RECT rc;
                GetClientRect( hList, &rc );
                int iScroll = GetSystemMetrics( SM_CXVSCROLL );
                LVCOLUMNW col = {};
                col.mask = LVCF_TEXT | LVCF_WIDTH;
                col.pszText = const_cast< LPWSTR >( L"Line" );
                col.cx = ( rc.right - iScroll ) * 3 / 5;
                ListView_InsertColumn( hList, 0, &col );
                col.pszText = const_cast< LPWSTR >( L"Section" );
                col.cx = rc.right - iScroll - col.cx;
                ListView_InsertColumn( hList, 1, &col );
                pDlg->Fill( hWnd, 0 );
                AddTips( hWnd, { { IDC_STATS_LIST, L"Notes lines are counted as a song loads (open it again after turning them on). The synth "
                                                   L"lines need playback; voices and synth CPU need KDMAPI or Maestro. More lines: Stats > Advanced lines." } } );
                // Its places, for resizing (it starts at its smallest)
                RECT rcClient, rcWnd;
                GetClientRect( hWnd, &rcClient );
                GetWindowRect( hWnd, &rcWnd );
                pDlg->szClient = { rcClient.right, rcClient.bottom };
                pDlg->szMin = { rcWnd.right - rcWnd.left, rcWnd.bottom - rcWnd.top };
                for ( HWND h = GetWindow( hWnd, GW_CHILD ); h; h = GetWindow( h, GW_HWNDNEXT ) )
                {
                    RECT r;
                    GetWindowRect( h, &r );
                    MapWindowPoints( nullptr, hWnd, ( LPPOINT )&r, 2 );
                    pDlg->vPlaces.push_back( { h, r } );
                }
                return TRUE;
            }
            case WM_SIZE:
                if ( pDlg && !pDlg->vPlaces.empty() && wParam != SIZE_MINIMIZED ) pDlg->Layout( hWnd, LOWORD( lParam ), HIWORD( lParam ) );
                return TRUE;
            case WM_GETMINMAXINFO:
                if ( pDlg && pDlg->szMin.cx ) ( ( MINMAXINFO * )lParam )->ptMinTrackSize = { pDlg->szMin.cx, pDlg->szMin.cy };
                return TRUE;
            case WM_NOTIFY:
            {
                LPNMHDR pnm = ( LPNMHDR )lParam;
                if ( !pDlg || pnm->idFrom != IDC_STATS_LIST || pnm->code != LVN_ITEMCHANGED || pDlg->bFilling ) break;
                // A checkbox clicked (its state image changed)
                LPNMLISTVIEW pnlv = ( LPNMLISTVIEW )lParam;
                if ( !( pnlv->uChanged & LVIF_STATE ) || ( ( pnlv->uNewState ^ pnlv->uOldState ) & LVIS_STATEIMAGEMASK ) == 0 ) break;
                if ( pnlv->iItem < 0 || pnlv->iItem >= (int)pDlg->vPos.size() ) break;
                int iStat = pDlg->c.aOrder[pDlg->vPos[pnlv->iItem]];
                if ( ListView_GetCheckState( pnm->hwndFrom, pnlv->iItem ) ) pDlg->c.uStats |= 1u << iStat;
                else pDlg->c.uStats &= ~( 1u << iStat );
                return TRUE;
            }
            case WM_COMMAND:
            {
                int iId = LOWORD( wParam );
                switch ( iId )
                {
                    case IDC_STATS_UP: pDlg->Move( hWnd, -1 ); return TRUE;
                    case IDC_STATS_DOWN: pDlg->Move( hWnd, 1 ); return TRUE;
                    case IDC_STATS_RESETORDER:
                        std::copy( VisualSettings::DefaultStatOrder, VisualSettings::DefaultStatOrder + VisualSettings::StatCount, pDlg->c.aOrder );
                        pDlg->Fill( hWnd, 0 );
                        return TRUE;
                    case IDOK:
                        *pDlg->pOut = pDlg->c;
                        EndDialog( hWnd, IDOK );
                        return TRUE;
                    case IDCANCEL:
                        EndDialog( hWnd, IDCANCEL );
                        return TRUE;
                }
                break;
            }
            case WM_DESTROY:
                delete pDlg;
                SetWindowLongPtrW( hWnd, GWLP_USERDATA, 0 );
                break;
        }
        return FALSE;
    }

    // The main window's size when the page opened, or when it was last applied (applied again only
    // when it is changed)
    SIZE g_szWindow = {};

    VOID SetWindowSizeEdits( HWND hWnd )
    {
        g_szWindow = MainWindowSize();
        SIZE szMax = MainWindowMaxSize();
        SetDlgItemInt( hWnd, IDC_WINWIDTH, (UINT)g_szWindow.cx, FALSE );
        SetDlgItemInt( hWnd, IDC_WINHEIGHT, (UINT)g_szWindow.cy, FALSE );
        bool bFullScreen = Config::GetConfig().GetViewSettings().GetFullScreen();
        wchar_t buf[96];
        if ( bFullScreen ) swprintf( buf, 96, L"pixels (not in full screen)" );
        else swprintf( buf, 96, L"notes and keyboard, up to %ld x %ld", szMax.cx, szMax.cy );
        SetDlgItemTextW( hWnd, IDC_WINSIZEMAX, buf );
        EnableWindow( GetDlgItem( hWnd, IDC_WINWIDTH ), !bFullScreen );
        EnableWindow( GetDlgItem( hWnd, IDC_WINHEIGHT ), !bFullScreen );
    }

    // Reads a window size edit within [iMin, iMax] (or the size it showed, iShown, as it is);
    // otherwise says so and keeps the sheet open
    bool ReadSize( HWND hWnd, int iId, int iMin, int iMax, int iShown, const wchar_t *sWhat, int &iValue )
    {
        BOOL bOk = FALSE;
        UINT u = GetDlgItemInt( hWnd, iId, &bOk, FALSE );
        if ( bOk && ( (int)u == iShown || ( (int)u >= iMin && (int)u <= iMax ) ) ) { iValue = (int)u; return true; }
        wchar_t buf[128];
        swprintf( buf, 128, L"Please specify a view %ls (notes and keyboard) between %d and %d pixels", sWhat, iMin, iMax );
        Invalid( hWnd, iId, buf );
        return false;
    }

    // The colour dialog's hex box (added under its buttons), kept in step with its Red, Green and Blue
    // boxes both ways
    const int IDC_HEXCOLOR = 0x7001, IDC_HEXLABEL = 0x7002;
    bool g_bHexSync = false;      // one side is being set from the other

    // "#RRGGBB", "RRGGBB" or "#RGB" (spaces around ignored); false: not one
    bool ParseHex( const wchar_t *s, COLORREF &cr )
    {
        while ( *s == L' ' ) s++;
        if ( *s == L'#' ) s++;
        unsigned v = 0;
        int n = 0;
        for ( ; iswxdigit( *s ); s++, n++ ) v = v * 16 + ( iswdigit( *s ) ? *s - L'0' : towlower( *s ) - L'a' + 10 );
        while ( *s == L' ' ) s++;
        if ( *s || ( n != 6 && n != 3 ) ) return false;
        if ( n == 3 ) v = ( v >> 8 & 0xF ) * 0x110000 + ( v >> 4 & 0xF ) * 0x1100 + ( v & 0xF ) * 0x11;
        cr = RGB( v >> 16 & 0xFF, v >> 8 & 0xFF, v & 0xFF );
        return true;
    }

    VOID ShowHex( HWND hDlg, COLORREF cr )
    {
        wchar_t s[16];
        swprintf( s, 16, L"#%02X%02X%02X", GetRValue( cr ), GetGValue( cr ), GetBValue( cr ) );
        g_bHexSync = true;
        SetDlgItemTextW( hDlg, IDC_HEXCOLOR, s );
        g_bHexSync = false;
    }

    UINT_PTR CALLBACK ColorHook( HWND hDlg, UINT msg, WPARAM wParam, LPARAM lParam )
    {
        if ( msg == WM_INITDIALOG )
        {
            // The hex box where OK and Cancel were; they move to a row of their own at the bottom right,
            // under Add to Custom Colors, and the dialog grows to fit it
            auto Rect = [&]( HWND h ) { RECT rc; GetWindowRect( h, &rc ); MapWindowPoints( nullptr, hDlg, ( LPPOINT )&rc, 2 ); return rc; };
            HWND hOk = GetDlgItem( hDlg, IDOK ), hCancel = GetDlgItem( hDlg, IDCANCEL );
            const RECT rcOk = Rect( hOk ), rcCancel = Rect( hCancel ), rcAdd = Rect( GetDlgItem( hDlg, COLOR_ADD ) );
            RECT rcClient, rcWnd;
            GetClientRect( hDlg, &rcClient );
            const int cy = rcOk.bottom - rcOk.top, cxButton = rcCancel.right - rcCancel.left, cxGap = rcCancel.left - rcOk.right;
            const int y = std::max( rcOk.bottom, rcAdd.bottom ) + cy / 2, iMargin = rcClient.bottom - rcOk.bottom;
            const HFONT hFont = ( HFONT )SendMessageW( hDlg, WM_GETFONT, 0, 0 );
            HWND hLabel = CreateWindowExW( 0, L"Static", L"He&x:", WS_CHILD | WS_VISIBLE | SS_CENTERIMAGE, rcOk.left, rcOk.top,
                                           rcCancel.left - rcOk.left, cy, hDlg, ( HMENU )(INT_PTR)IDC_HEXLABEL, nullptr, nullptr );
            HWND hEdit = CreateWindowExW( WS_EX_CLIENTEDGE, L"Edit", L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL, rcCancel.left, rcCancel.top,
                                          cxButton, cy, hDlg, ( HMENU )(INT_PTR)IDC_HEXCOLOR, nullptr, nullptr );
            SendMessageW( hLabel, WM_SETFONT, ( WPARAM )hFont, FALSE );
            SendMessageW( hEdit, WM_SETFONT, ( WPARAM )hFont, FALSE );
            SendMessageW( hEdit, EM_SETLIMITTEXT, 9, 0 );
            // (tab order: the hex box after Define Custom Colors, OK and Cancel last)
            SetWindowPos( hLabel, GetDlgItem( hDlg, COLOR_MIX ), 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE );
            SetWindowPos( hEdit, hLabel, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE );
            SetWindowPos( hOk, HWND_BOTTOM, rcAdd.right - cxButton * 2 - cxGap, y, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE );
            SetWindowPos( hCancel, HWND_BOTTOM, rcAdd.right - cxButton, y, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE );
            GetWindowRect( hDlg, &rcWnd );
            SetWindowPos( hDlg, nullptr, 0, 0, rcWnd.right - rcWnd.left, rcWnd.bottom - rcWnd.top + ( y + cy + iMargin - rcClient.bottom ),
                          SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE );
            ShowHex( hDlg, ( ( const CHOOSECOLORW * )lParam )->rgbResult );
        }
        else if ( msg == WM_COMMAND && HIWORD( wParam ) == EN_CHANGE && !g_bHexSync )
        {
            // (COLOR_RED, COLOR_GREEN, COLOR_BLUE: the dialog's own boxes, set by it as the colour changes)
            const int iId = LOWORD( wParam );
            if ( iId == IDC_HEXCOLOR )
            {
                wchar_t s[16];
                COLORREF cr;
                GetDlgItemTextW( hDlg, IDC_HEXCOLOR, s, 16 );
                if ( !ParseHex( s, cr ) ) return 0;
                g_bHexSync = true;
                SetDlgItemInt( hDlg, COLOR_RED, GetRValue( cr ), FALSE );
                SetDlgItemInt( hDlg, COLOR_GREEN, GetGValue( cr ), FALSE );
                SetDlgItemInt( hDlg, COLOR_BLUE, GetBValue( cr ), FALSE );
                g_bHexSync = false;
            }
            else if ( iId == COLOR_RED || iId == COLOR_GREEN || iId == COLOR_BLUE )
                ShowHex( hDlg, RGB( std::min( 255u, GetDlgItemInt( hDlg, COLOR_RED, nullptr, FALSE ) ),
                                    std::min( 255u, GetDlgItemInt( hDlg, COLOR_GREEN, nullptr, FALSE ) ),
                                    std::min( 255u, GetDlgItemInt( hDlg, COLOR_BLUE, nullptr, FALSE ) ) ) );
        }
        return 0;
    }

    // Windows' colour dialog from cr (darkened as it opens, with a hex box); false: cancelled
    bool PickColor( HWND hWnd, COLORREF &cr )
    {
        static COLORREF acrCustClr[16] = { 0x00FFFFFF, 0x00FFFFFF, 0x00FFFFFF, 0x00FFFFFF, 0x00FFFFFF, 0x00FFFFFF, 0x00FFFFFF, 0x00FFFFFF,
                                           0x00FFFFFF, 0x00FFFFFF, 0x00FFFFFF, 0x00FFFFFF, 0x00FFFFFF, 0x00FFFFFF, 0x00FFFFFF, 0x00FFFFFF };
        CHOOSECOLORW cc = {};
        cc.lStructSize = sizeof( cc );
        cc.hwndOwner = hWnd;
        cc.lpCustColors = acrCustClr;
        cc.rgbResult = cr;
        cc.Flags = CC_FULLOPEN | CC_RGBINIT | CC_ENABLEHOOK;
        cc.lpfnHook = ColorHook;
        if ( !ChooseColorW( &cc ) ) return false;
        cr = cc.rgbResult;
        return true;
    }

    // A colour button: its colour (kept in its user data)
    VOID DrawSwatch( LPDRAWITEMSTRUCT pdis )
    {
        SetDCBrushColor( pdis->hDC, ( COLORREF )GetWindowLongPtrW( pdis->hwndItem, GWLP_USERDATA ) );
        FillRect( pdis->hDC, &pdis->rcItem, ( HBRUSH )GetStockObject( DC_BRUSH ) );
        if ( pdis->itemState & ODS_FOCUS ) DrawFocusRect( pdis->hDC, &pdis->rcItem );
    }

    //-------------------------------------------------------------------------
    // Notes & keys (VisualSettings: the keys shown, the track colours, how notes are drawn)
    //-------------------------------------------------------------------------

    VOID ShowKeys( HWND hWnd, const VisualSettings &v )
    {
        for ( int i = 0; i < 5; i++ ) Check( hWnd, aKeyModeIds[i], i == v.eKeysShown );
        EnableCustomKeys( hWnd, v.eKeysShown == VisualSettings::Custom );
        SendDlgItemMessageW( hWnd, IDC_FIRSTKEY, CB_SETCURSEL, v.iFirstKey, 0 );
        SendDlgItemMessageW( hWnd, IDC_LASTKEY, CB_SETCURSEL, v.iLastKey, 0 );
        Check( hWnd, IDC_EDO31KEYS, v.bEdo31Keys );
        std::copy( v.colors, v.colors + VisualSettings::MaxColors, g_aPalette );
        SendDlgItemMessageW( hWnd, IDC_COLORCOUNTSPIN, UDM_SETRANGE32, 1, VisualSettings::MaxColors );
        SendDlgItemMessageW( hWnd, IDC_COLORCOUNTSPIN, UDM_SETPOS32, 0, v.iColorCount );
        InvalidateRect( GetDlgItem( hWnd, IDC_PALETTE ), nullptr, FALSE );
        SendDlgItemMessageW( hWnd, IDC_LOOPCOLORS, CB_SETCURSEL, v.bLoopColors ? 0 : v.bUniqueColors ? 2 : 1, 0 );
        Check( hWnd, IDC_HIDELINES, v.bHideLines );
        g_uClean = v.uClean & 7;
        ShowClean( hWnd );
    }

    INT_PTR CALLBACK KeysProc( HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam )
    {
        switch ( msg )
        {
            case WM_INITDIALOG:
            {
                for ( int i = 0; i < 256; i++ )
                {
                    SendDlgItemMessageW( hWnd, IDC_FIRSTKEY, CB_ADDSTRING, 0, ( LPARAM )Notes::NoteName( i ) );
                    SendDlgItemMessageW( hWnd, IDC_LASTKEY, CB_ADDSTRING, 0, ( LPARAM )Notes::NoteName( i ) );
                }
                // After the track colours: the colours again, random ones, or random ones each different
                for ( const wchar_t *s : { L"then loop", L"then random", L"then unique" } )
                    SendDlgItemMessageW( hWnd, IDC_LOOPCOLORS, CB_ADDSTRING, 0, ( LPARAM )s );
                SendDlgItemMessageW( hWnd, IDC_LOOPCOLORS, CB_SETDROPPEDWIDTH, 200, 0 );
                const VisualSettings &v = Config::GetConfig().GetVisualSettings();
                ShowKeys( hWnd, v );
                g_vPalettes = v.vPalettes;
                ShowPalettes( hWnd, -1 );
                AddTips( hWnd, {
                    { IDC_SHOWSONGKEYS, L"From the song's lowest key to its highest." },
                    { IDC_EDO31KEYS, L"With Show 256 keys: the keys laid out as 31-EDO's, 31 to an octave. Misc > 31-EDO tunes them." },
                    { IDC_LOOPCOLORS, L"After the track colours: the same colours again, random ones, or random ones each different." },
                    { IDC_CLEAN, L"Every note at least one pixel tall; short notes kept on screen from the top edge until they reach the keyboard; "
                                 L"note edges rounded evenly, so lower layers never show past notes above. Advanced turns each on or off." },
                } );
                return TRUE;
            }
            case WM_DRAWITEM:
            {
                LPDRAWITEMSTRUCT pdis = ( LPDRAWITEMSTRUCT )lParam;
                if ( pdis->CtlID != IDC_PALETTE ) return FALSE;
                // Each colour in use filled, the rest outlined; a 1-pixel gap between cells
                FillRect( pdis->hDC, &pdis->rcItem, GetSysColorBrush( COLOR_BTNFACE ) );
                int n = PaletteCount( hWnd );
                for ( int i = 0; i < VisualSettings::MaxColors; i++ )
                {
                    RECT rc = PaletteCell( pdis->rcItem, i );
                    rc.right--;
                    rc.bottom--;
                    if ( i < n )
                    {
                        SetDCBrushColor( pdis->hDC, g_aPalette[i] );
                        FillRect( pdis->hDC, &rc, ( HBRUSH )GetStockObject( DC_BRUSH ) );
                    }
                    else
                    {
                        SetDCBrushColor( pdis->hDC, GetSysColor( COLOR_BTNSHADOW ) );
                        FrameRect( pdis->hDC, &rc, ( HBRUSH )GetStockObject( DC_BRUSH ) );
                    }
                }
                if ( pdis->itemState & ODS_FOCUS ) DrawFocusRect( pdis->hDC, &pdis->rcItem );
                return TRUE;
            }
            case WM_COMMAND:
            {
                int iId = LOWORD( wParam );
                if ( UserChange( wParam, lParam ) ) Changed( hWnd );
                switch ( iId )
                {
                    case IDC_SHOWCUSTOMKEYS:
                        EnableCustomKeys( hWnd, TRUE );
                        return TRUE;
                    case IDC_SHOWALLKEYS: case IDC_SHOWSONGKEYS: case IDC_SHOWALL128KEYS: case IDC_SHOWALL256KEYS:
                        EnableCustomKeys( hWnd, FALSE );
                        return TRUE;
                    case IDC_COLORCOUNT:
                        if ( HIWORD( wParam ) == EN_CHANGE ) { InvalidateRect( GetDlgItem( hWnd, IDC_PALETTE ), nullptr, FALSE ); Changed( hWnd ); }
                        return TRUE;
                    // Saved palettes: one chosen fills the editor; the editor's saved under a name; the
                    // default palette as a new one
                    case IDC_PALETTES:
                    {
                        if ( HIWORD( wParam ) != CBN_SELCHANGE ) return TRUE;
                        int i = (int)SendDlgItemMessageW( hWnd, IDC_PALETTES, CB_GETCURSEL, 0, 0 );
                        if ( i >= 0 && i < (int)g_vPalettes.size() ) ShowColors( hWnd, g_vPalettes[i].vColors.data(), (int)g_vPalettes[i].vColors.size() );
                        EnableWindow( GetDlgItem( hWnd, IDC_PALETTEDELETE ), i >= 0 );
                        Changed( hWnd );
                        return TRUE;
                    }
                    case IDC_PALETTESAVE:
                    {
                        int i = (int)SendDlgItemMessageW( hWnd, IDC_PALETTES, CB_GETCURSEL, 0, 0 );
                        std::wstring sName = i >= 0 && i < (int)g_vPalettes.size() ? g_vPalettes[i].sName : L"Palette " + std::to_wstring( g_vPalettes.size() + 1 );
                        if ( DialogBoxParamW( GetModuleHandleW( nullptr ), MAKEINTRESOURCEW( IDD_PALETTENAME ), GetParent( hWnd ), PaletteNameProc,
                                              ( LPARAM )&sName ) != IDOK ) return TRUE;
                        VisualSettings::Palette pal = { sName, std::vector< unsigned >( g_aPalette, g_aPalette + PaletteCount( hWnd ) ) };
                        auto it = std::find_if( g_vPalettes.begin(), g_vPalettes.end(), [&]( const VisualSettings::Palette &p ) { return _wcsicmp( p.sName.c_str(), sName.c_str() ) == 0; } );
                        if ( it != g_vPalettes.end() ) *it = pal;
                        else it = g_vPalettes.insert( g_vPalettes.end(), pal );
                        ShowPalettes( hWnd, (int)( it - g_vPalettes.begin() ) );
                        Changed( hWnd );
                        return TRUE;
                    }
                    case IDC_PALETTEDELETE:
                    {
                        int i = (int)SendDlgItemMessageW( hWnd, IDC_PALETTES, CB_GETCURSEL, 0, 0 );
                        if ( i < 0 || i >= (int)g_vPalettes.size() ) return TRUE;
                        std::wstring sAsk = L"Delete the palette \"" + g_vPalettes[i].sName + L"\"?";
                        if ( MessageBoxW( GetParent( hWnd ), sAsk.c_str(), L"Delete Palette", MB_YESNO | MB_ICONQUESTION ) != IDYES ) return TRUE;
                        g_vPalettes.erase( g_vPalettes.begin() + i );
                        ShowPalettes( hWnd, -1 );
                        Changed( hWnd );
                        return TRUE;
                    }
                    case IDC_PALETTENEW:
                    {
                        VisualSettings def;
                        def.LoadDefaultValues();
                        ShowColors( hWnd, def.colors, def.iColorCount );
                        ShowPalettes( hWnd, -1 );
                        Changed( hWnd );
                        return TRUE;
                    }
                    // A colour: the chooser, for the cell clicked (with the keyboard, the first); one past the
                    // colours in use adds it, and those before it
                    case IDC_PALETTE:
                    {
                        HWND hWndBtn = ( HWND )lParam;
                        DWORD dwPos = GetMessagePos();
                        POINT pt = { (short)LOWORD( dwPos ), (short)HIWORD( dwPos ) };
                        ScreenToClient( hWndBtn, &pt );
                        RECT rc;
                        GetClientRect( hWndBtn, &rc );
                        int iCell = 0;
                        if ( PtInRect( &rc, pt ) )
                            for ( int i = 0; i < VisualSettings::MaxColors; i++ )
                            {
                                RECT rcCell = PaletteCell( rc, i );
                                if ( PtInRect( &rcCell, pt ) ) { iCell = i; break; }
                            }
                        COLORREF cr = g_aPalette[iCell];
                        if ( !PickColor( hWnd, cr ) ) return TRUE;
                        // (the page's state once the colour is in: Apply lights by what changed)
                        g_aPalette[iCell] = cr;
                        if ( iCell >= PaletteCount( hWnd ) ) SendDlgItemMessageW( hWnd, IDC_COLORCOUNTSPIN, UDM_SETPOS32, 0, iCell + 1 );
                        InvalidateRect( hWndBtn, nullptr, FALSE );
                        Changed( hWnd );
                        return TRUE;
                    }
                    case IDC_CLEAN:
                        g_uClean = g_uClean == 7 ? 0 : 7;
                        ShowClean( hWnd );
                        Changed( hWnd );
                        return TRUE;
                    case IDC_CLEANADV:
                    {
                        unsigned u = g_uClean;
                        if ( DialogBoxParamW( GetModuleHandleW( nullptr ), MAKEINTRESOURCEW( IDD_CLEANADV ), GetParent( hWnd ), CleanAdvProc,
                                              ( LPARAM )&u ) == IDOK && u != g_uClean )
                        {
                            g_uClean = u;
                            ShowClean( hWnd );
                            Changed( hWnd );
                        }
                        return TRUE;
                    }
                    case IDC_RESTOREDEFAULTS:
                    {
                        VisualSettings d;
                        d.LoadDefaultValues();
                        ShowKeys( hWnd, d );
                        ShowPalettes( hWnd, -1 );
                        Changed( hWnd );
                        return TRUE;
                    }
                }
                break;
            }
            case WM_NOTIFY:
                if ( ( ( LPNMHDR )lParam )->code == PSN_APPLY )
                {
                    Config &config = Config::GetConfig();
                    VisualSettings v = config.GetVisualSettings();
                    v.eKeysShown = VisualSettings::All128;
                    for ( int i = 0; i < 5; i++ )
                        if ( Checked( hWnd, aKeyModeIds[i] ) ) v.eKeysShown = static_cast< VisualSettings::KeysShown >( i );
                    v.iFirstKey = (int)SendDlgItemMessageW( hWnd, IDC_FIRSTKEY, CB_GETCURSEL, 0, 0 );
                    v.iLastKey = (int)SendDlgItemMessageW( hWnd, IDC_LASTKEY, CB_GETCURSEL, 0, 0 );
                    v.bEdo31Keys = Checked( hWnd, IDC_EDO31KEYS );
                    std::copy( g_aPalette, g_aPalette + VisualSettings::MaxColors, v.colors );
                    v.vPalettes = g_vPalettes;
                    v.iColorCount = PaletteCount( hWnd );
                    int iAfter = (int)SendDlgItemMessageW( hWnd, IDC_LOOPCOLORS, CB_GETCURSEL, 0, 0 );
                    v.bLoopColors = iAfter == 0;
                    if ( iAfter > 0 ) v.bUniqueColors = iAfter == 2;     // (looping keeps the random kind for later)
                    v.bHideLines = Checked( hWnd, IDC_HIDELINES );
                    v.uClean = g_uClean;
                    config.SetVisualSettings( v );
                    return Applied( hWnd );
                }
                break;
        }
        return FALSE;
    }

    //-------------------------------------------------------------------------
    // Stats (VisualSettings: the stats box's lines and look, the graphs)
    //-------------------------------------------------------------------------

    VOID ShowStatsPage( HWND hWnd, const VisualSettings &v )
    {
        g_Stats.uStats = v.uStats;
        std::copy( v.aStatOrder, v.aStatOrder + VisualSettings::StatCount, g_Stats.aOrder );
        g_Graph = v.graph;
        Check( hWnd, IDC_GRAPHON, v.bGraph );     // (also View > Graphs)
        Check( hWnd, IDC_STATS_ADVANCED, v.bAdvancedStats );
        ShowStatsCount( hWnd );
        Check( hWnd, IDC_STATSSCALED, v.bStatsScaled );
        SetDlgItemInt( hWnd, IDC_STATSSIZE, (UINT)v.iStatsCX, FALSE );
        SetDlgItemInt( hWnd, IDC_STATSHEIGHT, (UINT)v.iStatsCY, FALSE );
        // (the font's size or the height: one or the other)
        Check( hWnd, IDC_STATSFONTSET, v.bStatsFontSet );
        SetDlgItemInt( hWnd, IDC_STATSFONTPX, (UINT)v.iStatsFontPx, FALSE );
        Check( hWnd, IDC_STATSPFASIZE, v.bStatsPfaSize && !v.bStatsFontSet );
        ShowStatsSize( hWnd );
        SendDlgItemMessageW( hWnd, IDC_STATSCORNER, CB_SETCURSEL, v.iStatsCorner, 0 );
        SetDlgItemTextW( hWnd, IDC_STATSFONT, v.sStatsFont.c_str() );
        Check( hWnd, IDC_STATSBKG, v.bStatsBackground );
        Check( hWnd, IDC_STATSSHADOW, v.bStatsShadow );
    }

    INT_PTR CALLBACK StatsPageProc( HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam )
    {
        switch ( msg )
        {
            case WM_INITDIALOG:
            {
                // By VisualSettings::StatsCorner bits
                for ( const wchar_t *s : { L"Top right", L"Top left", L"Bottom right", L"Bottom left" } )
                    SendDlgItemMessageW( hWnd, IDC_STATSCORNER, CB_ADDSTRING, 0, ( LPARAM )s );
                // The installed fonts (each family once; not the vertical "@" ones)
                LOGFONTW lf = {};
                lf.lfCharSet = DEFAULT_CHARSET;
                HDC hdc = GetDC( hWnd );
                EnumFontFamiliesExW( hdc, &lf, []( const LOGFONTW *plf, const TEXTMETRICW *, DWORD, LPARAM l ) -> int {
                    HWND hCombo = ( HWND )l;
                    if ( plf->lfFaceName[0] != L'@' && SendMessageW( hCombo, CB_FINDSTRINGEXACT, (WPARAM)-1, ( LPARAM )plf->lfFaceName ) == CB_ERR )
                        SendMessageW( hCombo, CB_ADDSTRING, 0, ( LPARAM )plf->lfFaceName );
                    return 1;
                }, ( LPARAM )GetDlgItem( hWnd, IDC_STATSFONT ), 0 );
                ReleaseDC( hWnd, hdc );
                ShowStatsPage( hWnd, Config::GetConfig().GetVisualSettings() );
                AddTips( hWnd, {
                    { IDC_STATSPFASIZE, L"156 pixels wide and as tall as its lines, unscaled, as in the original." },
                    { IDC_STATSSCALED, L"The sizes are as at 1080p, and the box grows and shrinks with the window's height. Off: they are pixels." },
                    { IDC_STATS_ADVANCED, L"For troubleshooting playback: messages sent, skipped and collapsed, the lag, the decoder, sender and ring, "
                                          L"the send cost, and the frame time's parts. Chosen in Statistics... once on." },
                    { IDC_STATSHEIGHT, L"Always the height the box is drawn at: by the font's size or as PFA's, it follows them." },
                } );
                return TRUE;
            }
            case WM_COMMAND:
            {
                if ( UserChange( wParam, lParam ) ) Changed( hWnd );
                switch ( LOWORD( wParam ) )
                {
                    case IDC_STATSFONTPX:
                        if ( HIWORD( wParam ) == EN_CHANGE ) ShowStatsSize( hWnd );
                        return TRUE;
                    case IDC_STATS_ADVANCED:
                        ShowStatsCount( hWnd );
                        ShowStatsSize( hWnd );
                        return TRUE;
                    case IDC_STATSFONTSET:
                    case IDC_STATSPFASIZE:
                        // (one or the other)
                        if ( Checked( hWnd, LOWORD( wParam ) ) )
                            CheckDlgButton( hWnd, LOWORD( wParam ) == IDC_STATSFONTSET ? IDC_STATSPFASIZE : IDC_STATSFONTSET, BST_UNCHECKED );
                        ShowStatsSize( hWnd );
                        return TRUE;
                    case IDC_GRAPHBTN:
                    {
                        VisualSettings::GraphSettings c = g_Graph;
                        if ( DialogBoxParamW( GetModuleHandleW( nullptr ), MAKEINTRESOURCEW( IDD_GRAPH ), GetParent( hWnd ), GraphProc,
                                              ( LPARAM )&c ) == IDOK && !SameGraph( c, g_Graph ) )
                        {
                            g_Graph = c;
                            Changed( hWnd );
                        }
                        return TRUE;
                    }
                    case IDC_STATSBOX:
                    {
                        StatsChoice c = g_Stats;
                        c.bAdvanced = Checked( hWnd, IDC_STATS_ADVANCED );
                        if ( DialogBoxParamW( GetModuleHandleW( nullptr ), MAKEINTRESOURCEW( IDD_STATS ), GetParent( hWnd ), StatsProc,
                                              ( LPARAM )&c ) == IDOK &&
                             ( c.uStats != g_Stats.uStats || !std::equal( c.aOrder, c.aOrder + VisualSettings::StatCount, g_Stats.aOrder ) ) )
                        {
                            g_Stats = c;
                            ShowStatsCount( hWnd );
                            ShowStatsSize( hWnd );
                            Changed( hWnd );
                        }
                        return TRUE;
                    }
                    case IDC_RESTOREDEFAULTS:
                    {
                        VisualSettings d;
                        d.LoadDefaultValues();
                        ShowStatsPage( hWnd, d );
                        Changed( hWnd );
                        return TRUE;
                    }
                }
                break;
            }
            case WM_NOTIFY:
                if ( ( ( LPNMHDR )lParam )->code == PSN_APPLY )
                {
                    Config &config = Config::GetConfig();
                    VisualSettings v = config.GetVisualSettings();
                    // The box's size: the width, then the height or the font's size, whichever is set (the other kept)
                    const bool bStatsFontSet = Checked( hWnd, IDC_STATSFONTSET );
                    const bool bStatsPfaSize = !bStatsFontSet && Checked( hWnd, IDC_STATSPFASIZE );
                    int aiStatsSize[3] = { 0, v.iStatsCY, v.iStatsFontPx };
                    {
                        const int aiId[3] = { IDC_STATSSIZE, IDC_STATSHEIGHT, IDC_STATSFONTPX };
                        const int aiMin[3] = { VisualSettings::StatsCXMin, VisualSettings::StatsCYMin, VisualSettings::StatsFontMin };
                        const int aiMax[3] = { VisualSettings::StatsCXMax, VisualSettings::StatsCYMax, VisualSettings::StatsFontMax };
                        static const wchar_t *const asWhat[3] = { L"width", L"height", L"font size" };
                        for ( int i = 0; i < 3; i++ )
                        {
                            BOOL bOk = FALSE;
                            UINT u = GetDlgItemInt( hWnd, aiId[i], &bOk, FALSE );
                            if ( i == 2 && !bStatsFontSet ) continue;
                            // (by the font's size, or as PFA's: the height as it shows, kept for when it is set again)
                            if ( i == 1 && ( bStatsFontSet || bStatsPfaSize ) )
                            {
                                if ( bOk ) aiStatsSize[1] = std::clamp( (int)std::min( u, 100000u ), aiMin[1], aiMax[1] );
                                continue;
                            }
                            if ( !bOk || u < (UINT)aiMin[i] || u > (UINT)aiMax[i] )
                            {
                                wchar_t sMsg[128];
                                swprintf( sMsg, 128, L"Please specify a stats box %ls between %d and %d pixels", asWhat[i], aiMin[i], aiMax[i] );
                                return Invalid( hWnd, aiId[i], sMsg );
                            }
                            aiStatsSize[i] = (int)u;
                        }
                    }
                    v.uStats = g_Stats.uStats;
                    v.bAdvancedStats = Checked( hWnd, IDC_STATS_ADVANCED );
                    std::copy( g_Stats.aOrder, g_Stats.aOrder + VisualSettings::StatCount, v.aStatOrder );
                    v.graph = g_Graph;
                    v.bStatsScaled = Checked( hWnd, IDC_STATSSCALED );
                    v.iStatsCX = aiStatsSize[0];
                    v.iStatsCY = aiStatsSize[1];
                    v.bStatsFontSet = bStatsFontSet;
                    v.bStatsPfaSize = bStatsPfaSize;
                    v.iStatsFontPx = aiStatsSize[2];
                    v.iStatsCorner = std::max( 0, (int)SendDlgItemMessageW( hWnd, IDC_STATSCORNER, CB_GETCURSEL, 0, 0 ) );
                    wchar_t sFont[LF_FACESIZE] = L"";
                    GetDlgItemTextW( hWnd, IDC_STATSFONT, sFont, LF_FACESIZE );
                    v.sStatsFont = sFont[0] ? sFont : L"Tahoma";
                    v.bStatsBackground = Checked( hWnd, IDC_STATSBKG );
                    v.bStatsShadow = Checked( hWnd, IDC_STATSSHADOW );
                    const bool bGraph = Checked( hWnd, IDC_GRAPHON ), bGraphChanged = bGraph != v.bGraph;
                    v.bGraph = bGraph;
                    config.SetVisualSettings( v );
                    if ( bGraphChanged ) ShowGraphs( bGraph );
                    return Applied( hWnd );
                }
                break;
        }
        return FALSE;
    }

    //-------------------------------------------------------------------------
    // Audio (AudioSettings, and KDMAPI's and Maestro's in PerformanceSettings): a subtab per output, KDMAPI,
    // WinMM and Maestro.
    // Choosing a subtab switches to that output at once (as the MIDI output device chosen does); the rest
    // waits for Apply
    //-------------------------------------------------------------------------

    // The panels: each subtab's controls, after its marker in the template (IDC_PANEL_*, in this order)
    enum AudioOutput { OutKdmapi, OutWinmm, OutMaestro, OutCount };
    std::vector< HWND > g_avPanel[OutCount];

    // The output in use, as the subtabs show it
    int CurrentOutput()
    {
        const PerformanceSettings &cPerf = Config::GetConfig().GetPerformanceSettings();
        return cPerf.bPreferMaestro ? OutMaestro : cPerf.bPreferKDMAPI ? OutKdmapi : OutWinmm;
    }

    // Only the chosen subtab's controls shown
    VOID ShowAudioPanels( HWND hWnd )
    {
        const int iOut = TabCtrl_GetCurSel( GetDlgItem( hWnd, IDC_AUDIO_TABS ) );
        for ( int p = 0; p < OutCount; p++ )
            for ( HWND h : g_avPanel[p] ) ShowWindow( h, p == iOut ? SW_SHOWNA : SW_HIDE );
    }

    // A subtab chosen: that output in use at once
    VOID SetOutput( int iOut )
    {
        Config &config = Config::GetConfig();
        PerformanceSettings cPerf = config.GetPerformanceSettings();
        const bool bWasKdmapi = cPerf.bPreferKDMAPI, bWasMaestro = cPerf.bPreferMaestro;
        cPerf.bPreferKDMAPI = iOut == OutKdmapi;
        cPerf.bPreferMaestro = iOut == OutMaestro;
        config.SetPerformanceSettings( cPerf );
        if ( bWasKdmapi != cPerf.bPreferKDMAPI || bWasMaestro != cPerf.bPreferMaestro ) HandOffMsg( WM_DEVICECHANGE, 0, 0 );
    }

    // Each port's list starts with "(none)", but port 0's (none there means the last device)
    int PortNoneItems( int p ) { return p ? 1 : 0; }

    // The WinMM devices listed again, each port's chosen, and what KDMAPI and Maestro report
    VOID ShowDevices( HWND hWnd )
    {
        Config::GetConfig().LoadMIDIDevices();
        const AudioSettings cAudio = Config::GetConfig().CopyAudioSettings();
        for ( int p = 0; p < AudioSettings::Ports; p++ )
        {
            HWND hCombo = GetDlgItem( hWnd, IDC_PORTDEV0 + p );
            SendMessageW( hCombo, CB_RESETCONTENT, 0, 0 );
            if ( PortNoneItems( p ) ) SendMessageW( hCombo, CB_ADDSTRING, 0, ( LPARAM )L"(none)" );
            for ( const std::wstring &s : cAudio.vMIDIOutDevices ) SendMessageW( hCombo, CB_ADDSTRING, 0, ( LPARAM )s.c_str() );
            SendMessageW( hCombo, CB_SETCURSEL, cAudio.aiPortDevice[p] < 0 ? ( PortNoneItems( p ) ? 0 : -1 ) : cAudio.aiPortDevice[p] + PortNoneItems( p ), 0 );
        }
        SetDlgItemTextW( hWnd, IDC_KDMAPISTATUS, MidiOutputs::KdmapiStatus().c_str() );
        SetDlgItemTextW( hWnd, IDC_MAESTROSTATUS, MidiOutputs::MaestroStatus().c_str() );
    }

    // Port p's device chosen, in use at once
    VOID SetPortDevice( HWND hWnd, int p )
    {
        Config &config = Config::GetConfig();
        AudioSettings cAudio = config.CopyAudioSettings();
        const int i = (int)SendDlgItemMessageW( hWnd, IDC_PORTDEV0 + p, CB_GETCURSEL, 0, 0 ) - PortNoneItems( p );
        if ( i < -1 || i >= (int)cAudio.vMIDIOutDevices.size() || i == cAudio.aiPortDevice[p] ) return;
        cAudio.asPortDesired[p] = i < 0 ? std::wstring() : cAudio.vMIDIOutDevices[i];
        cAudio.ResolvePorts();
        config.SetAudioSettings( cAudio );
        HandOffMsg( WM_DEVICECHANGE, 0, 0 );
    }

    // Merged ports: the max and auto ports don't apply
    VOID EnableMaestroPorts( HWND hWnd )
    {
        const bool bEnable = !Checked( hWnd, IDC_MAESTRO_MERGEPORTS );
        for ( int iId : { IDC_MAESTRO_MAXPORTS, IDC_MAESTRO_MAXPORTSSPIN, IDC_MAESTRO_AUTOPORTS } )
            EnableWindow( GetDlgItem( hWnd, iId ), bEnable );
    }

    VOID ShowAudio( HWND hWnd, const PerformanceSettings &cPerf )
    {
        Check( hWnd, IDC_PERF_LONGSENDS, cPerf.bKdmapiLongSends );
        Check( hWnd, IDC_MAESTRO_LONGSENDS, cPerf.bMaestroLongSends );
        Check( hWnd, IDC_MAESTRO_NOLATENCY, cPerf.bMaestroRemoveLatency );
        Check( hWnd, IDC_MAESTRO_AUTOPORTS, cPerf.bMaestroAutoPorts );
        SendDlgItemMessageW( hWnd, IDC_MAESTRO_MAXPORTSSPIN, UDM_SETPOS32, 0, cPerf.iMaestroMaxPorts );
        Check( hWnd, IDC_MAESTRO_MERGEPORTS, cPerf.bMaestroMergePorts );
        EnableMaestroPorts( hWnd );
    }

    INT_PTR CALLBACK AudioProc( HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam )
    {
        switch ( msg )
        {
            case WM_INITDIALOG:
            {
                // The subtabs, each panel's controls (the template's order), the tabs under them
                HWND hTabs = GetDlgItem( hWnd, IDC_AUDIO_TABS );
                auto AddTab = []( HWND hTab, int i, const wchar_t *s ) {
                    TCITEMW ti = {};
                    ti.mask = TCIF_TEXT;
                    ti.pszText = const_cast< LPWSTR >( s );
                    TabCtrl_InsertItem( hTab, i, &ti );
                };
                AddTab( hTabs, OutKdmapi, L"KDMAPI" );
                AddTab( hTabs, OutWinmm, L"WinMM" );
                AddTab( hTabs, OutMaestro, L"Maestro" );
                for ( auto &v : g_avPanel ) v.clear();
                int iPanel = -1;
                for ( HWND h = GetWindow( hWnd, GW_CHILD ); h; h = GetWindow( h, GW_HWNDNEXT ) )
                {
                    const int iId = GetDlgCtrlID( h );
                    if ( iId >= IDC_PANEL_KDMAPI && iId <= IDC_PANEL_MAESTRO ) iPanel = iId - IDC_PANEL_KDMAPI;
                    else if ( iId == IDC_PANEL_END ) iPanel = -1;
                    else if ( iPanel >= 0 ) g_avPanel[iPanel].push_back( h );
                }
                SetWindowPos( hTabs, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE );
                TabCtrl_SetCurSel( hTabs, CurrentOutput() );
                ShowAudioPanels( hWnd );
                AddTips( hWnd, {
                    { IDC_AUDIO_TABS, L"Choosing a tab switches to that output at once. KDMAPI: OmniMIDI's direct interface. WinMM: a MIDI output "
                                      L"device. Maestro: its own engine, with a port for each MIDI port and events scheduled ahead." },
                    { IDC_MAESTRO_LONGSENDS, L"Raw MIDI, one long message per port and batch of events." },
                    { IDC_MAESTRO_NOLATENCY, L"Events are scheduled Maestro's latency early, so they are heard at their times (in step with the notes "
                                             L"on screen)." },
                    { IDC_MAESTRO_SETTINGS, L"Opens Maestro's settings for PFAviz++ (soundfonts, synth). A change there applies at once." },
                    { IDC_MAESTRO_MAXPORTS, L"1 to 16. A MIDI port past the ports created is not played." },
                    { IDC_MAESTRO_MERGEPORTS, L"Maestro is opened with 1 port, and every MIDI port's events are sent to it. The max and "
                                              L"automatic ports don't apply." },
                    { IDC_MAESTRO_AUTOPORTS, L"Each song opens Maestro with the ports it uses (its highest port + 1, up to the max). Off: always the "
                                             L"max." },
                    { IDC_PERF_LONGSENDS, L"Raw MIDI, one long message per batch of events." },
                    { IDC_PORTDEV0, L"The device chosen is in use at once. A port with none is not played (on WinMM; KDMAPI plays every port)." },
                    { IDC_REFRESHDEVS, L"Lists the WinMM devices again (one added or removed)." },
                } );
                SendDlgItemMessageW( hWnd, IDC_MAESTRO_MAXPORTSSPIN, UDM_SETRANGE32, 1, 16 );
                ShowDevices( hWnd );
                ShowAudio( hWnd, Config::GetConfig().GetPerformanceSettings() );
                return TRUE;
            }
            case WM_DEVICECHANGE:
                Sleep( 200 );
                ShowDevices( hWnd );
                break;
            case WM_COMMAND:
            {
                const WORD wId = LOWORD( wParam ), wCode = HIWORD( wParam );
                if ( wId >= IDC_PORTDEV0 && wId < IDC_PORTDEV0 + AudioSettings::Ports && wCode == CBN_SELCHANGE ) { SetPortDevice( hWnd, wId - IDC_PORTDEV0 ); return TRUE; }
                if ( wId == IDC_REFRESHDEVS && wCode == BN_CLICKED ) { ShowDevices( hWnd ); HandOffMsg( WM_DEVICECHANGE, 0, 0 ); return TRUE; }
                if ( wId == IDC_MAESTRO_SETTINGS && wCode == BN_CLICKED )
                {
                    if ( !MidiOutputs::MaestroShowSettings() )
                        MessageBoxW( hWnd, MidiOutputs::MaestroStatus().c_str(), L"Maestro settings could not be opened", MB_OK | MB_ICONEXCLAMATION );
                    return TRUE;
                }
                if ( wId == IDC_MAESTRO_MERGEPORTS && wCode == BN_CLICKED ) EnableMaestroPorts( hWnd );
                if ( wId == IDC_RESTOREDEFAULTS && wCode == BN_CLICKED )
                {
                    // (the output kept)
                    PerformanceSettings cPerf;
                    cPerf.LoadDefaultValues();
                    ShowAudio( hWnd, cPerf );
                    Changed( hWnd );
                    return TRUE;
                }
                if ( UserChange( wParam, lParam ) ) Changed( hWnd );
                break;
            }
            case WM_NOTIFY:
            {
                LPNMHDR pnm = ( LPNMHDR )lParam;
                if ( pnm->code == TCN_SELCHANGE && pnm->idFrom == IDC_AUDIO_TABS )
                {
                    SetOutput( TabCtrl_GetCurSel( pnm->hwndFrom ) );
                    ShowAudioPanels( hWnd );
                    return TRUE;
                }
                if ( pnm->code == PSN_APPLY )
                {
                    Config &config = Config::GetConfig();
                    PerformanceSettings cPerf = config.GetPerformanceSettings();
                    BOOL bOk = FALSE;
                    UINT uPorts = GetDlgItemInt( hWnd, IDC_MAESTRO_MAXPORTS, &bOk, FALSE );
                    if ( !bOk || uPorts < 1 || uPorts > 16 ) return Invalid( hWnd, IDC_MAESTRO_MAXPORTS, L"Please specify between 1 and 16 Maestro ports" );
                    // (its ports changed: Maestro opened again with them)
                    const bool bPorts = (int)uPorts != cPerf.iMaestroMaxPorts || Checked( hWnd, IDC_MAESTRO_AUTOPORTS ) != cPerf.bMaestroAutoPorts ||
                                       Checked( hWnd, IDC_MAESTRO_MERGEPORTS ) != cPerf.bMaestroMergePorts;
                    cPerf.bKdmapiLongSends = Checked( hWnd, IDC_PERF_LONGSENDS );
                    cPerf.bMaestroLongSends = Checked( hWnd, IDC_MAESTRO_LONGSENDS );
                    cPerf.bMaestroRemoveLatency = Checked( hWnd, IDC_MAESTRO_NOLATENCY );
                    cPerf.iMaestroMaxPorts = (int)uPorts;
                    cPerf.bMaestroAutoPorts = Checked( hWnd, IDC_MAESTRO_AUTOPORTS );
                    cPerf.bMaestroMergePorts = Checked( hWnd, IDC_MAESTRO_MERGEPORTS );
                    config.SetPerformanceSettings( cPerf );
                    if ( bPorts ) HandOffMsg( WM_DEVICECHANGE, 0, 0 );
                    return Applied( hWnd );
                }
                break;
            }
        }
        return FALSE;
    }

    //-------------------------------------------------------------------------
    // Edits stepped by up-down arrows (the Interface page's)
    //-------------------------------------------------------------------------

    // Spin buttons step the edit's number by dStep
    VOID StepEdit( HWND hWndEdit, int iDelta, double dStep )
    {
        wchar_t buf[32];
        double dOld = 0;
        if ( GetWindowTextW( hWndEdit, buf, 32 ) > 0 && swscanf( buf, L"%lf", &dOld ) == 1 )
        {
            swprintf( buf, 32, L"%g", dOld - iDelta * dStep );
            SetWindowTextW( hWndEdit, buf );
        }
    }

    bool ReadEdit( HWND hWnd, int iId, double &dValue, const wchar_t *sError )
    {
        wchar_t buf[32];
        HWND hWndEdit = GetDlgItem( hWnd, iId );
        if ( GetWindowTextW( hWndEdit, buf, 32 ) > 0 && swscanf( buf, L"%lf", &dValue ) == 1 ) return true;
        Invalid( hWnd, iId, sError );
        return false;
    }

    //-------------------------------------------------------------------------
    // Interface (the window and toolbar, the frame rate, the arrow keys' steps)
    //-------------------------------------------------------------------------

    VOID ShowInterface( HWND hWnd, const VisualSettings &v, const VideoSettings &cVideo, const ControlsSettings &c )
    {
        Check( hWnd, IDC_SHOWCONTROLS, v.bAlwaysShowControls );
        Check( hWnd, IDC_LIMITFPS, cVideo.bLimitFPS );
        wchar_t buf[32];
        swprintf( buf, 32, L"%g", c.dFwdBackSecs );
        SetDlgItemTextW( hWnd, IDC_LRARROWS, buf );
        swprintf( buf, 32, L"%g", c.dSpeedUpPct );
        SetDlgItemTextW( hWnd, IDC_UDARROWS, buf );
        swprintf( buf, 32, L"%g", c.dNSpeedUpPct );
        SetDlgItemTextW( hWnd, IDC_NSARROWS, buf );
    }

    INT_PTR CALLBACK InterfaceProc( HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam )
    {
        switch ( msg )
        {
            case WM_INITDIALOG:
            {
                Config &config = Config::GetConfig();
                ShowInterface( hWnd, config.GetVisualSettings(), config.GetVideoSettings(), config.GetControlsSettings() );
                SetWindowSizeEdits( hWnd );
                AddTips( hWnd, {
                    { IDC_SHOWCONTROLS, L"Off: in full screen, the toolbar shows only while the mouse is near the top." },
                    { IDC_NSARROWS, L"The note speed: how fast the notes fall." },
                } );
                return TRUE;
            }
            case WM_COMMAND:
                if ( UserChange( wParam, lParam ) ) Changed( hWnd );
                if ( LOWORD( wParam ) == IDC_RESTOREDEFAULTS )
                {
                    VisualSettings v;
                    v.LoadDefaultValues();
                    VideoSettings cVideo;
                    cVideo.LoadDefaultValues();
                    ControlsSettings c;
                    c.LoadDefaultValues();
                    ShowInterface( hWnd, v, cVideo, c );
                    Changed( hWnd );
                    return TRUE;
                }
                break;
            case WM_NOTIFY:
            {
                LPNMHDR lpnmhdr = ( LPNMHDR )lParam;
                if ( lpnmhdr->code == UDN_DELTAPOS )
                {
                    LPNMUPDOWN lpnmud = ( LPNMUPDOWN )lParam;
                    if ( lpnmhdr->idFrom == IDC_LRARROWSSPIN ) StepEdit( GetDlgItem( hWnd, IDC_LRARROWS ), lpnmud->iDelta, 0.1 );
                    else if ( lpnmhdr->idFrom == IDC_UDARROWSSPIN ) StepEdit( GetDlgItem( hWnd, IDC_UDARROWS ), lpnmud->iDelta, 1.0 );
                    else if ( lpnmhdr->idFrom == IDC_NSARROWSSPIN ) StepEdit( GetDlgItem( hWnd, IDC_NSARROWS ), lpnmud->iDelta, 1.0 );
                    return TRUE;
                }
                if ( lpnmhdr->code == PSN_APPLY )
                {
                    Config &config = Config::GetConfig();
                    ViewSettings &cView = config.GetViewSettings();
                    ControlsSettings c = config.GetControlsSettings();
                    if ( !ReadEdit( hWnd, IDC_LRARROWS, c.dFwdBackSecs, L"Please specify a numeric value for the left and right arrows" ) ) return TRUE;
                    if ( !ReadEdit( hWnd, IDC_UDARROWS, c.dSpeedUpPct, L"Please specify a numeric value for the up and down arrows" ) ) return TRUE;
                    if ( !ReadEdit( hWnd, IDC_NSARROWS, c.dNSpeedUpPct, L"Please specify a numeric value for Shift+up and down" ) ) return TRUE;
                    int iWidth = (int)g_szWindow.cx, iHeight = (int)g_szWindow.cy;
                    if ( !cView.GetFullScreen() )
                    {
                        SIZE szMin = MainWindowMinSize(), szMax = MainWindowMaxSize();
                        if ( !ReadSize( hWnd, IDC_WINWIDTH, (int)szMin.cx, (int)szMax.cx, (int)g_szWindow.cx, L"width", iWidth ) ) return TRUE;
                        if ( !ReadSize( hWnd, IDC_WINHEIGHT, (int)szMin.cy, (int)szMax.cy, (int)g_szWindow.cy, L"height", iHeight ) ) return TRUE;
                    }
                    config.SetControlsSettings( c );
                    VisualSettings v = config.GetVisualSettings();
                    const bool bOldShowControls = v.bAlwaysShowControls;
                    v.bAlwaysShowControls = Checked( hWnd, IDC_SHOWCONTROLS );
                    config.SetVisualSettings( v );
                    if ( cView.GetFullScreen() && bOldShowControls != v.bAlwaysShowControls ) cView.SetControls( cView.GetControls(), true );
                    VideoSettings cVideo = config.GetVideoSettings();
                    cVideo.bLimitFPS = Checked( hWnd, IDC_LIMITFPS );
                    config.SetVideoSettings( cVideo );
                    if ( iWidth != g_szWindow.cx || iHeight != g_szWindow.cy )
                    {
                        SetMainWindowSize( iWidth, iHeight );
                        SetWindowSizeEdits( hWnd );
                    }
                    return Applied( hWnd );
                }
                break;
            }
        }
        return FALSE;
    }

    //-------------------------------------------------------------------------
    // Misc (the background and bar colours, the background image, the tick-based view, exact tempo, note
    // pairing, 31-EDO tuning, the loading statistics)
    //-------------------------------------------------------------------------

    // The image's controls only while it is shown
    VOID EnableBackground( HWND hWnd )
    {
        BOOL bOn = IsDlgButtonChecked( hWnd, IDC_BKGON ) == BST_CHECKED;
        for ( int iId : { IDC_BKGIMAGE, IDC_BKGBROWSE, IDC_BKGFIT, IDC_BKGOPACITY } ) EnableWindow( GetDlgItem( hWnd, iId ), bOn );
    }

    VOID ShowMisc( HWND hWnd, const VisualSettings &v, const PerformanceSettings &cPerf )
    {
        SetWindowLongPtrW( GetDlgItem( hWnd, IDC_BKGCOLOR ), GWLP_USERDATA, v.iBkgColor );
        SetWindowLongPtrW( GetDlgItem( hWnd, IDC_BARCOLOR ), GWLP_USERDATA, v.iBarColor );
        InvalidateRect( GetDlgItem( hWnd, IDC_BKGCOLOR ), nullptr, FALSE );
        InvalidateRect( GetDlgItem( hWnd, IDC_BARCOLOR ), nullptr, FALSE );
        Check( hWnd, IDC_BKGON, v.bBkgImage );
        SetDlgItemTextW( hWnd, IDC_BKGIMAGE, v.sBkgImage.c_str() );
        SendDlgItemMessageW( hWnd, IDC_BKGFIT, CB_SETCURSEL, v.iBkgFit, 0 );
        SetDlgItemInt( hWnd, IDC_BKGOPACITY, (UINT)v.iBkgOpacity, FALSE );
        EnableBackground( hWnd );
        Check( hWnd, IDC_TICKBASED, v.bTickBased );
        Check( hWnd, IDC_PERF_EXACTTEMPO, cPerf.bExactTempo );
        Check( hWnd, IDC_PERF_ENDOPEN, cPerf.bEndOpenNotes );
        Check( hWnd, IDC_PERF_TUNING31, cPerf.bTuning31 );
        Check( hWnd, IDC_PERF_TUNING31BEND, cPerf.bTuning31PitchBend );
        EnableWindow( GetDlgItem( hWnd, IDC_PERF_TUNING31BEND ), cPerf.bTuning31 );
        Check( hWnd, IDC_PERF_LOADSTATS, cPerf.bShowLoadStats );
        Check( hWnd, IDC_PERF_FULLLOADSTATS, cPerf.bFullLoadStats );
    }

    INT_PTR CALLBACK MiscProc( HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam )
    {
        switch ( msg )
        {
            case WM_INITDIALOG:
                // By Renderer::ImageFit
                for ( const wchar_t *s : { L"Fill (cropped)", L"Fit (whole image)", L"Stretch", L"Center", L"Tile" } )
                    SendDlgItemMessageW( hWnd, IDC_BKGFIT, CB_ADDSTRING, 0, ( LPARAM )s );
                ShowMisc( hWnd, Config::GetConfig().GetVisualSettings(), Config::GetConfig().GetPerformanceSettings() );
                AddTips( hWnd, {
                    { IDC_BARCOLOR, L"The bar above the keys." },
                    { IDC_TICKBASED, L"A quarter note is always as tall as half a second at 120 BPM, so a tempo change no longer stretches or squeezes "
                                     L"the notes. Key fades and the hit line keep real time." },
                    { IDC_PERF_EXACTTEMPO, L"Very fast tempos keep their length. Off: times are rounded at each tempo change, as the original's are "
                                           L"(pixel for pixel)." },
                    { IDC_PERF_TUNING31, L"Off: keys past 127 are not played (Notes & keys > Show 256 keys still shows them)." },
                    { IDC_PERF_TUNING31BEND, L"For synths without MTS. Broken." },
                    { IDC_PERF_LOADSTATS, L"The loading window stays open with the statistics once a file is loaded. File > Loading Statistics "
                                          L"shows the last ones either way." },
                    { IDC_PERF_FULLLOADSTATS, L"Every stage's parts, the song's memory by part, the process's memory and how the file was read, "
                                              L"while loading and after. Off: a summary." },
                } );
                return TRUE;
            case WM_DRAWITEM:
                if ( ( ( LPDRAWITEMSTRUCT )lParam )->CtlID != IDC_BKGCOLOR && ( ( LPDRAWITEMSTRUCT )lParam )->CtlID != IDC_BARCOLOR ) return FALSE;
                DrawSwatch( ( LPDRAWITEMSTRUCT )lParam );
                return TRUE;
            case WM_COMMAND:
            {
                if ( UserChange( wParam, lParam ) ) Changed( hWnd );
                switch ( LOWORD( wParam ) )
                {
                    case IDC_BKGCOLOR:
                    case IDC_BARCOLOR:
                    {
                        if ( HIWORD( wParam ) != BN_CLICKED ) return TRUE;
                        HWND hWndBtn = ( HWND )lParam;
                        COLORREF cr = ( COLORREF )GetWindowLongPtrW( hWndBtn, GWLP_USERDATA );
                        if ( !PickColor( hWnd, cr ) ) return TRUE;
                        // (the colour kept first: Apply lights by the page's state with it)
                        SetWindowLongPtrW( hWndBtn, GWLP_USERDATA, cr );
                        InvalidateRect( hWndBtn, nullptr, FALSE );
                        Changed( hWnd );
                        return TRUE;
                    }
                    case IDC_BKGON:
                        EnableBackground( hWnd );
                        return TRUE;
                    case IDC_BKGBROWSE:
                    {
                        wchar_t sFile[1024] = {};
                        GetDlgItemTextW( hWnd, IDC_BKGIMAGE, sFile, 1024 );
                        OPENFILENAMEW ofn = {};
                        ofn.lStructSize = sizeof( ofn );
                        ofn.hwndOwner = hWnd;
                        ofn.lpstrFilter = L"Images\0*.png;*.jpg;*.jpeg;*.bmp;*.gif;*.tif;*.tiff;*.webp;*.heic;*.heif;*.jxr;*.ico\0All files (*.*)\0*.*\0";
                        ofn.lpstrFile = sFile;
                        ofn.nMaxFile = 1024;
                        ofn.lpstrTitle = L"Choose a background image";
                        ofn.Flags = OFN_EXPLORER | OFN_HIDEREADONLY | OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
                        if ( GetOpenFileNameW( &ofn ) ) { SetDlgItemTextW( hWnd, IDC_BKGIMAGE, sFile ); Changed( hWnd ); }
                        return TRUE;
                    }
                    case IDC_PERF_TUNING31:
                        EnableWindow( GetDlgItem( hWnd, IDC_PERF_TUNING31BEND ), Checked( hWnd, IDC_PERF_TUNING31 ) );
                        return TRUE;
                    case IDC_RESTOREDEFAULTS:
                    {
                        VisualSettings v;
                        v.LoadDefaultValues();
                        PerformanceSettings cPerf;
                        cPerf.LoadDefaultValues();
                        ShowMisc( hWnd, v, cPerf );
                        Changed( hWnd );
                        return TRUE;
                    }
                }
                break;
            }
            case WM_NOTIFY:
                if ( ( ( LPNMHDR )lParam )->code == PSN_APPLY )
                {
                    Config &config = Config::GetConfig();
                    VisualSettings v = config.GetVisualSettings();
                    BOOL bOk = FALSE;
                    UINT uOpacity = GetDlgItemInt( hWnd, IDC_BKGOPACITY, &bOk, FALSE );
                    const bool bBkgOn = Checked( hWnd, IDC_BKGON );
                    if ( !bOk && !bBkgOn ) uOpacity = (UINT)v.iBkgOpacity;     // not checked while the image is off
                    else if ( bBkgOn && ( !bOk || uOpacity > 100 ) )
                        return Invalid( hWnd, IDC_BKGOPACITY, L"Please specify a background image opacity between 0 and 100 percent" );
                    wchar_t sImage[1024] = {};
                    GetDlgItemTextW( hWnd, IDC_BKGIMAGE, sImage, 1024 );
                    if ( bBkgOn && !sImage[0] )
                        return Invalid( hWnd, IDC_BKGIMAGE, L"Please choose a background image file, or uncheck the background image." );
                    if ( bBkgOn && GetFileAttributesW( sImage ) == INVALID_FILE_ATTRIBUTES )
                        return Invalid( hWnd, IDC_BKGIMAGE, L"The background image file was not found. Please choose an existing file, or leave the box empty for no image." );
                    v.iBkgColor = ( unsigned )GetWindowLongPtrW( GetDlgItem( hWnd, IDC_BKGCOLOR ), GWLP_USERDATA );
                    v.iBarColor = ( unsigned )GetWindowLongPtrW( GetDlgItem( hWnd, IDC_BARCOLOR ), GWLP_USERDATA );
                    v.bBkgImage = bBkgOn;
                    v.sBkgImage = sImage;
                    v.iBkgOpacity = std::min( 100, (int)uOpacity );
                    v.iBkgFit = std::max( 0, (int)SendDlgItemMessageW( hWnd, IDC_BKGFIT, CB_GETCURSEL, 0, 0 ) );
                    v.bTickBased = Checked( hWnd, IDC_TICKBASED );
                    config.SetVisualSettings( v );
                    PerformanceSettings cPerf = config.GetPerformanceSettings();
                    cPerf.bExactTempo = Checked( hWnd, IDC_PERF_EXACTTEMPO );
                    cPerf.bEndOpenNotes = Checked( hWnd, IDC_PERF_ENDOPEN );
                    cPerf.bTuning31 = Checked( hWnd, IDC_PERF_TUNING31 );
                    cPerf.bTuning31PitchBend = Checked( hWnd, IDC_PERF_TUNING31BEND );
                    cPerf.bShowLoadStats = Checked( hWnd, IDC_PERF_LOADSTATS );
                    cPerf.bFullLoadStats = Checked( hWnd, IDC_PERF_FULLLOADSTATS );
                    config.SetPerformanceSettings( cPerf );
                    return Applied( hWnd );
                }
                break;
        }
        return FALSE;
    }

    //-------------------------------------------------------------------------
    // Performance (loading, drawing and memory; what is sent and how it is decoded)
    //-------------------------------------------------------------------------

    // A thread count edit: 0 is auto (Parallel::ThreadCount: half the logical processors)
    const int MaxThreads = 256;

    bool ReadThreads( HWND hWnd, int iId, const wchar_t *sWhat, int &iValue )
    {
        BOOL bOk = FALSE;
        UINT u = GetDlgItemInt( hWnd, iId, &bOk, FALSE );
        if ( bOk && (int)u <= MaxThreads ) { iValue = (int)u; return true; }
        wchar_t buf[128];
        swprintf( buf, 128, L"Please specify %ls between 0 (auto) and %d", sWhat, MaxThreads );
        Invalid( hWnd, iId, buf );
        return false;
    }

    VOID ShowPerformance( HWND hWnd, const PerformanceSettings &cPerf, const ControlsSettings &c )
    {
        SetDlgItemInt( hWnd, IDC_PERF_THREADS, (UINT)cPerf.iWorkerThreads, FALSE );
        Check( hWnd, IDC_PERF_LOD, cPerf.bLodCache );
        Check( hWnd, IDC_PERF_INSTANCING, cPerf.bGpuInstancing );
        Check( hWnd, IDC_PERF_COMPACT, cPerf.bCompactVisual );
        SetDlgItemInt( hWnd, IDC_PERF_CACHEMB, (UINT)cPerf.iBlockCacheMB, FALSE );
        Check( hWnd, IDC_PERF_DEDUP, cPerf.bDedup );
        Check( hWnd, IDC_PERF_DEDUPASSUME, cPerf.bDedupAssume );
        EnableWindow( GetDlgItem( hWnd, IDC_PERF_DEDUPASSUME ), cPerf.bDedup );
        Check( hWnd, IDC_PERF_SKIPPING, cPerf.bVelocitySkip );
        Check( hWnd, IDC_PERF_VELFLOOR, cPerf.bVelocityFloor );
        SetDlgItemInt( hWnd, IDC_PERF_MINVEL, (UINT)cPerf.iMinVelocity, FALSE );
        Check( hWnd, IDC_PERF_COLLAPSE, cPerf.bCollapseStacks );
        Check( hWnd, IDC_PERF_SENDLIMIT, cPerf.bSendLimit );
        SetDlgItemInt( hWnd, IDC_PERF_MAXSENDS, (UINT)cPerf.iMaxSendsPerSec, FALSE );
        SetDlgItemInt( hWnd, IDC_PERF_PLAYTHREADS, (UINT)cPerf.iPlaybackThreads, FALSE );
        Check( hWnd, IDC_STARTPAUSED, c.bStartPaused );
    }

    INT_PTR CALLBACK PerformanceProc( HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam )
    {
        switch ( msg )
        {
            case WM_INITDIALOG:
            {
                wchar_t buf[64];
                swprintf( buf, 64, L"(0: auto, %d)", Parallel::ThreadCount( 0 ) );
                SetDlgItemTextW( hWnd, IDC_PERF_THREADSNOTE, buf );
                SetDlgItemTextW( hWnd, IDC_PERF_PLAYTHREADSNOTE, buf );
                ShowPerformance( hWnd, Config::GetConfig().GetPerformanceSettings(), Config::GetConfig().GetControlsSettings() );
                AddTips( hWnd, {
                    { IDC_PERF_THREADS, L"0: auto, half the logical processors. Drawing takes a change at once, loading from the next file on." },
                    { IDC_PERF_LOD, L"Keeps, for the window's size and note speed, only the notes that can show, built in the background around the playhead." },
                    { IDC_PERF_INSTANCING, L"Each note goes to the graphics card as one 32-byte instance instead of two quads. A note's gradient can be off by "
                                           L"one colour level along a pixel column; its edges never are." },
                    { IDC_PERF_CACHEMB, L"For the compact store: how many decoded notes are kept, 16 to 65536 MB." },
                    { IDC_PERF_DEDUP, L"Also in layered compressed files, whose repeats are read once." },
                    { IDC_PERF_DEDUPASSUME, L"Fast; exact unless two layers' sizes happen to match. Assumed: the rest of a layer repeats its first part." },
                    { IDC_PERF_SKIPPING, L"A last resort for a synth that cannot keep up: once it lags over 100 ms behind, note-ons are skipped by "
                                         L"velocity, the quietest first, and at 400 ms every one. Off: every event is sent." },
                    { IDC_PERF_VELFLOOR, L"1 to 128. Their note-offs are skipped too." },
                    { IDC_PERF_COLLAPSE, L"One voice per channel, key and tick." },
                    { IDC_PERF_SENDLIMIT, L"1,000 to 1,000,000,000 messages a second; the quietest notes are skipped first." },
                    { IDC_PERF_PLAYTHREADS, L"The most threads decoding playback: 0 is auto, half the logical processors. Takes effect at once." },
                } );
                return TRUE;
            }
            case WM_COMMAND:
                if ( LOWORD( wParam ) == IDC_PERF_DEDUP && HIWORD( wParam ) == BN_CLICKED )
                    EnableWindow( GetDlgItem( hWnd, IDC_PERF_DEDUPASSUME ), Checked( hWnd, IDC_PERF_DEDUP ) );
                if ( UserChange( wParam, lParam ) ) Changed( hWnd );
                if ( LOWORD( wParam ) == IDC_RESTOREDEFAULTS )
                {
                    PerformanceSettings cPerf;
                    cPerf.LoadDefaultValues();
                    ControlsSettings c;
                    c.LoadDefaultValues();
                    ShowPerformance( hWnd, cPerf, c );
                    Changed( hWnd );
                    return TRUE;
                }
                break;
            case WM_NOTIFY:
                if ( ( ( LPNMHDR )lParam )->code == PSN_APPLY )
                {
                    Config &config = Config::GetConfig();
                    int iThreads = 0, iPlayThreads = 0;
                    if ( !ReadThreads( hWnd, IDC_PERF_THREADS, L"a thread count for loading and drawing", iThreads ) ) return TRUE;
                    if ( !ReadThreads( hWnd, IDC_PERF_PLAYTHREADS, L"a thread count for playback decoding", iPlayThreads ) ) return TRUE;
                    BOOL bOk = FALSE;
                    UINT uCache = GetDlgItemInt( hWnd, IDC_PERF_CACHEMB, &bOk, FALSE );
                    if ( !bOk || uCache < 16 || uCache > 65536 ) return Invalid( hWnd, IDC_PERF_CACHEMB, L"Please specify a block cache between 16 and 65536 MB" );
                    UINT uMinVel = GetDlgItemInt( hWnd, IDC_PERF_MINVEL, &bOk, FALSE );
                    if ( !bOk || uMinVel < 1 || uMinVel > 128 ) return Invalid( hWnd, IDC_PERF_MINVEL, L"Please specify a velocity between 1 and 128 to skip notes below" );
                    UINT uSends = GetDlgItemInt( hWnd, IDC_PERF_MAXSENDS, &bOk, FALSE );
                    if ( !bOk || uSends < 1000 || uSends > 1000000000 )
                        return Invalid( hWnd, IDC_PERF_MAXSENDS, L"Please specify a sending limit between 1,000 and 1,000,000,000 messages per second" );
                    PerformanceSettings cPerf = config.GetPerformanceSettings();
                    cPerf.iWorkerThreads = iThreads;
                    cPerf.bLodCache = Checked( hWnd, IDC_PERF_LOD );
                    cPerf.bGpuInstancing = Checked( hWnd, IDC_PERF_INSTANCING );
                    cPerf.bCompactVisual = Checked( hWnd, IDC_PERF_COMPACT );
                    cPerf.iBlockCacheMB = (int)uCache;
                    cPerf.bDedup = Checked( hWnd, IDC_PERF_DEDUP );
                    cPerf.bDedupAssume = Checked( hWnd, IDC_PERF_DEDUPASSUME );
                    cPerf.bVelocitySkip = Checked( hWnd, IDC_PERF_SKIPPING );
                    cPerf.bVelocityFloor = Checked( hWnd, IDC_PERF_VELFLOOR );
                    cPerf.iMinVelocity = (int)uMinVel;
                    cPerf.bCollapseStacks = Checked( hWnd, IDC_PERF_COLLAPSE );
                    cPerf.bSendLimit = Checked( hWnd, IDC_PERF_SENDLIMIT );
                    cPerf.iMaxSendsPerSec = (int)uSends;
                    cPerf.iPlaybackThreads = iPlayThreads;
                    config.SetPerformanceSettings( cPerf );
                    ControlsSettings c = config.GetControlsSettings();
                    c.bStartPaused = Checked( hWnd, IDC_STARTPAUSED );
                    config.SetControlsSettings( c );
                    return Applied( hWnd );
                }
                break;
        }
        return FALSE;
    }

    //-------------------------------------------------------------------------
    // Each page's settings kept outside its controls, as text (PageState)
    //-------------------------------------------------------------------------

    std::wstring KeysExtra()
    {
        std::wstring s = std::to_wstring( g_uClean ) + L";";
        for ( unsigned c : g_aPalette ) s += std::to_wstring( c ) + L",";
        for ( const VisualSettings::Palette &p : g_vPalettes )
        {
            s += L"|" + p.sName + L":";
            for ( unsigned c : p.vColors ) s += std::to_wstring( c ) + L",";
        }
        return s;
    }
    std::wstring StatsExtra()
    {
        VisualSettings v = Config::GetConfig().GetVisualSettings();
        v.uStats = g_Stats.uStats;
        std::copy( g_Stats.aOrder, g_Stats.aOrder + VisualSettings::StatCount, v.aStatOrder );
        v.graph = g_Graph;
        IniFile ini;
        v.Save( ini );
        return Widen( ini.Text() );
    }
    //-------------------------------------------------------------------------
    // Video rendering (ExportSettings; the controls are the Render Video dialog's: app/VideoExport.cpp)
    //-------------------------------------------------------------------------

    INT_PTR CALLBACK VideoProc( HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam )
    {
        switch ( msg )
        {
            case WM_INITDIALOG:
                VideoPage::Init( hWnd );
                return TRUE;
            case WM_COMMAND:
                if ( LOWORD( wParam ) == IDC_VID_START )
                {
                    // (the settings are saved as the render starts)
                    if ( HIWORD( wParam ) == BN_CLICKED )
                    {
                        if ( VideoPage::Start( hWnd ) ) Baseline( hWnd );
                        else Changed( hWnd );
                    }
                    return TRUE;
                }
                if ( LOWORD( wParam ) == IDC_RESTOREDEFAULTS )
                {
                    ExportSettings d;
                    d.LoadDefaultValues();
                    VideoPage::Show( hWnd, d );
                    Changed( hWnd );
                    return TRUE;
                }
                if ( VideoPage::Command( hWnd, wParam ) || UserChange( wParam, lParam ) ) Changed( hWnd );
                break;
            case WM_NOTIFY:
                if ( ( ( LPNMHDR )lParam )->code == PSN_APPLY )
                {
                    // (only when changed: the Render Video dialog keeps the same settings)
                    if ( PageDiffers( hWnd ) ) VideoPage::Keep( hWnd );
                    return Applied( hWnd );
                }
                break;
        }
        return FALSE;
    }

    //-------------------------------------------------------------------------
    // Fitting the screen: with a large scaling or a small screen the sheet can be taller (or wider)
    // than the work area, its OK and Apply out of reach. Each page is made from a copy of its
    // template, cut to what fits around the sheet's frame, tabs and buttons; a page cut short scrolls.
    //-------------------------------------------------------------------------

    DLGPROC g_aPageProcs[MaxPages];
    SIZE g_aPageFull[MaxPages];             // the templates' sizes, in dialog units
    DWORD g_aPageBars[MaxPages];            // the scroll bars of a page cut short (the sheet drops them from its template)

    // The largest page that fits the work area of the owner's monitor, in dialog units
    SIZE PageFit( HWND hWndOwner )
    {
        MONITORINFO mi = { sizeof( mi ) };
        GetMonitorInfoW( MonitorFromWindow( hWndOwner, MONITOR_DEFAULTTONEAREST ), &mi );
        int iWorkW = mi.rcWork.right - mi.rcWork.left, iWorkH = mi.rcWork.bottom - mi.rcWork.top;
        // (PFAVIZ_PREFSAREA=WxH: a smaller work area, for testing)
        if ( const wchar_t *s = _wgetenv( L"PFAVIZ_PREFSAREA" ) ) swscanf( s, L"%dx%d", &iWorkW, &iWorkH );
        // The pages' font gives the dialog units: 4 across its average character, 8 down its height
        HDC hdc = GetDC( nullptr );
        HFONT hFont = CreateFontW( -MulDiv( 8, GetDeviceCaps( hdc, LOGPIXELSY ), 72 ), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, 0, 0, L"MS Shell Dlg 2" );
        HGDIOBJ hOld = SelectObject( hdc, hFont );
        TEXTMETRICW tm = {};
        GetTextMetricsW( hdc, &tm );
        SIZE sz = {};
        GetTextExtentPoint32W( hdc, L"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz", 52, &sz );
        SelectObject( hdc, hOld );
        DeleteObject( hFont );
        ReleaseDC( nullptr, hdc );
        int iUnitX = std::max( 1, (int)( ( sz.cx / 26 + 1 ) / 2 ) ), iUnitY = std::max( 1, (int)tm.tmHeight );
        // Around a page: the frame, and the caption, the tabs and the buttons (about 50 units)
        int iFrame = 2 * ( GetSystemMetrics( SM_CXFRAME ) + GetSystemMetrics( SM_CXPADDEDBORDER ) );
        SIZE fit;
        fit.cx = std::max( 160, MulDiv( iWorkW - iFrame, 4, iUnitX ) - 16 );
        fit.cy = std::max( 80, MulDiv( iWorkH - iFrame - GetSystemMetrics( SM_CYCAPTION ), 8, iUnitY ) - 50 );
        return fit;
    }

    // A page cut short: scrolled by its scroll bars, the wheel, and to a field that takes the focus
    void ScrollPage( HWND hWnd, int iBar, int iPos )
    {
        SCROLLINFO si = { sizeof( si ), SIF_ALL };
        if ( !GetScrollInfo( hWnd, iBar, &si ) ) return;
        iPos = std::max( si.nMin, std::min( iPos, si.nMax - (int)si.nPage + 1 ) );
        if ( iPos == si.nPos ) return;
        int d = si.nPos - iPos;
        si.fMask = SIF_POS;
        si.nPos = iPos;
        SetScrollInfo( hWnd, iBar, &si, TRUE );
        ScrollWindowEx( hWnd, iBar == SB_HORZ ? d : 0, iBar == SB_VERT ? d : 0, nullptr, nullptr, nullptr, nullptr, SW_SCROLLCHILDREN | SW_INVALIDATE | SW_ERASE );
    }
    void PageScrollRanges( HWND hWnd, int iPage )
    {
        RECT rcFull = { 0, 0, g_aPageFull[iPage].cx, g_aPageFull[iPage].cy }, rc;
        MapDialogRect( hWnd, &rcFull );
        GetClientRect( hWnd, &rc );
        LONG lStyle = GetWindowLongW( hWnd, GWL_STYLE );
        for ( int iBar : { SB_HORZ, SB_VERT } )
        {
            if ( !( lStyle & ( iBar == SB_HORZ ? WS_HSCROLL : WS_VSCROLL ) ) ) continue;
            SCROLLINFO si = { sizeof( si ), SIF_RANGE | SIF_PAGE | SIF_DISABLENOSCROLL };
            si.nMax = ( iBar == SB_HORZ ? rcFull.right : rcFull.bottom ) - 1;
            si.nPage = (UINT)( iBar == SB_HORZ ? rc.right : rc.bottom );
            SetScrollInfo( hWnd, iBar, &si, TRUE );
            ScrollPage( hWnd, iBar, GetScrollPos( hWnd, iBar ) );     // (within the new range)
        }
    }
    bool PageScroll( HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam, int iPage )
    {
        LONG lStyle = GetWindowLongW( hWnd, GWL_STYLE );
        if ( !( lStyle & ( WS_VSCROLL | WS_HSCROLL ) ) ) return false;
        switch ( msg )
        {
            case WM_VSCROLL: case WM_HSCROLL:
            {
                if ( lParam ) return false;     // an up-down or slider control's
                int iBar = msg == WM_VSCROLL ? SB_VERT : SB_HORZ;
                SCROLLINFO si = { sizeof( si ), SIF_ALL };
                GetScrollInfo( hWnd, iBar, &si );
                int iLine = 16, iPos = si.nPos;
                switch ( LOWORD( wParam ) )
                {
                    case SB_LINEUP: iPos -= iLine; break;
                    case SB_LINEDOWN: iPos += iLine; break;
                    case SB_PAGEUP: iPos -= (int)si.nPage; break;
                    case SB_PAGEDOWN: iPos += (int)si.nPage; break;
                    case SB_THUMBTRACK: case SB_THUMBPOSITION: iPos = si.nTrackPos; break;
                    case SB_TOP: iPos = si.nMin; break;
                    case SB_BOTTOM: iPos = si.nMax; break;
                }
                ScrollPage( hWnd, iBar, iPos );
                return true;
            }
            case WM_MOUSEWHEEL:
            {
                int iBar = ( lStyle & WS_VSCROLL ) ? SB_VERT : SB_HORZ;
                ScrollPage( hWnd, iBar, GetScrollPos( hWnd, iBar ) - GET_WHEEL_DELTA_WPARAM( wParam ) * 48 / WHEEL_DELTA );
                return true;
            }
            case WM_SIZE:
                PageScrollRanges( hWnd, iPage );
                return false;
            case WM_COMMAND:
            {
                // A field taking the focus (tabbed to, or an error pointing at it) brought into view
                WORD w = HIWORD( wParam );
                if ( lParam && ( w == EN_SETFOCUS || w == CBN_SETFOCUS || w == LBN_SETFOCUS || w == BN_SETFOCUS ) )
                {
                    RECT rc, rcCtl;
                    GetClientRect( hWnd, &rc );
                    GetWindowRect( ( HWND )lParam, &rcCtl );
                    MapWindowPoints( nullptr, hWnd, ( LPPOINT )&rcCtl, 2 );
                    if ( lStyle & WS_VSCROLL )
                    {
                        int iPos = GetScrollPos( hWnd, SB_VERT );
                        if ( rcCtl.top < 0 ) ScrollPage( hWnd, SB_VERT, iPos + rcCtl.top - 8 );
                        else if ( rcCtl.bottom > rc.bottom ) ScrollPage( hWnd, SB_VERT, iPos + rcCtl.bottom - rc.bottom + 8 );
                    }
                    if ( lStyle & WS_HSCROLL )
                    {
                        int iPos = GetScrollPos( hWnd, SB_HORZ );
                        if ( rcCtl.left < 0 ) ScrollPage( hWnd, SB_HORZ, iPos + rcCtl.left - 8 );
                        else if ( rcCtl.right > rc.right ) ScrollPage( hWnd, SB_HORZ, iPos + rcCtl.right - rc.right + 8 );
                    }
                }
                return false;
            }
        }
        return false;
    }

    // Every page's procedure: its own, behind the scrolling
    INT_PTR CALLBACK PageProc( HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam )
    {
        if ( msg == WM_INITDIALOG ) SetPropW( hWnd, L"PFAviz.Page", ( HANDLE )( ( ( LPPROPSHEETPAGEW )lParam )->lParam + 1 ) );
        INT_PTR i = ( INT_PTR )GetPropW( hWnd, L"PFAviz.Page" ) - 1;
        if ( i < 0 || i >= MaxPages ) return FALSE;
        if ( msg == WM_NCDESTROY ) { RemovePropW( hWnd, L"PFAviz.Page" ); g_mPageBase.erase( hWnd ); }
        if ( PageScroll( hWnd, msg, wParam, lParam, (int)i ) ) return TRUE;
        // An up-down's arrows change its field's number (UserChange)
        if ( ( msg == WM_VSCROLL || msg == WM_HSCROLL ) && lParam && LOWORD( wParam ) == SB_THUMBPOSITION )
        {
            wchar_t sClass[32];
            if ( GetClassNameW( ( HWND )lParam, sClass, 32 ) && _wcsicmp( sClass, UPDOWN_CLASSW ) == 0 ) Changed( hWnd );
        }
        INT_PTR r = g_aPageProcs[i]( hWnd, msg, wParam, lParam );
        if ( msg == WM_INITDIALOG ) Baseline( hWnd );
        if ( msg == WM_NOTIFY && ( ( LPNMHDR )lParam )->code == PSN_APPLY && GetWindowLongPtrW( hWnd, DWLP_MSGRESULT ) == PSNRET_NOERROR )
            Baseline( hWnd );
        if ( msg == WM_INITDIALOG && g_aPageBars[i] )
        {
            SetWindowLongW( hWnd, GWL_STYLE, GetWindowLongW( hWnd, GWL_STYLE ) | (LONG)g_aPageBars[i] );
            SetWindowPos( hWnd, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED );
            PageScrollRanges( hWnd, (int)i );
        }
        return r;
    }
}

static HWND g_hWndPrefs = nullptr;

VOID DoPreferences( HWND hWndOwner )
{
    if ( g_hWndPrefs )
    {
        if ( IsIconic( g_hWndPrefs ) ) ShowWindow( g_hWndPrefs, SW_RESTORE );
        SetForegroundWindow( g_hWndPrefs );
        return;
    }
    // Each page sets only its own settings, so they apply in any order
    const int aDialogs[] = { IDD_PP_KEYS, IDD_PP_STATS, IDD_PP_AUDIO, IDD_PP_INTERFACE, IDD_PP_PERFORMANCE, IDD_PP_VIDEO,
                             IDD_PP_MISC };
    const DLGPROC aProcs[] = { KeysProc, StatsPageProc, AudioProc, InterfaceProc, PerformanceProc, VideoProc, MiscProc };
    const PageExtraFn aExtras[] = { KeysExtra, StatsExtra, nullptr, nullptr, nullptr, nullptr, nullptr };
    // ("&&": a tab's title takes & as a mnemonic)
    const wchar_t *const aTitles[] = { L"Notes && keys", L"Stats", L"Audio", L"Interface", L"Performance", L"Video rendering", L"Misc" };
    const int iPages = 7;
    static_assert( iPages <= MaxPages, "MaxPages" );
    PROPSHEETPAGEW psp[iPages] = {};
    // (kept while the window is open: a page is made from its template when its tab is first shown)
    static std::vector< uint8_t > vTemplates[iPages];
    const SIZE fit = PageFit( hWndOwner );
    for ( int i = 0; i < iPages; i++ )
    {
        psp[i].dwSize = sizeof( PROPSHEETPAGEW );
        psp[i].dwFlags = PSP_USETITLE;
        psp[i].hInstance = g_hInstance;
        psp[i].pszTemplate = MAKEINTRESOURCEW( aDialogs[i] );
        psp[i].pfnDlgProc = PageProc;
        psp[i].pszTitle = aTitles[i];
        psp[i].lParam = i;
        g_aPageProcs[i] = aProcs[i];
        g_aPageExtra[i] = aExtras[i];
        // The template's copy (DLGTEMPLATEEX: cx and cy at 22 and 24), cut to fit
        HRSRC hRes = FindResourceW( g_hInstance, MAKEINTRESOURCEW( aDialogs[i] ), RT_DIALOG );
        HGLOBAL hGlobal = hRes ? LoadResource( g_hInstance, hRes ) : nullptr;
        const uint8_t *p = hGlobal ? ( const uint8_t * )LockResource( hGlobal ) : nullptr;
        DWORD n = hRes ? SizeofResource( g_hInstance, hRes ) : 0;
        if ( !p || n < 26 || p[2] != 0xFF || p[3] != 0xFF ) continue;
        vTemplates[i].assign( p, p + n );
        uint8_t *t = vTemplates[i].data();
        int16_t cx, cy;
        memcpy( &cx, t + 22, 2 );
        memcpy( &cy, t + 24, 2 );
        g_aPageFull[i] = { cx, cy };
        g_aPageBars[i] = 0;
        if ( cx > fit.cx ) { cx = (int16_t)fit.cx; g_aPageBars[i] |= WS_HSCROLL; }
        if ( cy > fit.cy ) { cy = (int16_t)fit.cy; g_aPageBars[i] |= WS_VSCROLL; }
        memcpy( t + 22, &cx, 2 );
        memcpy( t + 24, &cy, 2 );
        psp[i].dwFlags |= PSP_DLGINDIRECT;
        psp[i].pResource = ( LPCDLGTEMPLATEW )t;
    }
    PROPSHEETHEADERW psh = {};
    psh.dwSize = sizeof( PROPSHEETHEADERW );
    psh.dwFlags = PSH_PROPSHEETPAGE | PSH_NOCONTEXTHELP | PSH_USECALLBACK | PSH_MODELESS;
    psh.pfnCallback = []( HWND hWnd, UINT msg, LPARAM ) -> int {
        if ( msg == PSCB_INITIALIZED ) OnScreen::Track( hWnd );
        return 0;
    };
    psh.hwndParent = hWndOwner;
    psh.hInstance = g_hInstance;
    psh.pszCaption = L"Preferences";
    psh.nPages = iPages;
    psh.ppsp = psp;
    g_hWndPrefs = ( HWND )PropertySheetW( &psh );
    if ( g_hWndPrefs == ( HWND )-1 ) g_hWndPrefs = nullptr;
}

BOOL PreferencesMessage( MSG *pMsg )
{
    if ( !g_hWndPrefs ) return FALSE;
    BOOL bHandled = PropSheet_IsDialogMessage( g_hWndPrefs, pMsg );
    // (OK, Cancel or the close button: the sheet has no page left, and is destroyed here)
    if ( !PropSheet_GetCurrentPageHwnd( g_hWndPrefs ) )
    {
        HWND hWndOwner = GetWindow( g_hWndPrefs, GW_OWNER );
        DestroyWindow( g_hWndPrefs );
        g_hWndPrefs = nullptr;
        if ( hWndOwner ) SetForegroundWindow( hWndOwner );
    }
    return bHandled;
}
