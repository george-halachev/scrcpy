#include "titlebar.h"

#ifdef _WIN32

#include <assert.h>
#include <stdint.h>
#include <string.h>
#include <wchar.h>
#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <uxtheme.h>
#include <SDL3/SDL_events.h>
#include <SDL3/SDL_properties.h>

#include "events.h"
#include "util/log.h"

#ifndef WM_DPICHANGED
# define WM_DPICHANGED 0x02E0
#endif
#ifndef WM_GETDPISCALEDSIZE
# define WM_GETDPISCALEDSIZE 0x02E4
#endif

// Posted on leaving fullscreen, to restore the windowed rectangle
#define SC_WM_RESTORE_RECT (WM_APP + 0x51)

// Windows 11 "tall" title bar height, in pixels at 100%
#define TITLEBAR_HEIGHT 48

#define COLOR_BG 0x202020
#define COLOR_HOVER 0x2D2D2D
#define COLOR_PRESSED 0x292929
#define COLOR_CLOSE_HOVER 0xC42B1C
#define COLOR_CLOSE_PRESSED 0xB0281C
#define COLOR_TEXT 0xFFFFFF
#define COLOR_TEXT_INACTIVE 0x8C8C8C
#define COLOR_TOGGLE_ON 0x60CDFF
#define COLOR_TOGGLE_OFF 0x8C8C8C
#define COLOR_TOGGLE_OFF_HOVER 0xC8C8C8
#define COLOR_SLIDER_RAIL 0x8A8A8A
#define COLOR_SLIDER_THUMB 0x454545
#define COLOR_SEGMENTS 0x2B2B2B
#define COLOR_SEGMENT_HOVER 0x363636
#define COLOR_SEGMENT_ON 0x3A3A3A

typedef UINT (WINAPI *GetDpiForWindow_fn)(HWND);
typedef BOOL (WINAPI *AdjustWindowRectExForDpi_fn)(LPRECT, DWORD, BOOL, DWORD,
                                                   UINT);
typedef int (WINAPI *GetSystemMetricsForDpi_fn)(int, UINT);

// Buttons, from left to right (the toggles first, in the order of enum
// sc_titlebar_toggle)
enum {
    B_NONE = -1,
    B_AUDIO,
    B_SCREEN_OFF,
    B_LOCK,
    B_PORTRAIT,
    B_LANDSCAPE,
    B_MIN,
    B_MAX,
    B_CLOSE,
    B_COUNT,
};

// The volume slider, outside of tb.buttons
#define B_VOLUME 100

enum {
    G_MIN,
    G_MAX,
    G_RESTORE,
    G_CLOSE,
    G_AUDIO_ON,
    G_AUDIO_OFF,
    G_SCREEN_OFF_ON,
    G_SCREEN_OFF_OFF,
    G_LOCK_ON,
    G_LOCK_OFF,
    G_PHONE,
    G_COUNT,
};

// Segoe Fluent Icons (Windows 11) / Segoe MDL2 Assets (Windows 10)
static const wchar_t GLYPH_CHARS[G_COUNT] = {
    0xE921, // ChromeMinimize
    0xE922, // ChromeMaximize
    0xE923, // ChromeRestore
    0xE8BB, // ChromeClose
    0xE767, // Volume
    0xE74F, // Mute
    0xEA14, // monitor off
    0xE7F4, // monitor
    0xE72E, // Lock
    0xE785, // Unlock
    0xE8EA, // CellPhone (drawn rotated for landscape)
};

struct sc_glyph {
    SDL_Texture *tex;
    int w;
    int h;
};

static struct {
    bool installed;
    SDL_Window *window;
    HWND hwnd;
    WNDPROC old_proc;
    GetDpiForWindow_fn GetDpiForWindow;
    AdjustWindowRectExForDpi_fn AdjustWindowRectExForDpi;
    GetSystemMetricsForDpi_fn GetSystemMetricsForDpi;

    int hover;
    int pressed;
    // A mouse button was pressed in the content: all the mouse events go to
    // SDL until released, even over the bar
    bool content_down;
    bool active;
    bool toggles[SC_TITLEBAR_TOGGLE_COUNT];
    float aspect_ratio; // content width / height, 0 if none
    bool minimize_hides;

    RECT buttons[B_COUNT]; // client coordinates
    int layout_w;
    int layout_h;
    UINT layout_dpi;

    // Last windowed (not maximized nor fullscreen) window rectangle
    RECT windowed_rect;
    bool windowed_rect_valid;
    RECT fullscreen_saved_rect;
    bool fullscreen_saved_valid;

    UINT glyph_dpi; // 0: to (re)create
    struct sc_glyph glyphs[G_COUNT];
    struct sc_glyph title;
    struct sc_glyph disc; // white anti-aliased disc, scaled when drawn

    // Volume slider (hidden until the device reports its volume)
    RECT slider;
    int volume;
    int volume_max;
    wchar_t volume_tip[48];

    HWND tooltip;
} tb;

static UINT
get_dpi(void) {
    if (tb.GetDpiForWindow) {
        UINT dpi = tb.GetDpiForWindow(tb.hwnd);
        if (dpi) {
            return dpi;
        }
    }
    return USER_DEFAULT_SCREEN_DPI;
}

static int
get_metric(int index, UINT dpi) {
    return tb.GetSystemMetricsForDpi ? tb.GetSystemMetricsForDpi(index, dpi)
                                     : GetSystemMetrics(index);
}

static int
scaled(int value, UINT dpi) {
    return MulDiv(value, dpi, USER_DEFAULT_SCREEN_DPI);
}

static bool
is_custom(void) {
    if (!tb.installed) {
        return false;
    }
    // No caption style in fullscreen
    LONG style = GetWindowLongW(tb.hwnd, GWL_STYLE);
    return (style & WS_CAPTION) == WS_CAPTION;
}

// Height of the native caption and top border, as SDL computes it
static int
get_top_frame(UINT dpi) {
    RECT r = {0, 0, 0, 0};
    DWORD style = GetWindowLongW(tb.hwnd, GWL_STYLE)
                & ~(WS_MINIMIZE | WS_MAXIMIZE);
    DWORD ex_style = GetWindowLongW(tb.hwnd, GWL_EXSTYLE);
    BOOL ok = tb.AdjustWindowRectExForDpi
            ? tb.AdjustWindowRectExForDpi(&r, style, FALSE, ex_style, dpi)
            : AdjustWindowRectEx(&r, style, FALSE, ex_style);
    return ok ? -r.top : 0;
}

// Resize border thickness (maximized windows extend beyond the monitor by it)
static int
get_border(UINT dpi) {
    return get_metric(SM_CYSIZEFRAME, dpi)
         + get_metric(SM_CXPADDEDBORDER, dpi);
}

static int
get_bar_px_for_dpi(UINT dpi) {
    return scaled(TITLEBAR_HEIGHT, dpi);
}

static int
get_bar_px(void) {
    return is_custom() ? get_bar_px_for_dpi(get_dpi()) : 0;
}

// Native frame without the top (removed in WM_NCCALCSIZE)
static void
get_side_frames(UINT dpi, int *left, int *right, int *bottom) {
    RECT r = {0, 0, 0, 0};
    DWORD style = GetWindowLongW(tb.hwnd, GWL_STYLE)
                & ~(WS_MINIMIZE | WS_MAXIMIZE);
    DWORD ex_style = GetWindowLongW(tb.hwnd, GWL_EXSTYLE);
    if (tb.AdjustWindowRectExForDpi) {
        tb.AdjustWindowRectExForDpi(&r, style, FALSE, ex_style, dpi);
    } else {
        AdjustWindowRectEx(&r, style, FALSE, ex_style);
    }
    *left = -r.left;
    *right = r.right;
    *bottom = r.bottom;
}

static float
get_density(void) {
    float d = SDL_GetWindowPixelDensity(tb.window);
    return d > 0 ? d : 1;
}

static const wchar_t *
get_tooltip_text(int b) {
    switch (b) {
        case B_AUDIO:
            return L"Phone audio on PC (Alt+A)";
        case B_SCREEN_OFF:
            return L"Phone screen off while shown";
        case B_LOCK:
            return L"Lock phone when hidden";
        case B_PORTRAIT:
            return L"Lock portrait";
        case B_LANDSCAPE:
            return L"Lock landscape";
        case B_MIN:
            return tb.minimize_hides ? L"Hide" : L"Minimize";
        case B_CLOSE:
            return L"Close";
        default:
            // B_MAX: Windows shows the snap layouts instead
            return NULL;
    }
}

static void
init_tool(TTTOOLINFOW *ti, int b) {
    memset(ti, 0, sizeof(*ti));
    ti->cbSize = sizeof(*ti);
    ti->hwnd = tb.hwnd;
    ti->uId = (UINT_PTR) b;
    if (b == B_VOLUME) {
        ti->rect = tb.slider;
        ti->lpszText = tb.volume_tip;
    } else {
        ti->rect = tb.buttons[b];
        ti->lpszText = (LPWSTR) get_tooltip_text(b);
    }
}

static void
create_tooltip(void) {
    tb.tooltip = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, NULL,
                                 WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX,
                                 CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT,
                                 CW_USEDEFAULT, tb.hwnd, NULL,
                                 GetModuleHandleW(NULL), NULL);
    if (!tb.tooltip) {
        LOGW("Could not create the title bar tooltips");
        return;
    }
    SetWindowTheme(tb.tooltip, L"DarkMode_Explorer", NULL);
    for (int b = 0; b < B_COUNT; ++b) {
        if (get_tooltip_text(b)) {
            TTTOOLINFOW ti;
            init_tool(&ti, b);
            SendMessageW(tb.tooltip, TTM_ADDTOOLW, 0, (LPARAM) &ti);
        }
    }
    TTTOOLINFOW ti;
    init_tool(&ti, B_VOLUME);
    SendMessageW(tb.tooltip, TTM_ADDTOOLW, 0, (LPARAM) &ti);
}

static void
update_tooltips(bool rects, bool texts) {
    if (!tb.tooltip) {
        return;
    }
    for (int b = 0; b < B_COUNT; ++b) {
        if (get_tooltip_text(b)) {
            TTTOOLINFOW ti;
            init_tool(&ti, b);
            if (rects) {
                SendMessageW(tb.tooltip, TTM_NEWTOOLRECTW, 0, (LPARAM) &ti);
            }
            if (texts) {
                SendMessageW(tb.tooltip, TTM_UPDATETIPTEXTW, 0, (LPARAM) &ti);
            }
        }
    }
    TTTOOLINFOW ti;
    init_tool(&ti, B_VOLUME);
    if (rects) {
        SendMessageW(tb.tooltip, TTM_NEWTOOLRECTW, 0, (LPARAM) &ti);
    }
    if (texts) {
        SendMessageW(tb.tooltip, TTM_UPDATETIPTEXTW, 0, (LPARAM) &ti);
    }
}

static void
relay_to_tooltip(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (tb.tooltip) {
        MSG m = {
            .hwnd = hwnd,
            .message = msg,
            .wParam = wp,
            .lParam = lp,
            .time = GetMessageTime(),
        };
        GetCursorPos(&m.pt);
        SendMessageW(tb.tooltip, TTM_RELAYEVENT, 0, (LPARAM) &m);
    }
}

static void
layout(void) {
    RECT rc;
    if (!GetClientRect(tb.hwnd, &rc)) {
        return;
    }
    UINT dpi = get_dpi();
    int w = rc.right;
    int h = get_bar_px();
    if (w == tb.layout_w && h == tb.layout_h && dpi == tb.layout_dpi) {
        return;
    }
    tb.layout_w = w;
    tb.layout_h = h;
    tb.layout_dpi = dpi;

    int caption_w = scaled(46, dpi);
    int toggle_w = scaled(40, dpi);
    int right = w;
    for (int b = B_CLOSE; b >= 0; --b) {
        int bw = b >= B_MIN ? caption_w : toggle_w;
        SetRect(&tb.buttons[b], right - bw, 0, right, h);
        right -= bw;
    }
    if (tb.volume_max > 0) {
        int sr = tb.buttons[0].left - scaled(6, dpi);
        SetRect(&tb.slider, sr - scaled(120, dpi), 0, sr, h);
    } else {
        SetRectEmpty(&tb.slider);
    }
    update_tooltips(true, false);
}

static int
hit_button(POINT pt) {
    layout();
    if (pt.y < 0 || pt.y >= tb.layout_h) {
        return B_NONE;
    }
    if (!IsRectEmpty(&tb.slider) && PtInRect(&tb.slider, pt)) {
        return B_VOLUME;
    }
    for (int b = 0; b < B_COUNT; ++b) {
        if (PtInRect(&tb.buttons[b], pt)) {
            return b;
        }
    }
    return B_NONE;
}

static void
post_redraw(void) {
    sc_push_event(SC_EVENT_TITLEBAR_REDRAW);
}

static void
set_hover(int b) {
    if (tb.hover != b) {
        tb.hover = b;
        post_redraw();
    }
}

static void
set_pressed(int b) {
    if (tb.pressed != b) {
        tb.pressed = b;
        post_redraw();
    }
}

static void
track_leave(bool nonclient) {
    TRACKMOUSEEVENT tme = {
        .cbSize = sizeof(tme),
        .dwFlags = TME_LEAVE | (nonclient ? TME_NONCLIENT : 0),
        .hwndTrack = tb.hwnd,
    };
    TrackMouseEvent(&tme);
}

static void
get_slider_track(int *x0, int *x1, int *cy) {
    int r = scaled(10, tb.layout_dpi); // thumb radius
    *x0 = tb.slider.left + r;
    *x1 = tb.slider.right - r;
    *cy = (tb.slider.top + tb.slider.bottom) / 2;
}

static void
update_volume_tip(void) {
    swprintf(tb.volume_tip, sizeof(tb.volume_tip) / sizeof(wchar_t),
             L"Phone volume: %d/%d", tb.volume, tb.volume_max);
}

// Selected by the user: notify (the device volume is set)
static void
set_volume_from_user(int volume) {
    if (volume < 0) {
        volume = 0;
    } else if (volume > tb.volume_max) {
        volume = tb.volume_max;
    }
    if (volume == tb.volume) {
        return;
    }
    tb.volume = volume;
    update_volume_tip();
    update_tooltips(false, true);
    SDL_Event event;
    memset(&event, 0, sizeof(event));
    event.type = SC_EVENT_TITLEBAR_ACTION;
    event.user.code = SC_TITLEBAR_ACTION_VOLUME + volume;
    SDL_PushEvent(&event);
    post_redraw();
}

static void
set_volume_from_x(int x) {
    int x0, x1, cy;
    get_slider_track(&x0, &x1, &cy);
    if (x1 <= x0) {
        return;
    }
    float ratio = (float) (x - x0) / (x1 - x0);
    set_volume_from_user((int) (ratio * tb.volume_max + 0.5f));
}

static void
do_action(int b) {
    switch (b) {
        case B_MIN:
            PostMessageW(tb.hwnd, WM_SYSCOMMAND, SC_MINIMIZE, 0);
            break;
        case B_MAX:
            PostMessageW(tb.hwnd, WM_SYSCOMMAND,
                         IsZoomed(tb.hwnd) ? SC_RESTORE : SC_MAXIMIZE, 0);
            break;
        case B_CLOSE:
            PostMessageW(tb.hwnd, WM_SYSCOMMAND, SC_CLOSE, 0);
            break;
        default: {
            SDL_Event event;
            memset(&event, 0, sizeof(event));
            event.type = SC_EVENT_TITLEBAR_ACTION;
            event.user.code = b;
            if (!SDL_PushEvent(&event)) {
                LOGW("Could not post title bar action: %s", SDL_GetError());
            }
            break;
        }
    }
}

static bool
is_in_bar(LPARAM lp) {
    return is_custom() && GET_Y_LPARAM(lp) < get_bar_px();
}

#define ANY_BUTTON (MK_LBUTTON | MK_RBUTTON | MK_MBUTTON | MK_XBUTTON1 \
                    | MK_XBUTTON2)

static LRESULT CALLBACK
titlebar_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_NCCALCSIZE:
            if (wp && is_custom()) {
                // Keep the native frame (left, right and bottom borders), but
                // remove the caption and top border
                NCCALCSIZE_PARAMS *params = (NCCALCSIZE_PARAMS *) lp;
                LONG top = params->rgrc[0].top;
                LRESULT ret = CallWindowProcW(tb.old_proc, hwnd, msg, wp, lp);
                params->rgrc[0].top = top;
                if (IsZoomed(hwnd)) {
                    // A maximized window extends beyond the monitor
                    params->rgrc[0].top += get_border(get_dpi());
                }
                return ret;
            }
            break;
        case WM_NCHITTEST: {
            if (!is_custom()) {
                break;
            }
            LRESULT ret = CallWindowProcW(tb.old_proc, hwnd, msg, wp, lp);
            if (ret != HTCLIENT || tb.content_down) {
                return ret;
            }
            POINT pt = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            ScreenToClient(hwnd, &pt);
            if (pt.y >= get_bar_px()) {
                return HTCLIENT;
            }
            UINT dpi = get_dpi();
            if (!IsZoomed(hwnd) && pt.y < get_metric(SM_CYSIZEFRAME, dpi)) {
                // Top resize border, inside the bar
                RECT rc;
                GetClientRect(hwnd, &rc);
                int corner = get_border(dpi) * 2;
                if (pt.x < corner) {
                    return HTTOPLEFT;
                }
                if (pt.x >= rc.right - corner) {
                    return HTTOPRIGHT;
                }
                return HTTOP;
            }
            int b = hit_button(pt);
            if (b == B_MAX) {
                // Windows 11 shows the snap layouts over the maximize button
                return HTMAXBUTTON;
            }
            return b == B_NONE ? HTCAPTION : HTCLIENT;
        }

        // Client mouse messages over the bar are for our buttons, not SDL
        case WM_MOUSEMOVE:
            if (tb.content_down && !(wp & ANY_BUTTON)) {
                tb.content_down = false;
            }
            if (!is_custom() || tb.content_down) {
                break;
            }
            relay_to_tooltip(hwnd, msg, wp, lp);
            if (tb.pressed == B_VOLUME) {
                set_volume_from_x(GET_X_LPARAM(lp));
                return 0;
            }
            if (tb.pressed != B_NONE || is_in_bar(lp)) {
                POINT pt = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
                set_hover(hit_button(pt));
                track_leave(false);
                return 0;
            }
            if (tb.hover != B_NONE) {
                set_hover(B_NONE);
            }
            break;
        case WM_LBUTTONDOWN:
        case WM_LBUTTONDBLCLK:
            relay_to_tooltip(hwnd, msg, wp, lp);
            if (!tb.content_down && is_in_bar(lp)) {
                POINT pt = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
                int b = hit_button(pt);
                if (b != B_NONE && b != B_MAX) {
                    set_pressed(b);
                    SetCapture(hwnd);
                    if (b == B_VOLUME) {
                        set_volume_from_x(pt.x);
                    }
                }
                return 0;
            }
            tb.content_down = true;
            break;
        case WM_RBUTTONDOWN:
        case WM_RBUTTONDBLCLK:
        case WM_MBUTTONDOWN:
        case WM_MBUTTONDBLCLK:
        case WM_XBUTTONDOWN:
        case WM_XBUTTONDBLCLK:
            if (!tb.content_down && tb.pressed == B_NONE && is_in_bar(lp)) {
                return msg == WM_XBUTTONDOWN || msg == WM_XBUTTONDBLCLK;
            }
            tb.content_down = true;
            break;
        case WM_LBUTTONUP:
            relay_to_tooltip(hwnd, msg, wp, lp);
            if (tb.pressed != B_NONE) {
                POINT pt = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
                int b = hit_button(pt);
                int pressed = tb.pressed;
                set_pressed(B_NONE);
                ReleaseCapture();
                if (b == pressed && b != B_VOLUME) {
                    do_action(b);
                }
                return 0;
            }
            // fall through
        case WM_RBUTTONUP:
        case WM_MBUTTONUP:
        case WM_XBUTTONUP:
            if (tb.content_down) {
                tb.content_down = (wp & ANY_BUTTON) != 0;
                break;
            }
            if (is_in_bar(lp)) {
                return msg == WM_XBUTTONUP;
            }
            break;
        case WM_MOUSEWHEEL:
            if (is_custom() && !IsRectEmpty(&tb.slider)) {
                POINT pt = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
                ScreenToClient(hwnd, &pt);
                if (PtInRect(&tb.slider, pt)) {
                    // Several notches may come in one message
                    int delta = GET_WHEEL_DELTA_WPARAM(wp);
                    int steps = delta / WHEEL_DELTA;
                    if (!steps) {
                        steps = delta > 0 ? 1 : -1;
                    }
                    set_volume_from_user(tb.volume + steps);
                    return 0;
                }
            }
            break;
        case WM_MOUSELEAVE:
            if (tb.hover != B_MAX) {
                set_hover(B_NONE);
            }
            break;
        case WM_CAPTURECHANGED:
            if (tb.pressed != B_NONE && tb.pressed != B_MAX
                    && (HWND) lp != hwnd) {
                set_pressed(B_NONE);
            }
            break;

        // The maximize button is a non-client area (HTMAXBUTTON)
        case WM_NCMOUSEMOVE:
            if (is_custom()) {
                if (wp == HTMAXBUTTON) {
                    set_hover(B_MAX);
                    track_leave(true);
                } else if (tb.hover == B_MAX) {
                    set_hover(B_NONE);
                }
            }
            break;
        case WM_NCMOUSELEAVE:
            if (tb.hover == B_MAX) {
                set_hover(B_NONE);
            }
            if (tb.pressed == B_MAX) {
                set_pressed(B_NONE);
            }
            break;
        case WM_NCLBUTTONDOWN:
        case WM_NCLBUTTONDBLCLK:
            if (is_custom() && wp == HTMAXBUTTON) {
                // Do not let the default handler draw a classic button
                set_pressed(B_MAX);
                return 0;
            }
            break;
        case WM_NCLBUTTONUP:
            if (is_custom() && wp == HTMAXBUTTON) {
                bool click = tb.pressed == B_MAX;
                set_pressed(B_NONE);
                if (click) {
                    do_action(B_MAX);
                }
                return 0;
            }
            if (tb.pressed == B_MAX) {
                set_pressed(B_NONE);
            }
            break;

        case WM_ACTIVATE:
            tb.active = LOWORD(wp) != WA_INACTIVE;
            post_redraw();
            break;
        case WM_SETTEXT: {
            LRESULT ret = CallWindowProcW(tb.old_proc, hwnd, msg, wp, lp);
            tb.glyph_dpi = 0; // recreate the title texture
            post_redraw();
            return ret;
        }
        case WM_SYSCOMMAND:
            if (tb.minimize_hides && (wp & 0xFFF0) == SC_MINIMIZE) {
                // Hide completely (not in the taskbar), like the hotkey
                ShowWindow(hwnd, SW_HIDE);
                return 0;
            }
            break;
        case WM_SIZING:
            if (is_custom() && tb.aspect_ratio > 0) {
                // Keep the content aspect ratio (SDL would include the bar)
                RECT *r = (RECT *) lp;
                int fl, fr, fb;
                get_side_frames(get_dpi(), &fl, &fr, &fb);
                int bar = get_bar_px();
                int cw = r->right - r->left - fl - fr;
                int ch = r->bottom - r->top - fb - bar;
                switch (wp) {
                    case WMSZ_LEFT:
                    case WMSZ_RIGHT:
                        ch = (int) (cw / tb.aspect_ratio + 0.5f);
                        r->bottom = r->top + bar + ch + fb;
                        break;
                    case WMSZ_TOPLEFT:
                    case WMSZ_BOTTOMLEFT:
                        cw = (int) (ch * tb.aspect_ratio + 0.5f);
                        r->left = r->right - cw - fl - fr;
                        break;
                    default: // top, bottom, right corners
                        cw = (int) (ch * tb.aspect_ratio + 0.5f);
                        r->right = r->left + cw + fl + fr;
                        break;
                }
                return TRUE;
            }
            break;
        case WM_GETDPISCALEDSIZE:
            if (is_custom()) {
                // Like SDL: keep the content size in pixels, with the bar and
                // the frame of the new DPI
                UINT next = (UINT) wp;
                SIZE *size = (SIZE *) lp;
                RECT c;
                GetClientRect(hwnd, &c);
                int content_h = c.bottom - get_bar_px();
                int fl, fr, fb;
                get_side_frames(next, &fl, &fr, &fb);
                size->cx = c.right + fl + fr;
                size->cy = content_h + get_bar_px_for_dpi(next) + fb;
                return TRUE;
            }
            break;
        case WM_DPICHANGED: {
            // Use the size computed in WM_GETDPISCALEDSIZE (by SDL, which
            // keeps the content size): SDL's own handler would add the bar
            const RECT *r = (const RECT *) lp;
            SetWindowPos(hwnd, NULL, r->left, r->top, r->right - r->left,
                         r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
            tb.glyph_dpi = 0;
            return 0;
        }
        case WM_WINDOWPOSCHANGED: {
            LRESULT ret = CallWindowProcW(tb.old_proc, hwnd, msg, wp, lp);
            if (is_custom() && !IsZoomed(hwnd) && !IsIconic(hwnd)) {
                tb.windowed_rect_valid =
                    GetWindowRect(hwnd, &tb.windowed_rect) != 0;
            }
            return ret;
        }
        case SC_WM_RESTORE_RECT:
            if (tb.fullscreen_saved_valid && is_custom() && !IsZoomed(hwnd)) {
                const RECT *r = &tb.fullscreen_saved_rect;
                SetWindowPos(hwnd, NULL, r->left, r->top, r->right - r->left,
                             r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
            }
            tb.fullscreen_saved_valid = false;
            return 0;
        case WM_NCDESTROY: {
            WNDPROC old_proc = tb.old_proc;
            SetWindowLongPtrW(hwnd, GWLP_WNDPROC, (LONG_PTR) old_proc);
            tb.installed = false;
            tb.tooltip = NULL; // destroyed with its owner
            return CallWindowProcW(old_proc, hwnd, msg, wp, lp);
        }
        default:
            break;
    }

    return CallWindowProcW(tb.old_proc, hwnd, msg, wp, lp);
}

bool
sc_titlebar_init(SDL_Window *window, bool minimize_hides) {
    SDL_PropertiesID props = SDL_GetWindowProperties(window);
    HWND hwnd = SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WIN32_HWND_POINTER,
                                       NULL);
    if (!hwnd) {
        LOGW("Custom title bar: no window handle");
        return false;
    }

    memset(&tb, 0, sizeof(tb));
    tb.window = window;
    tb.hwnd = hwnd;
    tb.hover = B_NONE;
    tb.pressed = B_NONE;
    tb.minimize_hides = minimize_hides;

    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (user32) {
        tb.GetDpiForWindow = (GetDpiForWindow_fn) (void (*)(void))
            GetProcAddress(user32, "GetDpiForWindow");
        tb.AdjustWindowRectExForDpi = (AdjustWindowRectExForDpi_fn)
            (void (*)(void)) GetProcAddress(user32, "AdjustWindowRectExForDpi");
        tb.GetSystemMetricsForDpi = (GetSystemMetricsForDpi_fn)
            (void (*)(void)) GetProcAddress(user32, "GetSystemMetricsForDpi");
    }

    INITCOMMONCONTROLSEX icc = {
        .dwSize = sizeof(icc),
        .dwICC = ICC_WIN95_CLASSES,
    };
    InitCommonControlsEx(&icc);

    tb.old_proc = (WNDPROC) SetWindowLongPtrW(hwnd, GWLP_WNDPROC,
                                              (LONG_PTR) titlebar_proc);
    if (!tb.old_proc) {
        LOGW("Custom title bar: could not subclass the window");
        return false;
    }
    tb.installed = true;
    tb.active = GetForegroundWindow() == hwnd;

    create_tooltip();

    // Recompute the frame (WM_NCCALCSIZE)
    SetWindowPos(hwnd, NULL, 0, 0, 0, 0, SWP_FRAMECHANGED | SWP_NOMOVE
                 | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    return true;
}

static void
free_glyph(struct sc_glyph *g) {
    if (g->tex) {
        SDL_DestroyTexture(g->tex);
    }
    memset(g, 0, sizeof(*g));
}

static void
free_glyphs(void) {
    for (int i = 0; i < G_COUNT; ++i) {
        free_glyph(&tb.glyphs[i]);
    }
    free_glyph(&tb.title);
    free_glyph(&tb.disc);
}

void
sc_titlebar_destroy(void) {
    free_glyphs();
    if (!tb.installed) {
        return;
    }
    if (tb.tooltip) {
        DestroyWindow(tb.tooltip);
        tb.tooltip = NULL;
    }
    SetWindowLongPtrW(tb.hwnd, GWLP_WNDPROC, (LONG_PTR) tb.old_proc);
    tb.installed = false;
}

int
sc_titlebar_get_height(void) {
    int px = get_bar_px();
    return px ? (int) (px / get_density() + 0.5f) : 0;
}

int
sc_titlebar_get_position_offset(void) {
    if (!is_custom() || IsZoomed(tb.hwnd)) {
        return 0;
    }
    return (int) (get_top_frame(get_dpi()) / get_density() + 0.5f);
}

int
sc_titlebar_get_extra_height(void) {
    if (!is_custom()) {
        return 0;
    }
    UINT dpi = get_dpi();
    int extra = get_bar_px_for_dpi(dpi) - get_top_frame(dpi);
    return (int) (extra / get_density() + (extra >= 0 ? 0.5f : -0.5f));
}

void
sc_titlebar_set_aspect_ratio(float ratio) {
    tb.aspect_ratio = ratio;
}

void
sc_titlebar_set_volume(int volume, int max) {
    if (!tb.installed || max <= 0) {
        return;
    }
    if (max != tb.volume_max) {
        tb.volume_max = max;
        tb.layout_w = -1; // show the slider
    }
    if (tb.pressed != B_VOLUME) {
        // Not while dragging (the device reports the values being set)
        tb.volume = volume;
    }
    update_volume_tip();
    layout();
    update_tooltips(false, true);
    post_redraw();
}

void
sc_titlebar_set_toggle(enum sc_titlebar_toggle toggle, bool on) {
    assert(toggle < SC_TITLEBAR_TOGGLE_COUNT);
    if (tb.toggles[toggle] != on) {
        tb.toggles[toggle] = on;
        if (tb.installed) {
            update_tooltips(false, true);
            post_redraw();
        }
    }
}

void
sc_titlebar_center_window(void) {
    if (!is_custom()) {
        return;
    }
    RECT wr;
    HMONITOR monitor = MonitorFromWindow(tb.hwnd, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi = {.cbSize = sizeof(mi)};
    if (!GetWindowRect(tb.hwnd, &wr) || !GetMonitorInfoW(monitor, &mi)) {
        return;
    }
    const RECT *work = &mi.rcWork;
    int w = wr.right - wr.left;
    int h = wr.bottom - wr.top;
    int x = work->left + (work->right - work->left - w) / 2;
    int y = work->top + (work->bottom - work->top - h) / 2;
    if (y < work->top) {
        y = work->top; // never the bar above the work area
    }
    SetWindowPos(tb.hwnd, NULL, x, y, 0, 0,
                 SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
}

void
sc_titlebar_on_fullscreen(bool entered) {
    if (!tb.installed) {
        return;
    }
    if (entered) {
        tb.fullscreen_saved_rect = tb.windowed_rect;
        tb.fullscreen_saved_valid = tb.windowed_rect_valid;
    } else {
        // SDL restores the windowed size with the bar counted twice
        PostMessageW(tb.hwnd, SC_WM_RESTORE_RECT, 0, 0);
    }
}

static HFONT
create_font(const wchar_t *face, const wchar_t *fallback, int px) {
    HFONT font = CreateFontW(-px, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                             DEFAULT_CHARSET, OUT_TT_PRECIS,
                             CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                             DEFAULT_PITCH, face);
    if (font && fallback) {
        wchar_t name[LF_FACESIZE] = {0};
        HDC dc = CreateCompatibleDC(NULL);
        HGDIOBJ old = SelectObject(dc, font);
        GetTextFaceW(dc, LF_FACESIZE, name);
        SelectObject(dc, old);
        DeleteDC(dc);
        if (_wcsicmp(name, face)) {
            DeleteObject(font);
            return create_font(fallback, NULL, px);
        }
    }
    return font;
}

// Render text with GDI into a white texture with alpha (the color is applied
// with a color mod). Glyphs are cropped to their ink, for exact centering.
static struct sc_glyph
create_text(SDL_Renderer *renderer, HFONT font, const wchar_t *text, int len,
            bool crop_vertically) {
    struct sc_glyph g = {0};
    HDC dc = CreateCompatibleDC(NULL);
    if (!dc) {
        return g;
    }
    HGDIOBJ old_font = SelectObject(dc, font);

    SIZE size;
    if (!GetTextExtentPoint32W(dc, text, len, &size) || !size.cx
            || !size.cy) {
        goto end;
    }
    int margin = 2;
    int w = size.cx + 2 * margin;
    int h = size.cy + 2 * margin;

    BITMAPINFO bi;
    memset(&bi, 0, sizeof(bi));
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h; // top-down
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    uint32_t *bits;
    HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, (void **) &bits,
                                   NULL, 0);
    if (!bmp) {
        goto end;
    }
    HGDIOBJ old_bmp = SelectObject(dc, bmp);
    memset(bits, 0, (size_t) w * h * 4);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(255, 255, 255));
    TextOutW(dc, margin, margin, text, len);
    GdiFlush();

    int x0 = w, y0 = h, x1 = -1, y1 = -1;
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            uint32_t p = bits[y * w + x];
            uint32_t r = (p >> 16) & 0xFF;
            uint32_t gr = (p >> 8) & 0xFF;
            uint32_t b = p & 0xFF;
            uint32_t a = r > gr ? r : gr;
            a = a > b ? a : b;
            bits[y * w + x] = (a << 24) | 0xFFFFFF;
            if (a) {
                if (x < x0) x0 = x;
                if (x > x1) x1 = x;
                if (y < y0) y0 = y;
                if (y > y1) y1 = y;
            }
        }
    }

    if (x1 >= 0) {
        if (!crop_vertically) {
            y0 = 0;
            y1 = h - 1;
        }
        int cw = x1 - x0 + 1;
        int ch = y1 - y0 + 1;
        SDL_Texture *tex = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ARGB8888,
                                             SDL_TEXTUREACCESS_STATIC, cw, ch);
        if (tex) {
            SDL_UpdateTexture(tex, NULL, bits + y0 * w + x0, w * 4);
            SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_BLEND);
            g.tex = tex;
            g.w = cw;
            g.h = ch;
        } else {
            LOGW("Could not create title bar texture: %s", SDL_GetError());
        }
    }

    SelectObject(dc, old_bmp);
    DeleteObject(bmp);
end:
    SelectObject(dc, old_font);
    DeleteDC(dc);
    return g;
}

static void
ensure_glyphs(SDL_Renderer *renderer) {
    UINT dpi = get_dpi();
    if (tb.glyph_dpi == dpi) {
        return;
    }
    free_glyphs();
    tb.glyph_dpi = dpi;

    // A disc, drawn scaled down (linear filtering) for the slider
    {
        enum { D = 64 };
        static uint32_t px[D * D];
        for (int y = 0; y < D; ++y) {
            for (int x = 0; x < D; ++x) {
                float dx = x + 0.5f - D / 2.f;
                float dy = y + 0.5f - D / 2.f;
                float a = D / 2.f - SDL_sqrtf(dx * dx + dy * dy) + 0.5f;
                a = a < 0 ? 0 : a > 1 ? 1 : a;
                px[y * D + x] = ((uint32_t) (a * 255) << 24) | 0xFFFFFF;
            }
        }
        SDL_Texture *t = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ARGB8888,
                                           SDL_TEXTUREACCESS_STATIC, D, D);
        if (t) {
            SDL_UpdateTexture(t, NULL, px, D * 4);
            SDL_SetTextureBlendMode(t, SDL_BLENDMODE_BLEND);
            SDL_SetTextureScaleMode(t, SDL_SCALEMODE_LINEAR);
            tb.disc.tex = t;
            tb.disc.w = D;
            tb.disc.h = D;
        }
    }

    HFONT caption_font = create_font(L"Segoe Fluent Icons",
                                     L"Segoe MDL2 Assets", scaled(10, dpi));
    HFONT toggle_font = create_font(L"Segoe Fluent Icons",
                                    L"Segoe MDL2 Assets", scaled(16, dpi));
    HFONT title_font = create_font(L"Segoe UI Variable Text", L"Segoe UI",
                                   scaled(12, dpi));
    for (int i = 0; i < G_COUNT; ++i) {
        HFONT font = i <= G_CLOSE ? caption_font : toggle_font;
        if (font) {
            tb.glyphs[i] = create_text(renderer, font, &GLYPH_CHARS[i], 1,
                                       true);
        }
    }
    wchar_t title[256];
    int len = GetWindowTextW(tb.hwnd, title, 256);
    if (len > 0 && title_font) {
        tb.title = create_text(renderer, title_font, title, len, false);
    }
    if (caption_font) {
        DeleteObject(caption_font);
    }
    if (toggle_font) {
        DeleteObject(toggle_font);
    }
    if (title_font) {
        DeleteObject(title_font);
    }
}

static void
set_color(SDL_Renderer *renderer, uint32_t rgb) {
    SDL_SetRenderDrawColor(renderer, (rgb >> 16) & 0xFF, (rgb >> 8) & 0xFF,
                           rgb & 0xFF, 0xFF);
}

static void
fill_rect(SDL_Renderer *renderer, const RECT *r, uint32_t rgb) {
    set_color(renderer, rgb);
    SDL_FRect rect = {
        .x = r->left,
        .y = r->top,
        .w = r->right - r->left,
        .h = r->bottom - r->top,
    };
    SDL_RenderFillRect(renderer, &rect);
}

static void
draw_glyph_rotated(SDL_Renderer *renderer, const struct sc_glyph *g,
                   const RECT *r, uint32_t rgb, double angle) {
    if (!g->tex) {
        return;
    }
    SDL_SetTextureColorMod(g->tex, (rgb >> 16) & 0xFF, (rgb >> 8) & 0xFF,
                           rgb & 0xFF);
    SDL_FRect dst = {
        .x = r->left + (r->right - r->left - g->w) / 2,
        .y = r->top + (r->bottom - r->top - g->h) / 2,
        .w = g->w,
        .h = g->h,
    };
    if (angle) {
        // Around the center of dst
        SDL_RenderTextureRotated(renderer, g->tex, NULL, &dst, angle, NULL,
                                 SDL_FLIP_NONE);
    } else {
        SDL_RenderTexture(renderer, g->tex, NULL, &dst);
    }
}

static void
draw_glyph(SDL_Renderer *renderer, const struct sc_glyph *g, const RECT *r,
           uint32_t rgb) {
    draw_glyph_rotated(renderer, g, r, rgb, 0);
}

// Portrait | landscape: a segmented control, the selected segment (if any)
// highlighted
static void
draw_orientation_segments(SDL_Renderer *renderer, UINT dpi) {
    const RECT *p = &tb.buttons[B_PORTRAIT];
    const RECT *l = &tb.buttons[B_LANDSCAPE];
    int inset = scaled(4, dpi);
    int half_h = scaled(15, dpi);
    int cy = (p->top + p->bottom) / 2;
    RECT group = {p->left + inset, cy - half_h, l->right - inset, cy + half_h};
    fill_rect(renderer, &group, COLOR_SEGMENTS);
    for (int b = B_PORTRAIT; b <= B_LANDSCAPE; ++b) {
        RECT seg = {b == B_PORTRAIT ? group.left : l->left, group.top,
                    b == B_PORTRAIT ? p->right : group.right, group.bottom};
        bool on = tb.toggles[b];
        bool hover = tb.hover == b;
        if (on) {
            fill_rect(renderer, &seg, COLOR_SEGMENT_ON);
        } else if (hover) {
            fill_rect(renderer, &seg, COLOR_SEGMENT_HOVER);
        }
        uint32_t rgb = on ? COLOR_TOGGLE_ON
                          : hover ? COLOR_TOGGLE_OFF_HOVER : COLOR_TOGGLE_OFF;
        draw_glyph_rotated(renderer, &tb.glyphs[G_PHONE], &seg, rgb,
                           b == B_LANDSCAPE ? 90 : 0);
    }
}

static void
draw_disc(SDL_Renderer *renderer, float cx, float cy, float d, uint32_t rgb) {
    if (!tb.disc.tex) {
        return;
    }
    SDL_SetTextureColorMod(tb.disc.tex, (rgb >> 16) & 0xFF, (rgb >> 8) & 0xFF,
                           rgb & 0xFF);
    SDL_FRect dst = {cx - d / 2, cy - d / 2, d, d};
    SDL_RenderTexture(renderer, tb.disc.tex, NULL, &dst);
}

// Windows 11 style: a thin rail, the part up to the value in the accent
// color, and a thumb (a dark disc with an accent dot, bigger on hover)
static void
draw_slider(SDL_Renderer *renderer, UINT dpi) {
    if (IsRectEmpty(&tb.slider) || tb.volume_max <= 0) {
        return;
    }
    int x0, x1, cy;
    get_slider_track(&x0, &x1, &cy);
    float th = scaled(4, dpi);
    float xv = x0 + (float) (x1 - x0) * tb.volume / tb.volume_max;

    // Rail, with round ends
    set_color(renderer, COLOR_SLIDER_RAIL);
    SDL_FRect rail = {x0, cy - th / 2, x1 - x0, th};
    SDL_RenderFillRect(renderer, &rail);
    draw_disc(renderer, x1, cy, th, COLOR_SLIDER_RAIL);
    // Value
    set_color(renderer, COLOR_TOGGLE_ON);
    SDL_FRect value = {x0, cy - th / 2, xv - x0, th};
    SDL_RenderFillRect(renderer, &value);
    draw_disc(renderer, x0, cy, th, COLOR_TOGGLE_ON);

    bool pressed = tb.pressed == B_VOLUME;
    bool hover = tb.hover == B_VOLUME;
    draw_disc(renderer, xv, cy, scaled(20, dpi), COLOR_SLIDER_THUMB);
    int dot = pressed ? 10 : hover ? 14 : 12;
    draw_disc(renderer, xv, cy, scaled(dot, dpi), COLOR_TOGGLE_ON);
}

void
sc_titlebar_render(SDL_Renderer *renderer) {
    int h = get_bar_px();
    if (!h) {
        return;
    }
    layout();
    ensure_glyphs(renderer);
    UINT dpi = tb.layout_dpi;

    RECT bar = {0, 0, tb.layout_w, h};
    fill_rect(renderer, &bar, COLOR_BG);

    if (tb.title.tex) {
        int x = scaled(12, dpi);
        int right = IsRectEmpty(&tb.slider) ? tb.buttons[0].left
                                            : tb.slider.left;
        int avail = right - x - scaled(8, dpi);
        if (avail > 0) {
            int w = tb.title.w < avail ? tb.title.w : avail;
            uint32_t rgb = tb.active ? COLOR_TEXT : COLOR_TEXT_INACTIVE;
            SDL_SetTextureColorMod(tb.title.tex, (rgb >> 16) & 0xFF,
                                   (rgb >> 8) & 0xFF, rgb & 0xFF);
            SDL_FRect src = {0, 0, w, tb.title.h};
            SDL_FRect dst = {x, (h - tb.title.h) / 2, w, tb.title.h};
            SDL_RenderTexture(renderer, tb.title.tex, &src, &dst);
        }
    }

    bool zoomed = IsZoomed(tb.hwnd);
    draw_orientation_segments(renderer, dpi);
    draw_slider(renderer, dpi);
    for (int b = 0; b < B_COUNT; ++b) {
        if (b == B_PORTRAIT || b == B_LANDSCAPE) {
            continue; // drawn above
        }
        const RECT *r = &tb.buttons[b];
        bool hover = tb.hover == b;
        bool pressed = tb.pressed == b && hover;
        if (b == B_CLOSE && (hover || pressed)) {
            fill_rect(renderer, r,
                      pressed ? COLOR_CLOSE_PRESSED : COLOR_CLOSE_HOVER);
        } else if (pressed) {
            fill_rect(renderer, r, COLOR_PRESSED);
        } else if (hover) {
            fill_rect(renderer, r, COLOR_HOVER);
        }

        int glyph;
        uint32_t rgb;
        if (b < B_MIN) {
            bool on = tb.toggles[b];
            static const int on_glyphs[] = {G_AUDIO_ON, G_SCREEN_OFF_ON,
                                            G_LOCK_ON, G_PHONE, G_PHONE};
            static const int off_glyphs[] = {G_AUDIO_OFF, G_SCREEN_OFF_OFF,
                                             G_LOCK_OFF, G_PHONE, G_PHONE};
            glyph = on ? on_glyphs[b] : off_glyphs[b];
            rgb = on ? COLOR_TOGGLE_ON
                     : hover ? COLOR_TOGGLE_OFF_HOVER : COLOR_TOGGLE_OFF;
        } else {
            glyph = b == B_MIN ? G_MIN
                  : b == B_MAX ? (zoomed ? G_RESTORE : G_MAX)
                  : G_CLOSE;
            rgb = tb.active || hover ? COLOR_TEXT : COLOR_TEXT_INACTIVE;
        }
        draw_glyph(renderer, &tb.glyphs[glyph], r, rgb);
    }
}

#else

bool
sc_titlebar_init(SDL_Window *window, bool minimize_hides) {
    (void) window;
    (void) minimize_hides;
    return false;
}

void
sc_titlebar_destroy(void) {
}

int
sc_titlebar_get_height(void) {
    return 0;
}

int
sc_titlebar_get_position_offset(void) {
    return 0;
}

void
sc_titlebar_set_toggle(enum sc_titlebar_toggle toggle, bool on) {
    (void) toggle;
    (void) on;
}

void
sc_titlebar_render(SDL_Renderer *renderer) {
    (void) renderer;
}

void
sc_titlebar_center_window(void) {
}

void
sc_titlebar_set_volume(int volume, int max) {
    (void) volume;
    (void) max;
}

int
sc_titlebar_get_extra_height(void) {
    return 0;
}

void
sc_titlebar_set_aspect_ratio(float ratio) {
    (void) ratio;
}

void
sc_titlebar_on_fullscreen(bool entered) {
    (void) entered;
}

#endif
