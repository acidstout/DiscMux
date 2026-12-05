/* DiscMux GUI - pick a disc, titles and tracks, save as MKV.
   Scan and save run on a worker thread; the core reports through the
   dm_log / progress hooks, which post messages to the window.
   SPDX-License-Identifier: GPL-3.0-or-later */
#define WIN32_LEAN_AND_MEAN
#define _WIN32_WINNT 0x0A00
#define WINVER 0x0A00
#define COBJMACROS

#include "discmux.h"
#include "theme.h"

#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <commdlg.h>
#include <dbt.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <uxtheme.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include <libavutil/log.h>

/* German or English text, chosen once from the Windows UI language */
#define W(de, en) (dm_lang_en ? L##en : L##de)
#define WIDEN2(x) L##x
#define WIDEN(x) WIDEN2(x)

enum {
    ID_SRC = 100, ID_FOLDER, ID_ISO, ID_MIN, ID_SCAN, ID_INFO,
    ID_TITLES, ID_TRKLBL, ID_TRACKS, ID_OUTLBL, ID_OUT, ID_OUTBROWSE,
    ID_SAVE, ID_CANCEL, ID_PROG, ID_PROGLBL, ID_LOG, ID_SRCLBL, ID_MINLBL, ID_OPTS, ID_ABOUT, ID_SKIP,
    /* options menu */
    IDM_LANG_AUTO = 300, IDM_LANG_DE, IDM_LANG_EN,
    IDM_THEME_SYS = 310, IDM_THEME_LIGHT, IDM_THEME_DARK
};

/* about box (res/gui.rc) */
#define IDD_ABOUT 100

enum {
    WM_APP_LOG = WM_APP + 1,   /* lParam: malloc'd UTF-8 text */
    WM_APP_PROGRESS,
    WM_APP_SCANDONE,           /* wParam: rc, lParam: dm_disc * */
    WM_APP_JOB,                /* wParam: job index */
    WM_APP_SAVEDONE            /* wParam: titles saved */
};

static HINSTANCE g_inst;
static HWND g_wnd, g_src, g_srclbl, g_folder, g_iso, g_minlbl, g_min, g_scan, g_info,
            g_titles, g_trklbl, g_tracks, g_outlbl, g_out, g_outbrowse, g_save, g_cancel,
            g_prog, g_proglbl, g_log, g_opts, g_about, g_skip;
static HFONT g_font;
static UINT g_dpi = 96;

/* user choices, kept in the registry: 0 = as Windows, 1 = German / light, 2 = English / dark */
static DWORD g_langpref, g_themepref;

/* disc shown in the lists */
static dm_disc       *g_disc;
static unsigned char **g_keep;     /* per title: track mask */
static int            g_cur = -1;  /* title whose tracks are shown */
static int            g_filling;   /* ignore list notifications while filling */

/* worker state */
enum { IDLE, SCANNING, SAVING };
static int    g_busy;
static HANDLE g_thread;
static int    g_close_after;

typedef struct {
    int            no;
    unsigned char *keep;
    int            n;
    wchar_t        out[MAX_PATH];
    char           out8[MAX_PATH * 3];
} job;
static job *g_jobs;
static int  g_njobs, g_curjob;

static CRITICAL_SECTION g_pcs;
static struct { uint64_t done, total; double mbs; int final; } g_pg;

/* custom sources (folders, ISOs) shown above the drives */
#define MAX_CUSTOM 8
static wchar_t g_custom[MAX_CUSTOM][MAX_PATH];
static int     g_ncustom;

static int S(int v) { return MulDiv(v, (int)g_dpi, 96); }

/* ---- strings -------------------------------------------------------------- */

static wchar_t *to_w(const char *s)
{
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    wchar_t *w = malloc((size_t)(n > 0 ? n : 1) * sizeof *w);
    if (!w) return NULL;
    if (n <= 0) { w[0] = 0; return w; }
    MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n);
    return w;
}

static void to_u8(const wchar_t *w, char *out, int sz)
{
    if (!WideCharToMultiByte(CP_UTF8, 0, w, -1, out, sz, NULL, NULL)) out[0] = 0;
}

/* decimal comma in German */
static void fmt_num(wchar_t *buf, size_t sz, const wchar_t *fmt, double v)
{
    swprintf(buf, sz, fmt, v);
    if (!dm_lang_en) for (wchar_t *p = buf; *p; p++) if (*p == L'.') *p = L',';
}

static void fmt_dur_w(wchar_t *buf, size_t sz, unsigned s)
{
    swprintf(buf, sz, L"%u:%02u:%02u", s / 3600, s / 60 % 60, s % 60);
}

/* ---- registry ------------------------------------------------------------- */

#define REG_KEY L"Software\\DiscMux"

static void reg_get_str(const wchar_t *name, wchar_t *buf, DWORD cch)
{
    DWORD cb = cch * sizeof(wchar_t);
    if (RegGetValueW(HKEY_CURRENT_USER, REG_KEY, name, RRF_RT_REG_SZ, NULL, buf, &cb) != ERROR_SUCCESS)
        buf[0] = 0;
}

static DWORD reg_get_dword(const wchar_t *name, DWORD def)
{
    DWORD v, cb = sizeof v;
    if (RegGetValueW(HKEY_CURRENT_USER, REG_KEY, name, RRF_RT_REG_DWORD, NULL, &v, &cb) != ERROR_SUCCESS)
        return def;
    return v;
}

static void reg_set_str(const wchar_t *name, const wchar_t *v)
{
    RegSetKeyValueW(HKEY_CURRENT_USER, REG_KEY, name, REG_SZ, v, (DWORD)((wcslen(v) + 1) * sizeof(wchar_t)));
}

static void reg_set_dword(const wchar_t *name, DWORD v)
{
    RegSetKeyValueW(HKEY_CURRENT_USER, REG_KEY, name, REG_DWORD, &v, sizeof v);
}

/* ---- window position --------------------------------------------------------
   Stored as screen coordinates of the restored ("normal") rectangle plus a
   maximized flag. The window is created directly at that rectangle so it gets
   the DPI of that monitor from the start (no WM_DPICHANGED rescaling). */

typedef struct { LONG l, t, r, b; DWORD max; } win_pos;

static void save_window_pos(HWND h)
{
    WINDOWPLACEMENT wpl = { .length = sizeof wpl };
    if (!GetWindowPlacement(h, &wpl)) return;
    RECT r = wpl.rcNormalPosition;            /* workspace coordinates */
    MONITORINFO mi = { .cbSize = sizeof mi };
    if (GetMonitorInfoW(MonitorFromRect(&r, MONITOR_DEFAULTTONEAREST), &mi))
        OffsetRect(&r, mi.rcWork.left - mi.rcMonitor.left, mi.rcWork.top - mi.rcMonitor.top);
    win_pos p = { r.left, r.top, r.right, r.bottom,
                  wpl.showCmd == SW_SHOWMAXIMIZED ||
                  (wpl.showCmd == SW_SHOWMINIMIZED && (wpl.flags & WPF_RESTORETOMAXIMIZED)) };
    RegSetKeyValueW(HKEY_CURRENT_USER, REG_KEY, L"Window", REG_BINARY, &p, sizeof p);
}

/* saved rectangle if it is still mostly on a monitor; else centered on the
   primary monitor's work area */
static void initial_window_rect(RECT *out, int *maximized)
{
    win_pos p;
    DWORD cb = sizeof p;
    *maximized = 0;
    if (RegGetValueW(HKEY_CURRENT_USER, REG_KEY, L"Window", RRF_RT_REG_BINARY, NULL, &p, &cb) == ERROR_SUCCESS &&
        cb == sizeof p && p.r - p.l >= 200 && p.b - p.t >= 150) {
        RECT r = { p.l, p.t, p.r, p.b };
        /* the title bar must be reachable on some monitor */
        RECT bar = { r.left + 40, r.top, r.right - 40, r.top + 30 };
        HMONITOR mon = MonitorFromRect(&bar, MONITOR_DEFAULTTONULL);
        MONITORINFO mi = { .cbSize = sizeof mi };
        RECT x;
        if (mon && GetMonitorInfoW(mon, &mi) && IntersectRect(&x, &bar, &mi.rcWork)) {
            *out = r;
            *maximized = p.max != 0;
            return;
        }
    }
    UINT dpi = GetDpiForSystem();
    int w = MulDiv(960, (int)dpi, 96), hgt = MulDiv(760, (int)dpi, 96);
    MONITORINFO mi = { .cbSize = sizeof mi };
    POINT origin = { 0, 0 };
    GetMonitorInfoW(MonitorFromPoint(origin, MONITOR_DEFAULTTOPRIMARY), &mi);
    RECT wa = mi.rcWork;
    if (w > wa.right - wa.left) w = wa.right - wa.left;
    if (hgt > wa.bottom - wa.top) hgt = wa.bottom - wa.top;
    out->left = wa.left + (wa.right - wa.left - w) / 2;
    out->top = wa.top + (wa.bottom - wa.top - hgt) / 2;
    out->right = out->left + w;
    out->bottom = out->top + hgt;
}

/* ---- log ------------------------------------------------------------------ */

static void log_append_w(const wchar_t *text)
{
    /* one line per message line; the CLI's "\n" decorations become line breaks */
    const wchar_t *p = text;
    while (*p) {
        const wchar_t *e = wcschr(p, L'\n');
        size_t n = e ? (size_t)(e - p) : wcslen(p);
        while (n && (p[n - 1] == L'\r' || p[n - 1] == L' ')) n--;
        if (n) {
            wchar_t line[1100];
            if (n > 1000) n = 1000;
            swprintf(line, 1100, L"%.*ls\r\n", (int)n, p);
            int len = GetWindowTextLengthW(g_log);
            SendMessageW(g_log, EM_SETSEL, (WPARAM)len, (LPARAM)len);
            SendMessageW(g_log, EM_REPLACESEL, FALSE, (LPARAM)line);
        }
        if (!e) break;
        p = e + 1;
    }
}

/* dm_log hook: any thread */
static void hook_log(const char *msg)
{
    char *copy = _strdup(msg);
    if (copy && !PostMessageW(g_wnd, WM_APP_LOG, 0, (LPARAM)copy)) free(copy);
}

static void hook_progress(uint64_t done, uint64_t total, double mbs, int final)
{
    EnterCriticalSection(&g_pcs);
    g_pg.done = done; g_pg.total = total; g_pg.mbs = mbs; g_pg.final = final;
    LeaveCriticalSection(&g_pcs);
    PostMessageW(g_wnd, WM_APP_PROGRESS, 0, 0);
}

/* ffmpeg errors (the core sets the level) */
static void av_cb(void *avcl, int level, const char *fmt, va_list vl)
{
    if (level > av_log_get_level()) return;
    static int prefix = 1;
    char line[1024];
    av_log_format_line(avcl, level, fmt, vl, line, sizeof line, &prefix);
    dm_log("%s", line);
}

/* ---- sources ------------------------------------------------------------- */

static void free_source_items(void)
{
    int n = (int)SendMessageW(g_src, CB_GETCOUNT, 0, 0);
    for (int i = 0; i < n; i++) free((void *)SendMessageW(g_src, CB_GETITEMDATA, (WPARAM)i, 0));
    SendMessageW(g_src, CB_RESETCONTENT, 0, 0);
}

static void add_source(const wchar_t *label, const wchar_t *path)
{
    int i = (int)SendMessageW(g_src, CB_ADDSTRING, 0, (LPARAM)label);
    if (i >= 0) SendMessageW(g_src, CB_SETITEMDATA, (WPARAM)i, (LPARAM)_wcsdup(path));
}

static const wchar_t *source_path(void)
{
    int i = (int)SendMessageW(g_src, CB_GETCURSEL, 0, 0);
    if (i < 0) return NULL;
    LRESULT d = SendMessageW(g_src, CB_GETITEMDATA, (WPARAM)i, 0);
    return d == CB_ERR ? NULL : (const wchar_t *)d;
}

/* Rebuilds the list (custom entries, then optical drives) and selects
   `select` or else keeps the current choice. */
static void refresh_sources(const wchar_t *select)
{
    wchar_t keep[MAX_PATH] = L"";
    const wchar_t *cur = source_path();
    if (select) wcsncpy(keep, select, MAX_PATH - 1);
    else if (cur) wcsncpy(keep, cur, MAX_PATH - 1);

    free_source_items();
    for (int i = 0; i < g_ncustom; i++) add_source(g_custom[i], g_custom[i]);

    DWORD drives = GetLogicalDrives();
    for (int d = 0; d < 26; d++) {
        if (!(drives & (1u << d))) continue;
        wchar_t root[4] = { (wchar_t)(L'A' + d), L':', L'\\', 0 };
        if (GetDriveTypeW(root) != DRIVE_CDROM) continue;
        wchar_t vol[MAX_PATH + 1] = L"", label[MAX_PATH + 32];
        if (GetVolumeInformationW(root, vol, MAX_PATH + 1, NULL, NULL, NULL, NULL, 0))
            swprintf(label, MAX_PATH + 32, L"%ls   %ls", root, vol[0] ? vol : W("(ohne Namen)", "(no name)"));
        else
            swprintf(label, MAX_PATH + 32, L"%ls   %ls", root, W("(leer)", "(empty)"));
        add_source(label, root);
    }

    int n = (int)SendMessageW(g_src, CB_GETCOUNT, 0, 0), sel = n ? 0 : -1;
    for (int i = 0; i < n; i++) {
        const wchar_t *p = (const wchar_t *)SendMessageW(g_src, CB_GETITEMDATA, (WPARAM)i, 0);
        if (keep[0] && p && !_wcsicmp(p, keep)) { sel = i; break; }
    }
    SendMessageW(g_src, CB_SETCURSEL, (WPARAM)sel, 0);
}

static void add_custom(const wchar_t *path)
{
    for (int i = 0; i < g_ncustom; i++)
        if (!_wcsicmp(g_custom[i], path)) { refresh_sources(path); return; }
    if (g_ncustom == MAX_CUSTOM) g_ncustom--;
    memmove(g_custom[1], g_custom[0], (size_t)g_ncustom * sizeof g_custom[0]);
    wcsncpy(g_custom[0], path, MAX_PATH - 1);
    g_custom[0][MAX_PATH - 1] = 0;
    g_ncustom++;
    refresh_sources(path);
}

static int pick_folder(const wchar_t *title, wchar_t *out)
{
    IFileOpenDialog *dlg;
    int ok = 0;
    if (FAILED(CoCreateInstance(&CLSID_FileOpenDialog, NULL, CLSCTX_INPROC_SERVER,
                                &IID_IFileOpenDialog, (void **)&dlg)))
        return 0;
    DWORD opt;
    IFileOpenDialog_GetOptions(dlg, &opt);
    IFileOpenDialog_SetOptions(dlg, opt | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    IFileOpenDialog_SetTitle(dlg, title);
    if (out[0]) {
        IShellItem *start;
        if (SUCCEEDED(SHCreateItemFromParsingName(out, NULL, &IID_IShellItem, (void **)&start))) {
            IFileOpenDialog_SetFolder(dlg, start);
            IShellItem_Release(start);
        }
    }
    if (SUCCEEDED(IFileOpenDialog_Show(dlg, g_wnd))) {
        IShellItem *it;
        if (SUCCEEDED(IFileOpenDialog_GetResult(dlg, &it))) {
            wchar_t *p;
            if (SUCCEEDED(IShellItem_GetDisplayName(it, SIGDN_FILESYSPATH, &p))) {
                wcsncpy(out, p, MAX_PATH - 1);
                out[MAX_PATH - 1] = 0;
                CoTaskMemFree(p);
                ok = 1;
            }
            IShellItem_Release(it);
        }
    }
    IFileOpenDialog_Release(dlg);
    return ok;
}

static int pick_iso(wchar_t *out)
{
    OPENFILENAMEW ofn = { 0 };
    wchar_t filter[128];
    /* "Disc images\0*.iso\0All files\0*.*\0\0" */
    int n = swprintf(filter, 128, L"%ls", W("Disc-Abbilder (*.iso)", "Disc images (*.iso)")) + 1;
    n += swprintf(filter + n, (size_t)(128 - n), L"*.iso") + 1;
    n += swprintf(filter + n, (size_t)(128 - n), L"%ls", W("Alle Dateien", "All files")) + 1;
    n += swprintf(filter + n, (size_t)(128 - n), L"*.*") + 1;
    filter[n] = 0;
    out[0] = 0;
    ofn.lStructSize = sizeof ofn;
    ofn.hwndOwner = g_wnd;
    ofn.lpstrFilter = filter;
    ofn.lpstrFile = out;
    ofn.nMaxFile = MAX_PATH;
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY;
    return GetOpenFileNameW(&ofn);
}

/* ---- lists ---------------------------------------------------------------- */

static void lv_add_column(HWND lv, int i, const wchar_t *text, int width, int right)
{
    LVCOLUMNW c = { 0 };
    c.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_FMT;
    c.fmt = right ? LVCFMT_RIGHT : LVCFMT_LEFT;
    c.cx = S(width);
    c.pszText = (wchar_t *)text;
    ListView_InsertColumn(lv, i, &c);
}

static const int title_cols[] = { 120, 75, 70, 75, 75, 130, 150 };
static const int track_cols[] = { 40, 90, 110, 70, 200 };

static void lv_set_widths(void)
{
    for (int i = 0; i < (int)(sizeof title_cols / sizeof *title_cols); i++)
        ListView_SetColumnWidth(g_titles, i, S(title_cols[i]));
    for (int i = 0; i < (int)(sizeof track_cols / sizeof *track_cols); i++)
        ListView_SetColumnWidth(g_tracks, i, S(track_cols[i]));
}

static void lv_set(HWND lv, int row, int col, const wchar_t *text)
{
    ListView_SetItemText(lv, row, col, (wchar_t *)text);
}

static const wchar_t *kind_name(dm_track_kind k)
{
    switch (k) {
    case TRK_VIDEO: return L"Video";
    case TRK_AUDIO: return W("Ton", "Audio");
    default:        return W("Untertitel", "Subtitle");
    }
}

static void show_tracks(int ti)
{
    g_filling = 1;
    ListView_DeleteAllItems(g_tracks);
    g_cur = ti;
    wchar_t lbl[96];
    if (!g_disc || ti < 0) {
        SetWindowTextW(g_trklbl, W("Spuren", "Tracks"));
        g_filling = 0;
        return;
    }
    const dm_title *t = &g_disc->titles[ti];
    swprintf(lbl, 96, W("Spuren von Titel %d", "Tracks of title %d"), t->no);
    SetWindowTextW(g_trklbl, lbl);

    for (int k = 0; k < t->ntrk; k++) {
        const dm_track *tr = &t->trk[k];
        wchar_t num[16], *w;
        swprintf(num, 16, L"%d", k + 1);
        LVITEMW it = { .mask = LVIF_TEXT, .iItem = k, .pszText = num };
        int row = ListView_InsertItem(g_tracks, &it);
        lv_set(g_tracks, row, 1, kind_name(tr->kind));
        if ((w = to_w(tr->codec))) { lv_set(g_tracks, row, 2, w); free(w); }
        if ((w = to_w(tr->lang[0] ? tr->lang : "-"))) { lv_set(g_tracks, row, 3, w); free(w); }
        if ((w = to_w(tr->detail))) { lv_set(g_tracks, row, 4, w); free(w); }
        ListView_SetCheckState(g_tracks, row, tr->kind == TRK_VIDEO || g_keep[ti][k]);
    }
    g_filling = 0;
}

static void clear_disc(void)
{
    g_filling = 1;
    ListView_DeleteAllItems(g_titles);
    ListView_DeleteAllItems(g_tracks);
    g_filling = 0;
    if (g_disc) {
        for (int i = 0; i < g_disc->ntitles; i++) free(g_keep[i]);
        free(g_keep);
        g_keep = NULL;
        dm_free(g_disc);
        free(g_disc);
        g_disc = NULL;
    }
    g_cur = -1;
    SetWindowTextW(g_info, L"");
    show_tracks(-1);
}

/* checks: check state per title (NULL: only the main title); sel: row to select (-1: main) */
static void fill_titles(const unsigned char *checks, int sel)
{
    g_filling = 1;
    for (int i = 0; i < g_disc->ntitles; i++) {
        const dm_title *t = &g_disc->titles[i];
        wchar_t b[96], *w;
        if (i == g_disc->main_title) swprintf(b, 96, W("%d (Haupttitel)", "%d (main title)"), t->no);
        else swprintf(b, 96, L"%d", t->no);
        LVITEMW it = { .mask = LVIF_TEXT, .iItem = i, .pszText = b };
        int row = ListView_InsertItem(g_titles, &it);

        if (t->playlist >= 0) swprintf(b, 96, L"%05d", t->playlist); else wcscpy(b, L"-");
        lv_set(g_titles, row, 1, b);
        fmt_dur_w(b, 96, t->seconds);
        lv_set(g_titles, row, 2, b);
        swprintf(b, 96, L"%u", t->chapters);
        lv_set(g_titles, row, 3, b);
        fmt_num(b, 96, L"%.2f GB", (double)t->bytes / 1e9);
        lv_set(g_titles, row, 4, b);
        if ((w = to_w(t->video))) { lv_set(g_titles, row, 5, w); free(w); }
        int na = 0, ns = 0;
        for (int k = 0; k < t->ntrk; k++) {
            if (t->trk[k].kind == TRK_AUDIO) na++;
            else if (t->trk[k].kind == TRK_SUB) ns++;
        }
        swprintf(b, 96, W("%d Ton, %d Untertitel", "%d audio, %d subtitles"), na, ns);
        if (t->angles > 1) {
            size_t l = wcslen(b);
            swprintf(b + l, 96 - l, W(", %u Winkel", ", %u angles"), t->angles);
        }
        lv_set(g_titles, row, 6, b);
        ListView_SetCheckState(g_titles, row, checks ? checks[i] : i == g_disc->main_title);
    }
    g_filling = 0;
    if (sel < 0) sel = g_disc->main_title >= 0 ? g_disc->main_title : 0;
    if (g_disc->ntitles) {
        ListView_SetItemState(g_titles, sel, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
        ListView_EnsureVisible(g_titles, sel, FALSE);
    }
}

/* ---- state ---------------------------------------------------------------- */

static void update_buttons(void)
{
    int idle = g_busy == IDLE;
    int any = 0;
    if (g_disc && !g_disc->locked)
        for (int i = 0; i < g_disc->ntitles; i++) if (ListView_GetCheckState(g_titles, i)) { any = 1; break; }
    EnableWindow(g_src, idle);
    EnableWindow(g_folder, idle);
    EnableWindow(g_iso, idle);
    EnableWindow(g_min, idle);
    EnableWindow(g_scan, idle);
    EnableWindow(g_out, idle);
    EnableWindow(g_outbrowse, idle);
    EnableWindow(g_skip, idle);
    EnableWindow(g_titles, g_busy != SCANNING);
    EnableWindow(g_tracks, idle);
    EnableWindow(g_save, idle && any);
    EnableWindow(g_cancel, g_busy == SAVING);
}

/* ---- scan ----------------------------------------------------------------- */

typedef struct { char path[MAX_PATH * 3]; int min; } scan_args;

static DWORD WINAPI scan_thread(void *p)
{
    scan_args *a = p;
    dm_disc *d = calloc(1, sizeof *d);
    int rc = d ? dm_scan(a->path, a->min, d) : 1;
    free(a);
    if (rc) { free(d); d = NULL; }
    PostMessageW(g_wnd, WM_APP_SCANDONE, (WPARAM)rc, (LPARAM)d);
    return 0;
}

static void start_scan(void)
{
    const wchar_t *src = source_path();
    if (!src || g_busy) return;
    wchar_t mins[16];
    GetWindowTextW(g_min, mins, 16);
    int min = _wtoi(mins);
    if (min < 0) min = 0;
    reg_set_dword(L"MinSeconds", (DWORD)min);

    clear_disc();
    scan_args *a = calloc(1, sizeof *a);
    if (!a) return;
    to_u8(src, a->path, (int)sizeof a->path);
    a->min = min;

    wchar_t msg[MAX_PATH + 64];
    swprintf(msg, MAX_PATH + 64, W("Lese %ls ...", "Reading %ls ..."), src);
    log_append_w(msg);
    SetWindowTextW(g_info, msg);

    g_busy = SCANNING;
    update_buttons();
    g_thread = CreateThread(NULL, 0, scan_thread, a, 0, NULL);
    if (!g_thread) { free(a); g_busy = IDLE; update_buttons(); }
}

/* the line under the source row; also returns the text */
static void set_info(wchar_t *info, size_t sz)
{
    const dm_disc *d = g_disc;
    wchar_t *name = to_w(d->name[0] ? d->name : "-");
    wchar_t *prot = to_w(d->protection);
    swprintf(info, sz, L"%ls  \x2022  %ls  \x2022  %ls  \x2022  %d %ls%ls",
             d->kind == SRC_BLURAY ? L"Blu-ray" : L"DVD", name ? name : L"", prot ? prot : L"",
             d->ntitles, dm_lang_en ? (d->ntitles == 1 ? L"title" : L"titles") : L"Titel",
             d->locked ? W("  \x2022  NICHT LESBAR (verschlüsselt)", "  \x2022  NOT READABLE (encrypted)") : L"");
    SetWindowTextW(g_info, info);
    free(name);
    free(prot);
}

static void scan_done(int rc, dm_disc *d)
{
    if (g_thread) { WaitForSingleObject(g_thread, INFINITE); CloseHandle(g_thread); g_thread = NULL; }
    g_busy = IDLE;
    if (g_close_after) {   /* closed while scanning */
        if (d) { dm_free(d); free(d); }
        DestroyWindow(g_wnd);
        return;
    }
    if (rc || !d) {
        SetWindowTextW(g_info, W("Keine lesbare Disc gefunden (Details im Protokoll).",
                                 "No readable disc found (see the log)."));
        update_buttons();
        return;
    }
    g_disc = d;
    g_keep = calloc(d->ntitles ? (size_t)d->ntitles : 1, sizeof *g_keep);
    for (int i = 0; g_keep && i < d->ntitles; i++) {
        int n = d->titles[i].ntrk;
        g_keep[i] = malloc(n ? (size_t)n : 1);
        if (g_keep[i]) memset(g_keep[i], 1, n ? (size_t)n : 1);
    }

    wchar_t info[400];
    set_info(info, 400);
    log_append_w(info);

    fill_titles(NULL, -1);
    if (!d->ntitles)
        log_append_w(W("Keine Titel ab der Mindestlänge.", "No titles at or above the minimum length."));
    update_buttons();
}

/* ---- save ----------------------------------------------------------------- */

static void sanitize(wchar_t *s)
{
    for (wchar_t *p = s; *p; p++)
        if (*p < 32 || wcschr(L"<>:\"/\\|?*", *p)) *p = L'_';
    size_t n = wcslen(s);
    while (n && (s[n - 1] == L' ' || s[n - 1] == L'.')) s[--n] = 0;
}

static int path_taken(const wchar_t *p, int njobs)
{
    if (GetFileAttributesW(p) != INVALID_FILE_ATTRIBUTES) return 1;
    for (int i = 0; i < njobs; i++) if (!_wcsicmp(g_jobs[i].out, p)) return 1;
    return 0;
}

static DWORD WINAPI save_thread(void *p)
{
    (void)p;
    int ok = 0;
    for (int i = 0; i < g_njobs && !dm_cancel; i++) {
        PostMessageW(g_wnd, WM_APP_JOB, (WPARAM)i, 0);
        dm_tracks t = { g_jobs[i].keep, g_jobs[i].n };
        if (dm_save(g_disc, g_jobs[i].no, &t, g_jobs[i].out8) == 0) ok++;
    }
    PostMessageW(g_wnd, WM_APP_SAVEDONE, (WPARAM)ok, 0);
    return 0;
}

static void free_jobs(void)
{
    for (int i = 0; i < g_njobs; i++) free(g_jobs[i].keep);
    free(g_jobs);
    g_jobs = NULL;
    g_njobs = 0;
}

static void start_save(void)
{
    if (g_busy || !g_disc) return;
    wchar_t dir[MAX_PATH];
    GetWindowTextW(g_out, dir, MAX_PATH);
    size_t dl = wcslen(dir);
    while (dl > 3 && (dir[dl - 1] == L'\\' || dir[dl - 1] == L'/')) dir[--dl] = 0;
    DWORD a = GetFileAttributesW(dir);
    if (!dl || a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_DIRECTORY)) {
        MessageBoxW(g_wnd, W("Der Zielordner existiert nicht.", "The output folder does not exist."),
                    L"DiscMux", MB_ICONWARNING);
        return;
    }
    reg_set_str(L"OutDir", dir);

    wchar_t base[128];
    wchar_t *nm = to_w(g_disc->name[0] ? g_disc->name : "Disc");
    wcsncpy(base, nm ? nm : L"Disc", 100);
    base[100] = 0;
    free(nm);
    sanitize(base);
    if (!base[0]) wcscpy(base, L"Disc");

    free_jobs();
    g_jobs = calloc((size_t)g_disc->ntitles, sizeof *g_jobs);
    if (!g_jobs) return;
    for (int i = 0; i < g_disc->ntitles; i++) {
        if (!ListView_GetCheckState(g_titles, i)) continue;
        const dm_title *t = &g_disc->titles[i];
        job *j = &g_jobs[g_njobs];
        j->no = t->no;
        j->n = t->ntrk;
        j->keep = malloc(t->ntrk ? (size_t)t->ntrk : 1);
        if (!j->keep) break;
        memcpy(j->keep, g_keep[i], t->ntrk ? (size_t)t->ntrk : 1);

        /* a name that does not fit is never shortened: a shortened name could
           hit an existing file, which the save would then overwrite */
        wchar_t stem[MAX_PATH];
        int ok = swprintf(stem, MAX_PATH - 12, L"%ls\\%ls_title%02d", dir, base, t->no) > 0 &&
                 swprintf(j->out, MAX_PATH, L"%ls.mkv", stem) > 0;
        for (int k = 2; ok && path_taken(j->out, g_njobs); k++)
            ok = k < 1000 && swprintf(j->out, MAX_PATH, L"%ls (%d).mkv", stem, k) > 0;
        if (!ok) {
            free(j->keep);
            j->keep = NULL;
            MessageBoxW(g_wnd, W("Der Zielordner-Pfad ist zu lang für den Dateinamen. Bitte einen kürzeren Ordner wählen.",
                                 "The output folder path is too long for the file name. Please choose a shorter folder."),
                        L"DiscMux", MB_ICONWARNING);
            free_jobs();
            return;
        }
        to_u8(j->out, j->out8, (int)sizeof j->out8);
        g_njobs++;
    }
    if (!g_njobs) return;

    dm_cancel = 0;
    dm_skip_errors = Button_GetCheck(g_skip) == BST_CHECKED;
    reg_set_dword(L"SkipErrors", (DWORD)dm_skip_errors);
    g_curjob = 0;
    g_busy = SAVING;
    SendMessageW(g_prog, PBM_SETPOS, 0, 0);
    update_buttons();
    g_thread = CreateThread(NULL, 0, save_thread, NULL, 0, NULL);
    if (!g_thread) { g_busy = IDLE; free_jobs(); update_buttons(); }
}

static void show_progress(void)
{
    uint64_t done, total;
    double mbs;
    EnterCriticalSection(&g_pcs);
    done = g_pg.done; total = g_pg.total; mbs = g_pg.mbs;
    LeaveCriticalSection(&g_pcs);
    if (total && done > total) total = done;
    double pct = total ? 100.0 * (double)done / (double)total : 0;
    SendMessageW(g_prog, PBM_SETPOS, (WPARAM)(pct * 10), 0);

    wchar_t a[32], b[32], c[32], eta[32] = L"-", txt[256];
    fmt_num(a, 32, L"%.1f", pct);
    fmt_num(b, 32, L"%.2f", (double)done / 1e9);
    fmt_num(c, 32, L"%.2f", (double)total / 1e9);
    if (mbs > 0.1 && total > done) fmt_dur_w(eta, 32, (unsigned)((double)(total - done) / 1048576.0 / mbs));
    wchar_t m[32];
    fmt_num(m, 32, L"%.1f", mbs);
    swprintf(txt, 256, W("Titel %d/%d  \x2022  %ls %%  \x2022  %ls / %ls GB  \x2022  %ls MB/s  \x2022  Rest %ls",
                         "Title %d/%d  \x2022  %ls %%  \x2022  %ls / %ls GB  \x2022  %ls MB/s  \x2022  %ls left"),
             g_curjob + 1, g_njobs, a, b, c, m, eta);
    SetWindowTextW(g_proglbl, txt);
}

static void save_done(int ok)
{
    if (g_thread) { WaitForSingleObject(g_thread, INFINITE); CloseHandle(g_thread); g_thread = NULL; }
    g_busy = IDLE;
    wchar_t msg[160];
    if (dm_cancel)
        swprintf(msg, 160, W("Abgebrochen – %d von %d Titeln gesichert.", "Cancelled – %d of %d titles saved."), ok, g_njobs);
    else
        swprintf(msg, 160, W("Fertig – %d von %d Titeln gesichert.", "Done – %d of %d titles saved."), ok, g_njobs);
    log_append_w(msg);
    SetWindowTextW(g_proglbl, msg);
    if (!dm_cancel && ok == g_njobs) SendMessageW(g_prog, PBM_SETPOS, 1000, 0);
    dm_cancel = 0;
    free_jobs();
    update_buttons();
    MessageBeep(ok == g_njobs ? MB_OK : MB_ICONWARNING);
    if (g_close_after) DestroyWindow(g_wnd);
}

/* ---- layout and theme ----------------------------------------------------- */

static void make_font(void)
{
    NONCLIENTMETRICSW ncm = { .cbSize = sizeof ncm };
    SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof ncm, &ncm, 0, g_dpi);
    HFONT f = CreateFontIndirectW(&ncm.lfMessageFont);
    HWND c = NULL;
    while ((c = FindWindowExW(g_wnd, c, NULL, NULL))) SendMessageW(c, WM_SETFONT, (WPARAM)f, TRUE);
    if (g_font) DeleteObject(g_font);
    g_font = f;
}

static void layout(void)
{
    RECT rc;
    GetClientRect(g_wnd, &rc);
    int Wd = rc.right, H = rc.bottom, m = S(10), gap = S(6), bh = S(26), lh = S(20);
    int r = Wd - m, y = m;
    HDWP dw = BeginDeferWindowPos(24);
#define MOVE(h, x, yy, w, hh) dw = DeferWindowPos(dw, h, NULL, x, yy, (w) > 0 ? (w) : 0, (hh) > 0 ? (hh) : 0, SWP_NOZORDER | SWP_NOACTIVATE)

    /* row 1: source */
    int xs = r - S(110);
    MOVE(g_scan, xs, y, S(110), bh);
    MOVE(g_min, xs - gap - S(50), y + 1, S(50), bh - 2);
    MOVE(g_minlbl, xs - gap - S(50) - S(118), y + S(4), S(115), lh);
    int xi = xs - gap - S(50) - S(118) - gap - S(70);
    MOVE(g_iso, xi, y, S(70), bh);
    MOVE(g_folder, xi - gap - S(80), y, S(80), bh);
    MOVE(g_srclbl, m, y + S(4), S(55), lh);
    MOVE(g_src, m + S(58), y + 1, xi - gap - S(80) - gap - (m + S(58)), S(300));
    y += bh + gap;
    int wa = S(90), wo = S(130);
    MOVE(g_about, r - wa, y, wa, bh);
    MOVE(g_opts, r - wa - gap - wo, y, wo, bh);
    MOVE(g_info, m, y + S(4), r - wa - gap - wo - gap - m, lh);
    y += bh + gap;

    int fixed = lh + gap /* tracks label */ + bh + gap /* output row */ + lh + gap /* skip option */
              + S(18) + gap /* bar */ + lh + gap;
    int flex = H - y - m - fixed - 2 * gap;
    if (flex < S(150)) flex = S(150);
    int ht = flex * 30 / 100, htr = flex * 34 / 100;   /* the log gets the rest */

    MOVE(g_titles, m, y, Wd - 2 * m, ht);
    y += ht + gap;
    MOVE(g_trklbl, m, y, Wd - 2 * m, lh);
    y += lh;
    MOVE(g_tracks, m, y, Wd - 2 * m, htr);
    y += htr + gap;

    /* output row */
    int xc = r - S(100);
    MOVE(g_cancel, xc, y, S(100), bh);
    MOVE(g_save, xc - gap - S(100), y, S(100), bh);
    int xb = xc - gap - S(100) - gap - S(80);
    MOVE(g_outbrowse, xb, y, S(80), bh);
    MOVE(g_outlbl, m, y + S(4), S(75), lh);
    MOVE(g_out, m + S(78), y + 1, xb - gap - (m + S(78)), bh - 2);
    y += bh + gap;
    MOVE(g_skip, m + S(78), y, S(420), lh);
    y += lh + gap;

    MOVE(g_prog, m, y, Wd - 2 * m, S(18));
    y += S(18) + S(3);
    MOVE(g_proglbl, m, y, Wd - 2 * m, lh);
    y += lh + gap;
    MOVE(g_log, m, y, Wd - 2 * m, H - m - y);
#undef MOVE
    EndDeferWindowPos(dw);
}

static void apply_theme(void)
{
    Theme_ApplyToMainWindow(g_wnd);
    Theme_ApplyToListView(g_titles);
    Theme_ApplyToListView(g_tracks);
    HWND btn[] = { g_folder, g_iso, g_scan, g_outbrowse, g_save, g_cancel, g_opts, g_about };
    for (size_t i = 0; i < sizeof btn / sizeof *btn; i++) Theme_ApplyToButton(btn[i]);
    Theme_ApplyToControl(g_src, L"DarkMode_CFD");
    Theme_ApplyToControl(g_min, L"DarkMode_CFD");
    Theme_ApplyToControl(g_out, L"DarkMode_CFD");
    Theme_ApplyToControl(g_log, L"DarkMode_Explorer");
    /* a themed check box ignores WM_CTLCOLORSTATIC text colours: classic in dark mode */
    SetWindowTheme(g_skip, Theme_IsDark() ? L"" : NULL, Theme_IsDark() ? L"" : NULL);
    /* the themed progress bar has no dark variant: classic bar in our colours */
    if (Theme_IsDark()) {
        SetWindowTheme(g_prog, L"", L"");
        SendMessageW(g_prog, PBM_SETBKCOLOR, 0, (LPARAM)RGB(0x20, 0x20, 0x20));
        SendMessageW(g_prog, PBM_SETBARCOLOR, 0, (LPARAM)Theme_Accent());
    } else {
        SetWindowTheme(g_prog, NULL, NULL);
        SendMessageW(g_prog, PBM_SETBKCOLOR, 0, (LPARAM)CLR_DEFAULT);
        SendMessageW(g_prog, PBM_SETBARCOLOR, 0, (LPARAM)CLR_DEFAULT);
    }
    RedrawWindow(g_wnd, NULL, NULL, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN | RDW_FRAME);
}

static HWND ctl(const wchar_t *cls, const wchar_t *text, DWORD style, DWORD ex, int id)
{
    return CreateWindowExW(ex, cls, text, WS_CHILD | WS_VISIBLE | style, 0, 0, 10, 10,
                           g_wnd, (HMENU)(INT_PTR)id, g_inst, NULL);
}

static void set_col(HWND lv, int i, const wchar_t *text)
{
    LVCOLUMNW c = { .mask = LVCF_TEXT, .pszText = (wchar_t *)text };
    ListView_SetColumn(lv, i, &c);
}

/* all fixed texts in the current language */
static void set_texts(void)
{
    SetWindowTextW(g_srclbl, W("Quelle:", "Source:"));
    SetWindowTextW(g_folder, W("Ordner…", "Folder…"));
    SetWindowTextW(g_iso, L"ISO…");
    SetWindowTextW(g_minlbl, W("Mindestlänge (s):", "Minimum length (s):"));
    SetWindowTextW(g_scan, W("Einlesen", "Scan"));
    SetWindowTextW(g_opts, W("Einstellungen \x25BE", "Settings \x25BE"));
    SetWindowTextW(g_about, W("Über…", "About…"));
    SetWindowTextW(g_outlbl, W("Zielordner:", "Output folder:"));
    SetWindowTextW(g_outbrowse, W("Ändern…", "Change…"));
    SetWindowTextW(g_save, W("Sichern", "Save"));
    SetWindowTextW(g_cancel, W("Abbrechen", "Cancel"));
    SetWindowTextW(g_skip, W("Defekte Sektoren überspringen (statt abzubrechen)",
                             "Skip bad sectors (instead of stopping)"));

    const wchar_t *tc[] = { W("Titel", "Title"), L"Playlist", W("Dauer", "Length"), W("Kapitel", "Chapters"),
                            W("Größe", "Size"), L"Video", W("Spuren", "Tracks") };
    for (int i = 0; i < 7; i++) set_col(g_titles, i, tc[i]);
    const wchar_t *kc[] = { L"Nr", W("Art", "Kind"), L"Format", W("Sprache", "Language"), L"Details" };
    for (int i = 0; i < 5; i++) set_col(g_tracks, i, kc[i]);
}

static void create_controls(void)
{
    g_srclbl = ctl(L"STATIC", L"", 0, 0, ID_SRCLBL);
    g_src = ctl(WC_COMBOBOXW, L"", CBS_DROPDOWNLIST | WS_TABSTOP | WS_VSCROLL, 0, ID_SRC);
    g_folder = ctl(L"BUTTON", L"", BS_PUSHBUTTON | WS_TABSTOP, 0, ID_FOLDER);
    g_iso = ctl(L"BUTTON", L"", BS_PUSHBUTTON | WS_TABSTOP, 0, ID_ISO);
    g_minlbl = ctl(L"STATIC", L"", SS_RIGHT, 0, ID_MINLBL);
    g_min = ctl(L"EDIT", L"", ES_NUMBER | ES_AUTOHSCROLL | WS_TABSTOP, WS_EX_CLIENTEDGE, ID_MIN);
    g_scan = ctl(L"BUTTON", L"", BS_DEFPUSHBUTTON | WS_TABSTOP, 0, ID_SCAN);
    g_info = ctl(L"STATIC", L"", SS_ENDELLIPSIS | SS_NOPREFIX, 0, ID_INFO);
    g_opts = ctl(L"BUTTON", L"", BS_PUSHBUTTON | WS_TABSTOP, 0, ID_OPTS);
    g_about = ctl(L"BUTTON", L"", BS_PUSHBUTTON | WS_TABSTOP, 0, ID_ABOUT);

    DWORD lvs = LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS | WS_TABSTOP | WS_BORDER;
    DWORD lvx = LVS_EX_CHECKBOXES | LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER | LVS_EX_GRIDLINES;
    g_titles = ctl(WC_LISTVIEWW, L"", lvs, 0, ID_TITLES);
    ListView_SetExtendedListViewStyle(g_titles, lvx);
    for (int i = 0; i < 7; i++) lv_add_column(g_titles, i, L"", title_cols[i], i >= 2 && i <= 4);

    g_trklbl = ctl(L"STATIC", L"", SS_NOPREFIX, 0, ID_TRKLBL);
    g_tracks = ctl(WC_LISTVIEWW, L"", lvs, 0, ID_TRACKS);
    ListView_SetExtendedListViewStyle(g_tracks, lvx);
    for (int i = 0; i < 5; i++) lv_add_column(g_tracks, i, L"", track_cols[i], i == 0);

    g_outlbl = ctl(L"STATIC", L"", 0, 0, ID_OUTLBL);
    g_out = ctl(L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, WS_EX_CLIENTEDGE, ID_OUT);
    g_outbrowse = ctl(L"BUTTON", L"", BS_PUSHBUTTON | WS_TABSTOP, 0, ID_OUTBROWSE);
    g_save = ctl(L"BUTTON", L"", BS_PUSHBUTTON | WS_TABSTOP, 0, ID_SAVE);
    g_cancel = ctl(L"BUTTON", L"", BS_PUSHBUTTON | WS_TABSTOP, 0, ID_CANCEL);
    g_skip = ctl(L"BUTTON", L"", BS_AUTOCHECKBOX | WS_TABSTOP, 0, ID_SKIP);
    Button_SetCheck(g_skip, reg_get_dword(L"SkipErrors", 0) ? BST_CHECKED : BST_UNCHECKED);
    g_prog = ctl(PROGRESS_CLASSW, L"", 0, 0, ID_PROG);
    SendMessageW(g_prog, PBM_SETRANGE32, 0, 1000);
    g_proglbl = ctl(L"STATIC", L"", SS_NOPREFIX | SS_ENDELLIPSIS, 0, ID_PROGLBL);
    g_log = ctl(L"EDIT", L"", ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | WS_VSCROLL | WS_TABSTOP,
                WS_EX_CLIENTEDGE, ID_LOG);
    SendMessageW(g_log, EM_SETLIMITTEXT, 4 * 1024 * 1024, 0);
    set_texts();
    show_tracks(-1);

    /* settings */
    wchar_t buf[MAX_PATH];
    swprintf(buf, 16, L"%lu", (unsigned long)reg_get_dword(L"MinSeconds", 120));
    SetWindowTextW(g_min, buf);
    reg_get_str(L"OutDir", buf, MAX_PATH);
    if (!buf[0]) {
        wchar_t *v;
        if (SUCCEEDED(SHGetKnownFolderPath(&FOLDERID_Videos, 0, NULL, &v))) {
            wcsncpy(buf, v, MAX_PATH - 1);
            buf[MAX_PATH - 1] = 0;
            CoTaskMemFree(v);
        }
    }
    SetWindowTextW(g_out, buf);
}

/* ---- preferences ------------------------------------------------------------ */

static void apply_lang_pref(void)
{
    dm_lang_en = g_langpref == 2 ? 1
               : g_langpref == 1 ? 0
               : PRIMARYLANGID(GetUserDefaultUILanguage()) != LANG_GERMAN;
}

static void apply_theme_pref(void)
{
    Theme_SetDark(g_themepref == 2 ? TRUE : g_themepref == 1 ? FALSE : Theme_SystemPrefersDark());
}

/* after a language switch: every text, the lists with their check states.
   Track details come from the scan and switch at the next scan. */
static void relabel(void)
{
    set_texts();
    if (g_disc) {
        unsigned char *checks = calloc(g_disc->ntitles ? (size_t)g_disc->ntitles : 1, 1);
        int cur = g_cur;
        for (int i = 0; checks && i < g_disc->ntitles; i++)
            checks[i] = (unsigned char)ListView_GetCheckState(g_titles, i);
        g_filling = 1;
        ListView_DeleteAllItems(g_titles);
        g_filling = 0;
        fill_titles(checks, cur);
        free(checks);
        wchar_t info[400];
        set_info(info, 400);
        show_tracks(g_cur);
    } else {
        show_tracks(-1);
    }
    layout();
    RedrawWindow(g_wnd, NULL, NULL, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
}

static void options_menu(void)
{
    HMENU m = CreatePopupMenu(), lang = CreatePopupMenu(), th = CreatePopupMenu();
    AppendMenuW(lang, MF_STRING, IDM_LANG_AUTO, W("Wie Windows", "Same as Windows"));
    AppendMenuW(lang, MF_STRING, IDM_LANG_DE, L"Deutsch");
    AppendMenuW(lang, MF_STRING, IDM_LANG_EN, L"English");
    CheckMenuRadioItem(lang, IDM_LANG_AUTO, IDM_LANG_EN, IDM_LANG_AUTO + (UINT)g_langpref, MF_BYCOMMAND);
    AppendMenuW(th, MF_STRING, IDM_THEME_SYS, W("Wie Windows", "Same as Windows"));
    AppendMenuW(th, MF_STRING, IDM_THEME_LIGHT, W("Hell", "Light"));
    AppendMenuW(th, MF_STRING, IDM_THEME_DARK, W("Dunkel", "Dark"));
    CheckMenuRadioItem(th, IDM_THEME_SYS, IDM_THEME_DARK, IDM_THEME_SYS + (UINT)g_themepref, MF_BYCOMMAND);
    AppendMenuW(m, MF_POPUP, (UINT_PTR)lang, W("Sprache", "Language"));
    AppendMenuW(m, MF_POPUP, (UINT_PTR)th, W("Darstellung", "Appearance"));

    RECT r;
    GetWindowRect(g_opts, &r);
    TrackPopupMenu(m, TPM_LEFTALIGN | TPM_TOPALIGN | TPM_LEFTBUTTON, r.left, r.bottom, 0, g_wnd, NULL);
    DestroyMenu(m);   /* with its submenus */
}

static INT_PTR CALLBACK about_proc(HWND dlg, UINT msg, WPARAM wp, LPARAM lp)
{
    static HFONT big;
    static HICON icon;
    (void)lp;
    switch (msg) {
    case WM_INITDIALOG: {
        SetWindowTextW(dlg, W("Über DiscMux", "About DiscMux"));
        SetDlgItemTextW(dlg, 202, L"Version " WIDEN(DISCMUX_VERSION));
        SetDlgItemTextW(dlg, 203, W("DVDs und Blu-rays als MKV sichern", "Save DVDs and Blu-rays as MKV"));
        SetDlgItemTextW(dlg, 204, L"Copyright \x00A9 " WIDEN(DISCMUX_YEAR) L" " WIDEN(DISCMUX_COMPANY));
        SetDlgItemTextW(dlg, 205, W("Freie Software unter der GPL-3.0-or-later.\nVerwendet libbluray, libdvdread und FFmpeg.",
                                    "Free software under the GPL-3.0-or-later.\nUses libbluray, libdvdread and FFmpeg."));
        int px = MulDiv(64, (int)GetDpiForWindow(dlg), 96);
        icon = LoadImageW(g_inst, MAKEINTRESOURCEW(1), IMAGE_ICON, px, px, 0);
        SendDlgItemMessageW(dlg, 200, STM_SETICON, (WPARAM)icon, 0);

        LOGFONTW lf;
        GetObjectW((HFONT)SendMessageW(dlg, WM_GETFONT, 0, 0), sizeof lf, &lf);
        lf.lfHeight = lf.lfHeight * 7 / 4;
        lf.lfWeight = FW_SEMIBOLD;
        big = CreateFontIndirectW(&lf);
        SendDlgItemMessageW(dlg, 201, WM_SETFONT, (WPARAM)big, TRUE);

        Theme_ApplyToMainWindow(dlg);
        Theme_ApplyToButton(GetDlgItem(dlg, IDOK));
        return TRUE;
    }
    case WM_CTLCOLORDLG:
        return (INT_PTR)Theme_BgBrush();
    case WM_CTLCOLORSTATIC: {
        HDC dc = (HDC)wp;
        int id = GetDlgCtrlID((HWND)lp);
        SetTextColor(dc, id == 201 ? Theme_Accent() : id == 205 ? Theme_DimText() : Theme_Text());
        SetBkColor(dc, Theme_Bg());
        return (INT_PTR)Theme_BgBrush();
    }
    case WM_COMMAND:
        if (LOWORD(wp) == IDOK || LOWORD(wp) == IDCANCEL) EndDialog(dlg, 0);
        return TRUE;
    case WM_DESTROY:
        if (big) { DeleteObject(big); big = NULL; }
        if (icon) { DestroyIcon(icon); icon = NULL; }
        return FALSE;
    }
    return FALSE;
}

/* ---- window --------------------------------------------------------------- */

/* Dark mode: a selected row of an unfocused list is drawn in the light
   "inactive selection" colour; paint selections ourselves. */
static LRESULT list_customdraw(NMLVCUSTOMDRAW *cd)
{
    if (!Theme_IsDark()) return CDRF_DODEFAULT;
    switch (cd->nmcd.dwDrawStage) {
    case CDDS_PREPAINT:
        return CDRF_NOTIFYITEMDRAW;
    case CDDS_ITEMPREPAINT:
        if (ListView_GetItemState(cd->nmcd.hdr.hwndFrom, (int)cd->nmcd.dwItemSpec, LVIS_SELECTED)) {
            cd->nmcd.uItemState &= ~(UINT)(CDIS_SELECTED | CDIS_FOCUS);
            cd->clrTextBk = GetFocus() == cd->nmcd.hdr.hwndFrom ? RGB(0x2E, 0x4A, 0x72) : RGB(0x3A, 0x3F, 0x48);
            cd->clrText = RGB(0xFF, 0xFF, 0xFF);
            return CDRF_NEWFONT;
        }
        return CDRF_DODEFAULT;
    }
    return CDRF_DODEFAULT;
}

static void on_notify(NMHDR *nm)
{
    if (nm->code != LVN_ITEMCHANGED || g_filling) return;
    NMLISTVIEW *lv = (NMLISTVIEW *)nm;
    if (lv->iItem < 0 || !(lv->uChanged & LVIF_STATE)) return;
    UINT diff = lv->uNewState ^ lv->uOldState;

    if (nm->hwndFrom == g_titles) {
        if ((diff & LVIS_SELECTED) && (lv->uNewState & LVIS_SELECTED)) show_tracks(lv->iItem);
        if (diff & LVIS_STATEIMAGEMASK) {
            if (g_busy == SAVING) {   /* the job list is fixed while saving */
                g_filling = 1;
                ListView_SetCheckState(g_titles, lv->iItem, !ListView_GetCheckState(g_titles, lv->iItem));
                g_filling = 0;
            }
            update_buttons();
        }
    } else if (nm->hwndFrom == g_tracks && g_disc && g_cur >= 0 && (diff & LVIS_STATEIMAGEMASK)) {
        const dm_title *t = &g_disc->titles[g_cur];
        if (lv->iItem >= t->ntrk) return;
        int on = ListView_GetCheckState(g_tracks, lv->iItem);
        if (t->trk[lv->iItem].kind == TRK_VIDEO && !on) {   /* video is always written */
            g_filling = 1;
            ListView_SetCheckState(g_tracks, lv->iItem, TRUE);
            g_filling = 0;
            return;
        }
        g_keep[g_cur][lv->iItem] = (unsigned char)on;
    }
}

static void on_command(int id, int code)
{
    wchar_t path[MAX_PATH];
    switch (id) {
    case ID_FOLDER:
        path[0] = 0;
        if (pick_folder(W("Disc-Ordner wählen (mit VIDEO_TS oder BDMV)", "Choose the disc folder (with VIDEO_TS or BDMV)"), path)) {
            add_custom(path);
            start_scan();
        }
        break;
    case ID_ISO:
        if (pick_iso(path)) { add_custom(path); start_scan(); }
        break;
    case IDOK:      /* Enter (IsDialogMessage) */
    case ID_SCAN:
        start_scan();
        break;
    case ID_SRC:
        if (code == CBN_SELCHANGE && g_busy == IDLE) clear_disc(), update_buttons();
        break;
    case ID_OUTBROWSE:
        GetWindowTextW(g_out, path, MAX_PATH);
        if (pick_folder(W("Zielordner wählen", "Choose the output folder"), path)) {
            SetWindowTextW(g_out, path);
            reg_set_str(L"OutDir", path);
        }
        break;
    case ID_SAVE:
        start_save();
        break;
    case ID_OPTS:
        options_menu();
        break;
    case ID_ABOUT:
        DialogBoxParamW(g_inst, MAKEINTRESOURCEW(IDD_ABOUT), g_wnd, about_proc, 0);
        break;
    case IDM_LANG_AUTO: case IDM_LANG_DE: case IDM_LANG_EN:
        g_langpref = (DWORD)(id - IDM_LANG_AUTO);
        reg_set_dword(L"Language", g_langpref);
        apply_lang_pref();
        relabel();
        break;
    case IDM_THEME_SYS: case IDM_THEME_LIGHT: case IDM_THEME_DARK:
        g_themepref = (DWORD)(id - IDM_THEME_SYS);
        reg_set_dword(L"Theme", g_themepref);
        apply_theme_pref();
        apply_theme();
        break;
    case ID_CANCEL:
        if (g_busy == SAVING) {
            dm_cancel = 1;
            EnableWindow(g_cancel, FALSE);
            SetWindowTextW(g_proglbl, W("Breche ab …", "Cancelling …"));
        }
        break;
    }
}

static LRESULT CALLBACK wndproc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_CREATE:
        g_wnd = h;
        g_dpi = GetDpiForWindow(h);
        create_controls();
        make_font();
        apply_theme();
        refresh_sources(NULL);
        update_buttons();
        return 0;

    case WM_SIZE:
        layout();
        return 0;

    case WM_GETMINMAXINFO: {
        MINMAXINFO *mi = (MINMAXINFO *)lp;
        mi->ptMinTrackSize.x = S(820);
        mi->ptMinTrackSize.y = S(560);
        return 0;
    }

    case WM_DPICHANGED: {
        g_dpi = HIWORD(wp);
        RECT *r = (RECT *)lp;
        make_font();
        lv_set_widths();
        SetWindowPos(h, NULL, r->left, r->top, r->right - r->left, r->bottom - r->top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        layout();
        return 0;
    }

    case WM_SETTINGCHANGE:
        if (Theme_IsColorSchemeChange(msg, lp)) {
            if (g_themepref == 0) {   /* follows Windows */
                apply_theme_pref();
                apply_theme();
            }
        }
        break;

    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLOREDIT:
    case WM_CTLCOLORLISTBOX: {
        HDC dc = (HDC)wp;
        HWND c = (HWND)lp;
        if (!Theme_IsDark() && msg != WM_CTLCOLORSTATIC) break;
        SetTextColor(dc, (c == g_info && g_disc && g_disc->locked) ? RGB(0xE0, 0x40, 0x40)
                         : IsWindowEnabled(c) ? Theme_Text() : Theme_DimText());
        SetBkColor(dc, Theme_Bg());
        return (LRESULT)Theme_BgBrush();
    }

    case WM_ERASEBKGND: {
        RECT rc;
        GetClientRect(h, &rc);
        FillRect((HDC)wp, &rc, Theme_BgBrush());
        return 1;
    }

    case WM_NOTIFY: {
        NMHDR *nm = (NMHDR *)lp;
        if (nm->code == NM_CUSTOMDRAW && (nm->hwndFrom == g_titles || nm->hwndFrom == g_tracks))
            return list_customdraw((NMLVCUSTOMDRAW *)lp);
        if ((nm->code == NM_SETFOCUS || nm->code == NM_KILLFOCUS) &&
            (nm->hwndFrom == g_titles || nm->hwndFrom == g_tracks))
            InvalidateRect(nm->hwndFrom, NULL, FALSE);
        on_notify(nm);
        break;
    }

    case WM_COMMAND:
        on_command(LOWORD(wp), HIWORD(wp));
        return 0;

    case WM_DEVICECHANGE:
        if ((wp == DBT_DEVICEARRIVAL || wp == DBT_DEVICEREMOVECOMPLETE) && lp &&
            ((DEV_BROADCAST_HDR *)lp)->dbch_devicetype == DBT_DEVTYP_VOLUME) {
            DEV_BROADCAST_VOLUME *v = (DEV_BROADCAST_VOLUME *)lp;
            const wchar_t *cur = source_path();
            int hit = 0;
            for (int d = 0; d < 26; d++)
                if ((v->dbcv_unitmask & (1u << d)) && cur && cur[1] == L':' && towupper(cur[0]) == L'A' + d)
                    hit = 1;
            if (g_busy == IDLE) {
                refresh_sources(NULL);
                if (hit && wp == DBT_DEVICEARRIVAL) start_scan();
                else if (hit) { clear_disc(); update_buttons(); }
            }
        }
        return TRUE;

    case WM_APP_LOG: {
        char *s = (char *)lp;
        wchar_t *w = to_w(s);
        if (w) { log_append_w(w); free(w); }
        free(s);
        return 0;
    }
    case WM_APP_PROGRESS:
        if (g_busy == SAVING) show_progress();
        return 0;
    case WM_APP_SCANDONE:
        scan_done((int)wp, (dm_disc *)lp);
        return 0;
    case WM_APP_JOB:
        g_curjob = (int)wp;
        SendMessageW(g_prog, PBM_SETPOS, 0, 0);
        {
            wchar_t msg2[MAX_PATH + 64];
            swprintf(msg2, MAX_PATH + 64, W("Sichere Titel %d nach %ls", "Saving title %d to %ls"),
                     g_jobs[g_curjob].no, g_jobs[g_curjob].out);
            log_append_w(msg2);
            SetWindowTextW(g_proglbl, msg2);
        }
        return 0;
    case WM_APP_SAVEDONE:
        save_done((int)wp);
        return 0;

    case WM_CLOSE:
        if (g_busy == SAVING) {
            if (MessageBoxW(h, W("Eine Sicherung läuft. Abbrechen und beenden?",
                                 "A save is running. Cancel it and quit?"),
                            L"DiscMux", MB_YESNO | MB_ICONQUESTION) != IDYES)
                return 0;
            dm_cancel = 1;
            g_close_after = 1;
            EnableWindow(g_cancel, FALSE);
            return 0;
        }
        if (g_busy == SCANNING) {   /* a scan cannot be cancelled: close when it is done */
            g_close_after = 1;
            ShowWindow(h, SW_HIDE);
            return 0;
        }
        DestroyWindow(h);
        return 0;

    case WM_DESTROY:
        save_window_pos(h);
        free_source_items();
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE prev, PWSTR cmd, int show)
{
    (void)prev; (void)cmd;
    g_inst = inst;
    g_langpref = reg_get_dword(L"Language", 0);
    g_themepref = reg_get_dword(L"Theme", 0);
    if (g_langpref > 2) g_langpref = 0;
    if (g_themepref > 2) g_themepref = 0;
    apply_lang_pref();
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX);
    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    InitializeCriticalSection(&g_pcs);

    INITCOMMONCONTROLSEX icc = { sizeof icc, ICC_LISTVIEW_CLASSES | ICC_PROGRESS_CLASS | ICC_STANDARD_CLASSES };
    InitCommonControlsEx(&icc);

    Theme_Init();
    apply_theme_pref();

    dm_set_hooks(hook_log, hook_progress);
    av_log_set_callback(av_cb);

    WNDCLASSEXW wc = { .cbSize = sizeof wc };
    wc.lpfnWndProc = wndproc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    wc.hIconSm = LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON),
                            GetSystemMetrics(SM_CYSMICON), 0);
    wc.lpszClassName = L"DiscMuxGUI";
    RegisterClassExW(&wc);

    RECT wr;
    int maximized;
    initial_window_rect(&wr, &maximized);
    HWND h = CreateWindowExW(WS_EX_CONTROLPARENT, wc.lpszClassName, L"DiscMux " WIDEN(DISCMUX_VERSION),
                             WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, wr.left, wr.top,
                             wr.right - wr.left, wr.bottom - wr.top, NULL, NULL, inst, NULL);
    if (!h) return 1;
    /* a shortcut's "minimized"/"maximized" setting wins; otherwise as last time */
    if (maximized && (show == SW_SHOWNORMAL || show == SW_SHOWDEFAULT || show == SW_SHOW))
        show = SW_SHOWMAXIMIZED;
    ShowWindow(h, show);
    UpdateWindow(h);

    MSG m;
    while (GetMessageW(&m, NULL, 0, 0) > 0) {
        if (IsDialogMessageW(h, &m)) continue;
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    if (g_thread) { dm_cancel = 1; WaitForSingleObject(g_thread, 10000); }
    clear_disc();
    if (g_font) DeleteObject(g_font);
    CoUninitialize();
    return (int)m.wParam;
}
