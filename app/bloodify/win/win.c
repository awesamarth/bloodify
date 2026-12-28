// What the Windows toolkit leaves out, behind the same bl_* calls as mac/bloodify.m: waking the
// window thread, single instance, dragging and zooming, clipboard and folder picking, process
// memory and processor time, and the playback buttons over the window's taskbar thumbnail. Features
// macOS gets from the system (media keys, Now Playing, the layers above the window, Metal textures)
// are quiet no-ops here; the window draws the song's line and clock itself instead.
#define _CRT_SECURE_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <dwmapi.h>
#include <shobjidl.h>
#include <shellapi.h>
#include <shlwapi.h>
#include <psapi.h>
#include <mmsystem.h>
#include <process.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <malloc.h>
#include <string.h>
#include <stdarg.h>
#include <wchar.h>

#ifndef SIGDN_FILESYSPATH
#define SIGDN_FILESYSPATH ((SIGDN)0x80058000)
#endif

uint64_t blood_ui_post_event(uint64_t host, uint64_t kind, uint64_t mods, int64_t a, int64_t b);
uint64_t blood_ui_toggle_fullscreen(uint64_t host);
uint64_t blood_ui_set_visible(uint64_t host, uint64_t visible);

static _Atomic uint64_t g_host = 0;
static _Atomic int32_t g_visible = 1;
static _Atomic int32_t g_pending = 0;
static _Atomic uintptr_t g_hwnd = 0;
static void (*_Atomic g_hook)(void) = NULL;

// Set by tests on the Mac; exposed here so test packages that declare them still link.
int32_t bl_testing = 0;
double bl_test_up = -1.0;

void bl_hook(void (*f)(void)) { atomic_store(&g_hook, f); }

// One wake at a time is enough: the window looks at everything when it comes round.
void bl_wake(void) {
    void (*f)(void) = atomic_load(&g_hook);
    if (f) f();
    uint64_t h = atomic_load(&g_host);
    if (h && !atomic_exchange(&g_pending, 1)) blood_ui_post_event(h, 0x5001, 0, 0, 0);
}
void bl_awake(void) { atomic_store(&g_pending, 0); }
void bl_host(uint64_t host) { atomic_store(&g_host, host); }

// ---- finding the toolkit's window (its host handle is not an HWND)

static BOOL CALLBACK find_mine_cb(HWND h, LPARAM lp) {
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (pid != GetCurrentProcessId()) return TRUE;
    wchar_t cls[64];
    if (!GetClassNameW(h, cls, 64)) return TRUE;
    if (wcscmp(cls, L"BloodUiWindowClass") != 0) return TRUE;
    *(HWND *)lp = h;
    return FALSE;
}

static HWND our_window(void) {
    HWND h = (HWND)(uintptr_t)atomic_load(&g_hwnd);
    if (h && IsWindow(h)) return h;
    HWND found = NULL;
    EnumWindows(find_mine_cb, (LPARAM)&found);
    atomic_store(&g_hwnd, (uintptr_t)found);
    return found;
}

static double dpi_scale(HWND h) {
    typedef UINT(WINAPI *GetDpiForWindowFn)(HWND);
    static GetDpiForWindowFn fn = NULL;
    static int looked = 0;
    if (!looked) {
        looked = 1;
        HMODULE u = GetModuleHandleW(L"user32.dll");
        if (u) fn = (GetDpiForWindowFn)(void *)GetProcAddress(u, "GetDpiForWindow");
    }
    UINT dpi = 0;
    if (fn && h) dpi = fn(h);
    if (dpi < 48) {
        HDC dc = GetDC(NULL);
        if (dc) {
            int d = GetDeviceCaps(dc, LOGPIXELSX);
            ReleaseDC(NULL, dc);
            if (d >= 48) dpi = (UINT)d;
        }
    }
    if (dpi < 48) dpi = 96;
    return (double)dpi / 96.0;
}

int32_t bl_visible(void) {
    if (bl_testing == 1) return 1;
    HWND h = our_window();
    if (h) {
        int32_t seen = IsWindowVisible(h) && !IsIconic(h) ? 1 : 0;
        atomic_store(&g_visible, seen);
    }
    return atomic_load(&g_visible);
}

// ---- what the menus, the media keys and the folder panel say, for the window to fetch

typedef struct { int32_t what; double value; } Said;
static Said g_said[64];
static uint32_t g_head, g_tail;
static SRWLOCK g_said_lock = SRWLOCK_INIT;

typedef struct { char **v; size_t n, cap; } Paths;
static Paths g_paths;
static SRWLOCK g_paths_lock = SRWLOCK_INIT;

static void say(int32_t what, double value) {
    AcquireSRWLockExclusive(&g_said_lock);
    if (g_tail - g_head < 64) g_said[g_tail++ % 64] = (Said){ what, value };
    ReleaseSRWLockExclusive(&g_said_lock);
    bl_wake();
}
int32_t bl_next(double *value) {
    AcquireSRWLockExclusive(&g_said_lock);
    if (g_head == g_tail) { ReleaseSRWLockExclusive(&g_said_lock); return 0; }
    Said s = g_said[g_head++ % 64];
    ReleaseSRWLockExclusive(&g_said_lock);
    *value = s.value;
    return s.what;
}
uint64_t bl_path(uint8_t *out, uint64_t room) {
    AcquireSRWLockExclusive(&g_paths_lock);
    if (g_paths.n == 0) { ReleaseSRWLockExclusive(&g_paths_lock); return 0; }
    char *p = g_paths.v[0];
    memmove(g_paths.v, g_paths.v + 1, (g_paths.n - 1) * sizeof(char *));
    g_paths.n--;
    ReleaseSRWLockExclusive(&g_paths_lock);
    size_t n = strlen(p);
    if (n > room) n = 0;
    else if (n) memcpy(out, p, n);
    free(p);
    return (uint64_t)n;
}
static void push_path(char *p) {
    AcquireSRWLockExclusive(&g_paths_lock);
    if (g_paths.n == g_paths.cap) {
        size_t cap = g_paths.cap ? g_paths.cap * 2 : 8;
        char **v = realloc(g_paths.v, cap * sizeof(char *));
        if (!v) { ReleaseSRWLockExclusive(&g_paths_lock); free(p); return; }
        g_paths.v = v;
        g_paths.cap = cap;
    }
    g_paths.v[g_paths.n++] = p;
    ReleaseSRWLockExclusive(&g_paths_lock);
}

// ---- UTF-8 <-> UTF-16

static wchar_t *wide_from_utf8(const uint8_t *s, uint64_t n) {
    if (!s) return NULL;
    if (n > 0x7fffffffu) n = 0x7fffffffu;
    int wn = MultiByteToWideChar(CP_UTF8, 0, (const char *)s, (int)n, NULL, 0);
    if (wn < 0) return NULL;
    wchar_t *w = malloc(((size_t)wn + 1) * sizeof(wchar_t));
    if (!w) return NULL;
    if (wn > 0) MultiByteToWideChar(CP_UTF8, 0, (const char *)s, (int)n, w, wn);
    w[wn] = 0;
    return w;
}
static char *utf8_from_wide(const wchar_t *w, size_t wn) {
    if (!w) return NULL;
    if (wn > 0x7fffffffu) wn = 0x7fffffffu;
    int n = WideCharToMultiByte(CP_UTF8, 0, w, (int)wn, NULL, 0, NULL, NULL);
    if (n < 0) return NULL;
    char *out = malloc((size_t)n + 1);
    if (!out) return NULL;
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w, (int)wn, out, n, NULL, NULL);
    out[n] = 0;
    return out;
}

// ---- media keys, Now Playing, the other Bloodify: not provided yet on Windows

void bl_media(void) {}
void bl_playing(void) {}
void bl_hear_others(void (*f)(void)) { (void)f; }
void bl_art(const uint8_t *rgba, uint64_t n, uint32_t side) { (void)rgba; (void)n; (void)side; }

// ---- the taskbar's hover buttons: previous song, play or pause, next song
//
// They give the same numbers as the Mac's menu bar and media keys (see mac.blood's said): 1 toggles
// play, 2 is next, 3 is previous. The window procedure is our own for as long as it runs so that the
// buttons' WM_COMMAND reaches us.

enum { THUMB_TOGGLE = 1, THUMB_NEXT = 2, THUMB_PREV = 3 };
enum { GLYPH_PREV = 0, GLYPH_PLAY = 1, GLYPH_PAUSE = 2, GLYPH_NEXT = 3 };

static ITaskbarList3 *g_taskbar = NULL;
static HICON g_thumb_icons[4] = { NULL, NULL, NULL, NULL };
static HWND g_thumb_window = NULL;
static WNDPROC g_old_proc = NULL;
static UINT g_thumb_change = 0;
static _Atomic int32_t g_thumb_state = 0;
static int32_t g_thumb_playing = -1;

// Whether the taskbar's hover pictures are light, so the symbols on them must be dark.
static int taskbar_is_light(void) {
    DWORD v = 0, sz = sizeof v;
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", L"SystemUsesLightTheme", RRF_RT_REG_DWORD, NULL, &v, &sz) == ERROR_SUCCESS) return v != 0;
    return 0;
}

// One symbol of the Windows icon font as a 32-bit icon in the taskbar's ink.
static HICON glyph_icon(wchar_t glyph, int side, COLORREF ink) {
    BITMAPINFO bi;
    memset(&bi, 0, sizeof bi);
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = side;
    bi.bmiHeader.biHeight = -side;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void *bits = NULL;
    HBITMAP bmp = CreateDIBSection(NULL, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
    if (!bmp || !bits) return NULL;
    HDC dc = CreateCompatibleDC(NULL);
    HFONT font = CreateFontW(-side, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe MDL2 Assets");
    if (!dc || !font) {
        if (font) DeleteObject(font);
        if (dc) DeleteDC(dc);
        DeleteObject(bmp);
        return NULL;
    }
    HGDIOBJ old_font = SelectObject(dc, font);
    HGDIOBJ old_bmp = SelectObject(dc, bmp);
    RECT rc = { 0, 0, side, side };
    FillRect(dc, &rc, (HBRUSH)GetStockObject(BLACK_BRUSH));
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(255, 255, 255));
    DrawTextW(dc, &glyph, 1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    GdiFlush();
    // GDI alone leaves the alpha byte at zero: the lightest channel is the glyph's coverage.
    uint8_t *p = (uint8_t *)bits;
    size_t n = (size_t)side * (size_t)side;
    for (size_t i = 0; i < n; i++, p += 4) {
        uint8_t a = p[0] > p[1] ? p[0] : p[1];
        if (p[2] > a) a = p[2];
        p[0] = GetBValue(ink);
        p[1] = GetGValue(ink);
        p[2] = GetRValue(ink);
        p[3] = a;
    }
    SelectObject(dc, old_font);
    SelectObject(dc, old_bmp);
    DeleteObject(font);
    DeleteDC(dc);
    HICON icon = NULL;
    HBITMAP mask = CreateBitmap(side, side, 1, 1, NULL);
    if (mask) {
        ICONINFO ii;
        memset(&ii, 0, sizeof ii);
        ii.fIcon = TRUE;
        ii.hbmMask = mask;
        ii.hbmColor = bmp;
        icon = CreateIconIndirect(&ii);
        DeleteObject(mask);
    }
    DeleteObject(bmp);
    return icon;
}

// Shows the Play or Pause symbol on the middle button, for the state the song is in (1 playing).
static void taskbar_show_playing(int32_t state) {
    int32_t playing = state == 1 ? 1 : 0;
    if (!g_taskbar || !g_thumb_window || playing == g_thumb_playing) return;
    g_thumb_playing = playing;
    THUMBBUTTON b;
    memset(&b, 0, sizeof b);
    b.iId = THUMB_TOGGLE;
    b.hIcon = g_thumb_icons[playing ? GLYPH_PAUSE : GLYPH_PLAY];
    b.dwMask = THB_ICON | THB_TOOLTIP;
    b.dwFlags = THBF_ENABLED;
    wcsncpy(b.szTip, playing ? L"Pause" : L"Play", 259);
    g_taskbar->lpVtbl->ThumbBarUpdateButtons(g_taskbar, g_thumb_window, 1, &b);
}

static LRESULT CALLBACK taskbar_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    if (g_thumb_change && msg == g_thumb_change) {
        taskbar_show_playing(atomic_load(&g_thumb_state));
        return 0;
    }
    if (msg == WM_COMMAND && HIWORD(wp) == THBN_CLICKED) {
        UINT id = (UINT)LOWORD(wp);
        if (id == (UINT)THUMB_TOGGLE || id == (UINT)THUMB_NEXT || id == (UINT)THUMB_PREV) {
            say((int32_t)id, 0);
            return 0;
        }
    }
    return g_old_proc ? CallWindowProcW(g_old_proc, h, msg, wp, lp) : DefWindowProcW(h, msg, wp, lp);
}

static void setup_taskbar(HWND h) {
    if (g_old_proc) return;
    g_thumb_change = RegisterWindowMessageW(L"Bloodify.TaskbarPlayback");
    g_old_proc = (WNDPROC)SetWindowLongPtrW(h, GWLP_WNDPROC, (LONG_PTR)taskbar_proc);

    // The taskbar wants its buttons' icons at the large icon size and scales them itself.
    int side = (int)(32.0 * dpi_scale(h) + 0.5);
    if (side < 16) side = 16;
    if (side > 128) side = 128;
    COLORREF ink = taskbar_is_light() ? RGB(0x1a, 0x1a, 0x1a) : RGB(0xff, 0xff, 0xff);
    static const wchar_t glyphs[4] = { 0xE892, 0xE768, 0xE769, 0xE893 };
    for (int i = 0; i < 4; i++) g_thumb_icons[i] = glyph_icon(glyphs[i], side, ink);
    if (SUCCEEDED(CoCreateInstance(&CLSID_TaskbarList, NULL, CLSCTX_INPROC_SERVER, &IID_ITaskbarList3, (void **)&g_taskbar)) && g_taskbar) {
        if (SUCCEEDED(g_taskbar->lpVtbl->HrInit(g_taskbar))) {
            static const struct { UINT id; UINT glyph; const wchar_t *tip; } defs[3] = {
                { THUMB_PREV, GLYPH_PREV, L"Previous" },
                { THUMB_TOGGLE, GLYPH_PLAY, L"Play" },
                { THUMB_NEXT, GLYPH_NEXT, L"Next" },
            };
            THUMBBUTTON bs[3];
            memset(bs, 0, sizeof bs);
            for (int i = 0; i < 3; i++) {
                bs[i].dwMask = THB_ICON | THB_TOOLTIP | THB_FLAGS;
                bs[i].iId = defs[i].id;
                bs[i].hIcon = g_thumb_icons[defs[i].glyph];
                wcsncpy(bs[i].szTip, defs[i].tip, 259);
                bs[i].dwFlags = THBF_ENABLED;
            }
            if (SUCCEEDED(g_taskbar->lpVtbl->ThumbBarAddButtons(g_taskbar, h, 3, bs))) g_thumb_window = h;
        }
    }
    taskbar_show_playing(atomic_load(&g_thumb_state));
}

void bl_now(const uint8_t *name, uint64_t nn, const uint8_t *by, uint64_t bn, const uint8_t *album, uint64_t an, double length, double at, int32_t state) {
    (void)name; (void)nn; (void)by; (void)bn; (void)album; (void)an; (void)length; (void)at;
    atomic_store(&g_thumb_state, state);
    HWND h = (HWND)(uintptr_t)atomic_load(&g_hwnd);
    if (h && g_thumb_change) PostMessageW(h, g_thumb_change, 0, 0);
}

// ---- the window

void bl_before(void) {}
int32_t bl_follow(void) { return 0; }
int32_t bl_live(void) { return 0; }
int32_t bl_overlays(void) { return 0; }

// Client size in points (monitor pixels without the monitor's DPI scale). The app divides by its
// own zoom, as the macOS bridge's bounds do.
void bl_size(double *w, double *h) {
    *w = 0.0; *h = 0.0;
    HWND hw = our_window();
    if (!hw) return;
    RECT rc;
    if (!GetClientRect(hw, &rc)) return;
    double d = dpi_scale(hw);
    *w = (double)(rc.right - rc.left) / d;
    *h = (double)(rc.bottom - rc.top) / d;
}

static void center_in_work(HWND h) {
    RECT wr;
    if (!GetWindowRect(h, &wr)) return;
    HMONITOR mon = MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi;
    mi.cbSize = sizeof mi;
    if (!GetMonitorInfoW(mon, &mi)) return;
    int w = wr.right - wr.left, ht = wr.bottom - wr.top;
    int x = mi.rcWork.left + (mi.rcWork.right - mi.rcWork.left - w) / 2;
    int y = mi.rcWork.top + (mi.rcWork.bottom - mi.rcWork.top - ht) / 2;
    SetWindowPos(h, NULL, x, y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
}

// The toolkit's window class carries no icon; give the window the exe's (resource 1) for the
// title bar, the taskbar button and its hover picture.
static void setup_window_icon(HWND h) {
    HINSTANCE inst = GetModuleHandleW(NULL);
    if (!inst) return;
    int big_px = (int)(32.0 * dpi_scale(h) + 0.5);
    int small_px = (int)(16.0 * dpi_scale(h) + 0.5);
    HICON hi = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, big_px, big_px, LR_DEFAULTCOLOR);
    HICON hs = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, small_px, small_px, LR_DEFAULTCOLOR);
    if (hi) SendMessageW(h, WM_SETICON, ICON_BIG, (LPARAM)hi);
    if (hs) SendMessageW(h, WM_SETICON, ICON_SMALL, (LPARAM)hs);
}

void bl_setup_extra(HWND h) {
    // A dark caption bar suits the app's dark window; ignore it on older Windows.
    BOOL dark = TRUE;
    if (FAILED(DwmSetWindowAttribute(h, 20, &dark, sizeof dark))) DwmSetWindowAttribute(h, 19, &dark, sizeof dark);
    setup_window_icon(h);
    center_in_work(h);
    setup_taskbar(h);
}

int32_t bl_setup(uint64_t host) {
    atomic_store(&g_host, host);
    HWND h = our_window();
    if (!h) return 0;
    atomic_store(&g_hwnd, (uintptr_t)h);
    if (bl_testing != 1) bl_setup_extra(h);
    atomic_store(&g_visible, 1);
    return 1;
}

static BOOL CALLBACK other_window_cb(HWND h, LPARAM lp) {
    struct { const wchar_t *me; HWND found; } *c = (void *)lp;
    wchar_t cls[64];
    if (!GetClassNameW(h, cls, 64) || wcscmp(cls, L"BloodUiWindowClass") != 0) return TRUE;
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (!pid || pid == GetCurrentProcessId()) return TRUE;
    HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!p) return TRUE;
    wchar_t exe[1024];
    DWORD cap = 1024;
    BOOL ok = QueryFullProcessImageNameW(p, 0, exe, &cap);
    CloseHandle(p);
    if (!ok) return TRUE;
    const wchar_t *base = wcsrchr(exe, L'\\');
    base = base ? base + 1 : exe;
    if (_wcsicmp(base, c->me) != 0) return TRUE;
    c->found = h;
    return FALSE;
}

static void bring_other_front(void) {
    wchar_t exe[1024];
    DWORD n = GetModuleFileNameW(NULL, exe, 1024);
    if (n == 0 || n >= 1024) return;
    const wchar_t *base = wcsrchr(exe, L'\\');
    base = base ? base + 1 : exe;
    struct { const wchar_t *me; HWND found; } c = { base, NULL };
    EnumWindows(other_window_cb, (LPARAM)&c);
    if (!c.found) return;
    if (IsIconic(c.found)) ShowWindow(c.found, SW_RESTORE);
    else ShowWindow(c.found, SW_SHOW);
    SetForegroundWindow(c.found);
    BringWindowToTop(c.found);
}

static HANDLE g_once = NULL;
int32_t bl_alone(void) {
    if (g_once) return 1;
    HANDLE m = CreateMutexW(NULL, TRUE, L"Local\\Bloodify.SingleInstance");
    if (!m) return 1;
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(m);
        bring_other_front();
        return 0;
    }
    g_once = m;
    return 1;
}

void bl_lights(int32_t on) { (void)on; }
void bl_drag(int32_t twice) {
    HWND h = our_window();
    if (!h) return;
    if (twice) {
        ShowWindow(h, IsZoomed(h) ? SW_RESTORE : SW_MAXIMIZE);
        return;
    }
    ReleaseCapture();
    SendMessageW(h, WM_NCLBUTTONDOWN, (WPARAM)HTCAPTION, 0);
}
void bl_fullscreen(void) {
    uint64_t host = atomic_load(&g_host);
    if (host) blood_ui_toggle_fullscreen(host);
}
void bl_hide_pointer(void) {}
void bl_front(void) {
    HWND h = our_window();
    if (h) {
        if (IsIconic(h)) ShowWindow(h, SW_RESTORE);
        else ShowWindow(h, SW_SHOW);
        SetForegroundWindow(h);
        BringWindowToTop(h);
    }
    uint64_t host = atomic_load(&g_host);
    if (host) blood_ui_set_visible(host, 1);
    atomic_store(&g_visible, 1);
    if (bl_testing) bl_testing = 1;
    bl_wake();
}

// ---- clipboard, links, folders

void bl_copy(const uint8_t *s, uint64_t n) {
    wchar_t *w = wide_from_utf8(s, n);
    if (!w) return;
    size_t bytes = (wcslen(w) + 1) * sizeof(wchar_t);
    for (int tries = 0; tries < 10; tries++) {
        if (OpenClipboard(NULL)) {
            EmptyClipboard();
            HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes);
            if (mem) {
                void *dst = GlobalLock(mem);
                if (dst) {
                    memcpy(dst, w, bytes);
                    GlobalUnlock(mem);
                    if (!SetClipboardData(CF_UNICODETEXT, mem)) GlobalFree(mem);
                } else GlobalFree(mem);
            }
            CloseClipboard();
            break;
        }
        Sleep(10);
    }
    free(w);
}
int32_t bl_pid(void) { return (int32_t)GetCurrentProcessId(); }

// The last steps on the way to a song, and when: any thread may tell one.
typedef struct { double when; char *what; } Step;
static Step g_steps[40];
static size_t g_steps_next, g_steps_count;
static SRWLOCK g_steps_lock = SRWLOCK_INIT;
static double seconds_now(void) { return (double)GetTickCount64() / 1000.0; }

void bl_step(const uint8_t *s, uint64_t n) {
    if (n > 0x7fffffffu) n = 0x7fffffffu;
    char *tmp = malloc((size_t)n + 1);
    if (!tmp) return;
    if (n) memcpy(tmp, s, (size_t)n);
    tmp[n] = 0;
    char *b = tmp;
    while (*b == '+' || *b == ' ') b++;
    size_t len = strlen(b);
    while (len > 0 && (b[len - 1] == '+' || b[len - 1] == ' ')) b[--len] = 0;
    const char *ms = strstr(b, " ms: ");
    if (ms) b = (char *)ms + 5;
    len = strlen(b);
    char *what = malloc(len + 1);
    if (what) memcpy(what, b, len + 1);
    free(tmp);
    if (!what) return;
    AcquireSRWLockExclusive(&g_steps_lock);
    if (g_steps_count < 40) g_steps_count++;
    else free(g_steps[g_steps_next].what);
    g_steps[g_steps_next].when = seconds_now();
    g_steps[g_steps_next].what = what;
    g_steps_next = (g_steps_next + 1) % 40;
    ReleaseSRWLockExclusive(&g_steps_lock);
}

typedef struct { char *p; size_t n, cap; } Buf;
static void buf_reserve(Buf *b, size_t want) {
    if (want <= b->cap) return;
    size_t cap = b->cap ? b->cap : 256;
    while (cap < want) cap *= 2;
    char *p = realloc(b->p, cap);
    if (!p) return;
    b->p = p;
    b->cap = cap;
    if (b->n == 0) b->p[0] = 0;
}
static void buf_printf(Buf *b, const char *fmt, ...) {
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    int need = _vscprintf(fmt, ap);
    va_end(ap);
    if (need < 0) { va_end(ap2); return; }
    buf_reserve(b, b->n + (size_t)need + 1);
    if (b->cap > b->n) {
        vsnprintf(b->p + b->n, b->cap - b->n, fmt, ap2);
        b->n += (size_t)need;
        if (b->n >= b->cap) b->n = b->cap - 1;
        b->p[b->n] = 0;
    }
    va_end(ap2);
}

static void windows_version(ULONG *major, ULONG *minor, ULONG *build) {
    typedef LONG(WINAPI *RtlGetVersionFn)(OSVERSIONINFOW *);
    *major = 10; *minor = 0; *build = 0;
    HMODULE nt = GetModuleHandleW(L"ntdll.dll");
    if (!nt) return;
    RtlGetVersionFn fn = (RtlGetVersionFn)(void *)GetProcAddress(nt, "RtlGetVersion");
    if (!fn) return;
    OSVERSIONINFOW vi;
    memset(&vi, 0, sizeof vi);
    vi.dwOSVersionInfoSize = sizeof vi;
    if (fn(&vi) == 0) {
        *major = vi.dwMajorVersion; *minor = vi.dwMinorVersion; *build = vi.dwBuildNumber;
    }
}

// Only what helps: no names, no account, no songs.
void bl_details(const uint8_t *why, uint64_t n) {
    if (n > 0x7fffffffu) n = 0x7fffffffu;
    ULONG major, minor, build;
    windows_version(&major, &minor, &build);
    Buf b = { 0 };
    buf_printf(&b, "Bloodify 0.2.0, Windows %lu.%lu.%lu\n", (unsigned long)major, (unsigned long)minor, (unsigned long)build);
    if (b.p) {
        if (why && n) {
            buf_reserve(&b, b.n + (size_t)n + 2);
            if (b.cap > b.n + (size_t)n + 1) {
                memcpy(b.p + b.n, why, (size_t)n);
                b.n += (size_t)n;
                b.p[b.n++] = '\n';
                b.p[b.n] = 0;
            }
        } else {
            buf_printf(&b, "\n");
        }
    }
    UINT nd = waveOutGetNumDevs();
    if (nd > 0) {
        WAVEOUTCAPSW caps;
        memset(&caps, 0, sizeof caps);
        if (waveOutGetDevCapsW(WAVE_MAPPER, &caps, sizeof caps) == MMSYSERR_NOERROR) {
            wchar_t name[64];
            wcsncpy(name, caps.szPname, 63);
            name[63] = 0;
            char *u = utf8_from_wide(name, wcslen(name));
            buf_printf(&b, "Sound output: %s, %u devices\n", u ? u : "waveOut", (unsigned)nd);
            free(u);
        } else {
            buf_printf(&b, "Sound output: waveOut, %u devices\n", (unsigned)nd);
        }
    } else {
        buf_printf(&b, "Sound output: none\n");
    }
    buf_printf(&b, "Steps, in seconds before now:\n");
    double now = seconds_now();
    AcquireSRWLockExclusive(&g_steps_lock);
    size_t oldest = (g_steps_next + 40 - g_steps_count) % 40;
    for (size_t i = 0; i < g_steps_count; i++) {
        Step *st = &g_steps[(oldest + i) % 40];
        buf_printf(&b, "%8.1f  %s\n", now - st->when, st->what);
    }
    ReleaseSRWLockExclusive(&g_steps_lock);
    bl_copy((const uint8_t *)(b.p ? b.p : ""), (uint64_t)b.n);
    free(b.p);
}

void bl_reveal(const uint8_t *s, uint64_t n) {
    wchar_t *w = wide_from_utf8(s, n);
    if (!w) return;
    for (wchar_t *p = w; *p; p++) if (*p == L'/') *p = L'\\';
    size_t len = wcslen(w);
    size_t cap = len + 32;
    wchar_t *args = malloc(cap * sizeof(wchar_t));
    if (args) {
        swprintf(args, cap, L"/select,\"%ls\"", w);
        ShellExecuteW(NULL, L"open", L"explorer.exe", args, NULL, SW_SHOWNORMAL);
        free(args);
    }
    free(w);
}

typedef struct { wchar_t *url; } BrowseArg;
static unsigned __stdcall browse_thread(void *vp) {
    BrowseArg *a = vp;
    HRESULT hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    ShellExecuteW(NULL, L"open", a->url, NULL, NULL, SW_SHOWNORMAL);
    if (SUCCEEDED(hr)) CoUninitialize();
    free(a->url);
    free(a);
    return 0;
}
void bl_browse(const uint8_t *s, uint64_t n) {
    if (!s || n < 8) return;
    char pre[8];
    for (int i = 0; i < 8; i++) {
        char c = (char)s[i];
        pre[i] = (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
    }
    if (memcmp(pre, "https://", 8) != 0) return;
    wchar_t *w = wide_from_utf8(s, n);
    if (!w) return;
    BrowseArg *a = malloc(sizeof *a);
    if (!a) { free(w); return; }
    a->url = w;
    uintptr_t th = _beginthreadex(NULL, 0, browse_thread, a, 0, NULL);
    if (th) CloseHandle((HANDLE)th);
    else { free(w); free(a); }
}

typedef struct { HWND parent; } FolderArg;
static unsigned __stdcall folder_thread(void *vp) {
    FolderArg *arg = vp;
    HWND parent = arg->parent;
    free(arg);
    HRESULT init = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    IFileOpenDialog *dlg = NULL;
    HRESULT ci = CoCreateInstance(&CLSID_FileOpenDialog, NULL, CLSCTX_INPROC_SERVER, &IID_IFileOpenDialog, (void **)&dlg);
    if (SUCCEEDED(ci) && dlg) {
        DWORD opts = 0;
        if (SUCCEEDED(dlg->lpVtbl->GetOptions(dlg, &opts))) {
            opts |= FOS_PICKFOLDERS | FOS_ALLOWMULTISELECT | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST;
            dlg->lpVtbl->SetOptions(dlg, opts);
        }
        dlg->lpVtbl->SetTitle(dlg, L"Choose folders with songs");
        dlg->lpVtbl->SetOkButtonLabel(dlg, L"Add");
        if (SUCCEEDED(dlg->lpVtbl->Show(dlg, parent))) {
            IShellItemArray *items = NULL;
            if (SUCCEEDED(dlg->lpVtbl->GetResults(dlg, &items)) && items) {
                DWORD count = 0;
                items->lpVtbl->GetCount(items, &count);
                for (DWORD i = 0; i < count; i++) {
                    IShellItem *item = NULL;
                    if (SUCCEEDED(items->lpVtbl->GetItemAt(items, i, &item)) && item) {
                        PWSTR wp = NULL;
                        if (SUCCEEDED(item->lpVtbl->GetDisplayName(item, SIGDN_FILESYSPATH, &wp)) && wp) {
                            char *u = utf8_from_wide(wp, wcslen(wp));
                            if (u) { push_path(u); say(40, 0); }
                            CoTaskMemFree(wp);
                        }
                        item->lpVtbl->Release(item);
                    }
                }
                items->lpVtbl->Release(items);
            }
        }
        dlg->lpVtbl->Release(dlg);
    }
    if (SUCCEEDED(init)) CoUninitialize();
    return 0;
}
void bl_folder(void) {
    FolderArg *a = malloc(sizeof *a);
    if (!a) return;
    a->parent = our_window();
    uintptr_t th = _beginthreadex(NULL, 0, folder_thread, a, 0, NULL);
    if (th) CloseHandle((HANDLE)th);
    else free(a);
}

// While something plays, Windows must not put the machine to sleep.
void bl_busy(int32_t on) {
    SetThreadExecutionState(ES_CONTINUOUS | (on ? ES_SYSTEM_REQUIRED : 0));
}

// ---- the song's place: drawn inside the window on Windows, so nothing to overlay here

void bl_line(int32_t what, double at, double total, double wake, double zoom, const uint8_t *font, uint64_t n) {
    (void)what; (void)at; (void)total; (void)wake; (void)zoom; (void)font; (void)n;
}

// How far the pointer is from the window's lower edge, in points; -1 when it is not in the window.
double bl_pointer_up(void) {
    if (bl_testing) return bl_test_up;
    HWND h = our_window();
    if (!h) return -1.0;
    POINT pt;
    if (!GetCursorPos(&pt)) return -1.0;
    if (!ScreenToClient(h, &pt)) return -1.0;
    RECT rc;
    if (!GetClientRect(h, &rc)) return -1.0;
    LONG w = rc.right - rc.left, hgt = rc.bottom - rc.top;
    if (pt.x < 0 || pt.x >= w || pt.y < 0 || pt.y >= hgt) return -1.0;
    return (double)(hgt - pt.y) / dpi_scale(h);
}

// ---- textures the visuals are drawn on: none without a Metal device

int32_t bl_textures(uint64_t w, uint64_t h, uint64_t *out, uint64_t n) {
    (void)w; (void)h; (void)out; (void)n;
    return 0;
}
void bl_texture_free(uint64_t t) { (void)t; }

// The toolkit's Blood side still names this macOS hook; on Windows no texture can be bound.
uint64_t blood_mac_set_external_texture(uint64_t host, uint64_t slot, uint64_t kind, uint64_t object, uint64_t flags) {
    (void)host; (void)slot; (void)kind; (void)object; (void)flags;
    return 0;
}

// ---- itself

// The folder beside the program, when it carries fonts; "" so the app uses app/bloodify/fonts.
uint64_t bl_resources(uint8_t *out, uint64_t room) {
    wchar_t path[32768];
    DWORD n = GetModuleFileNameW(NULL, path, 32768);
    if (n == 0 || n >= 32768) return 0;
    wchar_t *slash = wcsrchr(path, L'\\');
    if (!slash) slash = wcsrchr(path, L'/');
    if (!slash) return 0;
    slash[1] = 0;
    size_t len = wcslen(path);
    if (len + 8 >= 32768) return 0;
    wcscat(path, L"fonts");
    DWORD attr = GetFileAttributesW(path);
    if (attr == INVALID_FILE_ATTRIBUTES || !(attr & FILE_ATTRIBUTE_DIRECTORY)) return 0;
    char *u = utf8_from_wide(path, wcslen(path));
    if (!u) return 0;
    size_t un = strlen(u);
    if (un > room) { free(u); return 0; }
    memcpy(out, u, un);
    free(u);
    return (uint64_t)un;
}

// Megabytes committed for this process, as Activity Monitor's footprint counts them, and the seconds of processor time so far.
double bl_memory(void) {
    PROCESS_MEMORY_COUNTERS_EX pmc;
    memset(&pmc, 0, sizeof pmc);
    if (!GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS *)&pmc, sizeof pmc)) return 0.0;
    return (double)pmc.PrivateUsage / 1048576.0;
}
static uint64_t filetime_u64(FILETIME f) {
    return ((uint64_t)f.dwHighDateTime << 32) | (uint64_t)f.dwLowDateTime;
}
double bl_cpu(void) {
    FILETIME created, exited, kernel, user;
    if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) return 0.0;
    return (double)(filetime_u64(kernel) + filetime_u64(user)) / 1e7;
}
// Memory that was freed but kept for later goes back to Windows; unlike EmptyWorkingSet, live pages stay resident.
void bl_give_back(void) { _heapmin(); }
// Everything is saved: the threads that wait for the network need not be waited for.
void bl_leave(void) { _exit(0); }
