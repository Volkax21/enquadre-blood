#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#ifndef WINVER
#define WINVER 0x0A00
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif

#include <windows.h>
#include <dwmapi.h>

#ifndef CAPTUREBLT
#define CAPTUREBLT 0x40000000UL
#endif

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 199901L
#define ENQUADRE_RESTRICT restrict
#elif defined(_MSC_VER)
#define ENQUADRE_RESTRICT __restrict
#else
#define ENQUADRE_RESTRICT
#endif

/* ------------------------------------------------------------------------- */
/* Event, key, and modifier constants (must match enquadre_wl.c / Blood ABI) */
/* ------------------------------------------------------------------------- */

#define WIN_MAX_MONITORS 64u
#define WIN_EV_CAP       256u
#define FT_CACHE_SIZE    512u

#define ENQ_EV_MOUSE_MOVE 1
#define ENQ_EV_MOUSE_DOWN 2
#define ENQ_EV_MOUSE_UP   3
#define ENQ_EV_KEY_DOWN   4
#define ENQ_EV_RESIZE     5
#define ENQ_EV_CLOSE      6

#define ENQ_KEY_ESC       1001
#define ENQ_KEY_ENTER     1002
#define ENQ_KEY_BACKSPACE 1003
#define ENQ_KEY_TAB       1004
#define ENQ_KEY_LEFT      1005
#define ENQ_KEY_RIGHT     1006
#define ENQ_KEY_UP        1007
#define ENQ_KEY_DOWN      1008
#define ENQ_KEY_DELETE    1009

#define ENQ_MOD_CTRL  1
#define ENQ_MOD_SHIFT 2
#define ENQ_MOD_ALT   4
#define ENQ_MOD_SUPER 8

/* ------------------------------------------------------------------------- */
/* Global state                                                              */
/* ------------------------------------------------------------------------- */

typedef struct {
    int32_t v[6];
} WinEvItem;

typedef struct {
    HWND hwnd;
    HDC mem_dc;
    HBITMAP dib_bmp;
    HGDIOBJ old_bmp;
    uint32_t *dib_pixels;
    uint32_t dib_w;
    uint32_t dib_h;
    bool has_frame;

    uint32_t cur_w;
    uint32_t cur_h;
    uint32_t min_w;
    uint32_t min_h;
    uint32_t cursor_kind;
    bool is_layer;
    bool configured;
    bool closed;
    int32_t capture_count;

    WinEvItem ev_ring[WIN_EV_CAP];
    size_t ev_head;
    size_t ev_count;
} WinState;

typedef struct {
    uint8_t *bgra;
    uint32_t width;
    uint32_t height;
} WinStagedFrame;

typedef struct {
    bool valid;
    uint32_t px_size;
    uint32_t codepoint;
    int32_t bitmap_left;
    int32_t bitmap_top;
    uint32_t width;
    uint32_t rows;
    int32_t advance_x;
    int32_t ascender;
    uint8_t *alpha;
} WinGlyphEntry;

typedef struct {
    bool initialized;
    bool failed;
    HDC hdc;
    HFONT font;
    HGDIOBJ old_font;
    uint32_t cur_px_size;
    int32_t cur_ascender;
    WinGlyphEntry cache[FT_CACHE_SIZE];
} WinTextState;

typedef struct {
    HMONITOR hmon;
    int32_t x;
    int32_t y;
    int32_t w;
    int32_t h;
    RECT rc_work;
    bool primary;
    char name[128];
} WinMonitorEntry;

static WinState g_win;
static WinStagedFrame g_staged;
static WinTextState g_ft;
static bool g_dpi_done = false;
static bool g_class_registered = false;
static HANDLE g_capture_mutex = NULL;

static const WCHAR g_win_class_name[] = L"EnquadreWinClass";

/* ------------------------------------------------------------------------- */
/* DPI awareness initialization                                              */
/* ------------------------------------------------------------------------- */

static void ensure_dpi(void) {
    if (g_dpi_done) {
        return;
    }
    g_dpi_done = true;

    typedef BOOL (WINAPI *SetDpiCtxFn)(HANDLE);
    HMODULE u32 = GetModuleHandleW(L"user32.dll");
    if (u32 != NULL) {
        FARPROC proc = GetProcAddress(u32, "SetProcessDpiAwarenessContext");
        if (proc != NULL) {
            SetDpiCtxFn fn = NULL;
            memcpy(&fn, &proc, sizeof(fn));
            /* DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 == (HANDLE)-4 */
            if (fn((HANDLE)(intptr_t)-4)) {
                return;
            }
            /* DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE == (HANDLE)-3 */
            if (fn((HANDLE)(intptr_t)-3)) {
                return;
            }
        }
    }
    (void)SetProcessDPIAware();
}

/* ------------------------------------------------------------------------- */
/* Small coordinate, UTF-8/UTF-16, and JSON builder helpers                  */
/* ------------------------------------------------------------------------- */

static int32_t lparam_x(LPARAM lp) {
    return (int32_t)(int16_t)(uint16_t)((uintptr_t)lp & 0xFFFFu);
}

static int32_t lparam_y(LPARAM lp) {
    return (int32_t)(int16_t)(uint16_t)(((uintptr_t)lp >> 16u) & 0xFFFFu);
}

static size_t wide_to_utf8(const WCHAR *ws, int wlen, char *out, size_t out_cap) {
    if (out == NULL || out_cap == 0u) {
        return 0u;
    }
    out[0] = '\0';
    if (ws == NULL || wlen == 0) {
        return 0u;
    }
    int max_bytes = out_cap > (size_t)INT32_MAX ? INT32_MAX : (int)(out_cap - 1u);
    if (max_bytes <= 0) {
        return 0u;
    }
    int n = WideCharToMultiByte(CP_UTF8, 0u, ws, wlen, out, max_bytes, NULL, NULL);
    if (n <= 0) {
        out[0] = '\0';
        return 0u;
    }
    if (wlen < 0 && n > 0 && out[n - 1] == '\0') {
        n--;
    }
    out[n] = '\0';
    return (size_t)n;
}

static void utf8_to_wide_buf(
    const uint8_t *src,
    size_t src_len,
    WCHAR *dst,
    int dst_cap,
    const WCHAR *fallback
) {
    if (dst == NULL || dst_cap <= 0) {
        return;
    }
    if (src != NULL && src_len > 0u) {
        int slen = src_len > (size_t)INT32_MAX ? INT32_MAX : (int)src_len;
        int n = MultiByteToWideChar(CP_UTF8, 0u, (const char *)src, slen, dst, dst_cap - 1);
        if (n > 0) {
            dst[n] = L'\0';
            return;
        }
    }
    if (fallback != NULL) {
        size_t flen = (size_t)lstrlenW(fallback);
        size_t copy = flen < (size_t)(dst_cap - 1) ? flen : (size_t)(dst_cap - 1);
        memcpy(dst, fallback, copy * sizeof(WCHAR));
        dst[copy] = L'\0';
    } else {
        dst[0] = L'\0';
    }
}

typedef struct {
    uint8_t *buf;
    size_t cap;
    size_t len;
    bool overflow;
} JsonBuf;

static void jbuf_append_bytes(JsonBuf *jb, const char *s, size_t n) {
    if (jb->overflow || n == 0u) {
        return;
    }
    if (n > jb->cap - jb->len) {
        jb->overflow = true;
        return;
    }
    memcpy(jb->buf + jb->len, s, n);
    jb->len += n;
}

static void jbuf_append_str(JsonBuf *jb, const char *s) {
    jbuf_append_bytes(jb, s, strlen(s));
}

static void jbuf_append_char(JsonBuf *jb, char c) {
    jbuf_append_bytes(jb, &c, 1u);
}

static void jbuf_append_i32(JsonBuf *jb, int32_t v) {
    char tmp[32];
    int n = snprintf(tmp, sizeof(tmp), "%d", (int)v);
    if (n > 0) {
        jbuf_append_bytes(jb, tmp, (size_t)n);
    }
}

static void jbuf_append_u32(JsonBuf *jb, uint32_t v) {
    char tmp[32];
    int n = snprintf(tmp, sizeof(tmp), "%u", (unsigned)v);
    if (n > 0) {
        jbuf_append_bytes(jb, tmp, (size_t)n);
    }
}

static void jbuf_append_json_str(JsonBuf *jb, const char *s, size_t n) {
    jbuf_append_char(jb, '"');
    for (size_t i = 0u; i < n; i++) {
        uint8_t c = (uint8_t)s[i];
        switch (c) {
        case '"':  jbuf_append_bytes(jb, "\\\"", 2u); break;
        case '\\': jbuf_append_bytes(jb, "\\\\", 2u); break;
        case '\b': jbuf_append_bytes(jb, "\\b", 2u);  break;
        case '\f': jbuf_append_bytes(jb, "\\f", 2u);  break;
        case '\n': jbuf_append_bytes(jb, "\\n", 2u);  break;
        case '\r': jbuf_append_bytes(jb, "\\r", 2u);  break;
        case '\t': jbuf_append_bytes(jb, "\\t", 2u);  break;
        default:
            if (c < 0x20u) {
                char esc[8];
                int en = snprintf(esc, sizeof(esc), "\\u%04x", (unsigned)c);
                if (en > 0) {
                    jbuf_append_bytes(jb, esc, (size_t)en);
                }
            } else {
                char ch = (char)c;
                jbuf_append_bytes(jb, &ch, 1u);
            }
            break;
        }
    }
    jbuf_append_char(jb, '"');
}

/* ------------------------------------------------------------------------- */
/* Monitor & window enumeration (`enquadre_hypr_ipc`)                        */
/* ------------------------------------------------------------------------- */

typedef struct {
    WinMonitorEntry *items;
    size_t cap;
    size_t count;
} MonEnumCtx;

static BOOL CALLBACK enum_mon_cb(HMONITOR hmon, HDC hdc, LPRECT lprc, LPARAM data) {
    (void)hdc;
    (void)lprc;
    MonEnumCtx *ctx = (MonEnumCtx *)data;
    if (ctx == NULL || ctx->count >= ctx->cap) {
        return FALSE;
    }

    MONITORINFOEXW mi;
    memset(&mi, 0, sizeof(mi));
    mi.cbSize = (DWORD)sizeof(mi);
    if (!GetMonitorInfoW(hmon, (LPMONITORINFO)&mi)) {
        return TRUE;
    }

    WinMonitorEntry *e = &ctx->items[ctx->count++];
    memset(e, 0, sizeof(*e));
    e->hmon = hmon;
    e->x = (int32_t)mi.rcMonitor.left;
    e->y = (int32_t)mi.rcMonitor.top;
    e->w = (int32_t)(mi.rcMonitor.right - mi.rcMonitor.left);
    e->h = (int32_t)(mi.rcMonitor.bottom - mi.rcMonitor.top);
    e->rc_work = mi.rcWork;
    e->primary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0u;
    (void)wide_to_utf8(mi.szDevice, -1, e->name, sizeof(e->name));
    if (e->name[0] == '\0') {
        snprintf(e->name, sizeof(e->name), "DISPLAY%u", (unsigned)ctx->count);
    }
    return TRUE;
}

static size_t enum_all_monitors(WinMonitorEntry *out, size_t cap) {
    MonEnumCtx ctx;
    ctx.items = out;
    ctx.cap = cap;
    ctx.count = 0u;
    (void)EnumDisplayMonitors(NULL, NULL, enum_mon_cb, (LPARAM)&ctx);
    return ctx.count;
}

static bool find_monitor_entry(
    const uint8_t *name_ptr,
    size_t name_len,
    WinMonitorEntry *out_entry
) {
    WinMonitorEntry mons[WIN_MAX_MONITORS];
    size_t count = enum_all_monitors(mons, WIN_MAX_MONITORS);
    if (count == 0u) {
        return false;
    }

    if (name_ptr != NULL && name_len > 0u) {
        for (size_t i = 0u; i < count; i++) {
            size_t nlen = strlen(mons[i].name);
            if (nlen == name_len && memcmp(mons[i].name, name_ptr, name_len) == 0) {
                *out_entry = mons[i];
                return true;
            }
        }
    }

    POINT pt;
    pt.x = 0;
    pt.y = 0;
    if (GetCursorPos(&pt)) {
        HMONITOR hcur = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
        for (size_t i = 0u; i < count; i++) {
            if (mons[i].hmon == hcur) {
                *out_entry = mons[i];
                return true;
            }
        }
    }

    for (size_t i = 0u; i < count; i++) {
        if (mons[i].primary) {
            *out_entry = mons[i];
            return true;
        }
    }

    *out_entry = mons[0];
    return true;
}

typedef struct {
    JsonBuf *jb;
    size_t count;
} WinEnumCtx;

static BOOL CALLBACK enum_win_cb(HWND hwnd, LPARAM data) {
    WinEnumCtx *ctx = (WinEnumCtx *)data;
    if (ctx == NULL || ctx->jb == NULL || ctx->jb->overflow) {
        return FALSE;
    }
    if (hwnd == g_win.hwnd) {
        return TRUE;
    }
    if (!IsWindowVisible(hwnd) || IsIconic(hwnd)) {
        return TRUE;
    }

    DWORD cloaked = 0u;
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, (DWORD)sizeof(cloaked))) &&
        cloaked != 0u) {
        return TRUE;
    }

    LONG_PTR ex_style = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if ((ex_style & WS_EX_TOOLWINDOW) != 0) {
        return TRUE;
    }

    WCHAR cls_w[128];
    cls_w[0] = L'\0';
    (void)GetClassNameW(hwnd, cls_w, (int)(sizeof(cls_w) / sizeof(cls_w[0])));
    if (lstrcmpW(cls_w, L"Progman") == 0 || lstrcmpW(cls_w, L"WorkerW") == 0) {
        return TRUE;
    }

    WCHAR title_w[512];
    title_w[0] = L'\0';
    int title_wlen = GetWindowTextW(hwnd, title_w, (int)(sizeof(title_w) / sizeof(title_w[0])));
    if (title_wlen <= 0 &&
        (lstrcmpW(cls_w, L"Shell_TrayWnd") == 0 ||
         lstrcmpW(cls_w, L"Shell_SecondaryTrayWnd") == 0 ||
         lstrcmpW(cls_w, L"Windows.UI.Core.CoreWindow") == 0)) {
        return TRUE;
    }

    RECT rc;
    memset(&rc, 0, sizeof(rc));
    if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &rc, (DWORD)sizeof(rc)))) {
        if (!GetWindowRect(hwnd, &rc)) {
            return TRUE;
        }
    }

    int32_t wx = (int32_t)rc.left;
    int32_t wy = (int32_t)rc.top;
    int32_t ww = (int32_t)(rc.right - rc.left);
    int32_t wh = (int32_t)(rc.bottom - rc.top);
    if (ww <= 0 || wh <= 0) {
        return TRUE;
    }

    char title_utf8[1536];
    size_t title_len = title_wlen > 0
        ? wide_to_utf8(title_w, title_wlen, title_utf8, sizeof(title_utf8))
        : 0u;

    if (ctx->count > 0u) {
        jbuf_append_char(ctx->jb, ',');
    }
    jbuf_append_str(ctx->jb, "{\"mapped\":true,\"hidden\":false,\"workspace\":{\"id\":1},\"at\":[");
    jbuf_append_i32(ctx->jb, wx);
    jbuf_append_char(ctx->jb, ',');
    jbuf_append_i32(ctx->jb, wy);
    jbuf_append_str(ctx->jb, "],\"size\":[");
    jbuf_append_i32(ctx->jb, ww);
    jbuf_append_char(ctx->jb, ',');
    jbuf_append_i32(ctx->jb, wh);
    jbuf_append_str(ctx->jb, "],\"title\":");
    jbuf_append_json_str(ctx->jb, title_utf8, title_len);
    jbuf_append_char(ctx->jb, '}');
    ctx->count++;
    return !ctx->jb->overflow;
}

int64_t enquadre_hypr_ipc(
    const uint8_t *sock_ptr,
    size_t sock_len,
    const uint8_t *req_ptr,
    size_t req_len,
    uint8_t *out_ptr,
    size_t out_cap
) {
    (void)sock_ptr;
    (void)sock_len;

    ensure_dpi();

    if (req_ptr == NULL || req_len == 0u) {
        return -1;
    }
    if (out_cap > 0u && out_ptr == NULL) {
        return -1;
    }

    JsonBuf jb;
    jb.buf = out_ptr;
    jb.cap = out_cap;
    jb.len = 0u;
    jb.overflow = false;

    if (req_len == 10u && memcmp(req_ptr, "j/monitors", 10u) == 0) {
        WinMonitorEntry mons[WIN_MAX_MONITORS];
        size_t count = enum_all_monitors(mons, WIN_MAX_MONITORS);

        POINT pt;
        pt.x = 0;
        pt.y = 0;
        HMONITOR active_mon = NULL;
        if (GetCursorPos(&pt)) {
            active_mon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
        }

        bool any_focused = false;
        for (size_t i = 0u; i < count; i++) {
            if (mons[i].hmon == active_mon) {
                any_focused = true;
                break;
            }
        }

        jbuf_append_char(&jb, '[');
        for (size_t i = 0u; i < count; i++) {
            bool focused = any_focused ? (mons[i].hmon == active_mon) : (i == 0u);
            if (i > 0u) {
                jbuf_append_char(&jb, ',');
            }
            jbuf_append_str(&jb, "{\"id\":");
            jbuf_append_u32(&jb, (uint32_t)i);
            jbuf_append_str(&jb, ",\"name\":");
            jbuf_append_json_str(&jb, mons[i].name, strlen(mons[i].name));
            jbuf_append_str(&jb, ",\"x\":");
            jbuf_append_i32(&jb, mons[i].x);
            jbuf_append_str(&jb, ",\"y\":");
            jbuf_append_i32(&jb, mons[i].y);
            jbuf_append_str(&jb, ",\"width\":");
            jbuf_append_i32(&jb, mons[i].w);
            jbuf_append_str(&jb, ",\"height\":");
            jbuf_append_i32(&jb, mons[i].h);
            jbuf_append_str(&jb, ",\"scale\":1.0,\"focused\":");
            jbuf_append_str(&jb, focused ? "true" : "false");
            jbuf_append_str(&jb, ",\"activeWorkspace\":{\"id\":1}}");
        }
        jbuf_append_char(&jb, ']');

        if (jb.overflow) {
            return -1;
        }
        return (int64_t)jb.len;
    }

    if (req_len == 9u && memcmp(req_ptr, "j/clients", 9u) == 0) {
        jbuf_append_char(&jb, '[');
        WinEnumCtx wctx;
        wctx.jb = &jb;
        wctx.count = 0u;
        (void)EnumWindows(enum_win_cb, (LPARAM)&wctx);
        jbuf_append_char(&jb, ']');

        if (jb.overflow) {
            return -1;
        }
        return (int64_t)jb.len;
    }

    return -1;
}

/* ------------------------------------------------------------------------- */
/* Native GDI Screen Capture (`enquadre_screencopy_*`)                       */
/* ------------------------------------------------------------------------- */

static void clear_staged(void) {
    if (g_staged.bgra != NULL) {
        free(g_staged.bgra);
    }
    memset(&g_staged, 0, sizeof(g_staged));
}

uint32_t enquadre_screencopy_start(
    const uint8_t *name_ptr,
    size_t name_len,
    uint32_t overlay_cursor,
    uint32_t *out_dims,
    size_t out_dims_len
) {
    ensure_dpi();
    clear_staged();

    if (out_dims == NULL || out_dims_len < 2u) {
        return 0u;
    }
    out_dims[0] = 0u;
    out_dims[1] = 0u;

    int32_t mx = 0;
    int32_t my = 0;
    int32_t mw = 0;
    int32_t mh = 0;

    WinMonitorEntry mon;
    if (find_monitor_entry(name_ptr, name_len, &mon)) {
        mx = mon.x;
        my = mon.y;
        mw = mon.w;
        mh = mon.h;
    } else {
        mx = 0;
        my = 0;
        mw = (int32_t)GetSystemMetrics(SM_CXSCREEN);
        mh = (int32_t)GetSystemMetrics(SM_CYSCREEN);
    }

    if (mw <= 0 || mh <= 0) {
        return 0u;
    }

    uint64_t nbytes64 = (uint64_t)(uint32_t)mw * (uint64_t)(uint32_t)mh * 4ULL;
    if (nbytes64 == 0ULL || nbytes64 > (uint64_t)SIZE_MAX) {
        return 0u;
    }

    HDC screen_dc = GetDC(NULL);
    if (screen_dc == NULL) {
        return 0u;
    }
    HDC mem_dc = CreateCompatibleDC(screen_dc);
    if (mem_dc == NULL) {
        ReleaseDC(NULL, screen_dc);
        return 0u;
    }

    BITMAPINFO bmi;
    memset(&bmi, 0, sizeof(bmi));
    bmi.bmiHeader.biSize = (DWORD)sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = (LONG)mw;
    bmi.bmiHeader.biHeight = -(LONG)mh; /* top-down */
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void *dib_bits = NULL;
    HBITMAP hbmp = CreateDIBSection(screen_dc, &bmi, DIB_RGB_COLORS, &dib_bits, NULL, 0u);
    if (hbmp == NULL || dib_bits == NULL) {
        if (hbmp != NULL) {
            DeleteObject(hbmp);
        }
        DeleteDC(mem_dc);
        ReleaseDC(NULL, screen_dc);
        return 0u;
    }

    HGDIOBJ old_bmp = SelectObject(mem_dc, hbmp);
    BOOL ok_blt = BitBlt(mem_dc, 0, 0, (int)mw, (int)mh, screen_dc, (int)mx, (int)my, SRCCOPY | CAPTUREBLT);

    if (ok_blt && overlay_cursor != 0u) {
        CURSORINFO ci;
        memset(&ci, 0, sizeof(ci));
        ci.cbSize = (DWORD)sizeof(ci);
        if (GetCursorInfo(&ci) && (ci.flags & CURSOR_SHOWING) != 0u && ci.hCursor != NULL) {
            ICONINFO ii;
            memset(&ii, 0, sizeof(ii));
            if (GetIconInfo(ci.hCursor, &ii)) {
                int cx = (int)ci.ptScreenPos.x - (int)mx - (int)ii.xHotspot;
                int cy = (int)ci.ptScreenPos.y - (int)my - (int)ii.yHotspot;
                (void)DrawIconEx(mem_dc, cx, cy, ci.hCursor, 0, 0, 0u, NULL, DI_NORMAL);
                if (ii.hbmMask != NULL) {
                    DeleteObject(ii.hbmMask);
                }
                if (ii.hbmColor != NULL) {
                    DeleteObject(ii.hbmColor);
                }
            }
        }
    }

    (void)GdiFlush();

    uint32_t ok = 0u;
    if (ok_blt) {
        uint8_t *staged = (uint8_t *)malloc((size_t)nbytes64);
        if (staged != NULL) {
            memcpy(staged, dib_bits, (size_t)nbytes64);
            g_staged.bgra = staged;
            g_staged.width = (uint32_t)mw;
            g_staged.height = (uint32_t)mh;
            out_dims[0] = (uint32_t)mw;
            out_dims[1] = (uint32_t)mh;
            ok = 1u;
        }
    }

    SelectObject(mem_dc, old_bmp);
    DeleteObject(hbmp);
    DeleteDC(mem_dc);
    ReleaseDC(NULL, screen_dc);
    return ok;
}

uint64_t enquadre_screencopy_take_rgba(uint8_t *dst_ptr, size_t dst_len) {
    if (g_staged.bgra == NULL || dst_ptr == NULL) {
        clear_staged();
        return 0ULL;
    }

    uint32_t w = g_staged.width;
    uint32_t h = g_staged.height;
    uint64_t expected = (uint64_t)w * (uint64_t)h * 4ULL;
    if (expected == 0ULL || (uint64_t)dst_len < expected) {
        clear_staged();
        return 0ULL;
    }

    size_t npix = (size_t)w * (size_t)h;
    const uint8_t * ENQUADRE_RESTRICT src = g_staged.bgra;
    uint8_t * ENQUADRE_RESTRICT dst = dst_ptr;
    for (size_t i = 0u; i < npix; i++) {
        size_t o = i * 4u;
        dst[o + 0u] = src[o + 2u];
        dst[o + 1u] = src[o + 1u];
        dst[o + 2u] = src[o + 0u];
        dst[o + 3u] = 255u;
    }

    clear_staged();
    return expected;
}

/* ------------------------------------------------------------------------- */
/* Event ring buffer, cursor, and DIB back-buffer helpers                    */
/* ------------------------------------------------------------------------- */

static void ev_push(int32_t kind, int32_t a, int32_t b, int32_t c, int32_t d, int32_t mods) {
    if (g_win.ev_count > 0u) {
        size_t last = (g_win.ev_head + g_win.ev_count - 1u) % WIN_EV_CAP;
        if (kind == ENQ_EV_MOUSE_MOVE && g_win.ev_ring[last].v[0] == ENQ_EV_MOUSE_MOVE) {
            g_win.ev_ring[last].v[1] = a;
            g_win.ev_ring[last].v[2] = b;
            g_win.ev_ring[last].v[5] = mods;
            return;
        }
        if (kind == ENQ_EV_RESIZE && g_win.ev_ring[last].v[0] == ENQ_EV_RESIZE) {
            g_win.ev_ring[last].v[1] = a;
            g_win.ev_ring[last].v[2] = b;
            return;
        }
    }
    if (g_win.ev_count == WIN_EV_CAP) {
        g_win.ev_head = (g_win.ev_head + 1u) % WIN_EV_CAP;
        g_win.ev_count--;
    }
    size_t tail = (g_win.ev_head + g_win.ev_count) % WIN_EV_CAP;
    g_win.ev_ring[tail].v[0] = kind;
    g_win.ev_ring[tail].v[1] = a;
    g_win.ev_ring[tail].v[2] = b;
    g_win.ev_ring[tail].v[3] = c;
    g_win.ev_ring[tail].v[4] = d;
    g_win.ev_ring[tail].v[5] = mods;
    g_win.ev_count++;
}

static HCURSOR load_cursor_by_kind(uint32_t kind) {
    LPCWSTR id = IDC_ARROW;
    switch (kind) {
    case 1u: id = IDC_CROSS; break;
    case 2u: id = IDC_HAND;  break;
    case 3u: id = IDC_IBEAM; break;
    default: id = IDC_ARROW; break;
    }
    return LoadCursorW(NULL, id);
}

static void destroy_dib(void) {
    if (g_win.mem_dc != NULL) {
        if (g_win.old_bmp != NULL) {
            SelectObject(g_win.mem_dc, g_win.old_bmp);
            g_win.old_bmp = NULL;
        }
        if (g_win.dib_bmp != NULL) {
            DeleteObject(g_win.dib_bmp);
            g_win.dib_bmp = NULL;
        }
        DeleteDC(g_win.mem_dc);
        g_win.mem_dc = NULL;
    } else if (g_win.dib_bmp != NULL) {
        DeleteObject(g_win.dib_bmp);
        g_win.dib_bmp = NULL;
    }
    g_win.dib_pixels = NULL;
    g_win.dib_w = 0u;
    g_win.dib_h = 0u;
    g_win.has_frame = false;
}

static bool ensure_dib(uint32_t w, uint32_t h) {
    if (w == 0u || h == 0u || w > (uint32_t)INT32_MAX || h > (uint32_t)INT32_MAX) {
        return false;
    }
    if (g_win.mem_dc != NULL && g_win.dib_bmp != NULL && g_win.dib_pixels != NULL &&
        g_win.dib_w == w && g_win.dib_h == h) {
        return true;
    }

    uint64_t size64 = (uint64_t)w * (uint64_t)h * 4ULL;
    if (size64 == 0ULL || size64 > (uint64_t)INT32_MAX) {
        return false;
    }

    destroy_dib();

    HDC ref_dc = g_win.hwnd != NULL ? GetDC(g_win.hwnd) : GetDC(NULL);
    if (ref_dc == NULL) {
        return false;
    }
    HDC mem_dc = CreateCompatibleDC(ref_dc);
    if (mem_dc == NULL) {
        ReleaseDC(g_win.hwnd, ref_dc);
        return false;
    }

    BITMAPINFO bmi;
    memset(&bmi, 0, sizeof(bmi));
    bmi.bmiHeader.biSize = (DWORD)sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = (LONG)w;
    bmi.bmiHeader.biHeight = -(LONG)h; /* top-down */
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void *bits = NULL;
    HBITMAP bmp = CreateDIBSection(ref_dc, &bmi, DIB_RGB_COLORS, &bits, NULL, 0u);
    ReleaseDC(g_win.hwnd, ref_dc);
    if (bmp == NULL || bits == NULL) {
        if (bmp != NULL) {
            DeleteObject(bmp);
        }
        DeleteDC(mem_dc);
        return false;
    }

    g_win.mem_dc = mem_dc;
    g_win.dib_bmp = bmp;
    g_win.old_bmp = SelectObject(mem_dc, bmp);
    g_win.dib_pixels = (uint32_t *)bits;
    g_win.dib_w = w;
    g_win.dib_h = h;
    g_win.has_frame = false;
    return true;
}

static void blit_dib_to_window(uint32_t w, uint32_t h) {
    if (g_win.hwnd == NULL || g_win.mem_dc == NULL || g_win.dib_bmp == NULL) {
        return;
    }
    g_win.has_frame = true;
    HDC hdc = GetDC(g_win.hwnd);
    if (hdc != NULL) {
        (void)BitBlt(hdc, 0, 0, (int)w, (int)h, g_win.mem_dc, 0, 0, SRCCOPY);
        ReleaseDC(g_win.hwnd, hdc);
    }
}

/* ------------------------------------------------------------------------- */
/* Keyboard & Window Procedure                                               */
/* ------------------------------------------------------------------------- */

static int32_t query_mods(void) {
    int32_t m = 0;
    if ((GetKeyState(VK_CONTROL) & 0x8000) != 0) {
        m |= ENQ_MOD_CTRL;
    }
    if ((GetKeyState(VK_SHIFT) & 0x8000) != 0) {
        m |= ENQ_MOD_SHIFT;
    }
    if ((GetKeyState(VK_MENU) & 0x8000) != 0) {
        m |= ENQ_MOD_ALT;
    }
    if (((GetKeyState(VK_LWIN) | GetKeyState(VK_RWIN)) & 0x8000) != 0) {
        m |= ENQ_MOD_SUPER;
    }
    return m;
}

static int32_t map_vk_to_keycode(UINT vk) {
    switch (vk) {
    case VK_ESCAPE: return ENQ_KEY_ESC;
    case VK_RETURN: return ENQ_KEY_ENTER;
    case VK_BACK:   return ENQ_KEY_BACKSPACE;
    case VK_TAB:    return ENQ_KEY_TAB;
    case VK_LEFT:   return ENQ_KEY_LEFT;
    case VK_RIGHT:  return ENQ_KEY_RIGHT;
    case VK_UP:     return ENQ_KEY_UP;
    case VK_DOWN:   return ENQ_KEY_DOWN;
    case VK_DELETE: return ENQ_KEY_DELETE;
    case VK_SPACE:  return ' ';
    default:
        break;
    }
    if (vk >= (UINT)'A' && vk <= (UINT)'Z') {
        return (int32_t)('a' + (vk - (UINT)'A'));
    }
    if (vk >= (UINT)'0' && vk <= (UINT)'9') {
        return (int32_t)vk;
    }
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) {
        return (int32_t)('0' + (vk - VK_NUMPAD0));
    }
    return 0;
}

static void handle_mouse_button(HWND hwnd, LPARAM lParam, int32_t btn, bool down) {
    if (down) {
        if (g_win.capture_count == 0) {
            (void)SetCapture(hwnd);
        }
        g_win.capture_count++;
    } else if (g_win.capture_count > 0) {
        g_win.capture_count--;
        if (g_win.capture_count == 0) {
            (void)ReleaseCapture();
        }
    }
    ev_push(down ? ENQ_EV_MOUSE_DOWN : ENQ_EV_MOUSE_UP, lparam_x(lParam), lparam_y(lParam), btn, 0, query_mods());
}

static LRESULT CALLBACK enquadre_wnd_proc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_ERASEBKGND:
        return 1;

    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);
        if (hdc != NULL) {
            int pw = ps.rcPaint.right - ps.rcPaint.left;
            int ph = ps.rcPaint.bottom - ps.rcPaint.top;
            if (g_win.mem_dc != NULL && g_win.dib_bmp != NULL && g_win.has_frame && pw > 0 && ph > 0) {
                (void)BitBlt(
                    hdc,
                    ps.rcPaint.left,
                    ps.rcPaint.top,
                    pw,
                    ph,
                    g_win.mem_dc,
                    ps.rcPaint.left,
                    ps.rcPaint.top,
                    SRCCOPY
                );
            } else if (pw > 0 && ph > 0) {
                HBRUSH br = CreateSolidBrush(RGB(18, 18, 22));
                if (br != NULL) {
                    FillRect(hdc, &ps.rcPaint, br);
                    DeleteObject(br);
                }
            }
        }
        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_SETCURSOR:
        if (LOWORD(lParam) == HTCLIENT) {
            SetCursor(load_cursor_by_kind(g_win.cursor_kind));
            return TRUE;
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);

    case WM_MOUSEMOVE:
        ev_push(ENQ_EV_MOUSE_MOVE, lparam_x(lParam), lparam_y(lParam), 0, 0, query_mods());
        return 0;

    case WM_LBUTTONDOWN:
        handle_mouse_button(hwnd, lParam, 1, true);
        return 0;

    case WM_LBUTTONUP:
        handle_mouse_button(hwnd, lParam, 1, false);
        return 0;

    case WM_RBUTTONDOWN:
        handle_mouse_button(hwnd, lParam, 2, true);
        return 0;

    case WM_RBUTTONUP:
        handle_mouse_button(hwnd, lParam, 2, false);
        return 0;

    case WM_MBUTTONDOWN:
        handle_mouse_button(hwnd, lParam, 3, true);
        return 0;

    case WM_MBUTTONUP:
        handle_mouse_button(hwnd, lParam, 3, false);
        return 0;

    case WM_CAPTURECHANGED:
        g_win.capture_count = 0;
        return 0;

    case WM_KEYDOWN:
    case WM_SYSKEYDOWN: {
        UINT vk = (UINT)wParam;
        int32_t mods = query_mods();

        /* Let Windows process Alt+F4 cleanly so it dispatches WM_CLOSE. */
        if (msg == WM_SYSKEYDOWN && vk == VK_F4 && (mods & ENQ_MOD_ALT) != 0) {
            return DefWindowProcW(hwnd, msg, wParam, lParam);
        }

        int32_t key_code = map_vk_to_keycode(vk);
        uint32_t cp = 0u;

        if ((mods & (ENQ_MOD_CTRL | ENQ_MOD_ALT | ENQ_MOD_SUPER)) == 0) {
            BYTE kbd[256];
            if (GetKeyboardState(kbd)) {
                UINT scan = (UINT)(((uintptr_t)lParam >> 16u) & 0xFFu);
                WCHAR wbuf[4];
                memset(wbuf, 0, sizeof(wbuf));
                int n = ToUnicode(vk, scan, kbd, wbuf, 4, 0u);
                if (n == 1) {
                    cp = (uint32_t)wbuf[0];
                } else if (n >= 2) {
                    uint32_t w0 = (uint32_t)wbuf[0];
                    uint32_t w1 = (uint32_t)wbuf[1];
                    if (w0 >= 0xD800u && w0 <= 0xDBFFu && w1 >= 0xDC00u && w1 <= 0xDFFFu) {
                        cp = 0x10000u + ((w0 - 0xD800u) << 10u) + (w1 - 0xDC00u);
                    } else {
                        cp = w0;
                    }
                }
                if (cp < 0x20u || cp == 0x7Fu) {
                    cp = 0u;
                }
            }
        }

        if (key_code == 0 && cp >= 0x20u && cp <= 0x7Eu) {
            if (cp >= (uint32_t)'A' && cp <= (uint32_t)'Z') {
                key_code = (int32_t)(cp + 32u);
            } else {
                key_code = (int32_t)cp;
            }
        }

        if (key_code != 0 || cp != 0u) {
            ev_push(ENQ_EV_KEY_DOWN, key_code, (int32_t)cp, 0, 0, mods);
        }
        return 0;
    }

    case WM_GETMINMAXINFO:
        if (!g_win.is_layer && (g_win.min_w > 0u || g_win.min_h > 0u)) {
            MINMAXINFO *mmi = (MINMAXINFO *)lParam;
            RECT rc;
            rc.left = 0;
            rc.top = 0;
            rc.right = (LONG)(g_win.min_w > 0u ? g_win.min_w : 1u);
            rc.bottom = (LONG)(g_win.min_h > 0u ? g_win.min_h : 1u);
            DWORD st = (DWORD)GetWindowLongPtrW(hwnd, GWL_STYLE);
            DWORD ex = (DWORD)GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
            if (st == 0u) {
                st = WS_OVERLAPPEDWINDOW;
                ex = WS_EX_APPWINDOW;
            }
            (void)AdjustWindowRectEx(&rc, st, FALSE, ex);
            if (g_win.min_w > 0u) {
                mmi->ptMinTrackSize.x = rc.right - rc.left;
            }
            if (g_win.min_h > 0u) {
                mmi->ptMinTrackSize.y = rc.bottom - rc.top;
            }
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);

    case WM_SIZE:
        if (wParam != SIZE_MINIMIZED) {
            uint32_t nw = (uint32_t)LOWORD(lParam);
            uint32_t nh = (uint32_t)HIWORD(lParam);
            if (nw > 0u && nh > 0u) {
                bool changed = g_win.configured && (nw != g_win.cur_w || nh != g_win.cur_h);
                g_win.cur_w = nw;
                g_win.cur_h = nh;
                if (changed) {
                    ev_push(ENQ_EV_RESIZE, (int32_t)nw, (int32_t)nh, 0, 0, 0);
                }
            }
        }
        return 0;

    case WM_CLOSE:
        g_win.closed = true;
        ev_push(ENQ_EV_CLOSE, 0, 0, 0, 0, 0);
        return 0;

    case WM_DESTROY:
        if (!g_win.closed) {
            g_win.closed = true;
            ev_push(ENQ_EV_CLOSE, 0, 0, 0, 0, 0);
        }
        return 0;

    default:
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

static bool ensure_window_class(void) {
    if (g_class_registered) {
        return true;
    }
    WNDCLASSEXW wc;
    memset(&wc, 0, sizeof(wc));
    wc.cbSize = (UINT)sizeof(wc);
    wc.style = CS_OWNDC;
    wc.lpfnWndProc = enquadre_wnd_proc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.lpszClassName = g_win_class_name;

    if (RegisterClassExW(&wc) == 0u && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        return false;
    }
    g_class_registered = true;
    return true;
}

/* ------------------------------------------------------------------------- */
/* Text cache cleanup declaration (used by enquadre_wl_close)                */
/* ------------------------------------------------------------------------- */

static void ft_cleanup(void);

/* ------------------------------------------------------------------------- */
/* Exported windowing API (`enquadre_wl_*`)                                  */
/* ------------------------------------------------------------------------- */

void enquadre_wl_close(void) {
    if (g_win.capture_count > 0) {
        (void)ReleaseCapture();
        g_win.capture_count = 0;
    }
    destroy_dib();
    if (g_win.hwnd != NULL) {
        HWND hwnd = g_win.hwnd;
        g_win.hwnd = NULL;
        g_win.closed = true;
        DestroyWindow(hwnd);
    }
    ft_cleanup();
    memset(&g_win, 0, sizeof(g_win));
}

uint32_t enquadre_wl_open_layer(
    const uint8_t *output_ptr,
    size_t output_len,
    const uint8_t *ns_ptr,
    size_t ns_len,
    uint32_t width,
    uint32_t height
) {
    (void)ns_ptr;
    (void)ns_len;

    ensure_dpi();
    enquadre_wl_close();

    if (!ensure_window_class()) {
        return 0u;
    }

    int32_t mx = 0;
    int32_t my = 0;
    int32_t mw = (int32_t)width;
    int32_t mh = (int32_t)height;

    WinMonitorEntry mon;
    if (find_monitor_entry(output_ptr, output_len, &mon) && mon.w > 0 && mon.h > 0) {
        mx = mon.x;
        my = mon.y;
        mw = mon.w;
        mh = mon.h;
    } else if (mw <= 0 || mh <= 0) {
        mw = (int32_t)GetSystemMetrics(SM_CXSCREEN);
        mh = (int32_t)GetSystemMetrics(SM_CYSCREEN);
    }

    if (mw <= 0 || mh <= 0) {
        return 0u;
    }

    g_win.is_layer = true;
    g_win.cursor_kind = 1u; /* crosshair */
    g_win.cur_w = (uint32_t)mw;
    g_win.cur_h = (uint32_t)mh;

    DWORD style = WS_POPUP | WS_VISIBLE;
    DWORD ex_style = WS_EX_TOPMOST | WS_EX_TOOLWINDOW;

    HWND hwnd = CreateWindowExW(
        ex_style,
        g_win_class_name,
        L"Enquadre",
        style,
        (int)mx,
        (int)my,
        (int)mw,
        (int)mh,
        NULL,
        NULL,
        GetModuleHandleW(NULL),
        NULL
    );
    if (hwnd == NULL) {
        enquadre_wl_close();
        return 0u;
    }

    g_win.hwnd = hwnd;

    RECT cr;
    if (GetClientRect(hwnd, &cr)) {
        int32_t cw = (int32_t)(cr.right - cr.left);
        int32_t ch = (int32_t)(cr.bottom - cr.top);
        if (cw > 0 && ch > 0) {
            g_win.cur_w = (uint32_t)cw;
            g_win.cur_h = (uint32_t)ch;
        }
    }

    if (!ensure_dib(g_win.cur_w, g_win.cur_h)) {
        enquadre_wl_close();
        return 0u;
    }

    g_win.configured = true;
    (void)SetWindowPos(hwnd, HWND_TOPMOST, (int)mx, (int)my, (int)mw, (int)mh, SWP_SHOWWINDOW);
    (void)ShowWindow(hwnd, SW_SHOW);
    (void)SetForegroundWindow(hwnd);
    (void)SetFocus(hwnd);
    return 1u;
}

uint32_t enquadre_wl_open_xdg(
    const uint8_t *title_ptr,
    size_t title_len,
    const uint8_t *app_id_ptr,
    size_t app_id_len,
    uint32_t width,
    uint32_t height,
    uint32_t min_w,
    uint32_t min_h
) {
    (void)app_id_ptr;
    (void)app_id_len;

    ensure_dpi();
    enquadre_wl_close();

    if (!ensure_window_class()) {
        return 0u;
    }

    uint32_t req_w = width > 0u ? width : 960u;
    uint32_t req_h = height > 0u ? height : 640u;

    DWORD style = WS_OVERLAPPEDWINDOW | WS_VISIBLE;
    DWORD ex_style = WS_EX_APPWINDOW;

    RECT wr;
    wr.left = 0;
    wr.top = 0;
    wr.right = (LONG)req_w;
    wr.bottom = (LONG)req_h;
    (void)AdjustWindowRectEx(&wr, style, FALSE, ex_style);

    int32_t outer_w = (int32_t)(wr.right - wr.left);
    int32_t outer_h = (int32_t)(wr.bottom - wr.top);

    RECT work;
    work.left = 0;
    work.top = 0;
    work.right = GetSystemMetrics(SM_CXSCREEN);
    work.bottom = GetSystemMetrics(SM_CYSCREEN);

    WinMonitorEntry mon;
    if (find_monitor_entry(NULL, 0u, &mon)) {
        work = mon.rc_work;
    }

    int32_t work_w = (int32_t)(work.right - work.left);
    int32_t work_h = (int32_t)(work.bottom - work.top);
    if (work_w > 0 && outer_w > work_w) {
        outer_w = work_w;
    }
    if (work_h > 0 && outer_h > work_h) {
        outer_h = work_h;
    }

    int32_t pos_x = (int32_t)work.left + (work_w - outer_w) / 2;
    int32_t pos_y = (int32_t)work.top + (work_h - outer_h) / 2;
    if (pos_x < (int32_t)work.left) {
        pos_x = (int32_t)work.left;
    }
    if (pos_y < (int32_t)work.top) {
        pos_y = (int32_t)work.top;
    }

    WCHAR title_w[256];
    utf8_to_wide_buf(title_ptr, title_len, title_w, (int)(sizeof(title_w) / sizeof(title_w[0])), L"Enquadre");

    g_win.is_layer = false;
    g_win.cursor_kind = 0u; /* default arrow */
    g_win.min_w = min_w;
    g_win.min_h = min_h;
    g_win.cur_w = req_w;
    g_win.cur_h = req_h;

    HWND hwnd = CreateWindowExW(
        ex_style,
        g_win_class_name,
        title_w,
        style,
        (int)pos_x,
        (int)pos_y,
        (int)outer_w,
        (int)outer_h,
        NULL,
        NULL,
        GetModuleHandleW(NULL),
        NULL
    );
    if (hwnd == NULL) {
        enquadre_wl_close();
        return 0u;
    }

    g_win.hwnd = hwnd;

    BOOL dark = TRUE;
    (void)DwmSetWindowAttribute(
        hwnd,
        20u /* DWMWA_USE_IMMERSIVE_DARK_MODE */,
        &dark,
        (DWORD)sizeof(dark)
    );

    RECT cr;
    if (GetClientRect(hwnd, &cr)) {
        int32_t cw = (int32_t)(cr.right - cr.left);
        int32_t ch = (int32_t)(cr.bottom - cr.top);
        if (cw > 0 && ch > 0) {
            g_win.cur_w = (uint32_t)cw;
            g_win.cur_h = (uint32_t)ch;
        }
    }

    if (!ensure_dib(g_win.cur_w, g_win.cur_h)) {
        enquadre_wl_close();
        return 0u;
    }

    g_win.configured = true;
    (void)ShowWindow(hwnd, SW_SHOW);
    (void)SetForegroundWindow(hwnd);
    (void)SetFocus(hwnd);
    return 1u;
}

void enquadre_wl_set_cursor(uint32_t kind) {
    g_win.cursor_kind = kind;
    if (g_win.hwnd != NULL) {
        POINT pt;
        if (GetCursorPos(&pt) && WindowFromPoint(pt) == g_win.hwnd) {
            RECT cr;
            if (GetClientRect(g_win.hwnd, &cr)) {
                POINT cpt = pt;
                if (ScreenToClient(g_win.hwnd, &cpt) && PtInRect(&cr, cpt)) {
                    SetCursor(load_cursor_by_kind(kind));
                }
            }
        }
    }
}

void enquadre_wl_get_size(uint32_t *out_dims, size_t len) {
    if (out_dims == NULL) {
        return;
    }
    if (len >= 1u) {
        out_dims[0] = g_win.cur_w;
    }
    if (len >= 2u) {
        out_dims[1] = g_win.cur_h;
    }
    if (len >= 3u) {
        out_dims[2] = 1000u;
    }
}

uint32_t enquadre_wl_present_rgba(
    const uint8_t *rgba_ptr,
    size_t rgba_len,
    uint32_t w,
    uint32_t h
) {
    if (g_win.hwnd == NULL || rgba_ptr == NULL || w == 0u || h == 0u) {
        return 0u;
    }
    uint64_t expected = (uint64_t)w * (uint64_t)h * 4ULL;
    if ((uint64_t)rgba_len < expected) {
        return 0u;
    }
    if (!ensure_dib(w, h)) {
        return 0u;
    }

    size_t npix = (size_t)w * (size_t)h;
    uint32_t * ENQUADRE_RESTRICT dst = g_win.dib_pixels;
    const uint8_t * ENQUADRE_RESTRICT src = rgba_ptr;
    for (size_t i = 0u; i < npix; i++) {
        size_t o = i * 4u;
        dst[i] = 0xFF000000u |
                 ((uint32_t)src[o + 0u] << 16u) |
                 ((uint32_t)src[o + 1u] << 8u) |
                 (uint32_t)src[o + 2u];
    }

    blit_dib_to_window(w, h);
    return 1u;
}

static void fill_argb_rect(
    uint32_t *fb,
    uint32_t fb_w,
    uint32_t fb_h,
    int32_t rx,
    int32_t ry,
    int32_t rw,
    int32_t rh,
    uint32_t color
) {
    if (rw <= 0 || rh <= 0) {
        return;
    }
    int32_t x0 = rx < 0 ? 0 : rx;
    int32_t y0 = ry < 0 ? 0 : ry;
    int64_t x1_64 = (int64_t)rx + (int64_t)rw;
    int64_t y1_64 = (int64_t)ry + (int64_t)rh;
    int32_t x1 = x1_64 > (int64_t)fb_w ? (int32_t)fb_w : (int32_t)x1_64;
    int32_t y1 = y1_64 > (int64_t)fb_h ? (int32_t)fb_h : (int32_t)y1_64;
    if (x0 >= x1 || y0 >= y1) {
        return;
    }
    for (int32_t y = y0; y < y1; y++) {
        uint32_t *row = fb + (size_t)y * (size_t)fb_w;
        for (int32_t x = x0; x < x1; x++) {
            row[x] = color;
        }
    }
}

static void blit_rgba_over_argb(
    uint32_t *fb,
    uint32_t fb_w,
    uint32_t fb_h,
    int32_t dx,
    int32_t dy,
    const uint8_t *src_rgba,
    uint32_t sw,
    uint32_t sh
) {
    int32_t sx0 = dx < 0 ? -dx : 0;
    int32_t sy0 = dy < 0 ? -dy : 0;
    int32_t sx1 = (int32_t)sw;
    int32_t sy1 = (int32_t)sh;
    if ((int64_t)dx + (int64_t)sx1 > (int64_t)fb_w) {
        sx1 = (int32_t)((int64_t)fb_w - (int64_t)dx);
    }
    if ((int64_t)dy + (int64_t)sy1 > (int64_t)fb_h) {
        sy1 = (int32_t)((int64_t)fb_h - (int64_t)dy);
    }
    if (sx0 >= sx1 || sy0 >= sy1) {
        return;
    }

    for (int32_t sy = sy0; sy < sy1; sy++) {
        uint32_t *dst_row = fb + (size_t)(dy + sy) * (size_t)fb_w;
        const uint8_t *src_row = src_rgba + (size_t)sy * (size_t)sw * 4u;
        for (int32_t sx = sx0; sx < sx1; sx++) {
            size_t o = (size_t)sx * 4u;
            uint32_t a = src_row[o + 3u];
            if (a == 0u) {
                continue;
            }
            uint32_t sr = src_row[o + 0u];
            uint32_t sg = src_row[o + 1u];
            uint32_t sb = src_row[o + 2u];
            int32_t px = dx + sx;
            if (a == 255u) {
                dst_row[px] = 0xFF000000u | (sr << 16u) | (sg << 8u) | sb;
            } else {
                uint32_t inv = 255u - a;
                uint32_t d = dst_row[px];
                uint32_t dr = (d >> 16u) & 0xFFu;
                uint32_t dg = (d >> 8u) & 0xFFu;
                uint32_t db = d & 0xFFu;
                uint32_t r = (sr * a + dr * inv + 127u) / 255u;
                uint32_t g = (sg * a + dg * inv + 127u) / 255u;
                uint32_t b = (sb * a + db * inv + 127u) / 255u;
                dst_row[px] = 0xFF000000u | (r << 16u) | (g << 8u) | b;
            }
        }
    }
}

uint32_t enquadre_wl_present_capture(
    const uint8_t *src_rgba,
    size_t src_len,
    uint32_t src_w,
    uint32_t src_h,
    uint32_t win_w,
    uint32_t win_h,
    const int32_t *params,
    size_t params_len,
    const uint8_t *mag_rgba,
    size_t mag_len,
    const uint8_t *bar_rgba,
    size_t bar_len
) {
    if (g_win.hwnd == NULL || src_rgba == NULL || params == NULL || params_len < 13u ||
        src_w == 0u || src_h == 0u || win_w == 0u || win_h == 0u) {
        return 0u;
    }
    uint64_t expected_src = (uint64_t)src_w * (uint64_t)src_h * 4ULL;
    if ((uint64_t)src_len < expected_src) {
        return 0u;
    }
    if (!ensure_dib(win_w, win_h)) {
        return 0u;
    }

    int32_t sel_x   = params[0];
    int32_t sel_y   = params[1];
    int32_t sel_w   = params[2];
    int32_t sel_h   = params[3];
    int32_t has_sel = params[4];
    int32_t mag_x   = params[5];
    int32_t mag_y   = params[6];
    int32_t mag_w   = params[7];
    int32_t mag_h   = params[8];
    int32_t bar_x   = params[9];
    int32_t bar_y   = params[10];
    int32_t bar_w   = params[11];
    int32_t bar_h   = params[12];

    bool active_sel = (has_sel != 0 && sel_w > 0 && sel_h > 0);
    uint32_t dim = (has_sel == 2) ? 164u : 124u;

    uint32_t sx0 = 0u, sy0 = 0u, sx1 = 0u, sy1 = 0u;
    if (active_sel) {
        int32_t cx0 = sel_x < 0 ? 0 : sel_x;
        int32_t cy0 = sel_y < 0 ? 0 : sel_y;
        int64_t cx1 = (int64_t)sel_x + (int64_t)sel_w;
        int64_t cy1 = (int64_t)sel_y + (int64_t)sel_h;
        if (cx1 > (int64_t)win_w) {
            cx1 = (int64_t)win_w;
        }
        if (cy1 > (int64_t)win_h) {
            cy1 = (int64_t)win_h;
        }
        if (cx0 < cx1 && cy0 < cy1) {
            sx0 = (uint32_t)cx0;
            sy0 = (uint32_t)cy0;
            sx1 = (uint32_t)cx1;
            sy1 = (uint32_t)cy1;
        } else {
            active_sel = false;
        }
    }

    uint32_t * ENQUADRE_RESTRICT fb = g_win.dib_pixels;

    if (src_w == win_w && src_h == win_h) {
        for (uint32_t y = 0u; y < win_h; y++) {
            uint32_t * ENQUADRE_RESTRICT dst_row = fb + (size_t)y * (size_t)win_w;
            const uint8_t * ENQUADRE_RESTRICT src_row = src_rgba + (size_t)y * (size_t)src_w * 4u;
            if (!active_sel || y < sy0 || y >= sy1) {
                for (uint32_t x = 0u; x < win_w; x++) {
                    size_t o = (size_t)x * 4u;
                    uint32_t r = ((uint32_t)src_row[o + 0u] * dim) >> 8u;
                    uint32_t g = ((uint32_t)src_row[o + 1u] * dim) >> 8u;
                    uint32_t b = ((uint32_t)src_row[o + 2u] * dim) >> 8u;
                    dst_row[x] = 0xFF000000u | (r << 16u) | (g << 8u) | b;
                }
            } else {
                for (uint32_t x = 0u; x < sx0; x++) {
                    size_t o = (size_t)x * 4u;
                    uint32_t r = ((uint32_t)src_row[o + 0u] * dim) >> 8u;
                    uint32_t g = ((uint32_t)src_row[o + 1u] * dim) >> 8u;
                    uint32_t b = ((uint32_t)src_row[o + 2u] * dim) >> 8u;
                    dst_row[x] = 0xFF000000u | (r << 16u) | (g << 8u) | b;
                }
                for (uint32_t x = sx0; x < sx1; x++) {
                    size_t o = (size_t)x * 4u;
                    dst_row[x] = 0xFF000000u |
                                 ((uint32_t)src_row[o + 0u] << 16u) |
                                 ((uint32_t)src_row[o + 1u] << 8u) |
                                 (uint32_t)src_row[o + 2u];
                }
                for (uint32_t x = sx1; x < win_w; x++) {
                    size_t o = (size_t)x * 4u;
                    uint32_t r = ((uint32_t)src_row[o + 0u] * dim) >> 8u;
                    uint32_t g = ((uint32_t)src_row[o + 1u] * dim) >> 8u;
                    uint32_t b = ((uint32_t)src_row[o + 2u] * dim) >> 8u;
                    dst_row[x] = 0xFF000000u | (r << 16u) | (g << 8u) | b;
                }
            }
        }
    } else {
        for (uint32_t y = 0u; y < win_h; y++) {
            uint32_t sy = (uint32_t)(((uint64_t)y * (uint64_t)src_h) / (uint64_t)win_h);
            uint32_t * ENQUADRE_RESTRICT dst_row = fb + (size_t)y * (size_t)win_w;
            const uint8_t * ENQUADRE_RESTRICT src_row = src_rgba + (size_t)sy * (size_t)src_w * 4u;
            bool in_y = active_sel && y >= sy0 && y < sy1;
            for (uint32_t x = 0u; x < win_w; x++) {
                uint32_t sx = (uint32_t)(((uint64_t)x * (uint64_t)src_w) / (uint64_t)win_w);
                size_t o = (size_t)sx * 4u;
                if (in_y && x >= sx0 && x < sx1) {
                    dst_row[x] = 0xFF000000u |
                                 ((uint32_t)src_row[o + 0u] << 16u) |
                                 ((uint32_t)src_row[o + 1u] << 8u) |
                                 (uint32_t)src_row[o + 2u];
                } else {
                    uint32_t r = ((uint32_t)src_row[o + 0u] * dim) >> 8u;
                    uint32_t g = ((uint32_t)src_row[o + 1u] * dim) >> 8u;
                    uint32_t b = ((uint32_t)src_row[o + 2u] * dim) >> 8u;
                    dst_row[x] = 0xFF000000u | (r << 16u) | (g << 8u) | b;
                }
            }
        }
    }

    if (active_sel) {
        uint32_t border_col = (has_sel == 2) ? 0xFF7DD3FCu : 0xFFF4F5F7u;
        /* 2px crisp border around selection */
        fill_argb_rect(fb, win_w, win_h, sel_x, sel_y, sel_w, 2, border_col);
        fill_argb_rect(fb, win_w, win_h, sel_x, sel_y + sel_h - 2, sel_w, 2, border_col);
        fill_argb_rect(fb, win_w, win_h, sel_x, sel_y, 2, sel_h, border_col);
        fill_argb_rect(fb, win_w, win_h, sel_x + sel_w - 2, sel_y, 2, sel_h, border_col);

        if (has_sel == 1) {
            /* 6x6 corner handles */
            fill_argb_rect(fb, win_w, win_h, sel_x - 3, sel_y - 3, 6, 6, 0xFFF4F5F7u);
            fill_argb_rect(fb, win_w, win_h, sel_x + sel_w - 3, sel_y - 3, 6, 6, 0xFFF4F5F7u);
            fill_argb_rect(fb, win_w, win_h, sel_x - 3, sel_y + sel_h - 3, 6, 6, 0xFFF4F5F7u);
            fill_argb_rect(fb, win_w, win_h, sel_x + sel_w - 3, sel_y + sel_h - 3, 6, 6, 0xFFF4F5F7u);
        }
    }

    if (mag_rgba != NULL && mag_w > 0 && mag_h > 0 &&
        (uint64_t)mag_len >= (uint64_t)(uint32_t)mag_w * (uint64_t)(uint32_t)mag_h * 4ULL) {
        blit_rgba_over_argb(fb, win_w, win_h, mag_x, mag_y, mag_rgba, (uint32_t)mag_w, (uint32_t)mag_h);
    }

    if (bar_rgba != NULL && bar_w > 0 && bar_h > 0 &&
        (uint64_t)bar_len >= (uint64_t)(uint32_t)bar_w * (uint64_t)(uint32_t)bar_h * 4ULL) {
        blit_rgba_over_argb(fb, win_w, win_h, bar_x, bar_y, bar_rgba, (uint32_t)bar_w, (uint32_t)bar_h);
    }

    blit_dib_to_window(win_w, win_h);
    return 1u;
}

static void pump_win_messages(void) {
    MSG msg;
    while (PeekMessageW(&msg, NULL, 0u, 0u, PM_REMOVE)) {
        if (msg.message == WM_QUIT) {
            g_win.closed = true;
            ev_push(ENQ_EV_CLOSE, 0, 0, 0, 0, 0);
            break;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

uint32_t enquadre_wl_poll_events(int32_t *out_ev, size_t out_len, int32_t wait_ms) {
    if (g_win.hwnd == NULL || out_ev == NULL || out_len < 6u) {
        return 0u;
    }

    pump_win_messages();

    if (g_win.ev_count == 0u && wait_ms != 0) {
        DWORD timeout = wait_ms < 0 ? INFINITE : (DWORD)wait_ms;
        DWORD wr = MsgWaitForMultipleObjects(0u, NULL, FALSE, timeout, QS_ALLINPUT);
        if (wr == WAIT_OBJECT_0) {
            pump_win_messages();
        }
    }

    size_t max_ev = out_len / 6u;
    size_t written = 0u;
    while (written < max_ev && g_win.ev_count > 0u) {
        const WinEvItem *it = &g_win.ev_ring[g_win.ev_head];
        memcpy(out_ev + written * 6u, it->v, 6u * sizeof(int32_t));
        g_win.ev_head = (g_win.ev_head + 1u) % WIN_EV_CAP;
        g_win.ev_count--;
        written++;
    }
    return (uint32_t)written;
}

/* ------------------------------------------------------------------------- */
/* Win32 GDI anti-aliased text rasterizer (`enquadre_ft_*`)                  */
/* ------------------------------------------------------------------------- */

static void ft_cleanup(void) {
    for (size_t i = 0u; i < FT_CACHE_SIZE; i++) {
        if (g_ft.cache[i].alpha != NULL) {
            free(g_ft.cache[i].alpha);
            g_ft.cache[i].alpha = NULL;
        }
        g_ft.cache[i].valid = false;
    }
    if (g_ft.hdc != NULL) {
        if (g_ft.old_font != NULL) {
            SelectObject(g_ft.hdc, g_ft.old_font);
            g_ft.old_font = NULL;
        }
        if (g_ft.font != NULL) {
            DeleteObject(g_ft.font);
            g_ft.font = NULL;
        }
        DeleteDC(g_ft.hdc);
        g_ft.hdc = NULL;
    } else if (g_ft.font != NULL) {
        DeleteObject(g_ft.font);
        g_ft.font = NULL;
    }
    memset(&g_ft, 0, sizeof(g_ft));
}

static bool ft_ensure_init(void) {
    if (g_ft.initialized) {
        return true;
    }
    if (g_ft.failed) {
        return false;
    }
    g_ft.hdc = CreateCompatibleDC(NULL);
    if (g_ft.hdc == NULL) {
        g_ft.failed = true;
        return false;
    }
    g_ft.initialized = true;
    return true;
}

static bool ft_set_px_size(uint32_t px_size) {
    if (px_size == 0u || px_size > 1024u) {
        return false;
    }
    if (g_ft.cur_px_size == px_size && g_ft.font != NULL) {
        return true;
    }

    HFONT hf = CreateFontW(
        -(int)px_size,
        0,
        0,
        0,
        FW_NORMAL,
        FALSE,
        FALSE,
        FALSE,
        DEFAULT_CHARSET,
        OUT_TT_PRECIS,
        CLIP_DEFAULT_PRECIS,
        ANTIALIASED_QUALITY,
        DEFAULT_PITCH | FF_SWISS,
        L"Segoe UI"
    );
    if (hf == NULL) {
        return false;
    }

    HGDIOBJ prev = SelectObject(g_ft.hdc, hf);
    if (g_ft.old_font == NULL) {
        g_ft.old_font = prev;
    }
    if (g_ft.font != NULL) {
        DeleteObject(g_ft.font);
    }
    g_ft.font = hf;
    g_ft.cur_px_size = px_size;

    TEXTMETRICW tm;
    memset(&tm, 0, sizeof(tm));
    if (GetTextMetricsW(g_ft.hdc, &tm)) {
        int32_t asc = (int32_t)tm.tmAscent - (int32_t)(tm.tmInternalLeading / 2);
        g_ft.cur_ascender = asc > 0 ? asc : (int32_t)((px_size * 4u) / 5u);
    } else {
        g_ft.cur_ascender = (int32_t)((px_size * 4u) / 5u);
    }
    return true;
}

static const WinGlyphEntry *ft_get_glyph(uint32_t px_size, uint32_t cp) {
    uint32_t idx = ((px_size * 2654435761u) ^ (cp * 2246822519u)) & (FT_CACHE_SIZE - 1u);
    WinGlyphEntry *e = &g_ft.cache[idx];
    if (e->valid && e->px_size == px_size && e->codepoint == cp) {
        return e;
    }

    if (!ft_set_px_size(px_size)) {
        return NULL;
    }

    UINT uchar = cp <= 0xFFFFu ? (UINT)cp : (UINT)0xFFFDu;
    MAT2 mat2;
    memset(&mat2, 0, sizeof(mat2));
    mat2.eM11.value = 1;
    mat2.eM22.value = 1;

    GLYPHMETRICS gm;
    memset(&gm, 0, sizeof(gm));
    DWORD needed = GetGlyphOutlineW(g_ft.hdc, uchar, GGO_GRAY8_BITMAP, &gm, 0u, NULL, &mat2);
    if (needed == GDI_ERROR) {
        memset(&gm, 0, sizeof(gm));
        if (GetGlyphOutlineW(g_ft.hdc, uchar, GGO_METRICS, &gm, 0u, NULL, &mat2) == GDI_ERROR) {
            return NULL;
        }
        needed = 0u;
    }

    free(e->alpha);
    e->alpha = NULL;

    uint32_t w = 0u;
    uint32_t h = 0u;

    if (needed > 0u && gm.gmBlackBoxX > 0u && gm.gmBlackBoxY > 0u) {
        uint8_t *raw = (uint8_t *)malloc((size_t)needed);
        if (raw == NULL) {
            e->valid = false;
            return NULL;
        }
        DWORD got = GetGlyphOutlineW(g_ft.hdc, uchar, GGO_GRAY8_BITMAP, &gm, needed, raw, &mat2);
        if (got == GDI_ERROR) {
            free(raw);
            e->valid = false;
            return NULL;
        }

        w = (uint32_t)gm.gmBlackBoxX;
        h = (uint32_t)gm.gmBlackBoxY;
        uint32_t stride = (w + 3u) & ~3u;
        if ((uint64_t)stride * (uint64_t)h <= (uint64_t)got) {
            e->alpha = (uint8_t *)malloc((size_t)w * (size_t)h);
            if (e->alpha == NULL) {
                free(raw);
                e->valid = false;
                return NULL;
            }
            for (uint32_t row = 0u; row < h; row++) {
                const uint8_t *src_row = raw + (size_t)row * (size_t)stride;
                uint8_t *dst_row = e->alpha + (size_t)row * (size_t)w;
                for (uint32_t col = 0u; col < w; col++) {
                    uint32_t g = src_row[col];
                    if (g > 64u) {
                        g = 64u;
                    }
                    dst_row[col] = (uint8_t)((g * 255u + 32u) / 64u);
                }
            }
        } else {
            w = 0u;
            h = 0u;
        }
        free(raw);
    }

    e->valid = true;
    e->px_size = px_size;
    e->codepoint = cp;
    e->bitmap_left = (int32_t)gm.gmptGlyphOrigin.x;
    e->bitmap_top = (int32_t)gm.gmptGlyphOrigin.y;
    e->width = w;
    e->rows = h;
    e->advance_x = (int32_t)gm.gmCellIncX;
    e->ascender = g_ft.cur_ascender;
    return e;
}

static uint32_t utf8_next(const uint8_t *s, size_t len, size_t *pos) {
    if (*pos >= len) {
        return 0u;
    }
    uint8_t b0 = s[*pos];
    if (b0 < 0x80u) {
        (*pos) += 1u;
        return (uint32_t)b0;
    }
    if ((b0 & 0xE0u) == 0xC0u && *pos + 1u < len) {
        uint8_t b1 = s[*pos + 1u];
        if ((b1 & 0xC0u) == 0x80u) {
            (*pos) += 2u;
            return (((uint32_t)(b0 & 0x1Fu)) << 6u) | (uint32_t)(b1 & 0x3Fu);
        }
    } else if ((b0 & 0xF0u) == 0xE0u && *pos + 2u < len) {
        uint8_t b1 = s[*pos + 1u];
        uint8_t b2 = s[*pos + 2u];
        if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u) {
            (*pos) += 3u;
            return (((uint32_t)(b0 & 0x0Fu)) << 12u) |
                   (((uint32_t)(b1 & 0x3Fu)) << 6u) |
                   (uint32_t)(b2 & 0x3Fu);
        }
    } else if ((b0 & 0xF8u) == 0xF0u && *pos + 3u < len) {
        uint8_t b1 = s[*pos + 1u];
        uint8_t b2 = s[*pos + 2u];
        uint8_t b3 = s[*pos + 3u];
        if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u && (b3 & 0xC0u) == 0x80u) {
            (*pos) += 4u;
            return (((uint32_t)(b0 & 0x07u)) << 18u) |
                   (((uint32_t)(b1 & 0x3Fu)) << 12u) |
                   (((uint32_t)(b2 & 0x3Fu)) << 6u) |
                   (uint32_t)(b3 & 0x3Fu);
        }
    }
    (*pos) += 1u;
    return 0xFFFDu;
}

uint32_t enquadre_ft_measure(const uint8_t *text_ptr, size_t text_len, uint32_t px_size) {
    if (text_ptr == NULL || text_len == 0u || px_size == 0u) {
        return 0u;
    }
    if (!ft_ensure_init()) {
        return 0u;
    }
    int64_t total = 0;
    size_t pos = 0u;
    while (pos < text_len) {
        uint32_t cp = utf8_next(text_ptr, text_len, &pos);
        const WinGlyphEntry *g = ft_get_glyph(px_size, cp);
        if (g != NULL && g->advance_x > 0) {
            total += (int64_t)g->advance_x;
        }
    }
    return total > 0 ? (uint32_t)total : 0u;
}

void enquadre_ft_draw(
    uint8_t *rgba_ptr,
    size_t rgba_len,
    uint32_t img_w,
    uint32_t img_h,
    int32_t x,
    int32_t y,
    const uint8_t *text_ptr,
    size_t text_len,
    uint32_t px_size,
    uint32_t rgba_color
) {
    if (rgba_ptr == NULL || text_ptr == NULL || text_len == 0u ||
        img_w == 0u || img_h == 0u || px_size == 0u) {
        return;
    }
    uint64_t expected = (uint64_t)img_w * (uint64_t)img_h * 4ULL;
    if ((uint64_t)rgba_len < expected) {
        return;
    }
    uint32_t cr = (rgba_color >> 24u) & 0xFFu;
    uint32_t cg = (rgba_color >> 16u) & 0xFFu;
    uint32_t cb = (rgba_color >> 8u) & 0xFFu;
    uint32_t ca = rgba_color & 0xFFu;
    if (ca == 0u) {
        return;
    }
    if (!ft_ensure_init()) {
        return;
    }

    int32_t pen_x = x;
    size_t pos = 0u;
    while (pos < text_len) {
        uint32_t cp = utf8_next(text_ptr, text_len, &pos);
        const WinGlyphEntry *g = ft_get_glyph(px_size, cp);
        if (g == NULL) {
            continue;
        }
        int32_t baseline_y = y + g->ascender;
        int32_t gx0 = pen_x + g->bitmap_left;
        int32_t gy0 = baseline_y - g->bitmap_top;

        if (g->alpha != NULL && g->width > 0u && g->rows > 0u) {
            for (uint32_t row = 0u; row < g->rows; row++) {
                int32_t py = gy0 + (int32_t)row;
                if (py < 0 || py >= (int32_t)img_h) {
                    continue;
                }
                const uint8_t *alpha_row = g->alpha + (size_t)row * (size_t)g->width;
                uint8_t *dst_row = rgba_ptr + (size_t)py * (size_t)img_w * 4u;
                for (uint32_t col = 0u; col < g->width; col++) {
                    int32_t px = gx0 + (int32_t)col;
                    if (px < 0 || px >= (int32_t)img_w) {
                        continue;
                    }
                    uint32_t cov = alpha_row[col];
                    if (cov == 0u) {
                        continue;
                    }
                    uint32_t sa = (cov * ca + 127u) / 255u;
                    if (sa == 0u) {
                        continue;
                    }
                    uint8_t *dst = dst_row + (size_t)px * 4u;
                    uint32_t da = dst[3];
                    uint32_t inv_sa = 255u - sa;
                    if (da == 255u) {
                        dst[0] = (uint8_t)((cr * sa + (uint32_t)dst[0] * inv_sa + 127u) / 255u);
                        dst[1] = (uint8_t)((cg * sa + (uint32_t)dst[1] * inv_sa + 127u) / 255u);
                        dst[2] = (uint8_t)((cb * sa + (uint32_t)dst[2] * inv_sa + 127u) / 255u);
                        dst[3] = 255u;
                    } else if (da == 0u) {
                        dst[0] = (uint8_t)cr;
                        dst[1] = (uint8_t)cg;
                        dst[2] = (uint8_t)cb;
                        dst[3] = (uint8_t)sa;
                    } else {
                        uint32_t da_term = (da * inv_sa + 127u) / 255u;
                        uint32_t out_a = sa + da_term;
                        if (out_a > 255u) {
                            out_a = 255u;
                        }
                        if (out_a > 0u) {
                            dst[0] = (uint8_t)((cr * sa + (uint32_t)dst[0] * da_term + out_a / 2u) / out_a);
                            dst[1] = (uint8_t)((cg * sa + (uint32_t)dst[1] * da_term + out_a / 2u) / out_a);
                            dst[2] = (uint8_t)((cb * sa + (uint32_t)dst[2] * da_term + out_a / 2u) / out_a);
                            dst[3] = (uint8_t)out_a;
                        }
                    }
                }
            }
        }
        pen_x += g->advance_x;
    }
}

/* ------------------------------------------------------------------------- */
/* Platform helpers (`enquadre_platform_*`)                                  */
/* ------------------------------------------------------------------------- */

static bool open_clipboard_retry(void) {
    for (int attempt = 0; attempt < 5; attempt++) {
        if (OpenClipboard(NULL)) {
            return true;
        }
        Sleep(5u);
    }
    return false;
}

uint32_t enquadre_platform_copy_image(
    const uint8_t *png_ptr,
    size_t png_len,
    const uint8_t *rgba_ptr,
    size_t rgba_len,
    uint32_t w,
    uint32_t h
) {
    bool has_png = (png_ptr != NULL && png_len > 0u);
    uint64_t pixel_bytes64 = (uint64_t)w * (uint64_t)h * 4ULL;
    bool has_rgba = (rgba_ptr != NULL && w > 0u && h > 0u &&
                     w <= (uint32_t)INT32_MAX && h <= (uint32_t)INT32_MAX &&
                     pixel_bytes64 > 0ULL &&
                     pixel_bytes64 <= (uint64_t)rgba_len &&
                     pixel_bytes64 <= (uint64_t)UINT32_MAX - (uint64_t)sizeof(BITMAPINFOHEADER));

    if (!has_png && !has_rgba) {
        return 0u;
    }
    if (!open_clipboard_retry()) {
        return 0u;
    }
    if (!EmptyClipboard()) {
        CloseClipboard();
        return 0u;
    }

    bool any_ok = false;

    if (has_png) {
        UINT fmt_png = RegisterClipboardFormatW(L"PNG");
        if (fmt_png != 0u) {
            HGLOBAL hpng = GlobalAlloc(GMEM_MOVEABLE, (SIZE_T)png_len);
            if (hpng != NULL) {
                void *dst = GlobalLock(hpng);
                if (dst != NULL) {
                    memcpy(dst, png_ptr, png_len);
                    GlobalUnlock(hpng);
                    if (SetClipboardData(fmt_png, hpng) != NULL) {
                        any_ok = true;
                        hpng = NULL;
                    }
                }
                if (hpng != NULL) {
                    GlobalFree(hpng);
                }
            }
        }
    }

    if (has_rgba) {
        size_t total_size = sizeof(BITMAPINFOHEADER) + (size_t)pixel_bytes64;
        HGLOBAL hdib = GlobalAlloc(GMEM_MOVEABLE, (SIZE_T)total_size);
        if (hdib != NULL) {
            uint8_t *dst = (uint8_t *)GlobalLock(hdib);
            if (dst != NULL) {
                BITMAPINFOHEADER bih;
                memset(&bih, 0, sizeof(bih));
                bih.biSize = (DWORD)sizeof(BITMAPINFOHEADER);
                bih.biWidth = (LONG)w;
                bih.biHeight = (LONG)h; /* bottom-up for broadest app compatibility */
                bih.biPlanes = 1;
                bih.biBitCount = 32;
                bih.biCompression = BI_RGB;
                bih.biSizeImage = (DWORD)pixel_bytes64;
                memcpy(dst, &bih, sizeof(bih));

                uint8_t *pixels = dst + sizeof(bih);
                size_t row_bytes = (size_t)w * 4u;
                for (uint32_t y = 0u; y < h; y++) {
                    const uint8_t *src_row = rgba_ptr + (size_t)(h - 1u - y) * row_bytes;
                    uint8_t *dst_row = pixels + (size_t)y * row_bytes;
                    for (uint32_t x = 0u; x < w; x++) {
                        size_t o = (size_t)x * 4u;
                        dst_row[o + 0u] = src_row[o + 2u];
                        dst_row[o + 1u] = src_row[o + 1u];
                        dst_row[o + 2u] = src_row[o + 0u];
                        dst_row[o + 3u] = src_row[o + 3u];
                    }
                }

                GlobalUnlock(hdib);
                if (SetClipboardData(CF_DIB, hdib) != NULL) {
                    any_ok = true;
                    hdib = NULL;
                }
            }
            if (hdib != NULL) {
                GlobalFree(hdib);
            }
        }
    }

    CloseClipboard();
    return any_ok ? 1u : 0u;
}

uint32_t enquadre_platform_copy_text(const uint8_t *text_ptr, size_t text_len) {
    if (text_len > 0u && text_ptr == NULL) {
        return 0u;
    }

    int wlen = 0;
    if (text_len > 0u) {
        if (text_len > (size_t)INT32_MAX) {
            return 0u;
        }
        wlen = MultiByteToWideChar(CP_UTF8, 0u, (const char *)text_ptr, (int)text_len, NULL, 0);
        if (wlen <= 0) {
            return 0u;
        }
    }

    size_t alloc_bytes = ((size_t)wlen + 1u) * sizeof(WCHAR);
    HGLOBAL hmem = GlobalAlloc(GMEM_MOVEABLE, (SIZE_T)alloc_bytes);
    if (hmem == NULL) {
        return 0u;
    }

    WCHAR *wbuf = (WCHAR *)GlobalLock(hmem);
    if (wbuf == NULL) {
        GlobalFree(hmem);
        return 0u;
    }
    if (wlen > 0) {
        int written = MultiByteToWideChar(CP_UTF8, 0u, (const char *)text_ptr, (int)text_len, wbuf, wlen);
        if (written <= 0) {
            GlobalUnlock(hmem);
            GlobalFree(hmem);
            return 0u;
        }
        wbuf[written] = L'\0';
    } else {
        wbuf[0] = L'\0';
    }
    GlobalUnlock(hmem);

    if (!open_clipboard_retry()) {
        GlobalFree(hmem);
        return 0u;
    }
    if (!EmptyClipboard()) {
        CloseClipboard();
        GlobalFree(hmem);
        return 0u;
    }
    if (SetClipboardData(CF_UNICODETEXT, hmem) == NULL) {
        CloseClipboard();
        GlobalFree(hmem);
        return 0u;
    }

    CloseClipboard();
    return 1u;
}

uint64_t enquadre_platform_timestamp(uint8_t *out_ptr, size_t out_cap) {
    if (out_ptr == NULL || out_cap == 0u) {
        return 0ULL;
    }
    SYSTEMTIME st;
    GetLocalTime(&st);

    char tmp[64];
    int n = snprintf(
        tmp,
        sizeof(tmp),
        "Enquadre %04u-%02u-%02u %02u.%02u.%02u",
        (unsigned)st.wYear,
        (unsigned)st.wMonth,
        (unsigned)st.wDay,
        (unsigned)st.wHour,
        (unsigned)st.wMinute,
        (unsigned)st.wSecond
    );
    if (n <= 0 || (size_t)n > out_cap) {
        return 0ULL;
    }
    memcpy(out_ptr, tmp, (size_t)n);
    return (uint64_t)n;
}

void enquadre_platform_sleep_ms(uint32_t ms) {
    Sleep((DWORD)ms);
}

uint32_t enquadre_platform_try_capture_lock(void) {
    if (g_capture_mutex != NULL) {
        return 1u;
    }
    HANDLE h = CreateMutexW(NULL, FALSE, L"Local\\EnquadreBloodCaptureLock");
    if (h == NULL) {
        return 0u;
    }
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(h);
        return 0u;
    }
    g_capture_mutex = h;
    return 1u;
}

void enquadre_platform_release_capture_lock(void) {
    if (g_capture_mutex != NULL) {
        CloseHandle(g_capture_mutex);
        g_capture_mutex = NULL;
    }
}
