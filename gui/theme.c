/* From SystemInfo (MIT, same author), used in DiscMux. */
#ifndef WINVER
#define WINVER 0x0601
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif

#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <uxtheme.h>
#include <strsafe.h>

#include "theme.h"

/* ============================================================
 *  Palette
 * ============================================================ */

#define D_BG        RGB(0x2B, 0x2B, 0x2B)   /* window / dialog background   */
#define D_SURFACE   RGB(0x20, 0x20, 0x20)   /* list & tab body              */
#define D_FACE      RGB(0x33, 0x33, 0x33)   /* button face, unselected tab  */
#define D_HOT       RGB(0x45, 0x45, 0x45)
#define D_PRESSED   RGB(0x1C, 0x1C, 0x1C)
#define D_LINE      RGB(0x55, 0x55, 0x55)
#define D_TEXT      RGB(0xF0, 0xF0, 0xF0)
#define D_DIM       RGB(0x9A, 0x9A, 0x9A)
#define D_DISABLED  RGB(0x70, 0x70, 0x70)
#define D_ACCENT    RGB(0x6C, 0xA0, 0xE8)

#define L_BG        RGB(0xFF, 0xFF, 0xFF)
#define L_TEXT      RGB(0x00, 0x00, 0x00)
#define L_DIM       RGB(0x88, 0x88, 0x88)
#define L_ACCENT    RGB(0x2B, 0x57, 0x9A)

/* ============================================================
 *  Private uxtheme entry points (ordinals, Win10 1809+)
 * ============================================================ */

typedef enum {
    APPMODE_DEFAULT     = 0,
    APPMODE_ALLOWDARK   = 1,
    APPMODE_FORCEDARK   = 2,
    APPMODE_FORCELIGHT  = 3
} PreferredAppMode;

typedef PreferredAppMode (WINAPI *fnSetPreferredAppMode)(PreferredAppMode);
typedef BOOL (WINAPI *fnAllowDarkModeForApp)(BOOL);
typedef BOOL (WINAPI *fnAllowDarkModeForWindow)(HWND, BOOL);
typedef void (WINAPI *fnRefreshImmersiveColorPolicyState)(void);
typedef BOOL (WINAPI *fnRefreshTitleBarThemeColor)(HWND);
typedef void (WINAPI *fnFlushMenuThemes)(void);
typedef HRESULT (WINAPI *fnDwmSetWindowAttribute)(HWND, DWORD, LPCVOID, DWORD);
typedef LONG (WINAPI *fnRtlGetVersion)(RTL_OSVERSIONINFOW*);

static fnSetPreferredAppMode              p_SetPreferredAppMode;
static fnAllowDarkModeForApp              p_AllowDarkModeForApp;
static fnAllowDarkModeForWindow           p_AllowDarkModeForWindow;
static fnRefreshImmersiveColorPolicyState p_RefreshImmersiveColorPolicyState;
static fnRefreshTitleBarThemeColor        p_RefreshTitleBarThemeColor;
static fnFlushMenuThemes                  p_FlushMenuThemes;
static fnDwmSetWindowAttribute            p_DwmSetWindowAttribute;

static BOOL   g_supported = FALSE;
static BOOL   g_dark      = FALSE;
static BOOL   g_inited    = FALSE;
static HBRUSH g_brBg      = NULL;

/* Subclass ids */
#define SC_TAB     1
#define SC_LIST    2
#define SC_STATUS  3
#define SC_BUTTON  4

static LRESULT CALLBACK tab_proc(HWND, UINT, WPARAM, LPARAM, UINT_PTR, DWORD_PTR);
static LRESULT CALLBACK list_proc(HWND, UINT, WPARAM, LPARAM, UINT_PTR, DWORD_PTR);
static LRESULT CALLBACK status_proc(HWND, UINT, WPARAM, LPARAM, UINT_PTR, DWORD_PTR);
static LRESULT CALLBACK button_proc(HWND, UINT, WPARAM, LPARAM, UINT_PTR, DWORD_PTR);

/* ============================================================
 *  Init / mode
 * ============================================================ */

static DWORD os_build(void)
{
    HMODULE nt = GetModuleHandleW(L"ntdll.dll");
    fnRtlGetVersion get;
    RTL_OSVERSIONINFOW vi;
    if (!nt) return 0;
    get = (fnRtlGetVersion)(void*)GetProcAddress(nt, "RtlGetVersion");
    if (!get) return 0;
    ZeroMemory(&vi, sizeof(vi));
    vi.dwOSVersionInfoSize = sizeof(vi);
    if (get(&vi) != 0) return 0;
    if (vi.dwMajorVersion < 10) return 0;
    return vi.dwBuildNumber;
}

BOOL Theme_Init(void)
{
    HMODULE ux, dwm;
    DWORD build;

    if (g_inited) return g_supported;
    g_inited = TRUE;

    build = os_build();
    if (build < 17763)              /* dark mode arrived in 1809 */
        return FALSE;

    ux = LoadLibraryExW(L"uxtheme.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!ux) return FALSE;

    p_RefreshImmersiveColorPolicyState =
        (fnRefreshImmersiveColorPolicyState)(void*)GetProcAddress(ux, MAKEINTRESOURCEA(104));
    p_RefreshTitleBarThemeColor =
        (fnRefreshTitleBarThemeColor)(void*)GetProcAddress(ux, MAKEINTRESOURCEA(106));
    p_AllowDarkModeForWindow =
        (fnAllowDarkModeForWindow)(void*)GetProcAddress(ux, MAKEINTRESOURCEA(133));
    p_FlushMenuThemes =
        (fnFlushMenuThemes)(void*)GetProcAddress(ux, MAKEINTRESOURCEA(136));

    /* Ordinal 135 is AllowDarkModeForApp(BOOL) on 1809 and
       SetPreferredAppMode(PreferredAppMode) from 1903 on. */
    if (build < 18362)
        p_AllowDarkModeForApp = (fnAllowDarkModeForApp)(void*)GetProcAddress(ux, MAKEINTRESOURCEA(135));
    else
        p_SetPreferredAppMode = (fnSetPreferredAppMode)(void*)GetProcAddress(ux, MAKEINTRESOURCEA(135));

    dwm = LoadLibraryExW(L"dwmapi.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (dwm)
        p_DwmSetWindowAttribute =
            (fnDwmSetWindowAttribute)(void*)GetProcAddress(dwm, "DwmSetWindowAttribute");

    g_supported = (p_AllowDarkModeForWindow != NULL) &&
                  (p_SetPreferredAppMode != NULL || p_AllowDarkModeForApp != NULL);
    return g_supported;
}

BOOL Theme_Supported(void) { return g_supported; }
BOOL Theme_IsDark(void)    { return g_dark; }

BOOL Theme_SystemPrefersDark(void)
{
    HKEY k;
    DWORD val = 1, cb = sizeof(val), type = REG_DWORD;
    if (RegOpenKeyExW(HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
            0, KEY_QUERY_VALUE, &k) != ERROR_SUCCESS)
        return FALSE;
    if (RegQueryValueExW(k, L"AppsUseLightTheme", NULL, &type,
                         (LPBYTE)&val, &cb) != ERROR_SUCCESS)
        val = 1;
    RegCloseKey(k);
    return val == 0;
}

void Theme_SetDark(BOOL dark)
{
    if (!g_supported) dark = FALSE;
    g_dark = dark;

    if (g_supported) {
        if (p_SetPreferredAppMode)
            /* ForceLight rather than Default: Default follows Windows and
               would override the choice made inside this app. */
            p_SetPreferredAppMode(dark ? APPMODE_FORCEDARK : APPMODE_FORCELIGHT);
        else if (p_AllowDarkModeForApp)
            p_AllowDarkModeForApp(dark);
        if (p_RefreshImmersiveColorPolicyState)
            p_RefreshImmersiveColorPolicyState();
        if (p_FlushMenuThemes)      /* popup menus cache their theme */
            p_FlushMenuThemes();
    }

    if (g_brBg) { DeleteObject(g_brBg); g_brBg = NULL; }
    g_brBg = CreateSolidBrush(Theme_Bg());
}

COLORREF Theme_Bg(void)      { return g_dark ? D_BG     : L_BG;     }
COLORREF Theme_Text(void)    { return g_dark ? D_TEXT   : L_TEXT;   }
COLORREF Theme_DimText(void) { return g_dark ? D_DIM    : L_DIM;    }
COLORREF Theme_Accent(void)  { return g_dark ? D_ACCENT : L_ACCENT; }

HBRUSH Theme_BgBrush(void)
{
    if (!g_brBg) g_brBg = CreateSolidBrush(Theme_Bg());
    return g_brBg;
}

BOOL Theme_IsColorSchemeChange(UINT msg, LPARAM lp)
{
    if (msg != WM_SETTINGCHANGE || !lp) return FALSE;
    return lstrcmpiW((const wchar_t*)lp, L"ImmersiveColorSet") == 0;
}

/* ============================================================
 *  Window application
 * ============================================================ */

void Theme_ApplyToMainWindow(HWND hwnd)
{
    BOOL on = g_dark;

    if (g_supported) {
        if (p_AllowDarkModeForWindow) p_AllowDarkModeForWindow(hwnd, on);
        if (p_RefreshImmersiveColorPolicyState) p_RefreshImmersiveColorPolicyState();

        /* Win11 path. On Win10 this returns S_OK and does nothing. */
        if (p_DwmSetWindowAttribute) {
            BOOL v = on;
            if (FAILED(p_DwmSetWindowAttribute(hwnd, 20, &v, sizeof(v))))
                p_DwmSetWindowAttribute(hwnd, 19, &v, sizeof(v));
        }
        /* Win10 path: the caption only repaints on the next activation
           change, so fake one or it shows the previous mode. */
        if (p_RefreshTitleBarThemeColor) p_RefreshTitleBarThemeColor(hwnd);
        if (IsWindowVisible(hwnd)) {
            BOOL act = (GetActiveWindow() == hwnd);
            SendMessageW(hwnd, WM_NCACTIVATE, (WPARAM)!act, 0);
            SendMessageW(hwnd, WM_NCACTIVATE, (WPARAM)act, 0);
        }
    }
    InvalidateRect(hwnd, NULL, TRUE);
}

void Theme_ApplyToTab(HWND hwnd)
{
    if (!hwnd) return;
    if (g_supported && p_AllowDarkModeForWindow) p_AllowDarkModeForWindow(hwnd, g_dark);
    SetWindowTheme(hwnd, g_dark ? L"DarkMode_Explorer" : NULL, NULL);
    SetWindowSubclass(hwnd, tab_proc, SC_TAB, (DWORD_PTR)(INT_PTR)-1);
    InvalidateRect(hwnd, NULL, TRUE);
}

void Theme_ApplyToListView(HWND hwnd)
{
    HWND hdr;
    DWORD ex;
    LONG_PTR style;

    if (!hwnd) return;
    hdr = ListView_GetHeader(hwnd);

    if (g_supported && p_AllowDarkModeForWindow) {
        p_AllowDarkModeForWindow(hwnd, g_dark);
        if (hdr) p_AllowDarkModeForWindow(hdr, g_dark);
    }
    SetWindowTheme(hwnd, g_dark ? L"DarkMode_Explorer" : NULL, NULL);
    if (hdr) SetWindowTheme(hdr, g_dark ? L"DarkMode_ItemsView" : NULL, NULL);

    ListView_SetBkColor(hwnd,     g_dark ? D_SURFACE : L_BG);
    ListView_SetTextBkColor(hwnd, g_dark ? D_SURFACE : L_BG);
    ListView_SetTextColor(hwnd,   g_dark ? D_TEXT    : L_TEXT);

    /* Grid lines are painted in a fixed light colour, so drop them. */
    ex = ListView_GetExtendedListViewStyle(hwnd);
    if (g_dark) ex &= ~LVS_EX_GRIDLINES;
    else        ex |=  LVS_EX_GRIDLINES;
    ListView_SetExtendedListViewStyle(hwnd, ex);

    /* WS_BORDER draws a light 3D frame that no theme touches. */
    style = GetWindowLongPtrW(hwnd, GWL_STYLE);
    if (g_dark) style &= ~(LONG_PTR)WS_BORDER;
    else        style |=  (LONG_PTR)WS_BORDER;
    SetWindowLongPtrW(hwnd, GWL_STYLE, style);
    SetWindowPos(hwnd, NULL, 0, 0, 0, 0,
        SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);

    SetWindowSubclass(hwnd, list_proc, SC_LIST, 0);
    InvalidateRect(hwnd, NULL, TRUE);
}

void Theme_ApplyToStatusBar(HWND hwnd)
{
    if (!hwnd) return;
    if (g_supported && p_AllowDarkModeForWindow) p_AllowDarkModeForWindow(hwnd, g_dark);
    SetWindowTheme(hwnd, g_dark ? L"DarkMode_Explorer" : NULL, NULL);
    SetWindowSubclass(hwnd, status_proc, SC_STATUS, 0);
    InvalidateRect(hwnd, NULL, TRUE);
}

void Theme_ApplyToButton(HWND hwnd)
{
    if (!hwnd) return;
    if (g_supported && p_AllowDarkModeForWindow) p_AllowDarkModeForWindow(hwnd, g_dark);
    /* No theme suits a push button in dark mode (DarkMode_CFD renders it
       light), so button_proc paints it by hand. */
    SetWindowTheme(hwnd, NULL, NULL);
    SetWindowSubclass(hwnd, button_proc, SC_BUTTON, FALSE);
    InvalidateRect(hwnd, NULL, TRUE);
}

void Theme_ApplyToControl(HWND hwnd, const wchar_t *dark_theme)
{
    if (!hwnd) return;
    if (g_supported && p_AllowDarkModeForWindow) p_AllowDarkModeForWindow(hwnd, g_dark);
    SetWindowTheme(hwnd, g_dark ? dark_theme : NULL, NULL);
    SendMessageW(hwnd, WM_THEMECHANGED, 0, 0);
    InvalidateRect(hwnd, NULL, TRUE);
}

/* ============================================================
 *  Painting helpers
 * ============================================================ */

static void fill(HDC dc, const RECT *rc, COLORREF c)
{
    HBRUSH b = CreateSolidBrush(c);
    FillRect(dc, rc, b);
    DeleteObject(b);
}

static void frame(HDC dc, const RECT *rc, COLORREF c)
{
    HBRUSH b = CreateSolidBrush(c);
    FrameRect(dc, rc, b);
    DeleteObject(b);
}

/* ============================================================
 *  Tab control  (owner-painted: no dark theme exists for it)
 * ============================================================ */

static LRESULT CALLBACK tab_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp,
                                 UINT_PTR id, DWORD_PTR ref)
{
    int hot = (int)(INT_PTR)ref;

    switch (msg) {
    case WM_NCDESTROY:
        RemoveWindowSubclass(hwnd, tab_proc, id);
        break;

    case WM_ERASEBKGND:
        if (g_dark) return 1;
        break;

    case WM_MOUSEMOVE:
        if (g_dark) {
            TCHITTESTINFO ht;
            TRACKMOUSEEVENT tme;
            int idx;
            ht.pt.x = GET_X_LPARAM(lp);
            ht.pt.y = GET_Y_LPARAM(lp);
            ht.flags = 0;
            idx = (int)SendMessageW(hwnd, TCM_HITTEST, 0, (LPARAM)&ht);
            if (idx != hot) {
                SetWindowSubclass(hwnd, tab_proc, id, (DWORD_PTR)(INT_PTR)idx);
                InvalidateRect(hwnd, NULL, FALSE);
            }
            ZeroMemory(&tme, sizeof(tme));
            tme.cbSize = sizeof(tme);
            tme.dwFlags = TME_LEAVE;
            tme.hwndTrack = hwnd;
            TrackMouseEvent(&tme);
        }
        break;

    case WM_MOUSELEAVE:
        if (hot != -1) {
            SetWindowSubclass(hwnd, tab_proc, id, (DWORD_PTR)(INT_PTR)-1);
            InvalidateRect(hwnd, NULL, FALSE);
        }
        break;

    case WM_PAINT:
        if (g_dark) {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(hwnd, &ps);
            HDC mem = CreateCompatibleDC(dc);
            RECT rc, disp, body;
            HBITMAP bmp, oldBmp;
            HFONT f = (HFONT)SendMessageW(hwnd, WM_GETFONT, 0, 0);
            HFONT oldFont;
            int i, n, sel;

            GetClientRect(hwnd, &rc);
            bmp = CreateCompatibleBitmap(dc, rc.right, rc.bottom);
            oldBmp = (HBITMAP)SelectObject(mem, bmp);
            oldFont = (HFONT)SelectObject(mem, f);

            fill(mem, &rc, D_BG);

            /* The display area holds a sibling window (the list view) that
               sits below this one in the z-order, so painting over it would
               blank it until something else invalidates it. Only the edge
               around it is ours; body is excluded from the blit below. */
            body = rc;
            SendMessageW(hwnd, TCM_ADJUSTRECT, FALSE, (LPARAM)&body);
            disp = body;
            InflateRect(&disp, 2, 2);
            if (disp.left   < rc.left)   disp.left   = rc.left;
            if (disp.top    < rc.top)    disp.top    = rc.top;
            if (disp.right  > rc.right)  disp.right  = rc.right;
            if (disp.bottom > rc.bottom) disp.bottom = rc.bottom;
            fill(mem, &disp, D_SURFACE);
            frame(mem, &disp, D_LINE);

            n   = (int)SendMessageW(hwnd, TCM_GETITEMCOUNT, 0, 0);
            sel = (int)SendMessageW(hwnd, TCM_GETCURSEL, 0, 0);
            SetBkMode(mem, TRANSPARENT);

            for (i = 0; i < n; i++) {
                RECT ir, tr;
                TCITEMW ti;
                wchar_t txt[128];
                BOOL isSel = (i == sel);

                if (!SendMessageW(hwnd, TCM_GETITEMRECT, i, (LPARAM)&ir))
                    continue;

                fill(mem, &ir, isSel ? D_SURFACE : (i == hot ? D_HOT : D_FACE));
                frame(mem, &ir, D_LINE);
                if (isSel) {
                    RECT ac = ir;
                    ac.bottom = ac.top + 2;
                    fill(mem, &ac, D_ACCENT);
                }

                txt[0] = 0;
                ZeroMemory(&ti, sizeof(ti));
                ti.mask = TCIF_TEXT;
                ti.pszText = txt;
                ti.cchTextMax = ARRAYSIZE(txt);
                SendMessageW(hwnd, TCM_GETITEMW, i, (LPARAM)&ti);

                tr = ir;
                tr.left += 6;
                tr.right -= 6;
                SetTextColor(mem, isSel ? D_TEXT : D_DIM);
                /* HIDEPREFIX, not NOPREFIX: the labels escape their ampersands
                   ("Grafik && Anzeige") the way the tab control expects. */
                DrawTextW(mem, txt, -1, &tr,
                          DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_HIDEPREFIX);
            }

            ExcludeClipRect(dc, body.left, body.top, body.right, body.bottom);
            BitBlt(dc, 0, 0, rc.right, rc.bottom, mem, 0, 0, SRCCOPY);
            SelectObject(mem, oldFont);
            SelectObject(mem, oldBmp);
            DeleteObject(bmp);
            DeleteDC(mem);
            EndPaint(hwnd, &ps);
            return 0;
        }
        break;
    }
    return DefSubclassProc(hwnd, msg, wp, lp);
}

/* ============================================================
 *  List view  (only the header needs hand painting)
 * ============================================================ */

static LRESULT list_header_customdraw(HWND list, NMCUSTOMDRAW *cd)
{
    HWND hdr = ListView_GetHeader(list);

    switch (cd->dwDrawStage) {
    case CDDS_PREPAINT:
        return CDRF_NOTIFYITEMDRAW;

    case CDDS_ITEMPREPAINT: {
        HDITEMW hi;
        wchar_t txt[128];
        RECT rc = cd->rc, tr, s;
        HFONT f = (HFONT)SendMessageW(hdr, WM_GETFONT, 0, 0);
        HFONT old = f ? (HFONT)SelectObject(cd->hdc, f) : NULL;
        BOOL pressed = (cd->uItemState & CDIS_SELECTED) != 0;

        fill(cd->hdc, &rc, pressed ? D_FACE : D_SURFACE);

        s = rc; s.left = s.right - 1;   fill(cd->hdc, &s, D_LINE);
        s = rc; s.top  = s.bottom - 1;  fill(cd->hdc, &s, D_LINE);

        txt[0] = 0;
        ZeroMemory(&hi, sizeof(hi));
        hi.mask = HDI_TEXT;
        hi.pszText = txt;
        hi.cchTextMax = ARRAYSIZE(txt);
        SendMessageW(hdr, HDM_GETITEMW, (WPARAM)cd->dwItemSpec, (LPARAM)&hi);

        tr = rc;
        tr.left += 8;
        tr.right -= 8;
        SetBkMode(cd->hdc, TRANSPARENT);
        SetTextColor(cd->hdc, D_TEXT);
        DrawTextW(cd->hdc, txt, -1, &tr,
                  DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);

        if (old) SelectObject(cd->hdc, old);
        return CDRF_SKIPDEFAULT;
    }
    }
    return CDRF_DODEFAULT;
}

static LRESULT CALLBACK list_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp,
                                  UINT_PTR id, DWORD_PTR ref)
{
    (void)ref;
    switch (msg) {
    case WM_NCDESTROY:
        RemoveWindowSubclass(hwnd, list_proc, id);
        break;

    case WM_NOTIFY: {
        NMHDR *nm = (NMHDR*)lp;
        /* The header is a child of the list view, so its notifications stop
           here instead of reaching the main window. */
        if (g_dark && nm && nm->code == NM_CUSTOMDRAW &&
            nm->hwndFrom == ListView_GetHeader(hwnd))
            return list_header_customdraw(hwnd, (NMCUSTOMDRAW*)lp);
        break;
    }
    }
    return DefSubclassProc(hwnd, msg, wp, lp);
}

/* ============================================================
 *  Status bar  (frames itself with light 3D edges otherwise)
 * ============================================================ */

/* The classic size grip: a 3-2-1 triangle of dots wedged into the bottom
   right corner, each dot a highlight square over a shadow square. Same shape
   as the themed one, drawn in colours that suit a dark bar. Returns the width
   it occupies so the text can keep clear of it. */
static int draw_size_grip(HDC dc, const RECT *rc)
{
    int dpi  = GetDeviceCaps(dc, LOGPIXELSX);
    int step = MulDiv(4, dpi, 96);
    int dot  = MulDiv(2, dpi, 96);
    int pad  = MulDiv(1, dpi, 96);   /* lines the triangle up with the themed grip */
    int row, col;

    if (step < 3) step = 3;
    if (dot  < 2) dot  = 2;
    if (pad  < 1) pad  = 1;

    for (row = 0; row < 3; row++) {
        for (col = 0; col + row < 3; col++) {
            RECT d, sh;
            int x = rc->right  - pad - (col + 1) * step;
            int y = rc->bottom - pad - (row + 1) * step;
            if (x < rc->left || y < rc->top) continue;
            SetRect(&d, x, y, x + dot, y + dot);
            sh = d;
            OffsetRect(&sh, 1, 1);
            fill(dc, &sh, D_PRESSED);
            fill(dc, &d, D_DIM);
        }
    }
    return pad + 3 * step;
}

static LRESULT CALLBACK status_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp,
                                    UINT_PTR id, DWORD_PTR ref)
{
    (void)ref;
    switch (msg) {
    case WM_NCDESTROY:
        RemoveWindowSubclass(hwnd, status_proc, id);
        break;

    case WM_ERASEBKGND:
        if (g_dark) return 1;
        break;

    case WM_PAINT:
        if (g_dark) {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(hwnd, &ps);
            RECT rc, tr, top;
            wchar_t txt[512];
            HFONT f = (HFONT)SendMessageW(hwnd, WM_GETFONT, 0, 0);
            HFONT old = f ? (HFONT)SelectObject(dc, f) : NULL;
            HWND parent = GetParent(hwnd);
            int gripW = 0;

            GetClientRect(hwnd, &rc);
            fill(dc, &rc, D_BG);
            top = rc;
            top.bottom = top.top + 1;
            fill(dc, &top, D_LINE);

            /* Like the themed bar, no grip while the window is maximized. */
            if ((GetWindowLongPtrW(hwnd, GWL_STYLE) & SBARS_SIZEGRIP) &&
                !(parent && IsZoomed(parent)))
                gripW = draw_size_grip(dc, &rc);

            txt[0] = 0;
            SendMessageW(hwnd, SB_GETTEXTW, 0, (LPARAM)txt);
            tr = rc;
            tr.left += 4;
            tr.right -= gripW + 4;
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, D_TEXT);
            DrawTextW(dc, txt, -1, &tr,
                      DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);

            if (old) SelectObject(dc, old);
            EndPaint(hwnd, &ps);
            return 0;
        }
        break;
    }
    return DefSubclassProc(hwnd, msg, wp, lp);
}

/* ============================================================
 *  Push buttons
 * ============================================================ */

static LRESULT CALLBACK button_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp,
                                    UINT_PTR id, DWORD_PTR ref)
{
    BOOL hot = (BOOL)ref;

    switch (msg) {
    case WM_NCDESTROY:
        RemoveWindowSubclass(hwnd, button_proc, id);
        break;

    case WM_ERASEBKGND:
        if (g_dark) return 1;
        break;

    /* comctl32 renders these state changes straight into its own DC rather
       than invalidating, so WM_PAINT below never runs and the light themed
       button is left on screen. Force a real repaint afterwards. */
    case WM_ENABLE:
    case WM_SETFOCUS:
    case WM_KILLFOCUS:
    case WM_SETTEXT:
    case BM_SETSTATE:
    case BM_SETCHECK:
        if (g_dark) {
            LRESULT r = DefSubclassProc(hwnd, msg, wp, lp);
            InvalidateRect(hwnd, NULL, FALSE);
            return r;
        }
        break;

    case WM_MOUSEMOVE:
        if (g_dark && !hot) {
            TRACKMOUSEEVENT tme;
            ZeroMemory(&tme, sizeof(tme));
            tme.cbSize = sizeof(tme);
            tme.dwFlags = TME_LEAVE;
            tme.hwndTrack = hwnd;
            TrackMouseEvent(&tme);
            SetWindowSubclass(hwnd, button_proc, id, TRUE);
            InvalidateRect(hwnd, NULL, FALSE);
        }
        break;

    case WM_MOUSELEAVE:
        if (hot) {
            SetWindowSubclass(hwnd, button_proc, id, FALSE);
            InvalidateRect(hwnd, NULL, FALSE);
        }
        break;

    case WM_PAINT:
        if (g_dark) {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(hwnd, &ps);
            RECT rc, tr;
            wchar_t txt[128];
            HFONT f = (HFONT)SendMessageW(hwnd, WM_GETFONT, 0, 0);
            HFONT old = f ? (HFONT)SelectObject(dc, f) : NULL;
            BOOL enabled = IsWindowEnabled(hwnd);
            LRESULT st = SendMessageW(hwnd, BM_GETSTATE, 0, 0);
            BOOL pressed = (st & BST_PUSHED) != 0;
            COLORREF face;

            GetClientRect(hwnd, &rc);
            if (!enabled)     face = D_BG;
            else if (pressed) face = D_PRESSED;
            else if (hot)     face = D_HOT;
            else              face = D_FACE;

            fill(dc, &rc, face);
            frame(dc, &rc, enabled ? (hot ? D_ACCENT : D_LINE) : D_LINE);

            txt[0] = 0;
            GetWindowTextW(hwnd, txt, ARRAYSIZE(txt));
            tr = rc;
            tr.left += 4;
            tr.right -= 4;
            if (pressed) OffsetRect(&tr, 1, 1);
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, enabled ? D_TEXT : D_DISABLED);
            DrawTextW(dc, txt, -1, &tr,
                      DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_HIDEPREFIX);

            if (enabled && GetFocus() == hwnd) {
                RECT fr = rc;
                InflateRect(&fr, -3, -3);
                SetTextColor(dc, D_TEXT);
                SetBkColor(dc, face);
                DrawFocusRect(dc, &fr);
            }

            if (old) SelectObject(dc, old);
            EndPaint(hwnd, &ps);
            return 0;
        }
        break;
    }
    return DefSubclassProc(hwnd, msg, wp, lp);
}
