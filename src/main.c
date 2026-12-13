/* remmacc - Win32 shell: window, drawn bars and menus, connection screen, input, event pump. */
#define COBJMACROS
#include "common.h"
#include "rfb.h"
#include "render.h"
#include "keymap.h"
#include "net.h"
#include "resource.h"
#include "fsbar.h"
#include "connscreen.h"
#include "canvas.h"
#include "menu.h"
#include "notice.h"
#include "clipsync.h"
#include "srv_link.h"
#include "srv_session.h"
#include "filexfer.h"
#include "shot.h"
#include "rec.h"
#include <objbase.h>
#include <shellapi.h>
#include <math.h>
#include <stdio.h>
#include <wchar.h>

#define WM_APP_RFB     (WM_APP + 1)
#define WM_APP_HOOKKEY (WM_APP + 2)
#define WM_APP_SRVLINK (WM_APP + 5)  /* lParam: srv_job * with the result of a server check */
#define WM_APP_SRVS    (WM_APP + 6)  /* remmacc server video: wParam SRVS_EV_*, lParam session id */
#define RFB_MAX_FPS    30            /* Screen Sharing (lock screen, fallback): updates per second at most;
                                        the server's video paces itself (2026-12-02: no fps choice any more) */
#define APPLE_IDLE_SCALE 0.25        /* Screen Sharing picture while the server sends the video */
#define TIMER_STATS    1
#define TIMER_BAR_SHOW 2      /* pointer resting at the top edge */
#define TIMER_BAR_HIDE 3
#define TIMER_BAR_ANIM 4
#define TIMER_CS_BLINK 5      /* caret of the connection screen */
#define TIMER_NOTE     6      /* a note on the bar expires */
#define TIMER_AUTOSCALE 7     /* window size settled: fit the Mac-side scaling to it */
#define TIMER_CLIP_RETRY 8    /* the clipboard could not be sent yet */
#define TIMER_SRV_PTR  9      /* a pointer move held back for the remmacc server (16 ms) */
#define TIMER_FX_BLINK 10     /* caret of the file panel's name field */
#define TIMER_REC      11     /* recording: a frame every 1/30 s (checked every 15 ms) */
#define AUTOSCALE_MS   500
#define VIDEO_RESIZE_MS 1000  /* the server's video restarts on a new size: wait for the window to settle */
#define BAR_SHOW_MS    300
#define BAR_HIDE_MS    700
#define BAR_NOTE_MS    5000
#define BAR_ANIM_MS    15
#define REG_PATH       L"Software\\remmacc"
#define APP_TITLE      L"remmacc"

#define BAR_DISPLAYS 6        /* display buttons in the bars (ID_DISPLAY_FIRST + 0..5) */

static struct app {
    HINSTANCE inst;
    HWND main, view;
    renderer *rnd;
    rfb_client *client;
    u32 session;
    bool connected;
    int fb_w, fb_h;      /* framebuffer size known by the UI */
    int tex_w, tex_h;    /* size uploaded to the renderer */
    rect_t dst;
    bool need_full;

    bool fullscreen;
    WINDOWPLACEMENT wp_prev;

    /* full-screen bar (fsbar.c), drawn by the renderer as an overlay */
    fsbar *bar;
    bool bar_auto;           /* opens when the pointer rests at the top edge */
    bool bar_pinned;         /* stays open */
    bool bar_open;           /* target state; bar_y slides towards it */
    int bar_y;               /* top of the bar in view coordinates (-height .. 0) */
    int bar_press;           /* item pressed on the bar (its button-up belongs to the bar) */
    bool bar_upload;         /* the overlay texture must be uploaded again */
    bool bar_show_pending, bar_hide_pending, bar_tracking;
    DWORD bar_note_until;
    wchar_t bar_note[200], bar_stats[160];
    fsbar *dock;             /* windowed mode: the same bar docked at the top */
    fsbar *bar_uploaded;     /* which bar the layer texture holds */

    /* popup menus (menu.c): the "⋯" menu and the display picker */
    menu *pop;
    bool pop_open, pop_upload;
    int pop_kind, pop_x, pop_y, pop_press;

    /* reconnect card (notice.c) over the dimmed picture */
    notice *recon_card;
    bool recon, recon_press, dim_upload, panel_is_recon;
    DWORD recon_t0;
    wchar_t recon_msg[256], recon_step[96];

    /* remote displays (Apple layout) */
    rfb_display_info disp[RFB_MAX_DISPLAYS];
    int ndisp;
    u32 disp_shown;
    wchar_t disp_label[48];
    wchar_t disp_tip[BAR_DISPLAYS][64];   /* the bar's display buttons: "Schermo 2 · 1920 × 1200" */

    /* connection screen (connscreen.c), drawn by the renderer as a layer */
    connscreen *cs;
    bool cs_visible, cs_upload, cs_tracking;
    /* file-transfer panel (filexfer.c), drawn as a layer over the dimmed picture */
    bool fx_upload, fx_tracking;
    bool quitting;
    cs_mac macs[CS_MAX_MACS];
    int nmacs;

    bool capture, view_only;
    bool scale_auto;         /* Mac-side scaling follows the window size */
    double auto_factor;      /* last factor auto scaling asked for (0 = none yet) */
    bool fit_first;          /* new connection: window at 100% once the first layout shows the display fits */
    bool slow_scale;         /* option: with Auto, reduce further on a slow link */
    int slow_step;           /* index into k_slow_steps (0 = no extra reduction) */
    int slow_bad, slow_good; /* seconds in a row with a slow / good link */
    DWORD slow_hold;         /* no decision before this tick (a scale change repaints everything) */
    DWORD slow_up_tick;      /* when we last stepped back up */
    DWORD slow_block;        /* stepping up again is not tried before this tick */
    bool remote;             /* remote and not fast (RTT and link estimate): x0.8 is the floor */
    int remote_s, fast_s;    /* seconds in a row looking remote-and-slow / fast */
    bool fs_on_connect;      /* go full screen as soon as a session is up */
    bool rec_mic;            /* recordings take the microphone too */
    bool clip_on;            /* clipboard shared with the Mac */
    bool fs_once;            /* --fullscreen: the same, for this run only */
    wchar_t fs_monitor[CCHDEVICENAME];   /* PC monitor for full screen ("" = where the window is) */
    MONITORINFOEXW mons[8];
    int nmons;
    int filter;              /* render filter: 0 bicubic, 1 bilinear, 2 nearest */
    int wheel_points;        /* scroll points per wheel notch */
    int server_scale_pct;    /* Apple server-side scaling, 33..100 */
    int quality;             /* enum rfb_quality */
    int srv_quality;         /* SRVS_QUALITY_*: image quality of the server's video */
    bool focus_anim;         /* pointer area first during full-screen animations */
    kb_state kb;
    u8 buttons;
    int last_fx, last_fy;

    HCURSOR remote_cursor, dot_cursor;
    bool cursor_hidden;
    rfb_cursor *cursor_img;
    HHOOK kbhook;

    wchar_t host[256], user[128];
    wchar_t mac_name[64];    /* the Mac's name from Screen Sharing (screenshot file names) */
    int port;
    bool remember;

    rfb_stats last_stats;
    DWORD last_tick;
    /* render latency (log only): decoded -> uploaded -> presented, per frame with new pixels */
    float lat_wait[256], lat_total[256];
    int lat_n;
    double lat_upload_ms, lat_present_ms, lat_mb, lat_t0;

    /*
     * remmacc server video (step 1b): the picture comes from the server, decoded on the GPU; the
     * Screen Sharing session stays for input, cursor, clipboard and the display layout, its own
     * picture reduced to APPLE_IDLE_SCALE.
     */
    bool srv_video;          /* option, off by default since 2026-12-08: the server's picture and input instead of
                                Screen Sharing's (the server stays paired for the file transfer either way) */
    bool srv_ok;             /* the check of this connection verified the server */
    srv_session *srv;
    u32 srv_id;
    int vid_w, vid_h;        /* picture on screen from the server (0 = none yet) */
    bool last_native;        /* last_fx/fy are unscaled display pixels (video mode) */
    bool sizing;             /* the user is dragging the window's frame (WM_ENTERSIZEMOVE) */
    /* step 1c: input and cursor through the server */
    bool srv_input;          /* the server injects input (Accessibility granted on the Mac) */
    bool srv_input_warned;   /* the missing permission was shown once this connection */
    bool srv_cursor;         /* g.cursor_img came from the server (display pixels) */
    bool last_srv;           /* last_fx/fy are server fractions of 65536 */
    /* step 3 */
    int srv_level;           /* the verified server's ServerInfo.version (RMCP_LEVEL_STEP3: clipboard, audio, files) */
    int audio_mode;          /* enum rmcp_audio: the Mac's sound on the PC (default), on both, or off */
    bool audio_on;           /* the server says its audio runs */
    bool apple_paused;       /* Screen Sharing sends no frames (rfb_set_paused) */
    bool srv_1c;             /* the server sent InputState: it also sends the cursor (step 1c) */
    rmcp_display srv_disp[RMCP_MAX_DISPLAYS];   /* the server's displays in pixels, from the last check */
    int srv_ndisp;
    int srv_state;           /* enum rmcp_session as the server last said (1d: lock screen) */
    DWORD srv_retry_at;      /* a lost server session is tried again at this tick (0 = no) */
    int srv_retry_ms;        /* the delay of the next attempt: 3 s, doubling up to 60 s */
    bool apple_idle;         /* the Screen Sharing picture was reduced to APPLE_IDLE_SCALE */
    LONG manual_milli;       /* manual scale last sent (x1000, after the points cap; 0 = none) */
} g;

static void srv_video_start(void);
static void srv_video_stop(bool restore);

/* The remmacc server's picture is on screen (Screen Sharing then runs paused, for input fallback,
   clipboard, the lock screen). */
static bool video_shown(void) { return g.srv && g.vid_w > 0; }
static bool shown_native(double *nw, double *nh);
static void release_input(void);

/* Server-side scaling steps (%) and wheel speeds (points per notch). */
static const int k_scales[] = { 100, 90, 80, 75, 66, 50, 33 };
static const int k_wheel[] = { 40, 120, 240, 480 };
enum { POP_MAIN = 1 };

/* ------------------------------------------------------------------ */
/* utilities                                                           */

static void to_utf8(const wchar_t *w, char *out, int outlen)
{
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, out, outlen, NULL, NULL);
    if (n <= 0) out[0] = 0;
}

static void status_text(const wchar_t *fmt, ...);   /* a note on the bar */
static int dock_height(void);

static void status_utf8(const char *s)
{
    wchar_t w[300];
    if (!MultiByteToWideChar(CP_UTF8, 0, s, -1, w, (int)ARRAY_LEN(w))) w[0] = 0;
    status_text(L"%ls", w);
}

static int dpi_scale(int v) { return MulDiv(v, (int)GetDpiForWindow(g.main), 96); }

/*
 * Windows 11 frame: dark title bar when apps use the dark theme, Mica backdrop. dwmapi.dll is
 * loaded from System32 at run time; on older builds the attributes are simply ignored.
 */
static void apply_window_theme(void)
{
    typedef HRESULT (WINAPI *set_attr_fn)(HWND, DWORD, LPCVOID, DWORD);
    static set_attr_fn set_attr;
    static bool loaded;
    DWORD light = 1, sz = sizeof light;
    BOOL dark;
    int backdrop = 2;      /* DWMSBT_MAINWINDOW (Mica) */
    if (!loaded) {
        HMODULE m = LoadLibraryExW(L"dwmapi.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
        set_attr = m ? (set_attr_fn)(void *)GetProcAddress(m, "DwmSetWindowAttribute") : NULL;
        loaded = true;
    }
    if (!set_attr || !g.main) return;
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                     L"AppsUseLightTheme", RRF_RT_REG_DWORD, NULL, &light, &sz) != ERROR_SUCCESS)
        light = 1;
    dark = TRUE;     /* the whole UI is dark now, whatever the Windows theme */
    (void)light;
    set_attr(g.main, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof dark);
    set_attr(g.main, 38 /* DWMWA_SYSTEMBACKDROP_TYPE */, &backdrop, sizeof backdrop);
}

/* ------------------------------------------------------------------ */
/* settings (HKCU, never the password)                                 */

static DWORD reg_dword(const wchar_t *name, DWORD def)
{
    DWORD v = def, sz = sizeof v;
    if (RegGetValueW(HKEY_CURRENT_USER, REG_PATH, name, RRF_RT_REG_DWORD, NULL, &v, &sz) != ERROR_SUCCESS) v = def;
    return v;
}

static void reg_str(const wchar_t *name, wchar_t *out, DWORD cch)
{
    DWORD sz = cch * sizeof(wchar_t);
    if (RegGetValueW(HKEY_CURRENT_USER, REG_PATH, name, RRF_RT_REG_SZ, NULL, out, &sz) != ERROR_SUCCESS) out[0] = 0;
}

static void reg_set_dword(const wchar_t *name, DWORD v)
{
    RegSetKeyValueW(HKEY_CURRENT_USER, REG_PATH, name, REG_DWORD, &v, sizeof v);
}

static void reg_set_str_at(const wchar_t *key, const wchar_t *name, const wchar_t *v)
{
    RegSetKeyValueW(HKEY_CURRENT_USER, key, name, REG_SZ, v, (DWORD)((wcslen(v) + 1) * sizeof(wchar_t)));
}

static void reg_set_str(const wchar_t *name, const wchar_t *v) { reg_set_str_at(REG_PATH, name, v); }

static void settings_load(void)
{
    reg_str(L"Host", g.host, ARRAY_LEN(g.host));
    reg_str(L"User", g.user, ARRAY_LEN(g.user));
    g.port = (int)reg_dword(L"Port", 5900);
    g.remember = reg_dword(L"Remember", 1) != 0;
    g.filter = (int)reg_dword(L"Filter", 0);
    if (g.filter < 0 || g.filter > 2) g.filter = 0;
    g.wheel_points = (int)reg_dword(L"WheelPoints", 120);
    if (g.wheel_points < 10 || g.wheel_points > 2000) g.wheel_points = 120;
    g.kb.swap_ctrl_cmd = reg_dword(L"SwapCtrlCmd", 0) != 0;
    g.capture = reg_dword(L"CaptureKeys", 1) != 0;
    g.server_scale_pct = (int)reg_dword(L"ServerScale", 100);
    if (g.server_scale_pct < 10 || g.server_scale_pct > 100) g.server_scale_pct = 100;
    g.quality = (int)reg_dword(L"Quality", RFB_QUALITY_ADAPTIVE);
    if (g.quality < RFB_QUALITY_ADAPTIVE || g.quality > RFB_QUALITY_FULL) g.quality = RFB_QUALITY_ADAPTIVE;
    g.srv_quality = (int)MIN(reg_dword(L"ImageQuality", SRVS_QUALITY_BALANCED), (DWORD)(SRVS_QUALITIES - 1));
    g.focus_anim = reg_dword(L"FocusAnim", 1) != 0;
    g.scale_auto = reg_dword(L"ScaleAuto", 0) != 0;
    g.slow_scale = reg_dword(L"SlowLinkScale", 1) != 0;
    g.fs_on_connect = reg_dword(L"FullscreenOnConnect", 0) != 0;
    g.rec_mic = reg_dword(L"RecordMicrophone", 0) != 0;
    g.clip_on = reg_dword(L"ClipboardSync", 1) != 0;
    g.srv_video = reg_dword(L"UseServerVideo", 0) != 0;     /* a new name: Screen Sharing is the main path again */
    g.audio_mode = (int)MIN(reg_dword(L"Audio", RMCP_AUDIO_CLIENT), (DWORD)RMCP_AUDIO_BOTH);    /* on: used as soon as the server is paired and verified */
    reg_str(L"FsMonitor", g.fs_monitor, ARRAY_LEN(g.fs_monitor));
    g.bar_auto = reg_dword(L"FsBarAuto", 1) != 0;
    g.bar_pinned = reg_dword(L"FsBarPinned", 0) != 0;
}

static void settings_save(void)
{
    if (g.remember) {
        reg_set_str(L"Host", g.host);
        reg_set_str(L"User", g.user);
        reg_set_dword(L"Port", (DWORD)g.port);
    }
    reg_set_dword(L"Remember", g.remember);
    reg_set_dword(L"Filter", (DWORD)g.filter);
    reg_set_dword(L"WheelPoints", (DWORD)g.wheel_points);
    reg_set_dword(L"SwapCtrlCmd", g.kb.swap_ctrl_cmd);
    reg_set_dword(L"CaptureKeys", g.capture);
    reg_set_dword(L"ServerScale", (DWORD)g.server_scale_pct);
    reg_set_dword(L"Quality", (DWORD)g.quality);
    reg_set_dword(L"ImageQuality", (DWORD)g.srv_quality);
    RegDeleteKeyValueW(HKEY_CURRENT_USER, REG_PATH, L"MaxFps");     /* the old fps choice (until 2026-12-02) */
    reg_set_dword(L"FocusAnim", g.focus_anim);
    RegDeleteKeyValueW(HKEY_CURRENT_USER, REG_PATH, L"InputFirst");  /* "input first", removed 2026-12-08 */
    reg_set_dword(L"ScaleAuto", g.scale_auto);
    reg_set_dword(L"SlowLinkScale", g.slow_scale);
    reg_set_dword(L"FullscreenOnConnect", g.fs_on_connect);
    reg_set_dword(L"RecordMicrophone", g.rec_mic);
    reg_set_dword(L"ClipboardSync", g.clip_on);
    reg_set_dword(L"UseServerVideo", g.srv_video);
    RegDeleteKeyValueW(HKEY_CURRENT_USER, REG_PATH, L"ServerVideo");  /* on by default until 2026-12-08 */
    reg_set_dword(L"Audio", (DWORD)g.audio_mode);
    reg_set_str(L"FsMonitor", g.fs_monitor);
    reg_set_dword(L"FsBarAuto", g.bar_auto);
    reg_set_dword(L"FsBarPinned", g.bar_pinned);
}

/* ------------------------------------------------------------------ */
/* cursor                                                              */

static HCURSOR make_cursor(const rfb_cursor *c, double scale)
{
    BITMAPV5HEADER bi;
    HBITMAP color, mask;
    ICONINFO ii;
    HCURSOR hc;
    void *bits = NULL;
    u8 *maskbits;
    HDC dc;
    int w, h;

    if (!c || c->w <= 0 || c->h <= 0 || !c->bgra) return NULL;
    if (scale <= 0) scale = 1;
    w = MAX(1, MIN(256, (int)(c->w * scale + 0.5)));
    h = MAX(1, MIN(256, (int)(c->h * scale + 0.5)));

    memset(&bi, 0, sizeof bi);
    bi.bV5Size = sizeof bi;
    bi.bV5Width = w;
    bi.bV5Height = -h;
    bi.bV5Planes = 1;
    bi.bV5BitCount = 32;
    bi.bV5Compression = BI_BITFIELDS;
    bi.bV5RedMask = 0x00FF0000;
    bi.bV5GreenMask = 0x0000FF00;
    bi.bV5BlueMask = 0x000000FF;
    bi.bV5AlphaMask = 0xFF000000;
    dc = GetDC(NULL);
    color = CreateDIBSection(dc, (BITMAPINFO *)&bi, DIB_RGB_COLORS, &bits, NULL, 0);
    ReleaseDC(NULL, dc);
    if (!color || !bits) return NULL;
    for (int y = 0; y < h; y++) {
        int sy = MIN(c->h - 1, y * c->h / h);
        for (int x = 0; x < w; x++) {
            int sx = MIN(c->w - 1, x * c->w / w);
            ((u32 *)bits)[y * w + x] = c->bgra[sy * c->w + sx];
        }
    }
    maskbits = calloc((size_t)((w + 15) / 16) * 2, (size_t)h);
    mask = CreateBitmap(w, h, 1, 1, maskbits);
    free(maskbits);
    memset(&ii, 0, sizeof ii);
    ii.fIcon = FALSE;
    ii.xHotspot = (DWORD)MIN(w - 1, (int)(c->hot_x * scale));
    ii.yHotspot = (DWORD)MIN(h - 1, (int)(c->hot_y * scale));
    ii.hbmMask = mask;
    ii.hbmColor = color;
    hc = (HCURSOR)CreateIconIndirect(&ii);
    DeleteObject(color);
    if (mask) DeleteObject(mask);
    return hc;
}

static HCURSOR make_dot_cursor(void)
{
    static u32 px[7 * 7];
    rfb_cursor c = { 7, 7, 3, 3, px };
    for (int y = 0; y < 7; y++)
        for (int x = 0; x < 7; x++) {
            int dx = x - 3, dy = y - 3, d = dx * dx + dy * dy;
            px[y * 7 + x] = d <= 4 ? 0xFFFFFFFFu : d <= 9 ? 0xFF000000u : 0;
        }
    return make_cursor(&c, 1.0);
}

static void rebuild_cursor(void)
{
    double scale = g.fb_w > 0 && g.dst.w > 0 ? (double)g.dst.w / g.fb_w : 1.0, nw, nh;
    if (g.srv_cursor && g.dst.w > 0 && shown_native(&nw, &nh)) scale = g.dst.w / nw;   /* the server's: display pixels */
    if (g.remote_cursor) { DestroyCursor(g.remote_cursor); g.remote_cursor = NULL; }
    g.cursor_hidden = false;
    if (g.cursor_img) {
        if (g.cursor_img->w == 0 || g.cursor_img->h == 0) g.cursor_hidden = true;
        else g.remote_cursor = make_cursor(g.cursor_img, scale);
    }
    {
        POINT pt;
        GetCursorPos(&pt);
        if (WindowFromPoint(pt) == g.view) SendMessageW(g.view, WM_SETCURSOR, (WPARAM)g.view, HTCLIENT);
    }
}

static void clear_cursor(void)
{
    if (g.cursor_img) { free(g.cursor_img->bgra); free(g.cursor_img); g.cursor_img = NULL; }
    if (g.remote_cursor) { DestroyCursor(g.remote_cursor); g.remote_cursor = NULL; }
    g.cursor_hidden = false;
}

/* ------------------------------------------------------------------ */
/* rendering                                                           */

static void compute_dst(void)
{
    RECT rc;
    int vw, vh, pw = g.fb_w, ph = g.fb_h;
    int top = dock_height();
    GetClientRect(g.view, &rc);
    vw = rc.right; vh = MAX(1, (int)rc.bottom - top);
    if (g.srv && g.vid_w > 0 && g.vid_h > 0) { pw = g.vid_w; ph = g.vid_h; }   /* the server's picture */
    if (pw <= 0 || ph <= 0) { g.dst = (rect_t){ 0, 0, 0, 0 }; return; }
    if ((long long)vw * ph <= (long long)vh * pw) {
        g.dst.w = vw;
        g.dst.h = (int)((long long)ph * vw / pw);
    } else {
        g.dst.h = vh;
        g.dst.w = (int)((long long)pw * vh / ph);
    }
    {
        /* The Mac's display at most at its real size, never enlarged, centred: in full screen
           (user, 2026-12-02: a 1920x1200 display on a bigger monitor stays 1920x1200) and in a
           window (2026-12-03). A display bigger than the area is still fitted. */
        double nw, nh, k;
        if (shown_native(&nw, &nh) && (k = MIN(nw / g.dst.w, nh / g.dst.h)) < 1.0) {
            g.dst.w = MAX(1, (int)(g.dst.w * k + 0.5));
            g.dst.h = MAX(1, (int)(g.dst.h * k + 0.5));
        }
    }
    g.dst.x = (vw - g.dst.w) / 2;
    g.dst.y = top + (vh - g.dst.h) / 2;
}

static void recreate_renderer(void)
{
    char err[256];
    bool video = g.srv != NULL;      /* its decoder lives on the old device: start it again */
    srv_video_stop(false);
    render_destroy(g.rnd);
    g.rnd = render_create(g.view, err, sizeof err);
    g.tex_w = g.tex_h = 0;
    g.need_full = true;
    g.bar_upload = g.cs_upload = g.dim_upload = g.fx_upload = true;
    if (!g.rnd) status_utf8(err);
    else render_set_filter(g.rnd, g.filter);
    if (video) srv_video_start();
}

static void bar_present(void);
static void screen_present(void);
static void pop_present(void);
static void files_present(void);
static void files_close(void);
static void screen_open(void);

static int cmp_float(const void *a, const void *b)
{
    float x = *(const float *)a, y = *(const float *)b;
    return (x > y) - (x < y);
}

/* Every 5 s with --log: how long decoded pixels wait before they are on screen. */
static void lat_report(double now)
{
    if (g.lat_t0 == 0) { g.lat_t0 = now; return; }
    if (now - g.lat_t0 < 5000) return;
    if (g.lat_n > 0) {
        float w[256], t[256];
        int n = MIN(g.lat_n, 256);
        memcpy(w, g.lat_wait, sizeof(float) * n);
        memcpy(t, g.lat_total, sizeof(float) * n);
        qsort(w, n, sizeof(float), cmp_float);
        qsort(t, n, sizeof(float), cmp_float);
        LOG("render %.1fs: %d frames, decoded->upload p50 %.1f / p90 %.1f / max %.1f ms, decoded->presented p50 %.1f / p90 %.1f / max %.1f ms, "
            "upload %.1f ms (%.1f MB), present %.1f ms",
            (now - g.lat_t0) / 1000.0, g.lat_n, w[n / 2], w[n * 9 / 10], w[n - 1], t[n / 2], t[n * 9 / 10], t[n - 1],
            g.lat_upload_ms, g.lat_mb, g.lat_present_ms);
    }
    g.lat_n = 0;
    g.lat_upload_ms = g.lat_present_ms = g.lat_mb = 0;
    g.lat_t0 = now;
}

static void draw(void)
{
    double t_oldest = 0, t_up = 0, t_pr;
    if (!g.rnd) return;
    files_present();
    screen_present();
    bar_present();
    pop_present();
    if (g.srv) {
        ID3D11Texture2D *tex;
        int w, h, tw, th;
        bool full;
        if (srvs_acquire(g.srv, &tex, &w, &h, &tw, &th, &full)) {
            bool ok = render_set_video(g.rnd, tex, w, h, tw, th, full);
            ID3D11Texture2D_Release(tex);
            if (ok && (w != g.vid_w || h != g.vid_h)) {
                /* The first picture moves keyboard and pointer from Screen Sharing to the server
                   (srv_input_on): nothing held on the old path may stay down there. */
                if (g.vid_w == 0 && g.srv_input) release_input();
                LOG("srv: picture %dx%d", w, h);
                g.vid_w = w;
                g.vid_h = h;
                compute_dst();
            }
        }
        srvs_frame_done(g.srv);
    }
    if (g.client && g.connected && g.srv && g.vid_w > 0) {
        rfb_fb_view v;               /* the Screen Sharing picture is not shown: only keep its state moving */
        if (rfb_fb_acquire(g.client, &v, false)) rfb_fb_release(g.client);
        g.need_full = true;          /* for when the server's video stops */
    } else if (g.client && g.connected) {
        rfb_fb_view v;
        if (rfb_fb_acquire(g.client, &v, g.need_full)) {
            t_oldest = v.t_oldest;
            t_up = rfb_time_ms();
            if (log_enabled() && t_oldest > 0)
                for (int i = 0; i < v.ndirty; i++) g.lat_mb += (double)v.dirty[i].w * v.dirty[i].h * 4 / 1048576.0;
            if (v.w != g.tex_w || v.h != g.tex_h) {
                render_set_source(g.rnd, v.w, v.h);
                g.tex_w = v.w;
                g.tex_h = v.h;
                v.dirty[0] = (rect_t){ 0, 0, v.w, v.h };
                v.ndirty = 1;
            }
            render_upload(g.rnd, v.px, v.stride, v.dirty, v.ndirty);
            rfb_fb_release(g.client);
            g.need_full = false;
        }
    }
    t_pr = rfb_time_ms();
    if (!render_present(g.rnd, &g.dst)) recreate_renderer();
    if (log_enabled() && t_oldest > 0) {
        double end = rfb_time_ms();
        int i = g.lat_n % 256;
        g.lat_wait[i] = (float)(t_up - t_oldest);
        g.lat_total[i] = (float)(end - t_oldest);
        g.lat_n++;
        g.lat_upload_ms += t_pr - t_up;
        g.lat_present_ms += end - t_pr;
        lat_report(end);
    }
}

/* ------------------------------------------------------------------ */
/* bars: docked (windowed) and auto-hide (full screen), popup menus    */

static void on_command(int id);
static void pop_close(void);
static void monitors_enum(void);
static void set_fullscreen(bool on);

/* Icons: Segoe Fluent Icons (Windows 11) / Segoe MDL2 Assets code points. */
static const fsbar_item k_bar_items[] = {          /* full screen */
    { ID_MENU, FSBAR_ICON, L"", L"Altre opzioni", false },
    { ID_DISPLAY_FIRST + 0, FSBAR_DISPLAY, L"1", NULL, false },
    { ID_DISPLAY_FIRST + 1, FSBAR_DISPLAY, L"2", NULL, false },
    { ID_DISPLAY_FIRST + 2, FSBAR_DISPLAY, L"3", NULL, false },
    { ID_DISPLAY_FIRST + 3, FSBAR_DISPLAY, L"4", NULL, false },
    { ID_DISPLAY_FIRST + 4, FSBAR_DISPLAY, L"5", NULL, false },
    { ID_DISPLAY_FIRST + 5, FSBAR_DISPLAY, L"6", NULL, false },
    { 0, FSBAR_SEP, NULL, NULL, false },
    { ID_SWAP_CTRL_CMD, FSBAR_TEXT, L"⌘", L"Ctrl di Windows come Command", false },
    { ID_CAPTURE_KEYS, FSBAR_ICON, L"", L"Cattura tasti di sistema (Win, Alt+Tab)", false },
    { ID_VIEW_ONLY, FSBAR_ICON, L"", L"Solo visualizzazione", false },
    { ID_CLIPBOARD, FSBAR_ICON, L"", L"Appunti condivisi con il Mac (testo formattato; immagini fino a 1 MB)", false },
    { ID_FILES, FSBAR_ICON, L"\xE8B7", L"Trasferimento file tra questo PC e il Mac", false },
    { 0, FSBAR_SEP, NULL, NULL, false },
    { ID_SHOT, FSBAR_ICON, L"\xE722", L"Screenshot del Mac: negli appunti e in Immagini\\remmacc (Ctrl+Alt+S)", false },
    { ID_REC, FSBAR_ICON, L"\xE7C8", L"Registra lo schermo del Mac in Video\\remmacc (Ctrl+Alt+R)", false },
    { 0, FSBAR_SEP, NULL, NULL, false },
    { ID_BAR_PIN, FSBAR_ICON, L"", L"Tieni la barra sempre visibile", false },
    { ID_MINIMIZE, FSBAR_ICON, L"", L"Riduci a icona", false },
    { ID_FULLSCREEN, FSBAR_ICON, L"", L"Esci da schermo intero (Ctrl+Alt+Invio)", false },
    { ID_DISCONNECT, FSBAR_ICON, L"", L"Disconnetti", true },
};

static const fsbar_item k_dock_items[] = {         /* windowed: docked at the top */
    { ID_MENU, FSBAR_ICON, L"", L"Altre opzioni", false },
    { ID_DISPLAY_FIRST + 0, FSBAR_DISPLAY, L"1", NULL, false },
    { ID_DISPLAY_FIRST + 1, FSBAR_DISPLAY, L"2", NULL, false },
    { ID_DISPLAY_FIRST + 2, FSBAR_DISPLAY, L"3", NULL, false },
    { ID_DISPLAY_FIRST + 3, FSBAR_DISPLAY, L"4", NULL, false },
    { ID_DISPLAY_FIRST + 4, FSBAR_DISPLAY, L"5", NULL, false },
    { ID_DISPLAY_FIRST + 5, FSBAR_DISPLAY, L"6", NULL, false },
    { 0, FSBAR_SEP, NULL, NULL, false },
    { ID_SWAP_CTRL_CMD, FSBAR_TEXT, L"⌘", L"Ctrl di Windows come Command", false },
    { ID_CAPTURE_KEYS, FSBAR_ICON, L"", L"Cattura tasti di sistema (Win, Alt+Tab)", false },
    { ID_VIEW_ONLY, FSBAR_ICON, L"", L"Solo visualizzazione", false },
    { ID_CLIPBOARD, FSBAR_ICON, L"", L"Appunti condivisi con il Mac (testo formattato; immagini fino a 1 MB)", false },
    { ID_FILES, FSBAR_ICON, L"\xE8B7", L"Trasferimento file tra questo PC e il Mac", false },
    { 0, FSBAR_SEP, NULL, NULL, false },
    { ID_SHOT, FSBAR_ICON, L"\xE722", L"Screenshot del Mac: negli appunti e in Immagini\\remmacc (Ctrl+Alt+S)", false },
    { ID_REC, FSBAR_ICON, L"\xE7C8", L"Registra lo schermo del Mac in Video\\remmacc (Ctrl+Alt+R)", false },
    { 0, FSBAR_SEP, NULL, NULL, false },
    { ID_FIT_WINDOW, FSBAR_ICON, L"\xE9A6", L"Finestra alla dimensione dello schermo del Mac, centrata", false },
    { ID_FULLSCREEN, FSBAR_ICON, L"", L"Schermo intero (Ctrl+Alt+Invio)", false },
    { ID_DISCONNECT, FSBAR_ICON, L"", L"Disconnetti", true },
};

static fsbar *cur_bar(void) { return g.fullscreen ? g.bar : g.dock; }

/* Height of the docked bar (0 in full screen, where the bar floats over the picture). */
static int dock_height(void)
{
    int w, h;
    if (g.fullscreen || !g.dock) return 0;
    fsbar_size(g.dock, &w, &h);
    return h;
}

static void bar_geom(int *x, int *y, int *w, int *h)
{
    RECT rc;
    GetClientRect(g.view, &rc);
    *x = *y = *w = *h = 0;
    if (!g.fullscreen) {
        if (!g.dock) return;
        fsbar_set_dock(g.dock, rc.right);
        fsbar_size(g.dock, w, h);
    } else {
        if (!g.bar) return;
        fsbar_set_dock(g.bar, rc.right);        /* full width, as in the window (user, 2026-11-29) */
        fsbar_size(g.bar, w, h);
        *y = g.bar_y;
    }
}

/* Uploads the current bar image when it changed and places it; called by draw(). */
static void bar_present(void)
{
    fsbar *b = cur_bar();
    int x, y, w, h;
    if (!g.rnd) return;
    bar_geom(&x, &y, &w, &h);
    if (!b || w <= 0) { render_place_layer(g.rnd, LAYER_BAR, false, 0, 0); return; }
    if (fsbar_dirty(b) || g.bar_upload || g.bar_uploaded != b) {
        const u32 *px = fsbar_render(b, &w, &h);
        g.bar_upload = !render_set_layer(g.rnd, LAYER_BAR, px, w, h);
        g.bar_uploaded = b;
    }
    render_place_layer(g.rnd, LAYER_BAR, y + h > 0, x, y);
}

static void bar_redraw(void)
{
    fsbar *b = cur_bar();
    if (b && fsbar_dirty(b)) draw();
}

/* The current bar takes clicks: always when docked, when open in full screen. */
static bool bar_interactive(void) { return g.fullscreen ? g.bar_open : g.dock != NULL; }

/* Item under a view point, FSBAR_OUTSIDE when the bar is not (even partly) on screen. */
static int bar_hit(int cx, int cy)
{
    fsbar *b = cur_bar();
    int x, y, w, h;
    if (!b) return FSBAR_OUTSIDE;
    bar_geom(&x, &y, &w, &h);
    if (w <= 0 || y + h <= 0) return FSBAR_OUTSIDE;
    return fsbar_hit(b, cx - x, cy - y);
}

static bool bar_note_active(void) { return g.bar_note[0] && (int)(g.bar_note_until - GetTickCount()) > 0; }

static void bar_update_label(void)
{
    const wchar_t *t = bar_note_active() ? g.bar_note : g.bar_stats;
    wchar_t r[300];
    if (rec_active()) {      /* recording: the elapsed time first, refreshed with the stats every second */
        unsigned s = (unsigned)rec_seconds();
        _snwprintf(r, ARRAY_LEN(r) - 1, L"● REC %u:%02u:%02u  ·  %ls", s / 3600, s / 60 % 60, s % 60, t);
        r[ARRAY_LEN(r) - 1] = 0;
        t = r;
    }
    if (g.bar) fsbar_set_label(g.bar, t);
    if (g.dock) fsbar_set_label(g.dock, t);
}

static void bar_schedule_hide(UINT ms)
{
    if (!g.fullscreen || !g.bar_open || g.bar_pinned || g.pop_open) return;
    SetTimer(g.view, TIMER_BAR_HIDE, ms, NULL);
    g.bar_hide_pending = true;
}

static void bar_set_open(bool open)
{
    if (!g.bar || !g.fullscreen) open = false;
    if (open == g.bar_open) return;
    g.bar_open = open;
    KillTimer(g.view, TIMER_BAR_HIDE);
    g.bar_hide_pending = false;
    if (!open && g.bar) {
        fsbar_set_hover(g.bar, 0, false);
        if (g.bar_press) { g.bar_press = 0; ReleaseCapture(); }
        pop_close();
    }
    SetTimer(g.view, TIMER_BAR_ANIM, BAR_ANIM_MS, NULL);
}

static void bar_animate(void)
{
    int x, y, w, h, step;
    if (!g.bar || !g.fullscreen) { KillTimer(g.view, TIMER_BAR_ANIM); return; }
    bar_geom(&x, &y, &w, &h);
    step = MAX(1, h / 6);     /* about 90 ms for the whole slide */
    if (g.bar_open) g.bar_y = MIN(0, g.bar_y + step);
    else g.bar_y = MAX(-h, g.bar_y - step);
    if (g.bar_y == (g.bar_open ? 0 : -h)) KillTimer(g.view, TIMER_BAR_ANIM);
    draw();
}

/* Shows a message on the bar for a few seconds; in full screen the bar opens for it. */
static void bar_note(const wchar_t *text, DWORD ms)
{
    if (!text || !text[0]) return;
    wcsncpy(g.bar_note, text, ARRAY_LEN(g.bar_note) - 1);
    g.bar_note[ARRAY_LEN(g.bar_note) - 1] = 0;
    g.bar_note_until = GetTickCount() + ms;
    bar_update_label();
    if (g.view) SetTimer(g.view, TIMER_NOTE, ms + 50, NULL);
    if (g.fullscreen) {
        bar_set_open(true);
        bar_schedule_hide(ms);
    }
    bar_redraw();
}

static void status_text(const wchar_t *fmt, ...)
{
    wchar_t buf[300];
    va_list ap;
    va_start(ap, fmt);
    _vsnwprintf(buf, ARRAY_LEN(buf) - 1, fmt, ap);
    va_end(ap);
    buf[ARRAY_LEN(buf) - 1] = 0;
    bar_note(buf, BAR_NOTE_MS);
}

static void bar_enter_fullscreen(void)
{
    int x, y, w, h;
    if (!g.bar) return;
    fsbar_set_dpi(g.bar, (int)GetDpiForWindow(g.main));
    g.bar_y = -10000;
    bar_geom(&x, &y, &w, &h);
    g.bar_y = -h;
    g.bar_open = false;
    g.bar_upload = true;
    if (g.bar_pinned) bar_set_open(true);
    else bar_note(L"Barra: puntatore al centro del bordo superiore, oppure Ctrl+Alt+Home", 3000);
}

static void bar_leave_fullscreen(void)
{
    KillTimer(g.view, TIMER_BAR_SHOW);
    KillTimer(g.view, TIMER_BAR_HIDE);
    KillTimer(g.view, TIMER_BAR_ANIM);
    g.bar_show_pending = g.bar_hide_pending = false;
    if (g.bar_press) { g.bar_press = 0; ReleaseCapture(); }
    g.bar_open = false;
    g.bar_y = -10000;
    if (g.bar) fsbar_set_hover(g.bar, 0, false);
    g.bar_upload = true;
}

/* Pointer moved over the view; true = it is on the bar (not sent to the Mac). */
static bool bar_mouse_move(int cx, int cy)
{
    fsbar *b = cur_bar();
    int hit;
    if (!b) return false;
    if (!g.bar_tracking) {
        TRACKMOUSEEVENT t = { sizeof t, TME_LEAVE, g.view, 0 };
        g.bar_tracking = TrackMouseEvent(&t) != 0;
    }
    if (g.bar_press) {
        hit = bar_hit(cx, cy);
        fsbar_set_hover(b, hit == g.bar_press ? hit : 0, hit == g.bar_press);
        bar_redraw();
        return true;
    }
    if (g.buttons) return false;          /* a drag on the Mac goes on undisturbed */
    hit = bar_hit(cx, cy);
    if (hit != FSBAR_OUTSIDE && bar_interactive()) {
        if (g.fullscreen) { KillTimer(g.view, TIMER_BAR_HIDE); g.bar_hide_pending = false; }
        fsbar_set_hover(b, hit > 0 ? hit : 0, false);
        bar_redraw();
        return true;
    }
    fsbar_set_hover(b, 0, false);
    bar_redraw();
    if (!g.fullscreen) return false;
    if (g.bar_open) {
        if (!g.bar_hide_pending)
            bar_schedule_hide(bar_note_active() ? g.bar_note_until - GetTickCount() + 50 : BAR_HIDE_MS);
    } else if (g.bar_auto) {
        int x, y, w, h;
        bar_geom(&x, &y, &w, &h);
        /* The bar is full width, but it opens only from the middle of the top edge, as before: the
           corners are where the Mac's menu bar has its menus and status icons. */
        x += MAX(0, (w - dpi_scale(1000)) / 2);
        w = MIN(w, dpi_scale(1000));
        if (cy <= 1 && cx >= x && cx < x + w) {
            if (!g.bar_show_pending) { SetTimer(g.view, TIMER_BAR_SHOW, BAR_SHOW_MS, NULL); g.bar_show_pending = true; }
        } else if (g.bar_show_pending) {
            KillTimer(g.view, TIMER_BAR_SHOW);
            g.bar_show_pending = false;
        }
    }
    return false;
}

/* A mouse button over the view; true = handled by the bar. */
static bool bar_mouse_button(UINT msg, int cx, int cy)
{
    fsbar *b = cur_bar();
    int hit;
    if (!b) return false;
    if (g.bar_press) {       /* the press started on the bar: so does its release */
        if (msg == WM_LBUTTONUP) {
            int id = g.bar_press;
            g.bar_press = 0;
            ReleaseCapture();
            hit = bar_hit(cx, cy);
            fsbar_set_hover(b, hit > 0 ? hit : 0, false);
            bar_redraw();
            if (hit == id && fsbar_enabled(b, id)) on_command(id);
        }
        return true;
    }
    if (g.buttons || !bar_interactive()) return false;
    hit = bar_hit(cx, cy);
    if (hit == FSBAR_OUTSIDE) return false;
    if ((msg == WM_LBUTTONDOWN || msg == WM_LBUTTONDBLCLK) && hit > 0 && fsbar_enabled(b, hit)) {
        g.bar_press = hit;
        SetCapture(g.view);
        fsbar_set_hover(b, hit, true);
        bar_redraw();
    }
    return true;             /* nothing that lands on the bar reaches the Mac */
}

static void bar_timer(WPARAM id)
{
    if (id == TIMER_BAR_ANIM) {
        bar_animate();
    } else if (id == TIMER_NOTE) {
        KillTimer(g.view, TIMER_NOTE);
        bar_update_label();
        bar_redraw();
    } else if (id == TIMER_BAR_SHOW) {
        POINT pt;
        int x, y, w, h;
        KillTimer(g.view, TIMER_BAR_SHOW);
        g.bar_show_pending = false;
        if (!g.fullscreen || !g.bar || g.buttons || !GetCursorPos(&pt) || !ScreenToClient(g.view, &pt)) return;
        bar_geom(&x, &y, &w, &h);
        if (pt.y <= 1 && pt.x >= x && pt.x < x + w) bar_set_open(true);
    } else if (id == TIMER_BAR_HIDE) {
        POINT pt;
        KillTimer(g.view, TIMER_BAR_HIDE);
        g.bar_hide_pending = false;
        if (g.bar_pinned || g.bar_press || g.pop_open) return;
        if (bar_note_active()) { bar_schedule_hide(g.bar_note_until - GetTickCount() + 50); return; }
        bar_update_label();
        if (GetCursorPos(&pt) && ScreenToClient(g.view, &pt) && bar_hit(pt.x, pt.y) != FSBAR_OUTSIDE) return;
        bar_set_open(false);
    }
}

/* Remote displays as last announced; the picker label shows which one is on screen. */
static void displays_refresh(void)
{
    int shown = 0;
    g.ndisp = g.client ? rfb_get_displays(g.client, g.disp, RFB_MAX_DISPLAYS, &g.disp_shown) : 0;
    for (int i = 0; i < g.ndisp; i++)
        if (g.disp[i].id == g.disp_shown) shown = i;
    if (g.ndisp > 1)
        _snwprintf(g.disp_label, ARRAY_LEN(g.disp_label) - 1, L"Schermo %d/%d ▾", shown + 1, g.ndisp);
    else
        wcscpy(g.disp_label, L"Schermo");
    g.disp_label[ARRAY_LEN(g.disp_label) - 1] = 0;
}

static void update_checks(void);

/*
 * Slow link: with Auto, the picture can be asked smaller than the area (x0.8, then x0.6, the
 * user's floor for non-Retina Macs) and enlarged on the GPU by the "Nitido" filter. Fewer pixels
 * to encode and send: -36% and -64%.
 */
static const double k_slow_steps[] = { 1.0, 0.8, 0.6 };
#define SLOW_DOWN_S   3        /* amber/red this many seconds in a row: one step down */
#define SLOW_UP_S     30       /* green this many seconds in a row: one step up */
#define SLOW_RETRY_MS 20000    /* slow again this soon after stepping up: that step failed... */
#define SLOW_BLOCK_MS 300000   /* ...so do not step up again for 5 minutes */
#define SLOW_HOLD_MS  5000     /* after a change: the full repaint must not count as slow */
/*
 * Remote link: the M4 at 2560x1440 1:1 sends 100-230 KB per full frame (2026-11-24). Over a
 * remote link (minimum TCP RTT above 15 ms, so never the LAN) slower than 15 Mbit/s, x0.8 is the
 * starting point and the floor: 2048x1152, about the M1's 1920x1200 that the user finds smooth.
 * The link estimate swings (10-26 Mbit/s within a minute, 2026-11-24) and every change of scale
 * repaints the whole screen, so the floor is sticky: lifted only after 2 minutes in a row at
 * 25 Mbit/s or more.
 */
#define REMOTE_RTT_MS   15.0
#define REMOTE_MBIT     15.0
#define REMOTE_FAST_MBIT 25.0
#define REMOTE_ON_S     5
#define REMOTE_OFF_S    120

/*
 * Auto scaling: the Mac encodes the shown display at the size of the picture area, so the image
 * arrives 1:1 (sharp text, no GPU resampling) and never bigger than needed (less bandwidth).
 * Native size = encoded size / current Mac-side scale, both from the last layout.
 */
/*
 * Unscaled size of the shown display. From the server's own list when it is known: while the
 * server sends the video, Screen Sharing runs paused at x0.25 and its layout can be stale (2026-11-27:
 * display 1 was asked at 480x300, a quarter of 1920x1200). Otherwise encoded size / Mac-side scale.
 */
static bool shown_native(double *nw, double *nh)
{
    for (int i = 0; i < g.srv_ndisp; i++)
        if (g.srv_disp[i].id == g.disp_shown || (g.disp_shown == 0 && g.srv_disp[i].main)) {
            *nw = g.srv_disp[i].w;
            *nh = g.srv_disp[i].h;
            return *nw >= 1 && *nh >= 1;
        }
    for (int i = 0; i < g.ndisp; i++)
        if (g.disp[i].id == g.disp_shown && g.disp[i].scale > 0) {
            /* The encoded size is rounded by the Mac: 2033 / 0.794 = 2560.4 is a 2560 display. */
            *nw = floor(g.disp[i].w / g.disp[i].scale + 0.5);
            *nh = floor(g.disp[i].h / g.disp[i].scale + 0.5);
            return *nw >= 1 && *nh >= 1;
        }
    return false;
}

static void srv_video_resize(void);

/*
 * Retina (2026-12-08): Screen Sharing never sends more than the shown display's points. A 5K
 * display (density 2) comes as 2560x1440 at most: twice the pixels say nothing more on the PC,
 * and cost four times the bytes (the user's rule, as for the server's capture).
 */
static double points_cap(void)
{
    for (int i = 0; i < g.ndisp; i++)
        if (g.disp[i].id == g.disp_shown && g.disp[i].density >= 1.5)
            return floor(1000.0 / g.disp[i].density) / 1000.0;
    return 1.0;
}

static double mac_scale(double f) { return MIN(f, points_cap()); }

/* Manual scale: sent again when the layout shows a new cap (first layout, another display). */
static void manual_scale_apply(bool force)
{
    double f;
    LONG milli;
    if (g.scale_auto || !g.client || !g.connected || g.apple_idle) return;
    f = mac_scale(g.server_scale_pct / 100.0);
    milli = (LONG)(f * 1000.0 + 0.5);
    if (!force && milli == g.manual_milli) return;
    g.manual_milli = milli;
    if (f < g.server_scale_pct / 100.0 - 0.001) LOG("ui: scale %d%% capped to the display's points: %.3f", g.server_scale_pct, f);
    rfb_set_server_scale(g.client, f);
}

static void autoscale_apply(void)
{
    RECT rc;
    int aw, ah;
    double nw = 0, nh = 0, f;
    if (g.srv) { srv_video_resize(); return; }     /* the server's video follows the window instead */
    if (!g.scale_auto || !g.client || !g.connected || g.recon) return;
    for (int i = 0; i < g.ndisp; i++)
        if (g.disp[i].id == g.disp_shown && g.disp[i].scale > 0) {
            nw = g.disp[i].w / g.disp[i].scale;
            nh = g.disp[i].h / g.disp[i].scale;
        }
    if (nw < 1 || nh < 1) return;
    /* The encoded size is rounded by the Mac: 2033 / 0.794 = 2560.4 is a 2560 display. */
    nw = floor(nw + 0.5);
    nh = floor(nh + 0.5);
    GetClientRect(g.view, &rc);
    aw = rc.right;
    ah = (int)rc.bottom - dock_height();
    if (aw < 64 || ah < 64) return;                 /* minimised or tiny: leave it */
    f = MIN(1.0, MIN(aw / nw, ah / nh));
    f = floor(MAX(0.25, f) * 1000.0) / 1000.0;      /* rounded down: never larger than the area */
    if (f >= 0.99) f = 1.0;                         /* native size: exactly 1:1, nothing for the Mac to scale */
    f = mac_scale(f);                               /* Retina: the display's points at most */
    if (g.slow_step > 0) f = floor(MAX(0.25, f * k_slow_steps[g.slow_step]) * 1000.0) / 1000.0;
    if (g.auto_factor > 0 && fabs(f - g.auto_factor) < 0.01) return;
    g.auto_factor = f;
    g.server_scale_pct = (int)(f * 100.0 + 0.5);
    LOG("ui: auto scaling %.3f (display %.0fx%.0f, picture area %dx%d, slow-link step x%.1f)", f, nw, nh, aw, ah,
        k_slow_steps[g.slow_step]);
    rfb_set_server_scale(g.client, f);
    update_checks();
}

/* Back to the plain Auto size (option off, manual scale, new connection). */
static void slow_reset(bool apply)
{
    g.slow_bad = g.slow_good = 0;
    g.slow_up_tick = g.slow_block = g.slow_hold = 0;
    g.remote = false;
    g.remote_s = g.fast_s = 0;
    if (!g.slow_step) return;
    g.slow_step = 0;
    if (apply) {
        LOG("ui: slow link: reduction removed");
        g.auto_factor = 0;
        autoscale_apply();
    }
}

/* Once a second, with the connection quality from flow control (0 green, 1 amber, 2 red). */
static void slow_link_tick(int q, const rfb_stats *st)
{
    DWORD now = GetTickCount();
    int step = g.slow_step, floor_step;
    if (!g.slow_scale || !g.scale_auto || g.recon || !g.connected || g.srv) return;
    {
        bool distant = st->rtt_min_ms > REMOTE_RTT_MS;
        bool remote_slow = distant && st->link_mbit > 0 && st->link_mbit < REMOTE_MBIT;
        bool fast = !distant || st->link_mbit >= REMOTE_FAST_MBIT;
        g.remote_s = remote_slow ? g.remote_s + 1 : 0;
        g.fast_s = fast ? g.fast_s + 1 : 0;
        if (!g.remote && g.remote_s >= REMOTE_ON_S) {
            g.remote = true;
            LOG("ui: remote link (RTT %.0f ms, %.1f Mbit/s): x0.8 is the floor", st->rtt_min_ms, st->link_mbit);
        } else if (g.remote && g.fast_s >= REMOTE_OFF_S) {
            g.remote = false;
            LOG("ui: link fast again (RTT %.0f ms, %.1f Mbit/s): floor lifted", st->rtt_min_ms, st->link_mbit);
        }
    }
    floor_step = g.remote ? 1 : 0;
    if (g.slow_hold && (LONG)(now - g.slow_hold) < 0) return;
    if (q >= 1) {
        g.slow_good = 0;
        if (++g.slow_bad >= SLOW_DOWN_S && step + 1 < (int)ARRAY_LEN(k_slow_steps)) step++;
    } else {
        g.slow_bad = 0;
        if (++g.slow_good >= SLOW_UP_S && step > floor_step && (!g.slow_block || (LONG)(now - g.slow_block) >= 0)) step--;
    }
    step = MAX(step, floor_step);
    if (step == g.slow_step) return;
    /* Only a slow link proves a step up wrong; the remote floor coming back does not. */
    if (step > g.slow_step && q >= 1 && g.slow_up_tick && now - g.slow_up_tick < SLOW_RETRY_MS) {
        g.slow_block = now + SLOW_BLOCK_MS;
        LOG("ui: slow link: stepping up failed, staying reduced for %d min", SLOW_BLOCK_MS / 60000);
    }
    if (step < g.slow_step) g.slow_up_tick = now;
    LOG("ui: slow link: picture x%.1f of the Auto size", k_slow_steps[step]);
    g.slow_step = step;
    g.slow_bad = g.slow_good = 0;
    g.slow_hold = now + SLOW_HOLD_MS;
    g.auto_factor = 0;
    autoscale_apply();
}

/*
 * remmacc server video (step 1b, docs/SERVER_STEP1.md). The capture size is the shown display
 * fitted into the picture area (never larger than the display), so the picture arrives 1:1.
 */
static void srv_video_size(int *w, int *h)
{
    RECT rc;
    int aw, ah;
    double nw, nh, f;
    GetClientRect(g.view, &rc);
    aw = MAX(64, (int)rc.right);
    ah = MAX(64, (int)rc.bottom - dock_height());
    if (!shown_native(&nw, &nh)) {
        nw = MAX(1, g.fb_w);         /* no layout: the Screen Sharing picture's shape */
        nh = MAX(1, g.fb_h);
    }
    f = MIN(1.0, MIN(aw / nw, ah / nh));
    if (f >= 0.99) f = 1.0;
    *w = MAX(64, (int)(nw * f)) & ~1;
    *h = MAX(64, (int)(nh * f)) & ~1;
}

/*
 * No frames from Screen Sharing while the server's picture is on screen: it stays for the lock
 * screen and as the fallback. Only with a 1c server, which sends the cursor: a 1b server leaves
 * the cursor shape to Screen Sharing's updates (2026-11-27: the Mac still ran the 1b binary).
 */
static void apple_pause(void)
{
    if (g.apple_paused || !g.srv_1c || g.vid_w <= 0 || !g.client || !g.connected) return;
    g.apple_paused = true;
    LOG("srv: Screen Sharing frames paused");
    rfb_set_paused(g.client, true);
}

/* Screen Sharing's own picture back to what the user chose. */
static void apple_restore(void)
{
    if (g.apple_paused && g.client) {
        g.apple_paused = false;
        LOG("srv: Screen Sharing frames resumed");
        rfb_set_paused(g.client, false);
    }
    if (!g.apple_idle) return;
    g.apple_idle = false;
    if (!g.client || !g.connected) return;
    LOG("srv: Screen Sharing picture back to %s", g.scale_auto ? "Auto" : "the chosen scale");
    if (g.scale_auto) {
        g.auto_factor = 0;
        autoscale_apply();
    } else {
        manual_scale_apply(true);
    }
}

/*
 * Screen Sharing for the lock screen (1d): the server can neither capture it usefully nor type
 * into its password field. Screen Sharing gets its frames back, at x1.0: a reduced picture set at
 * the lock screen used to stall the session at the unlock (PROTOCOL 1g). The user's own scale
 * comes back with apple_restore when the server's picture goes away for good.
 */
static void apple_show_lock(void)
{
    apple_restore();
    if (g.client && g.connected) {
        LOG("srv: lock screen: Screen Sharing shows it, at x1.0 for the unlock");
        rfb_set_server_scale(g.client, 1.0);
        g.apple_idle = true;
    }
}

static void srv_video_start(void)
{
    char host[256];
    int w, h;
    bool video = g.srv_state == RMCP_SESSION_ACTIVE;
    if (g.srv || !g.srv_video || !g.srv_ok || !g.client || !g.connected || !g.rnd) return;
    g.srv_retry_at = 0;
    to_utf8(g.host, host, sizeof host);
    srv_video_size(&w, &h);
    g.vid_w = g.vid_h = 0;
    g.srv = srvs_start(host, render_device(g.rnd), g.disp_shown, w, h, g.srv_quality, video, g.main,
                       WM_APP_SRVS, ++g.srv_id);
    if (!g.srv) {
        bar_note(L"Server remmacc: avvio non riuscito", BAR_NOTE_MS);
        apple_restore();
        return;
    }
    srvs_set_audio(g.srv, g.audio_mode);     /* sent at connect, to a server that has audio */
    LOG("srv: remmacc server session: display %u, %dx%d%s", g.disp_shown, w, h, video ? "" : ", video after the unlock");
    slow_reset(false);
    if (video) status_text(L"Server remmacc: connessione…");
    else apple_show_lock();
}

/* The Mac left its user's desktop (lock screen, another user): Screen Sharing takes over, the
   server's session stays and resumes the video after the unlock. */
static void srv_video_suspend(void)
{
    if (!g.srv || srvs_suspended(g.srv)) return;
    release_input();
    KillTimer(g.view, TIMER_SRV_PTR);
    srvs_suspend(g.srv);
    if (g.rnd) render_set_video(g.rnd, NULL, 0, 0, 0, 0, false);
    g.vid_w = g.vid_h = 0;
    g.last_srv = false;
    g.need_full = true;
    apple_show_lock();
    compute_dst();
    if (g.cursor_img) rebuild_cursor();
    InvalidateRect(g.view, NULL, FALSE);
    bar_note(L"Mac bloccato: lo sblocchi con Condivisione schermo, poi torna il server remmacc", 8000);
}

/* restore: give the Screen Sharing picture back its size (not when the server restarts at once). */
static void srv_video_stop(bool restore)
{
    if (!g.srv) return;
    release_input();          /* nothing stays pressed on the Mac, whichever way it went */
    KillTimer(g.view, TIMER_SRV_PTR);
    clipsync_set_server(NULL);          /* the clipboard goes back to Screen Sharing */
    g.audio_on = false;
    srvs_stop(g.srv);
    g.srv = NULL;
    g.srv_input = false;
    g.srv_1c = false;
    g.last_srv = false;
    if (g.rnd) render_set_video(g.rnd, NULL, 0, 0, 0, 0, false);
    g.vid_w = g.vid_h = 0;
    g.need_full = true;
    if (restore) apple_restore();
    compute_dst();
    if (g.cursor_img) rebuild_cursor();
    InvalidateRect(g.view, NULL, FALSE);
}

static void srv_video_resize(void)
{
    int w, h;
    if (!g.srv || g.sizing) return;      /* WM_EXITSIZEMOVE asks again */
    srv_video_size(&w, &h);
    srvs_resize(g.srv, g.disp_shown, w, h);
}

static void on_srvs_event(WPARAM ev, LPARAM id)
{
    if (!g.srv || (u32)id != g.srv_id) return;      /* a session already stopped */
    if (ev == SRVS_EV_READY) {
        if (srvs_level(g.srv) >= RMCP_LEVEL_STEP3) {
            clipsync_set_server(g.srv);    /* text, RTF, HTML and small images through the server */
            LOG("srv: clipboard through the server%s", g.audio_mode != RMCP_AUDIO_OFF ? ", audio asked" : "");
        } else {
            LOG("srv: this server has no clipboard, audio or file transfer (level %d): update remmaccd", srvs_level(g.srv));
        }
        status_text(L"Video dal server remmacc: %ls", !strcmp(srvs_codec(g.srv), "HEVC") ? L"HEVC" : L"H.264");
    } else if (ev == SRVS_EV_FRAME) {
        int had = g.vid_w;
        draw();
        if (g.vid_w > 0 && !had) {
            if (g.cursor_img) rebuild_cursor();
            if (g.client && g.connected) {
                /* the server's picture is on screen: Screen Sharing only needs to stay alive */
                g.apple_idle = true;
                LOG("srv: first picture on screen: Screen Sharing reduced to x%.2f", APPLE_IDLE_SCALE);
                rfb_set_server_scale(g.client, APPLE_IDLE_SCALE);
            }
            g.srv_retry_ms = 0;          /* it works: a later loss starts again from 3 s */
            apple_pause();
        }
    } else if (ev == SRVS_EV_CURSOR) {
        rfb_cursor *c = srvs_take_cursor(g.srv);
        if (c) {
            clear_cursor();
            g.cursor_img = c;
            g.srv_cursor = true;
            rebuild_cursor();
        }
    } else if (ev == SRVS_EV_INPUT) {
        int st = srvs_input_state(g.srv);
        bool on = st == RMCP_INPUT_OK;
        if (!g.srv_1c) {
            g.srv_1c = true;
            apple_pause();
        }
        if (on != g.srv_input) {
            release_input();      /* keys held on one path must not stay down when the other takes over */
            g.srv_input = on;
            LOG("srv: keyboard and pointer through %s", on ? "the remmacc server" : "Screen Sharing");
        }
        if (on) {
            bar_note(L"Tastiera e mouse passano dal server remmacc", BAR_NOTE_MS);
        } else if (st == RMCP_INPUT_NO_PERMISSION && !g.srv_input_warned) {
            g.srv_input_warned = true;
            bar_note(L"Il server remmacc non ha il permesso Accessibilità: tastiera e mouse passano da Condivisione schermo. "
                     L"Sul Mac: Impostazioni di Sistema > Privacy e sicurezza > Accessibilità > remmaccd", 15000);
        }
    } else if (ev == SRVS_EV_INFO) {
        rmcp_info in;
        if (!srvs_info(g.srv, &in)) return;
        if (in.ndisplays > 0) {      /* 0 while the displays sleep: keep what we knew */
            bool changed = in.ndisplays != g.srv_ndisp ||
                           memcmp(g.srv_disp, in.displays, sizeof(rmcp_display) * (size_t)in.ndisplays) != 0;
            g.srv_ndisp = MIN(in.ndisplays, RMCP_MAX_DISPLAYS);
            memcpy(g.srv_disp, in.displays, sizeof(rmcp_display) * (size_t)g.srv_ndisp);
            if (changed) {
                LOG("srv: the Mac's displays changed (%d)", in.ndisplays);
                srv_video_resize();
            }
        }
        if (in.session != g.srv_state) {
            g.srv_state = in.session;
            if (in.session != RMCP_SESSION_ACTIVE) {
                LOG("srv: the Mac is %s: Screen Sharing takes over", in.session == RMCP_SESSION_LOCKED ? "locked" : "on another user");
                srv_video_suspend();
            } else if (srvs_suspended(g.srv)) {
                LOG("srv: the Mac is unlocked: back to the server's picture");
                srv_video_resize();          /* the size may have changed meanwhile: stored for the resume */
                srvs_resume(g.srv);
                status_text(L"Mac sbloccato: torna il server remmacc");
            }
        }
    } else if (ev == SRVS_EV_CLIP) {
        clipsync_srv_changed();
    } else if (ev == SRVS_EV_AUDIO) {
        int st = srvs_audio_state(g.srv);
        g.audio_on = st == RMCP_AUDIO_RUNNING;
        if (st == RMCP_AUDIO_FAILED)
            bar_note(L"Audio del Mac non disponibile: sul Mac consenti a remmaccd la registrazione dell'audio di sistema "
                     L"(Impostazioni di Sistema > Privacy e sicurezza)", 12000);
        else if (st == RMCP_AUDIO_UNSUPPORTED)
            bar_note(L"Audio del Mac non disponibile: serve macOS 14.2 o successivo", 8000);
    } else if (ev == SRVS_EV_CLOSED) {
        wchar_t w[200], note[300];
        bool retry = srvs_retryable(g.srv);
        if (!MultiByteToWideChar(CP_UTF8, 0, srvs_error(g.srv), -1, w, (int)ARRAY_LEN(w))) w[0] = 0;
        srv_video_stop(true);
        if (retry && g.srv_video && g.srv_ok && g.connected) {
            g.srv_retry_ms = g.srv_retry_ms ? MIN(60000, g.srv_retry_ms * 2) : 3000;
            g.srv_retry_at = GetTickCount() + (DWORD)g.srv_retry_ms;
            LOG("srv: trying the server again in %d s", g.srv_retry_ms / 1000);
        }
        _snwprintf(note, ARRAY_LEN(note) - 1, L"Server remmacc interrotto%ls%ls: torna Condivisione schermo%ls",
                   w[0] ? L": " : L"", w, g.srv_retry_at ? L", nuovo tentativo tra poco" : L"");
        note[ARRAY_LEN(note) - 1] = 0;
        bar_note(note, 10000);
    }
}

static void bar_sync(void)
{
    fsbar *bars[2] = { g.bar, g.dock };
    for (int i = 0; i < 2; i++) {
        fsbar *b = bars[i];
        if (!b) continue;
        fsbar_set_checked(b, ID_SWAP_CTRL_CMD, g.kb.swap_ctrl_cmd);
        fsbar_set_checked(b, ID_CAPTURE_KEYS, g.capture);
        fsbar_set_checked(b, ID_VIEW_ONLY, g.view_only);
        fsbar_set_checked(b, ID_CLIPBOARD, g.clip_on);
        fsbar_set_checked(b, ID_BAR_PIN, g.bar_pinned);
        fsbar_set_checked(b, ID_MENU, g.pop_open && g.pop_kind == POP_MAIN);
        fsbar_set_glyph(b, ID_BAR_PIN, g.bar_pinned ? L"" : L"",
                        g.bar_pinned ? L"Nascondi la barra automaticamente" : L"Tieni la barra sempre visibile");
        /* User, 2026-12-13: one button per Mac display, no picker menu; none with a single display. */
        for (int k = 0; k < BAR_DISPLAYS; k++) {
            int id = ID_DISPLAY_FIRST + k;
            bool on = g.connected && g.ndisp > 1 && k < g.ndisp;
            fsbar_set_visible(b, id, on);
            if (!on) continue;
            _snwprintf(g.disp_tip[k], ARRAY_LEN(g.disp_tip[k]) - 1, L"Schermo %d%ls · %d × %d", k + 1,
                       g.disp[k].main ? L" (principale)" : L"", g.disp[k].w, g.disp[k].h);
            g.disp_tip[k][ARRAY_LEN(g.disp_tip[k]) - 1] = 0;
            fsbar_set_glyph(b, id, k == 0 ? L"1" : k == 1 ? L"2" : k == 2 ? L"3" : k == 3 ? L"4" : k == 4 ? L"5" : L"6",
                            g.disp_tip[k]);
            fsbar_set_checked(b, id, g.disp[k].id == g.disp_shown);
        }
        fsbar_set_enabled(b, ID_DISCONNECT, g.client != NULL);
        fsbar_set_enabled(b, ID_FIT_WINDOW, g.connected);
        fsbar_set_enabled(b, ID_FILES, g.connected && g.srv_ok && g.srv_level >= RMCP_LEVEL_STEP3);
        fsbar_set_checked(b, ID_FILES, fx_visible());
        fsbar_set_enabled(b, ID_SHOT, g.connected && !fx_visible());
        fsbar_set_enabled(b, ID_REC, (g.connected && !fx_visible()) || rec_active());
        fsbar_set_checked(b, ID_REC, rec_active());
        fsbar_set_glyph(b, ID_REC, L"\xE7C8", rec_active() ? L"Ferma la registrazione (Ctrl+Alt+R)"
                                                         : L"Registra lo schermo del Mac in Video\\remmacc (Ctrl+Alt+R)");
    }
    bar_redraw();
}

/* ---- popup menus (menu.c): the "⋯" menu and the display picker ---- */

static void pop_build(void)
{
    static const wchar_t *const scale_l[] = { L"100%", L"90%", L"80%", L"75%", L"66%", L"50%", L"33%" };
    static const wchar_t *const qual_l[] = { L"Adattiva", L"Migliaia di colori", L"Piena" };
    static const wchar_t *const filt_l[] = { L"Nitido", L"Morbido", L"Pixel" };
    static const wchar_t *const wheel_l[] = { L"Lenta", L"Normale", L"Veloce", L"Molto veloce" };
    /* The keys for the Mac live here, not in the bar (user, 2026-12-13). */
    static const wchar_t *const keys_l[] = { L"Command+Tab", L"Spotlight", L"Mission Control" };
    static const int keys_ids[] = { ID_SEND_CMD_TAB, ID_SEND_CMD_SPACE, ID_SEND_MISSION };
    static const wchar_t *const send_l[] = { L"Uscita forzata", L"Command+Q", L"Blocca schermo" };
    static const int send_ids[] = { ID_SEND_FORCE_QUIT, ID_SEND_CMD_Q, ID_SEND_LOCK };
    menu *m = g.pop;
    int ids[8], sel = 0;
    menu_clear(m);
    menu_set_dpi(m, (int)GetDpiForWindow(g.main));
    /* The options of Screen Sharing's picture do nothing while the server's video is on screen. */
    bool apple_pic = !video_shown();
    menu_action(m, ID_CONNECT, g.connected ? L"Connetti a un altro Mac…" : L"Connetti…", L"Ctrl+N", true);
    menu_action(m, ID_DISCONNECT, L"Disconnetti", NULL, g.client != NULL);
    menu_sep(m);
    {   /* "Auto" first, then the fixed steps */
        const wchar_t *labels[8];
        wchar_t auto_l[24];
        if (g.scale_auto && g.connected) _snwprintf(auto_l, ARRAY_LEN(auto_l) - 1, L"Auto (%d%%)", g.server_scale_pct);
        else wcscpy(auto_l, L"Auto");
        auto_l[ARRAY_LEN(auto_l) - 1] = 0;
        ids[0] = ID_SCALE_AUTO;
        labels[0] = auto_l;
        for (int i = 0; i < (int)ARRAY_LEN(k_scales); i++) {
            ids[i + 1] = ID_SCALE_FIRST + i;
            labels[i + 1] = scale_l[i];
            if (abs(k_scales[i] - g.server_scale_pct) < abs(k_scales[sel] - g.server_scale_pct)) sel = i;
        }
        menu_chips(m, L"Riduzione sul Mac (Auto: adatta alla finestra)", ids, labels,
                   (int)ARRAY_LEN(k_scales) + 1, g.scale_auto ? 0 : sel + 1, apple_pic);
    }
    for (int i = 0; i < 3; i++) ids[i] = ID_QUAL_ADAPTIVE + i;
    menu_chips(m, L"Qualità colore", ids, qual_l, 3, g.quality, apple_pic);
    for (int i = 0; i < 3; i++) ids[i] = ID_FILTER_BICUBIC + i;
    menu_chips(m, L"Ingrandimento dell'immagine", ids, filt_l, 3, g.filter, true);
    sel = 1;
    for (int i = 0; i < (int)ARRAY_LEN(k_wheel); i++) { ids[i] = ID_WHEEL_FIRST + i; if (k_wheel[i] == g.wheel_points) sel = i; }
    menu_chips(m, L"Velocità della rotella", ids, wheel_l, (int)ARRAY_LEN(k_wheel), sel, true);
    menu_sep(m);
    menu_toggle(m, ID_FOCUS_ANIM, L"Priorità al puntatore durante le animazioni", NULL, g.focus_anim, apple_pic);
    menu_toggle(m, ID_SLOW_SCALE, L"Riduci l'immagine se la rete è lenta (con Auto)", NULL, g.slow_scale, apple_pic);
    menu_toggle(m, ID_BAR_AUTO, L"Barra a schermo intero dal bordo superiore", NULL, g.bar_auto, true);
    menu_toggle(m, ID_FS_ON_CONNECT, L"Schermo intero appena connesso", NULL, g.fs_on_connect, true);
    monitors_enum();
    if (g.nmons > 1) {      /* which PC monitor full screen uses */
        static wchar_t mon_l[8][24];
        const wchar_t *labels[8];
        int msel = 0, n = MIN(g.nmons, 7);
        ids[0] = ID_FSMON_AUTO;
        labels[0] = L"Dove sta la finestra";
        for (int i = 0; i < n; i++) {
            const RECT *r = &g.mons[i].rcMonitor;
            _snwprintf(mon_l[i], ARRAY_LEN(mon_l[i]) - 1, L"%d: %ld×%ld", i + 1, r->right - r->left, r->bottom - r->top);
            mon_l[i][ARRAY_LEN(mon_l[i]) - 1] = 0;
            ids[i + 1] = ID_FSMON_FIRST + i;
            labels[i + 1] = mon_l[i];
            if (g.fs_monitor[0] && !wcscmp(g.mons[i].szDevice, g.fs_monitor)) msel = i + 1;
        }
        menu_chips(m, L"Monitor del PC per lo schermo intero", ids, labels, n + 1, msel, true);
    }
    menu_sep(m);
    menu_chips(m, L"Invia al Mac", keys_ids, keys_l, 3, -1, g.connected && !g.view_only);
    menu_chips(m, L"Invia al Mac: uscita e blocco", send_ids, send_l, 3, -1, g.connected && !g.view_only);
    menu_action(m, ID_REFRESH, L"Aggiorna schermo", NULL, g.connected);
    if (!g.fullscreen) menu_action(m, ID_FIT_WINDOW, L"Finestra alla dimensione del Mac (centrata)", NULL, g.connected);
    menu_action(m, ID_SHOT, L"Screenshot del Mac", L"Ctrl+Alt+S", g.connected && !fx_visible());
    menu_action(m, ID_REC, rec_active() ? L"Ferma la registrazione" : L"Registra lo schermo del Mac", L"Ctrl+Alt+R",
                (g.connected && !fx_visible()) || rec_active());
    menu_toggle(m, ID_REC_MIC, L"Registra anche il microfono", NULL, g.rec_mic, !rec_active());
    menu_sep(m);
    {
        char h[256];
        to_utf8(g.host, h, sizeof h);
        menu_action(m, ID_SRV_PAIR, L"Abbina il server remmacc (dagli appunti)", NULL, g.host[0] != 0);
        if (h[0] && srvlink_paired(h)) {
            static const wchar_t *const audio_l[] = { L"Sul PC", L"Sul PC e sul Mac", L"Spento" };
            static const int audio_ids[] = { ID_AUDIO_PC, ID_AUDIO_BOTH, ID_AUDIO_OFF };
            static const wchar_t *const imgq_l[] = { L"Veloce", L"Bilanciata", L"Migliore" };
            static const int imgq_ids[] = { ID_IMGQ_FIRST, ID_IMGQ_FIRST + 1, ID_IMGQ_FIRST + 2 };
            menu_toggle(m, ID_SRV_VIDEO, L"Usa il server remmacc (immagine e input)", NULL, g.srv_video, true);
            menu_chips(m, L"Qualità dell'immagine (con il server remmacc)", imgq_ids, imgq_l, 3, g.srv_quality, true);
            menu_chips(m, L"Audio del Mac (con il server remmacc)", audio_ids, audio_l, 3,
                       g.audio_mode == RMCP_AUDIO_CLIENT ? 0 : g.audio_mode == RMCP_AUDIO_BOTH ? 1 : 2, true);
            menu_action(m, ID_FILES, L"Trasferimento file…", NULL, g.srv_ok && g.srv_level >= RMCP_LEVEL_STEP3);
            menu_action(m, ID_SRV_FORGET, L"Dimentica il server remmacc", NULL, true);
        }
    }
    menu_action(m, ID_ABOUT, L"Informazioni su remmacc", NULL, true);
    menu_action(m, ID_EXIT, L"Esci", L"Alt+F4", true);
}

static void pop_present(void)
{
    int w, h;
    if (!g.rnd || !g.pop) return;
    if (!g.pop_open) { render_place_layer(g.rnd, LAYER_MENU, false, 0, 0); return; }
    if (menu_dirty(g.pop) || g.pop_upload) {
        const u32 *px = menu_render(g.pop, &w, &h);
        g.pop_upload = !render_set_layer(g.rnd, LAYER_MENU, px, w, h);
    }
    render_place_layer(g.rnd, LAYER_MENU, true, g.pop_x, g.pop_y);
}

static void pop_open_at(int kind, int anchor)
{
    fsbar *b = cur_bar();
    rect_t r;
    RECT rc;
    int bx, by, bw, bh, mw, mh;
    if (!g.pop || !b) return;
    if (g.pop_open && g.pop_kind == kind) { pop_close(); return; }
    g.pop_kind = kind;
    pop_build();
    menu_set_hover(g.pop, 0, false);
    bar_geom(&bx, &by, &bw, &bh);
    if (!fsbar_item_rect(b, anchor, &r)) r = (rect_t){ 0, 0, 0, bh };
    GetClientRect(g.view, &rc);
    g.pop_y = MAX(0, by) + bh + dpi_scale(4);
    menu_set_max_height(g.pop, (int)rc.bottom - g.pop_y - dpi_scale(8));   /* short window: more columns */
    menu_size(g.pop, &mw, &mh);
    g.pop_x = MAX(dpi_scale(8), MIN(bx + r.x, (int)rc.right - dpi_scale(8) - mw));
    g.pop_open = true;
    g.pop_upload = true;
    if (g.fullscreen) { KillTimer(g.view, TIMER_BAR_HIDE); g.bar_hide_pending = false; }
    bar_sync();
    draw();
}

static void pop_close(void)
{
    if (!g.pop_open) return;
    g.pop_open = false;
    g.pop_press = 0;
    bar_sync();
    draw();
    bar_schedule_hide(BAR_HIDE_MS);
}

static int pop_hit(int cx, int cy)
{
    if (!g.pop_open) return MENU_OUTSIDE;
    return menu_hit(g.pop, cx - g.pop_x, cy - g.pop_y);
}

/* Mouse while a popup is open; true = consumed. A click outside closes it (and goes nowhere). */
static bool pop_mouse(UINT msg, int cx, int cy)
{
    int hit;
    if (!g.pop_open) return false;
    hit = pop_hit(cx, cy);
    switch (msg) {
    case WM_MOUSEMOVE:
        menu_set_hover(g.pop, hit > 0 ? hit : 0, g.pop_press && hit == g.pop_press);
        if (menu_dirty(g.pop)) draw();
        return hit != MENU_OUTSIDE;
    case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK:
        if (hit == MENU_OUTSIDE) { pop_close(); return true; }
        if (hit > 0 && menu_enabled(g.pop, hit)) {
            g.pop_press = hit;
            menu_set_hover(g.pop, hit, true);
            draw();
        }
        return true;
    case WM_LBUTTONUP:
        if (g.pop_press) {
            int id = g.pop_press;
            g.pop_press = 0;
            menu_set_hover(g.pop, hit > 0 ? hit : 0, false);
            if (hit == id) {
                bool closes = menu_closes_on(g.pop, id);
                if (closes) pop_close();
                on_command(id);              /* rebuilds the menu if it stays open */
            }
            draw();
            return true;
        }
        return hit != MENU_OUTSIDE;
    default:
        if (hit == MENU_OUTSIDE && (msg == WM_RBUTTONDOWN || msg == WM_MBUTTONDOWN)) { pop_close(); return true; }
        return hit != MENU_OUTSIDE;
    }
}

/* ------------------------------------------------------------------ */
/* layout / view modes                                                 */

static void update_checks(void)
{
    if (g.pop_open) { pop_build(); g.pop_upload = true; }
    bar_sync();
}

static void layout(void)
{
    RECT rc;
    GetClientRect(g.main, &rc);
    MoveWindow(g.view, 0, 0, rc.right, MAX(1, rc.bottom), TRUE);
}

/* PC monitors, for the full-screen choice (refreshed whenever the menu is built). */
static BOOL CALLBACK monitor_found(HMONITOR h, HDC dc, LPRECT r, LPARAM lp)
{
    (void)dc; (void)r; (void)lp;
    if (g.nmons >= (int)ARRAY_LEN(g.mons)) return FALSE;
    g.mons[g.nmons].cbSize = sizeof g.mons[0];
    if (GetMonitorInfoW(h, (MONITORINFO *)&g.mons[g.nmons])) g.nmons++;
    return TRUE;
}

static void monitors_enum(void)
{
    g.nmons = 0;
    EnumDisplayMonitors(NULL, NULL, monitor_found, 0);
}

/* The monitor for full screen: the chosen one if it is still connected, else where the window is. */
static void fullscreen_monitor(MONITORINFO *mi)
{
    if (g.fs_monitor[0]) {
        monitors_enum();
        for (int i = 0; i < g.nmons; i++)
            if (!wcscmp(g.mons[i].szDevice, g.fs_monitor)) { *mi = *(MONITORINFO *)&g.mons[i]; return; }
    }
    GetMonitorInfoW(MonitorFromWindow(g.main, MONITOR_DEFAULTTONEAREST), mi);
}

static void set_fullscreen(bool on)
{
    if (on == g.fullscreen) return;
    pop_close();
    if (on) {
        MONITORINFO mi = { sizeof mi };
        g.wp_prev.length = sizeof g.wp_prev;
        GetWindowPlacement(g.main, &g.wp_prev);
        fullscreen_monitor(&mi);
        g.fullscreen = true;
        SetWindowLongPtrW(g.main, GWL_STYLE, WS_POPUP | WS_VISIBLE | WS_CLIPCHILDREN);
        SetWindowPos(g.main, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top,
                     mi.rcMonitor.right - mi.rcMonitor.left, mi.rcMonitor.bottom - mi.rcMonitor.top,
                     SWP_FRAMECHANGED | SWP_NOOWNERZORDER);
    } else {
        bar_leave_fullscreen();
        g.fullscreen = false;
        SetWindowLongPtrW(g.main, GWL_STYLE, WS_OVERLAPPEDWINDOW | WS_VISIBLE | WS_CLIPCHILDREN);
        SetWindowPlacement(g.main, &g.wp_prev);
        SetWindowPos(g.main, NULL, 0, 0, 0, 0,
                     SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER);
    }
    layout();
    compute_dst();
    if (on) bar_enter_fullscreen();
    g.bar_upload = true;
    update_checks();
    SetFocus(g.view);
    InvalidateRect(g.view, NULL, FALSE);
}

/*
 * The window at the Mac display's real size, centred on its monitor (the bar's button and the ⋯ menu;
 * user, 2026-12-03). A display as big as the monitor or bigger gets the whole work area, and the
 * picture is then reduced to fit. A Retina display counts by its points (see points_cap).
 */
static bool size_at_100(int *w, int *h, RECT *work)
{
    RECT wr, vr;
    MONITORINFO mi = { sizeof mi };
    int extra_w, extra_h, mw, mh, pw = g.fb_w, ph = g.fb_h;
    double nw, nh;
    if (shown_native(&nw, &nh)) {                  /* the display, not a scaled picture */
        double cap = g.srv ? 1.0 : points_cap();
        pw = (int)(nw * cap + 0.5);
        ph = (int)(nh * cap + 0.5);
    }
    *w = *h = 0;
    if (pw <= 0 || ph <= 0) return false;
    GetWindowRect(g.main, &wr);
    GetClientRect(g.view, &vr);
    extra_w = (wr.right - wr.left) - vr.right;
    extra_h = (wr.bottom - wr.top) - vr.bottom + dock_height();
    GetMonitorInfoW(MonitorFromWindow(g.main, MONITOR_DEFAULTTONEAREST), &mi);
    *work = mi.rcWork;
    mw = (int)(mi.rcWork.right - mi.rcWork.left);
    mh = (int)(mi.rcWork.bottom - mi.rcWork.top);
    *w = MIN(pw + extra_w, mw);
    *h = MIN(ph + extra_h, mh);
    return pw + extra_w <= mw && ph + extra_h <= mh;
}

static void fit_window(void)
{
    RECT work;
    int w, h;
    if (g.fullscreen) return;
    if (IsZoomed(g.main)) ShowWindow(g.main, SW_RESTORE);
    size_at_100(&w, &h, &work);
    if (w <= 0 || h <= 0) return;
    SetWindowPos(g.main, NULL, work.left + ((int)(work.right - work.left) - w) / 2,
                 work.top + ((int)(work.bottom - work.top) - h) / 2, w, h, SWP_NOZORDER | SWP_NOACTIVATE);
}

/* ------------------------------------------------------------------ */
/* connection lifecycle                                                */

static void set_title(const char *name_utf8)
{
    wchar_t t[400], n[256];
    if (name_utf8 && *name_utf8 && MultiByteToWideChar(CP_UTF8, 0, name_utf8, -1, n, (int)ARRAY_LEN(n))) {
        _snwprintf(t, ARRAY_LEN(t) - 1, L"%ls - %ls (%ls)", n, APP_TITLE, g.host);
        t[ARRAY_LEN(t) - 1] = 0;
        SetWindowTextW(g.main, t);
    } else {
        SetWindowTextW(g.main, APP_TITLE);
    }
}

static void kb_send(void *ctx, u32 keysym, bool down)
{
    (void)ctx;
    if (g.client && g.connected && !g.view_only) rfb_send_key(g.client, keysym, down);
}

/* Keyboard and pointer go through the remmacc server: its picture is on screen and it may inject. */
static bool srv_input_on(void) { return video_shown() && g.srv_input; }

static void kb_mac_send(void *ctx, u16 code, bool down)
{
    (void)ctx;
    if (g.srv && !g.view_only) srvs_key(g.srv, code, down);
}

/* A key from the window or the low-level hook, to whichever path is in use. */
static void key_dispatch(HWND hwnd, UINT vk, LPARAM lp, bool down)
{
    if (srv_input_on()) kb_key_mac(&g.kb, hwnd, vk, lp, down, kb_mac_send, NULL);
    else kb_key(&g.kb, hwnd, vk, lp, down, kb_send, NULL);
}

static u8 rmcp_buttons(u8 rfb)
{
    return (u8)(((rfb & RFB_BTN_LEFT) ? RMCP_BTN_LEFT : 0) | ((rfb & RFB_BTN_RIGHT) ? RMCP_BTN_RIGHT : 0) |
                ((rfb & RFB_BTN_MIDDLE) ? RMCP_BTN_MIDDLE : 0));
}

/* The last pointer position, in whichever coordinates send_pointer chose for it. */
static void pointer_send(u8 buttons)
{
    if (g.last_srv) {
        if (srvs_pointer(g.srv, g.disp_shown, (u16)g.last_fx, (u16)g.last_fy, rmcp_buttons(buttons)))
            SetTimer(g.view, TIMER_SRV_PTR, 16, NULL);
    } else if (g.last_native) {
        rfb_send_pointer_native(g.client, g.last_fx, g.last_fy, buttons);
    } else {
        rfb_send_pointer(g.client, g.last_fx, g.last_fy, buttons);
    }
}

static void release_input(void)
{
    kb_release_all(&g.kb, kb_send, NULL);
    kb_release_all_mac(&g.kb, kb_mac_send, NULL);
    if (g.buttons && g.client && g.connected && !g.view_only) {
        g.buttons = 0;
        pointer_send(0);
    }
    g.buttons = 0;
}

static void disconnect(void)
{
    if (!g.client) return;
    if (rec_active()) rec_stop();     /* the file is closed; WM_APP_REC tells */
    release_input();
    srv_video_stop(false);    /* the server's session goes with this connection */
    files_close();            /* and the file transfer with it */
    g.srv_ok = false;
    g.srv_level = 0;
    g.srv_ndisp = 0;
    g.srv_state = RMCP_SESSION_ACTIVE;
    g.srv_retry_at = 0;
    g.srv_retry_ms = 0;
    g.apple_idle = false;
    g.apple_paused = false;
    g.srv_input_warned = false;
    g.srv_cursor = false;
    rfb_stop(g.client);       /* joins the protocol thread, aborts the socket */
    clipsync_set_client(NULL); /* joins an image upload (it fails now) before the client goes */
    rfb_destroy(g.client);
    g.client = NULL;
    g.connected = false;
    g.recon = g.recon_press = false;        /* the reconnect card goes with the session */
    g.fb_w = g.fb_h = 0;
    if (g.rnd) render_set_source(g.rnd, 0, 0);
    g.tex_w = g.tex_h = 0;
    clear_cursor();
    compute_dst();
    set_title(NULL);
    wcscpy(g.bar_stats, L"Non connesso");
    bar_update_label();
    if (g.bar) fsbar_set_dot(g.bar, 0);
    if (g.dock) fsbar_set_dot(g.dock, 0);
    update_checks();
    if (!g.quitting) screen_open();      /* back to the connection screen */
    InvalidateRect(g.view, NULL, FALSE);
}

/*
 * remmacc server check (docs/SERVER_STEP1.md): pairing, or a verified handshake with the stored
 * pairing, on a worker thread, once per connection when Screen Sharing is up. Its success starts
 * the server's video and input (srv_video_start) when that option is on.
 */
typedef struct srv_job {
    char host[256];
    char pairing[RMCP_PAIRING_LEN + 8];
    bool pair, ok, paired_now;
    rmcp_info info;
    char err[200];
} srv_job;

static DWORD WINAPI srv_job_thread(void *arg)
{
    srv_job *j = arg;
    j->ok = srvlink_check(j->host, j->pair ? j->pairing : NULL, &j->info, &j->paired_now, j->err, sizeof j->err);
    SecureZeroMemory(j->pairing, sizeof j->pairing);
    if (!PostMessageW(g.main, WM_APP_SRVLINK, 0, (LPARAM)j)) free(j);
    return 0;
}

static void srv_check_start(const char *pairing)
{
    srv_job *j = calloc(1, sizeof *j);
    HANDLE th;
    if (!j) return;
    to_utf8(g.host, j->host, sizeof j->host);
    if (pairing) {
        snprintf(j->pairing, sizeof j->pairing, "%s", pairing);
        j->pair = true;
    }
    LOG("server: %s %s:%d", pairing ? "pairing with" : "checking", j->host, RMCP_PORT);
    th = CreateThread(NULL, 0, srv_job_thread, j, 0, NULL);
    if (th) CloseHandle(th);
    else {
        SecureZeroMemory(j, sizeof *j);
        free(j);
    }
}

static void srv_job_done(srv_job *j)
{
    static const wchar_t *const states[3] = { L"sessione attiva", L"schermo bloccato", L"nessun utente" };
    wchar_t name[RMCP_MAX_NAME + 1], model[RMCP_MAX_NAME + 1], err[200];
    if (j->ok) {
        MultiByteToWideChar(CP_UTF8, 0, j->info.name, -1, name, ARRAY_LEN(name));
        MultiByteToWideChar(CP_UTF8, 0, j->info.model, -1, model, ARRAY_LEN(model));
        LOG("server: %s, \"%s\" (%s), %d display(s), session state %u", j->paired_now ? "paired" : "verified", j->info.name,
            j->info.model, j->info.ndisplays, j->info.session);
        for (int i = 0; i < j->info.ndisplays; i++)
            LOG("server:   display %u: %ux%u%s", j->info.displays[i].id, j->info.displays[i].w, j->info.displays[i].h,
                j->info.displays[i].main ? " (main)" : "");
        status_text(L"Server remmacc %ls: %ls (%ls), %d schermi, %ls", j->paired_now ? L"abbinato" : L"verificato", name,
                    model, j->info.ndisplays, states[j->info.session < 3 ? j->info.session : 0]);
        {
            char h[256];
            to_utf8(g.host, h, sizeof h);
            g.srv_ok = g.connected && !strcmp(h, j->host);      /* still the same Mac */
            if (g.srv_ok) {
                g.srv_ndisp = MIN(j->info.ndisplays, RMCP_MAX_DISPLAYS);
                memcpy(g.srv_disp, j->info.displays, sizeof(rmcp_display) * (size_t)g.srv_ndisp);
                g.srv_state = j->info.session;
                g.srv_level = j->info.version;
            }
        }
        srv_video_start();       /* if the option is on */
    } else {
        MultiByteToWideChar(CP_UTF8, 0, j->err, -1, err, ARRAY_LEN(err));
        LOG("server: %s", j->err);
        status_text(L"Server remmacc: %ls", err);
    }
    update_checks();
    SecureZeroMemory(j, sizeof *j);
    free(j);
}

/* The pairing string from the Windows clipboard (it usually arrives from the Mac's). */
static bool clipboard_utf8(char *out, size_t cap)
{
    bool ok = false;
    HANDLE h;
    const wchar_t *w;
    if (!OpenClipboard(g.main)) return false;
    h = GetClipboardData(CF_UNICODETEXT);
    w = h ? GlobalLock(h) : NULL;
    if (w) {
        ok = WideCharToMultiByte(CP_UTF8, 0, w, -1, out, (int)cap, NULL, NULL) > 0;
        GlobalUnlock(h);
    }
    CloseClipboard();
    return ok;
}

static void connect_to(const wchar_t *pass)
{
    rfb_config cfg;
    memset(&cfg, 0, sizeof cfg);
    to_utf8(g.host, cfg.host, sizeof cfg.host);
    to_utf8(g.user, cfg.user, sizeof cfg.user);
    to_utf8(pass, cfg.pass, sizeof cfg.pass);
    cfg.port = (u16)g.port;
    cfg.view_only = false;
    cfg.display_id = 0;                       /* the Mac's main display */
    cfg.server_scale = g.scale_auto && g.auto_factor > 0 ? g.auto_factor : mac_scale(g.server_scale_pct / 100.0);
    /* manual: the first layout sends it again only if the cap turns out different */
    g.manual_milli = g.scale_auto ? 0 : (LONG)(cfg.server_scale * 1000.0 + 0.5);
    g.auto_factor = 0;      /* auto scaling re-fits once the first layout arrives */
    g.fit_first = true;     /* and the window goes to 100% if the display fits (user, 2026-12-11) */
    slow_reset(false);      /* a new connection starts at the plain Auto size */
    cfg.quality = g.quality;
    cfg.max_fps = RFB_MAX_FPS;
    cfg.focus_anim = g.focus_anim;

    disconnect();
    g.session++;
    g.client = rfb_create(&cfg, g.main, WM_APP_RFB, g.session);
    clipsync_set_client(g.client);
    secure_zero(&cfg, sizeof cfg);
    if (!g.client || !rfb_start(g.client)) {
        rfb_destroy(g.client);
        g.client = NULL;
        status_text(L"Impossibile avviare la connessione");
    }
    g.last_tick = GetTickCount();
    memset(&g.last_stats, 0, sizeof g.last_stats);
    update_checks();
}

/* ------------------------------------------------------------------ */
/* connection screen (connscreen.c) and saved Macs                     */

#define REG_MACS REG_PATH L"\\Macs"

/* Saved Macs: HKCU\Software\remmacc\Macs, values Mac0..Mac7 = "host\tport\tuser\tname". */
static void macs_load(void)
{
    g.nmacs = 0;
    for (int i = 0; i < CS_MAX_MACS; i++) {
        wchar_t name[16], buf[512], *p[4];
        DWORD sz = sizeof buf;
        cs_mac m;
        int k = 1;
        _snwprintf(name, ARRAY_LEN(name) - 1, L"Mac%d", i);
        name[ARRAY_LEN(name) - 1] = 0;
        if (RegGetValueW(HKEY_CURRENT_USER, REG_MACS, name, RRF_RT_REG_SZ, NULL, buf, &sz) != ERROR_SUCCESS) continue;
        buf[ARRAY_LEN(buf) - 1] = 0;
        p[0] = buf;
        for (wchar_t *q = buf; *q && k < 4; q++)
            if (*q == L'\t') { *q = 0; p[k++] = q + 1; }
        if (k != 4 || !p[0][0] || wcslen(p[0]) >= ARRAY_LEN(m.host) || wcslen(p[2]) >= ARRAY_LEN(m.user) ||
            wcslen(p[3]) >= ARRAY_LEN(m.name))
            continue;
        memset(&m, 0, sizeof m);
        wcscpy(m.host, p[0]);
        m.port = (int)wcstol(p[1], NULL, 10);
        wcscpy(m.user, p[2]);
        wcscpy(m.name, p[3]);
        if (m.port <= 0 || m.port > 65535) m.port = 5900;
        g.macs[g.nmacs++] = m;
    }
    if (g.nmacs == 0) {       /* first run of this version: the address saved by the old dialog */
        cs_mac m;
        memset(&m, 0, sizeof m);
        reg_str(L"Host", m.host, ARRAY_LEN(m.host));
        reg_str(L"User", m.user, ARRAY_LEN(m.user));
        m.port = (int)reg_dword(L"Port", 5900);
        if (m.port <= 0 || m.port > 65535) m.port = 5900;
        if (m.host[0]) g.macs[g.nmacs++] = m;
    }
}

static void macs_save(void)
{
    RegDeleteKeyW(HKEY_CURRENT_USER, REG_MACS);
    for (int i = 0; i < g.nmacs; i++) {
        wchar_t name[16], buf[512];
        _snwprintf(name, ARRAY_LEN(name) - 1, L"Mac%d", i);
        name[ARRAY_LEN(name) - 1] = 0;
        _snwprintf(buf, ARRAY_LEN(buf) - 1, L"%ls\t%d\t%ls\t%ls", g.macs[i].host, g.macs[i].port, g.macs[i].user,
                   g.macs[i].name);
        buf[ARRAY_LEN(buf) - 1] = 0;
        reg_set_str_at(REG_MACS, name, buf);
    }
}

/* The session to g.host came up: put it first in the list, with the Mac's name. */
static void macs_remember(const char *desktop_utf8)
{
    cs_mac m;
    int found = -1;
    memset(&m, 0, sizeof m);
    wcsncpy(m.host, g.host, ARRAY_LEN(m.host) - 1);
    wcsncpy(m.user, g.user, ARRAY_LEN(m.user) - 1);
    m.port = g.port;
    if (desktop_utf8 && !MultiByteToWideChar(CP_UTF8, 0, desktop_utf8, -1, m.name, (int)ARRAY_LEN(m.name)))
        m.name[0] = 0;
    m.name[ARRAY_LEN(m.name) - 1] = 0;
    for (wchar_t *q = m.name; *q; q++) if (*q < 32) *q = L' ';      /* from the network: no tabs */
    for (int i = 0; i < g.nmacs; i++)
        if (!_wcsicmp(g.macs[i].host, m.host) && g.macs[i].port == m.port && !wcscmp(g.macs[i].user, m.user)) found = i;
    if (found < 0) found = g.nmacs < CS_MAX_MACS ? g.nmacs++ : CS_MAX_MACS - 1;
    memmove(&g.macs[1], &g.macs[0], (size_t)found * sizeof m);
    g.macs[0] = m;
    macs_save();
}

static void macs_forget(int i)
{
    if (i < 0 || i >= g.nmacs) return;
    memmove(&g.macs[i], &g.macs[i + 1], (size_t)(g.nmacs - i - 1) * sizeof g.macs[0]);
    g.nmacs--;
    macs_save();
}

static void screen_geom(int *x, int *y, int *w, int *h)
{
    RECT rc;
    GetClientRect(g.view, &rc);
    cs_size(g.cs, w, h);
    *x = (rc.right - *w) / 2;
    *y = dock_height() + MAX(dpi_scale(16), ((int)rc.bottom - dock_height() - *h) / 2);
}

/* ---- reconnect card: over the dimmed picture while the session comes back ---- */

static void recon_geom(int *x, int *y, int *w, int *h)
{
    RECT rc;
    int top = dock_height();
    GetClientRect(g.view, &rc);
    notice_size(g.recon_card, w, h);
    *x = (rc.right - *w) / 2;
    *y = top + MAX(dpi_scale(16), ((int)rc.bottom - top - *h) / 2);
}

static void recon_update(void)
{
    wchar_t detail[160];
    DWORD s = (GetTickCount() - g.recon_t0) / 1000;
    if (!g.recon_card) return;
    _snwprintf(detail, ARRAY_LEN(detail) - 1, L"%ls%lsda %lu s  ·  Esc per annullare", g.recon_step,
               g.recon_step[0] ? L"  ·  " : L"", (unsigned long)s);
    detail[ARRAY_LEN(detail) - 1] = 0;
    notice_set(g.recon_card, L"Riconnessione automatica", g.recon_msg, detail, L"Annulla");
}

static void recon_start(const wchar_t *msg)
{
    if (!g.recon) {
        g.recon = true;
        g.recon_t0 = GetTickCount();
        g.recon_press = false;
        release_input();
        pop_close();
    }
    wcsncpy(g.recon_msg, msg, ARRAY_LEN(g.recon_msg) - 1);
    g.recon_msg[ARRAY_LEN(g.recon_msg) - 1] = 0;
    g.recon_step[0] = 0;
    recon_update();
    draw();
}

static void recon_end(void)
{
    if (!g.recon) return;
    g.recon = false;
    g.recon_press = false;
    if (g.recon_card) notice_set_hover(g.recon_card, false, false);
    InvalidateRect(g.view, NULL, FALSE);
}

/* Mouse over the view while reconnecting (view coordinates): only the card's button reacts. */
static void recon_mouse(UINT msg, int vx, int vy)
{
    int x, y, w, h, hit;
    recon_geom(&x, &y, &w, &h);
    hit = notice_hit(g.recon_card, vx - x, vy - y);
    if (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONDBLCLK) g.recon_press = hit == NOTICE_BUTTON;
    if (msg == WM_LBUTTONUP) {
        bool go = g.recon_press && hit == NOTICE_BUTTON;
        g.recon_press = false;
        if (go) { on_command(ID_DISCONNECT); return; }
    }
    notice_set_hover(g.recon_card, hit == NOTICE_BUTTON, g.recon_press && hit == NOTICE_BUTTON);
    if (notice_dirty(g.recon_card)) draw();
}

/* Uploads the card when it changed and places it; called by draw(). */
static void screen_present(void)
{
    int x, y, w, h;
    if (!g.rnd || !g.cs) return;
    render_set_clear(g.rnd, g.connected ? 0 : CV_BACKDROP);
    if ((g.recon && !g.cs_visible && g.recon_card) || fx_visible()) {
        RECT rc;
        int top = dock_height();
        GetClientRect(g.view, &rc);
        if (g.dim_upload) {      /* one premultiplied pixel, stretched over the picture */
            static const u32 dim = 0xA6000000u;
            g.dim_upload = !render_set_layer(g.rnd, LAYER_DIM, &dim, 1, 1);
        }
        render_place_layer_sized(g.rnd, LAYER_DIM, true, 0, top, rc.right, MAX(1, (int)rc.bottom - top));
    }
    if (g.recon && !g.cs_visible && g.recon_card) {
        recon_geom(&x, &y, &w, &h);
        if (notice_dirty(g.recon_card) || g.cs_upload) {
            const u32 *px = notice_render(g.recon_card, &w, &h);
            g.cs_upload = !render_set_layer(g.rnd, LAYER_PANEL, px, w, h);
        }
        render_place_layer(g.rnd, LAYER_PANEL, w > 0, x, y);
        g.panel_is_recon = true;
        return;
    }
    if (!fx_visible()) render_place_layer(g.rnd, LAYER_DIM, false, 0, 0);
    if (g.panel_is_recon) { g.panel_is_recon = false; g.cs_upload = true; }   /* the layer holds the card */
    if (!g.cs_visible) { render_place_layer(g.rnd, LAYER_PANEL, false, 0, 0); return; }
    screen_geom(&x, &y, &w, &h);
    if (cs_dirty(g.cs) || g.cs_upload) {
        const u32 *px = cs_render(g.cs, &w, &h);
        g.cs_upload = !render_set_layer(g.rnd, LAYER_PANEL, px, w, h);
    }
    render_place_layer(g.rnd, LAYER_PANEL, w > 0, x, y);
}

static void screen_open(void)
{
    if (!g.cs) return;
    cs_set_closable(g.cs, g.connected);
    if (g.cs_visible) { cs_focus_default(g.cs); InvalidateRect(g.view, NULL, FALSE); return; }
    release_input();
    cs_set_macs(g.cs, g.macs, g.nmacs);
    cs_set_form(g.cs, g.host, g.port, g.user, g.remember);
    if (cs_state(g.cs) == CS_BUSY) cs_set_state(g.cs, CS_IDLE, L"");
    cs_focus_default(g.cs);
    g.cs_visible = true;
    SetTimer(g.view, TIMER_CS_BLINK, GetCaretBlinkTime(), NULL);
    SetFocus(g.view);
    InvalidateRect(g.view, NULL, FALSE);
}

static void screen_close(void)
{
    if (!g.cs_visible) return;
    g.cs_visible = false;
    cs_take_password(g.cs, NULL, 0);     /* a password typed but not used is wiped */
    KillTimer(g.view, TIMER_CS_BLINK);
    SetCursor(NULL);
    InvalidateRect(g.view, NULL, FALSE);
}

static void screen_connect(void)
{
    wchar_t host[256], user[128], pass[128];
    int port = 0;
    bool remember = false;
    if (!cs_get_form(g.cs, host, ARRAY_LEN(host), &port, user, ARRAY_LEN(user), &remember)) {
        cs_set_state(g.cs, CS_ERROR, host[0] ? L"Porta non valida: usa un numero tra 1 e 65535."
                                             : L"Inserisci l'indirizzo del Mac.");
        return;
    }
    wcscpy(g.host, host);
    wcscpy(g.user, user);
    g.port = port;
    g.remember = remember;
    settings_save();
    cs_take_password(g.cs, pass, ARRAY_LEN(pass));
    connect_to(pass);
    secure_zero(pass, sizeof pass);
    if (g.client) {
        wchar_t t[300];
        _snwprintf(t, ARRAY_LEN(t) - 1, L"Connessione a %ls:%d...", g.host, g.port);
        t[ARRAY_LEN(t) - 1] = 0;
        cs_set_state(g.cs, CS_BUSY, t);
    } else {
        cs_set_state(g.cs, CS_ERROR, L"Impossibile avviare la connessione.");
    }
}

static void screen_action(int a, int arg)
{
    switch (a) {
    case CS_CONNECT: screen_connect(); break;
    case CS_CANCEL:
        disconnect();
        cs_set_state(g.cs, CS_IDLE, L"Connessione annullata.");
        break;
    case CS_FORGET:
        macs_forget(arg);
        cs_set_macs(g.cs, g.macs, g.nmacs);
        break;
    case CS_CLOSE: screen_close(); break;
    default: break;
    }
    if (a != CS_NONE) draw();
}

/* Mouse over the view while the screen is shown (view coordinates). */
static void screen_mouse(UINT msg, int vx, int vy)
{
    int x, y, w, h, arg = -1;
    screen_geom(&x, &y, &w, &h);
    if (msg == WM_MOUSEMOVE && !g.cs_tracking) {
        TRACKMOUSEEVENT t = { sizeof t, TME_LEAVE, g.view, 0 };
        g.cs_tracking = TrackMouseEvent(&t) != 0;
    }
    screen_action(cs_mouse(g.cs, msg, vx - x, vy - y, &arg), arg);
}

/* ---- file-transfer panel (filexfer.c): over the dimmed picture; keyboard and mouse stay on the PC ---- */

static void files_geom(int *x, int *y, int *w, int *h)
{
    RECT rc;
    int top = dock_height(), m = dpi_scale(g.fullscreen ? 28 : 14);
    GetClientRect(g.view, &rc);
    *w = MIN(MAX(1, (int)rc.right - 2 * m), dpi_scale(1680));
    *h = MIN(MAX(1, (int)rc.bottom - top - 2 * m), dpi_scale(1000));
    *x = ((int)rc.right - *w) / 2;
    *y = top + ((int)rc.bottom - top - *h) / 2;
}

static void files_present(void)
{
    int x, y, w, h;
    if (!fx_visible()) { render_place_layer(g.rnd, LAYER_FILES, false, 0, 0); return; }
    files_geom(&x, &y, &w, &h);
    fx_set_size(w, h);
    if (fx_dirty() || g.fx_upload) {
        int rw, rh;
        const u32 *px = fx_render(&rw, &rh);
        g.fx_upload = !px || !render_set_layer(g.rnd, LAYER_FILES, px, rw, rh);
    }
    render_place_layer(g.rnd, LAYER_FILES, true, x, y);
}

static void files_show(void)
{
    char h[256];
    if (!g.client || !g.connected || !g.srv_ok || g.srv_level < RMCP_LEVEL_STEP3) return;
    to_utf8(g.host, h, sizeof h);
    release_input();                    /* nothing stays pressed on the Mac while the panel has the keys */
    fx_open(g.main, h, g.srv_level, (int)GetDpiForWindow(g.main));
    g.fx_upload = true;
    DragAcceptFiles(g.view, TRUE);
    SetTimer(g.view, TIMER_FX_BLINK, GetCaretBlinkTime(), NULL);
    SetFocus(g.view);
    bar_sync();
    draw();
}

static void files_hide(void)
{
    fx_hide();
    DragAcceptFiles(g.view, FALSE);
    KillTimer(g.view, TIMER_FX_BLINK);
    g.fx_tracking = false;
    bar_sync();
    draw();
}

/* Step 4a: the picture as shown, without the bar or the panels, to the clipboard and Pictures\remmacc. */
static void take_shot(void)
{
    wchar_t msg[200];
    u32 *px;
    int w = 0, h = 0;
    if (!g.rnd || !g.client || !g.connected || g.cs_visible) return;
    px = render_snapshot(g.rnd, &w, &h);
    if (!shot_take(g.main, px, w, h, g.mac_name[0] ? g.mac_name : g.host, msg, ARRAY_LEN(msg))) bar_note(msg, BAR_NOTE_MS);
}

/*
 * The Mac's pointer drawn into a recorded frame (the stream has none: the client shows it as the
 * Windows cursor). Where the local pointer was last seen over the picture, at the picture's scale.
 */
static void rec_draw_cursor(u32 *px, int w, int h, rect_t pic)
{
    static double u = -1, v = -1;
    const rfb_cursor *c = g.cursor_img;
    POINT pt;
    double base = g.fb_w, nw, nh, s;
    if (GetCursorPos(&pt) && ScreenToClient(g.view, &pt) && g.dst.w > 0 && g.dst.h > 0 && pt.x >= g.dst.x &&
        pt.y >= g.dst.y && pt.x < g.dst.x + g.dst.w && pt.y < g.dst.y + g.dst.h) {
        u = (double)(pt.x - g.dst.x) / g.dst.w;
        v = (double)(pt.y - g.dst.y) / g.dst.h;
    }
    if (u < 0 || !c || g.cursor_hidden || c->w <= 0 || c->h <= 0 || !c->bgra || pic.w <= 0) return;
    if (g.srv_cursor && shown_native(&nw, &nh)) base = nw;   /* the server's cursor: display pixels */
    if (base <= 0) return;
    s = pic.w / base;
    {
        int cw = MAX(1, (int)(c->w * s + 0.5)), ch = MAX(1, (int)(c->h * s + 0.5));
        int x0 = pic.x + (int)(u * pic.w) - (int)(c->hot_x * s + 0.5);
        int y0 = pic.y + (int)(v * pic.h) - (int)(c->hot_y * s + 0.5);
        for (int y = 0; y < ch; y++) {
            int ty = y0 + y, sy = MIN(c->h - 1, (int)(y / s));
            if (ty < 0 || ty >= h) continue;
            for (int x = 0; x < cw; x++) {
                int tx = x0 + x, sx = MIN(c->w - 1, (int)(x / s));
                u32 p = c->bgra[sy * c->w + sx];
                if (tx >= 0 && tx < w && (p >> 24) >= 128) px[(size_t)ty * w + tx] = p | 0xFF000000u;
            }
        }
    }
}

/* Every 15 ms while recording: a frame when one is due (30 per second). */
static void rec_tick(void)
{
    u32 *buf;
    int w, h;
    rect_t pic;
    if (!rec_active()) { KillTimer(g.view, TIMER_REC); return; }
    if (!rec_frame_due() || !g.rnd || !(buf = rec_frame_buffer(&w, &h))) return;
    if (render_capture(g.rnd, w, h, buf, &pic)) {
        rec_draw_cursor(buf, w, h, pic);
        rec_frame_commit();
    }
}

/* The bar's button, the menu and Ctrl+Alt+R. */
static void rec_toggle(void)
{
    wchar_t msg[260];
    int w = 0, h = 0;
    if (rec_active()) {
        rec_stop();
        bar_note(L"Chiusura del file della registrazione…", 3000);
        update_checks();
        return;
    }
    if (!g.rnd || !g.client || !g.connected || g.cs_visible) return;
    if (!render_source_size(g.rnd, &w, &h)) { bar_note(L"Nessuna immagine del Mac da registrare", BAR_NOTE_MS); return; }
    if (rec_start(g.main, w, h, g.rec_mic, g.mac_name[0] ? g.mac_name : g.host, msg, ARRAY_LEN(msg)))
        SetTimer(g.view, TIMER_REC, 15, NULL);
    bar_note(msg, 5000);
    update_checks();
}

static void files_close(void)
{
    fx_close();
    if (g.view) { DragAcceptFiles(g.view, FALSE); KillTimer(g.view, TIMER_FX_BLINK); }
}

static void files_action(int a)
{
    switch (a) {
    case FX_HIDE: files_hide(); break;
    case FX_SHOW: files_show(); break;
    case FX_NOTE: bar_note(fx_note(), 8000); draw(); break;
    case FX_REDRAW: draw(); break;
    default: break;
    }
}

static void files_mouse(UINT msg, int vx, int vy, WPARAM wp)
{
    int x, y, w, h;
    files_geom(&x, &y, &w, &h);
    if (msg == WM_MOUSEMOVE && !g.fx_tracking) {
        TRACKMOUSEEVENT t = { sizeof t, TME_LEAVE, g.view, 0 };
        g.fx_tracking = TrackMouseEvent(&t) != 0;
    }
    files_action(fx_mouse(msg, vx - x, vy - y, wp));
}

/* Windows clipboard to the Mac; retried in a second if it could not go yet (session not up, clipboard busy). */
static void clip_push(bool force)
{
    if (!clipsync_push(force)) SetTimer(g.main, TIMER_CLIP_RETRY, 1000, NULL);
}

/* ------------------------------------------------------------------ */
/* protocol events                                                     */

static void on_rfb_event(WPARAM type, LPARAM lp)
{
    rfb_event *ev;
    if (type == RFB_EV_FRAME) {
        if (g.client && (u32)lp == rfb_session(g.client)) draw();
        return;
    }
    ev = (rfb_event *)lp;
    if (!ev) return;
    if (!g.client || ev->session != rfb_session(g.client)) { rfb_event_free(ev); return; }

    switch (ev->type) {
    case RFB_EV_STATUS:
        {
            wchar_t w[200];
            if (!MultiByteToWideChar(CP_UTF8, 0, ev->text, -1, w, (int)ARRAY_LEN(w))) w[0] = 0;
            if (g.cs_visible && cs_state(g.cs) == CS_BUSY) { cs_set_state(g.cs, CS_BUSY, w); draw(); }
            else if (g.recon) {      /* handshake steps of a reconnect: shown on the card */
                wcsncpy(g.recon_step, w, ARRAY_LEN(g.recon_step) - 1);
                g.recon_step[ARRAY_LEN(g.recon_step) - 1] = 0;
                recon_update();
                draw();
            } else bar_note(w, BAR_NOTE_MS);
        }
        break;
    case RFB_EV_CLIP_CHANGED:
        clipsync_mac_changed();
        break;
    case RFB_EV_CLIP_NEEDED:
        LOG("clip: the Mac asks for our clipboard");
        clip_push(true);
        break;
    case RFB_EV_RECONNECTING:
    case RFB_EV_RECONNECTED: {
        wchar_t w[256];
        if (!MultiByteToWideChar(CP_UTF8, 0, ev->text, -1, w, (int)ARRAY_LEN(w))) w[0] = 0;
        if (ev->type == RFB_EV_RECONNECTING) {
            recon_start(w);
        } else {
            recon_end();
            bar_note(L"Di nuovo connesso al Mac", BAR_NOTE_MS);
        }
        break;
    }
    case RFB_EV_READY: {
        bool first = !g.connected;      /* not a reconnect */
        if (g.remember) macs_remember(ev->text);
        if (g.cs) cs_set_state(g.cs, CS_IDLE, L"");
        screen_close();
        g.connected = true;
        /* The server check waits for a working Screen Sharing session: right at connect a sleeping
           Mac answers on no port yet (2026-11-25: 5900 and 5960 both timed out while it woke up). */
        if (first) {
            char h[256];
            to_utf8(g.host, h, sizeof h);
            if (srvlink_paired(h)) srv_check_start(NULL);
        }
        if (first && (g.fs_on_connect || g.fs_once) && !g.fullscreen) { g.fs_once = false; set_fullscreen(true); }
        /* the clipboard a moment later: RFB_EV_READY comes before the encrypted session is up, and a
           send now only failed and was retried (2026-11-28) */
        if (GetForegroundWindow() == g.main) SetTimer(g.main, TIMER_CLIP_RETRY, 1000, NULL);
        g.fb_w = ev->w;
        g.fb_h = ev->h;
        g.need_full = true;
        compute_dst();
        set_title(ev->text);
        if (!MultiByteToWideChar(CP_UTF8, 0, ev->text, -1, g.mac_name, (int)ARRAY_LEN(g.mac_name))) g.mac_name[0] = 0;
        g.mac_name[ARRAY_LEN(g.mac_name) - 1] = 0;
        SetFocus(g.view);
        InvalidateRect(g.view, NULL, FALSE);
        break;
    }
    case RFB_EV_RESIZE:
        g.fb_w = ev->w;
        g.fb_h = ev->h;
        g.need_full = true;
        compute_dst();
        rebuild_cursor();
        InvalidateRect(g.view, NULL, FALSE);
        break;
    case RFB_EV_DISPLAYS:
        displays_refresh();
        /*
         * User, 2026-12-11: when the Mac display fits on this monitor, a new connection starts with
         * the window at 100% (1:1, nothing for the Mac to scale). Only in Auto, in a plain window,
         * once per connection: reconnects and later resizes by the user are left alone.
         */
        if (g.fit_first && !g.recon && g.ndisp > 0) {
            RECT work;
            int w, h;
            g.fit_first = false;
            if (g.scale_auto && !g.srv && !g.fullscreen && !IsZoomed(g.main) && size_at_100(&w, &h, &work)) {
                LOG("ui: the Mac display fits on this monitor: window at 100%% (%dx%d with its frame)", w, h);
                fit_window();
            }
        }
        update_checks();
        if (!video_shown()) manual_scale_apply(false);
        if (g.scale_auto || g.srv) SetTimer(g.view, TIMER_AUTOSCALE, g.srv ? VIDEO_RESIZE_MS : AUTOSCALE_MS, NULL);
        break;
    case RFB_EV_CURSOR:
        if (g.srv_cursor && video_shown()) break;      /* the server's cursor is the one in use */
        g.srv_cursor = false;
        clear_cursor();
        g.cursor_img = ev->cursor;
        ev->cursor = NULL;
        rebuild_cursor();
        break;
    case RFB_EV_BELL:
        MessageBeep(MB_OK);
        break;
    case RFB_EV_CLOSED: {
        char text[512];
        snprintf(text, sizeof text, "%s", ev->text);
        rfb_event_free(ev);
        ev = NULL;
        disconnect();             /* shows the connection screen */
        if (text[0]) {
            wchar_t w[512];
            if (!MultiByteToWideChar(CP_UTF8, 0, text, -1, w, (int)ARRAY_LEN(w))) w[0] = 0;
            if (g.cs) cs_set_state(g.cs, CS_ERROR, w);
        } else {
            if (g.cs) cs_set_state(g.cs, CS_IDLE, L"Disconnesso.");
        }
        draw();
        break;
    }
    default:
        break;
    }
    rfb_event_free(ev);
}

static void update_stats(void)
{
    rfb_stats st;
    DWORD now = GetTickCount(), dt = now - g.last_tick;
    if (!g.client || !g.connected || dt == 0) return;
    rfb_get_stats(g.client, &st);
    {
        double ups = (double)(st.updates - g.last_stats.updates) * 1000.0 / dt;
        double mbit = (double)(st.bytes_in - g.last_stats.bytes_in) * 8.0 / 1000.0 / dt;
        /*
         * Connection quality from flow control: the pacing interval grows when the link cannot carry
         * the updates. Green up to 1.5x the frame time at the chosen fps, amber up to 4x, red above.
         */
        double target = 1000.0 / RFB_MAX_FPS, iv = st.interval_ms > 0 ? st.interval_ms : target;
        int q = g.recon ? 2 : iv <= 1.5 * target ? 0 : iv <= 4.0 * target ? 1 : 2;
        if (video_shown() && !g.recon) {
            /* Screen Sharing is paused: the server's ping (behind its video) tells the link instead */
            double rtt = srvs_rtt_ms(g.srv);
            q = rtt <= 0 || rtt < 250 ? 0 : rtt < 600 ? 1 : 2;
        }
        static const u32 dots[3] = { 0xFF6CCB5Fu, 0xFFFCE100u, 0xFFFF99A4u };   /* Windows 11 dark: ok, caution, error */
        static const wchar_t *const words[3] = { L"", L"  ·  rete lenta", L"  ·  rete molto lenta" };
        wchar_t red[32] = L"";
        if (g.slow_step) _snwprintf(red, ARRAY_LEN(red) - 1, L"  ·  immagine al %.0f%%", k_slow_steps[g.slow_step] * 100.0);
        if (g.srv && g.vid_w > 0)          /* the Screen Sharing figures do not describe the picture now */
            /* the method on both sides: VideoToolbox on the Mac (hardware), then the GPU (DXVA) or the CPU here */
            _snwprintf(g.bar_stats, ARRAY_LEN(g.bar_stats) - 1, L"%ls  ·  server remmacc %ls (Mac hw → %ls)  ·  %d × %d%ls",
                       g.host, !strcmp(srvs_codec(g.srv), "HEVC") ? L"HEVC" : L"H.264",
                       srvs_decoder_hw(g.srv) ? L"GPU" : L"CPU", g.vid_w, g.vid_h,
                       g.srv_input ? L"" : L"  ·  input da Condivisione schermo");
        if (g.srv && g.vid_w > 0 && g.audio_on) {
            size_t l = wcslen(g.bar_stats);
            _snwprintf(g.bar_stats + l, ARRAY_LEN(g.bar_stats) - 1 - l, L"  ·  audio AAC%ls", g.audio_mode == RMCP_AUDIO_BOTH ? L" (anche sul Mac)" : L"");
        }
        else
            _snwprintf(g.bar_stats, ARRAY_LEN(g.bar_stats) - 1, L"%ls  ·  %.0f agg/s  ·  %.1f Mbit/s%ls%ls%ls%ls%ls%ls",
                       g.host, ups, mbit, st.encrypted ? L"  ·  AES" : L"", st.focus ? L"  ·  area puntatore" : L"",
                       words[q], red, st.reqmode ? L"  ·  a richiesta" : L"",
                       g.srv && srvs_suspended(g.srv) ? L"  ·  server remmacc in attesa dello sblocco" : L"");
        g.bar_stats[ARRAY_LEN(g.bar_stats) - 1] = 0;
        if (g.bar) fsbar_set_dot(g.bar, dots[q]);
        if (g.dock) fsbar_set_dot(g.dock, dots[q]);
        slow_link_tick(q, &st);
        bar_update_label();
        bar_redraw();
    }
    g.last_stats = st;
    g.last_tick = now;
}

/* ------------------------------------------------------------------ */
/* shortcuts sent from the menu                                        */

static void send_combo(const u32 *keys, int n)
{
    if (!g.client || !g.connected || g.view_only) return;
    if (srv_input_on()) {
        u16 codes[8];
        for (int i = 0; i < n && i < 8; i++)
            if ((codes[i] = kb_keysym_to_mac(keys[i])) == 0xffff) return;
        for (int i = 0; i < n && i < 8; i++) srvs_key(g.srv, codes[i], true);
        for (int i = MIN(n, 8) - 1; i >= 0; i--) srvs_key(g.srv, codes[i], false);
        return;
    }
    for (int i = 0; i < n; i++) rfb_send_key(g.client, keys[i], true);
    for (int i = n - 1; i >= 0; i--) rfb_send_key(g.client, keys[i], false);
}

/* ------------------------------------------------------------------ */
/* input                                                               */

static bool map_point(int mx, int my, int *fx, int *fy)
{
    if (g.fb_w <= 0 || g.dst.w <= 0 || g.dst.h <= 0) return false;
    *fx = (int)((long long)(mx - g.dst.x) * g.fb_w / g.dst.w);
    *fy = (int)((long long)(my - g.dst.y) * g.fb_h / g.dst.h);
    *fx = MAX(0, MIN(g.fb_w - 1, *fx));
    *fy = MAX(0, MIN(g.fb_h - 1, *fy));
    return true;
}

static void send_pointer(int mx, int my, bool force)
{
    int fx, fy;
    bool native = false, srv = false;
    double nw, nh;
    if (!g.client || !g.connected || g.view_only) return;
    if (srv_input_on() && g.dst.w > 0 && g.dst.h > 0) {
        /* the server maps a fraction of the display (65536 = its whole width) to its own points */
        fx = (int)((double)(mx - g.dst.x) * 65536.0 / g.dst.w);
        fy = (int)((double)(my - g.dst.y) * 65536.0 / g.dst.h);
        fx = MAX(0, MIN(65535, fx));
        fy = MAX(0, MIN(65535, fy));
        srv = true;
    } else if (g.srv && g.vid_w > 0 && g.dst.w > 0 && g.dst.h > 0 && shown_native(&nw, &nh)) {
        /* the server's picture: map straight to display pixels, not through the reduced Screen Sharing one */
        fx = (int)((double)(mx - g.dst.x) * nw / g.dst.w);
        fy = (int)((double)(my - g.dst.y) * nh / g.dst.h);
        fx = MAX(0, MIN((int)nw - 1, fx));
        fy = MAX(0, MIN((int)nh - 1, fy));
        native = true;
    } else if (!map_point(mx, my, &fx, &fy)) {
        return;
    }
    if (!force && fx == g.last_fx && fy == g.last_fy && native == g.last_native && srv == g.last_srv) return;
    g.last_fx = fx;
    g.last_fy = fy;
    g.last_native = native;
    g.last_srv = srv;
    pointer_send(g.buttons);
}

static void send_wheel(int mx, int my, int dx, int dy)
{
    send_pointer(mx, my, false);
    if (!g.client || !g.connected || g.view_only) return;
    if (srv_input_on()) srvs_wheel(g.srv, dx, dy, g.wheel_points);
    else rfb_send_scroll(g.client, dx, dy, g.wheel_points);
}

static LRESULT CALLBACK ll_keyboard(int code, WPARAM wp, LPARAM lp)
{
    if (code == HC_ACTION && g.capture && g.client && g.connected && !g.cs_visible && !g.recon && !fx_visible() && GetForegroundWindow() == g.main) {
        const KBDLLHOOKSTRUCT *k = (const KBDLLHOOKSTRUCT *)lp;
        bool down = wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN;
        bool alt = (k->flags & LLKHF_ALTDOWN) != 0;
        UINT vk = k->vkCode;
        bool grab = vk == VK_LWIN || vk == VK_RWIN ||
                    (alt && (vk == VK_TAB || vk == VK_ESCAPE || vk == VK_SPACE)) ||
                    (vk == VK_ESCAPE && (GetAsyncKeyState(VK_CONTROL) & 0x8000));
        if (grab && !(k->flags & LLKHF_INJECTED)) {
            LPARAM l = 1 | ((LPARAM)(k->scanCode & 0xff) << 16) | ((k->flags & LLKHF_EXTENDED) ? (1 << 24) : 0);
            PostMessageW(g.view, WM_APP_HOOKKEY, (WPARAM)vk | (down ? 0x10000u : 0), l);
            return 1;
        }
    }
    return CallNextHookEx(g.kbhook, code, wp, lp);
}

static LRESULT CALLBACK view_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        BeginPaint(hwnd, &ps);
        EndPaint(hwnd, &ps);
        draw();
        return 0;
    }
    case WM_SIZE:
        if (g.rnd) render_resize_target(g.rnd, LOWORD(lp), HIWORD(lp));
        compute_dst();
        if (g.cursor_img) rebuild_cursor();
        draw();
        if (g.scale_auto || g.srv)    /* once the resize settles */
            SetTimer(hwnd, TIMER_AUTOSCALE, g.srv ? VIDEO_RESIZE_MS : AUTOSCALE_MS, NULL);
        return 0;
    case WM_SETCURSOR:
        if (LOWORD(lp) == HTCLIENT) {     /* the local arrow over bars and menus */
            POINT pt;
            bool got = GetCursorPos(&pt) && ScreenToClient(hwnd, &pt);
            if (g.bar_press || g.pop_press || (got && pop_hit(pt.x, pt.y) != MENU_OUTSIDE) ||
                (got && bar_interactive() && bar_hit(pt.x, pt.y) != FSBAR_OUTSIDE)) {
                SetCursor(LoadCursorW(NULL, IDC_ARROW));
                return TRUE;
            }
        }
        if (LOWORD(lp) == HTCLIENT && g.cs_visible) {
            POINT pt;
            int x, y, w, h, k = CS_CURSOR_ARROW;
            if (GetCursorPos(&pt) && ScreenToClient(hwnd, &pt)) {
                screen_geom(&x, &y, &w, &h);
                k = cs_cursor(g.cs, pt.x - x, pt.y - y);
            }
            SetCursor(LoadCursorW(NULL, k == CS_CURSOR_IBEAM ? IDC_IBEAM : k == CS_CURSOR_HAND ? IDC_HAND : IDC_ARROW));
            return TRUE;
        }
        if (LOWORD(lp) == HTCLIENT && fx_visible()) {
            POINT pt;
            int x, y, w, h, k = FX_CURSOR_ARROW;
            if (GetCursorPos(&pt) && ScreenToClient(hwnd, &pt)) {
                files_geom(&x, &y, &w, &h);
                if (pt.x >= x && pt.y >= y && pt.x < x + w && pt.y < y + h) k = fx_cursor(pt.x - x, pt.y - y);
            }
            SetCursor(LoadCursorW(NULL, k == FX_CURSOR_IBEAM ? IDC_IBEAM : k == FX_CURSOR_HAND ? IDC_HAND : IDC_ARROW));
            return TRUE;
        }
        if (LOWORD(lp) == HTCLIENT && g.recon) {
            SetCursor(LoadCursorW(NULL, IDC_ARROW));
            return TRUE;
        }
        if (LOWORD(lp) == HTCLIENT && g.connected) {
            SetCursor(g.cursor_hidden ? NULL : g.remote_cursor ? g.remote_cursor : g.dot_cursor);
            return TRUE;
        }
        break;
    case WM_MOUSEACTIVATE:
        SetFocus(hwnd);
        return MA_ACTIVATE;
    case WM_MOUSEMOVE: {
        bool was_on_bar = bar_interactive();
        if (pop_mouse(WM_MOUSEMOVE, (short)LOWORD(lp), (short)HIWORD(lp))) return 0;
        if (bar_mouse_move((short)LOWORD(lp), (short)HIWORD(lp))) return 0;
        if (g.cs_visible) { screen_mouse(WM_MOUSEMOVE, (short)LOWORD(lp), (short)HIWORD(lp)); return 0; }
        if (g.recon) { recon_mouse(WM_MOUSEMOVE, (short)LOWORD(lp), (short)HIWORD(lp)); return 0; }
        if (fx_visible()) {
            files_mouse(WM_MOUSEMOVE, (short)LOWORD(lp), (short)HIWORD(lp), wp);
            if (was_on_bar) SendMessageW(hwnd, WM_SETCURSOR, (WPARAM)hwnd, HTCLIENT);
            return 0;
        }
        send_pointer((short)LOWORD(lp), (short)HIWORD(lp), false);
        if (was_on_bar) SendMessageW(hwnd, WM_SETCURSOR, (WPARAM)hwnd, HTCLIENT);
        return 0;
    }
    case WM_MOUSELEAVE:
        g.bar_tracking = false;
        g.cs_tracking = false;
        g.fx_tracking = false;
        if (g.cs_visible) screen_mouse(WM_MOUSELEAVE, 0, 0);
        else if (fx_visible()) files_mouse(WM_MOUSELEAVE, 0, 0, 0);
        if (g.pop_open) { menu_set_hover(g.pop, 0, false); if (menu_dirty(g.pop)) draw(); }
        if (cur_bar() && !g.bar_press) {
            fsbar_set_hover(cur_bar(), 0, false);
            bar_redraw();
            if (g.bar_open && !g.bar_hide_pending) bar_schedule_hide(BAR_HIDE_MS);
        }
        return 0;
    case WM_TIMER:
        if (wp == TIMER_AUTOSCALE) { KillTimer(hwnd, TIMER_AUTOSCALE); autoscale_apply(); }
        else if (wp == TIMER_SRV_PTR) { KillTimer(hwnd, TIMER_SRV_PTR); srvs_pointer_flush(g.srv); }
        else if (wp == TIMER_CS_BLINK) { if (g.cs_visible && cs_blink(g.cs) == CS_REDRAW) draw(); }
        else if (wp == TIMER_FX_BLINK) files_action(fx_blink());
        else if (wp == TIMER_REC) rec_tick();
        else bar_timer(wp);
        return 0;
    case WM_LBUTTONDOWN: case WM_LBUTTONUP: case WM_LBUTTONDBLCLK:
    case WM_RBUTTONDOWN: case WM_RBUTTONUP: case WM_RBUTTONDBLCLK:
    case WM_MBUTTONDOWN: case WM_MBUTTONUP: case WM_MBUTTONDBLCLK: {
        u8 bit = (msg >= WM_LBUTTONDOWN && msg <= WM_LBUTTONDBLCLK) ? RFB_BTN_LEFT
               : (msg >= WM_RBUTTONDOWN && msg <= WM_RBUTTONDBLCLK) ? RFB_BTN_RIGHT : RFB_BTN_MIDDLE;
        bool down = msg != WM_LBUTTONUP && msg != WM_RBUTTONUP && msg != WM_MBUTTONUP;
        if (pop_mouse(msg, (short)LOWORD(lp), (short)HIWORD(lp))) return 0;
        if (bar_mouse_button(msg, (short)LOWORD(lp), (short)HIWORD(lp))) return 0;
        if (g.recon && !g.cs_visible) {    /* reconnecting: only the card's button reacts */
            if (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONDBLCLK || msg == WM_LBUTTONUP)
                recon_mouse(msg, (short)LOWORD(lp), (short)HIWORD(lp));
            return 0;
        }
        if (g.cs_visible) {    /* nothing reaches the Mac while the connection screen is up */
            if (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONDBLCLK) screen_mouse(msg, (short)LOWORD(lp), (short)HIWORD(lp));
            return 0;
        }
        if (fx_visible()) {    /* the panel is modal: nothing reaches the Mac */
            if (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONDBLCLK || msg == WM_RBUTTONDOWN)
                files_mouse(msg, (short)LOWORD(lp), (short)HIWORD(lp), wp);
            return 0;
        }
        if (down) { g.buttons |= bit; SetCapture(hwnd); }
        else { g.buttons &= (u8)~bit; if (!g.buttons) ReleaseCapture(); }
        send_pointer((short)LOWORD(lp), (short)HIWORD(lp), true);
        return 0;
    }
    case WM_MOUSEWHEEL: case WM_MOUSEHWHEEL: {
        POINT pt = { (short)LOWORD(lp), (short)HIWORD(lp) };
        ScreenToClient(hwnd, &pt);
        if (pop_hit(pt.x, pt.y) != MENU_OUTSIDE) return 0;
        if (bar_interactive() && bar_hit(pt.x, pt.y) != FSBAR_OUTSIDE) return 0;
        if (g.cs_visible || g.recon) return 0;
        if (fx_visible()) {
            int x, y, w, h;
            files_geom(&x, &y, &w, &h);
            if (msg == WM_MOUSEWHEEL) files_action(fx_wheel(pt.x - x, pt.y - y, GET_WHEEL_DELTA_WPARAM(wp)));
            return 0;
        }
        if (msg == WM_MOUSEWHEEL)
            send_wheel(pt.x, pt.y, 0, GET_WHEEL_DELTA_WPARAM(wp));
        else
            send_wheel(pt.x, pt.y, GET_WHEEL_DELTA_WPARAM(wp), 0);
        return 0;
    }
    case WM_CAPTURECHANGED:
        if ((HWND)lp != hwnd && g.buttons) {
            g.buttons = 0;
            if (g.client && g.connected && !g.view_only) pointer_send(0);
        }
        return 0;
    case WM_KEYDOWN: case WM_SYSKEYDOWN: case WM_KEYUP: case WM_SYSKEYUP: {
        bool down = msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN;
        if (g.pop_open && down && wp == VK_ESCAPE) { pop_close(); return 0; }
        /* Local hotkey: Ctrl+Alt+Enter toggles full screen (not sent to the Mac). */
        if (down && wp == VK_RETURN && (GetKeyState(VK_CONTROL) & 0x8000) && (GetKeyState(VK_MENU) & 0x8000)) {
            set_fullscreen(!g.fullscreen);
            return 0;
        }
        /* Ctrl+Alt+S: screenshot of the Mac (local, step 4a); its key-up is not sent either. */
        if (wp == 'S' && (GetKeyState(VK_CONTROL) & 0x8000) && (GetKeyState(VK_MENU) & 0x8000) && !g.cs_visible &&
            !fx_visible()) {
            if (down && !(lp & (1 << 30))) take_shot();      /* not on auto-repeat */
            return 0;
        }
        /* Ctrl+Alt+R: recording on/off (local, step 4c); its key-up is not sent either. */
        if (wp == 'R' && (GetKeyState(VK_CONTROL) & 0x8000) && (GetKeyState(VK_MENU) & 0x8000) && !g.cs_visible &&
            !fx_visible()) {
            if (down && !(lp & (1 << 30))) rec_toggle();
            return 0;
        }
        /* Ctrl+Alt+Home: full-screen bar on/off (local, like the Remote Desktop client). */
        if (down && wp == VK_HOME && g.fullscreen && (GetKeyState(VK_CONTROL) & 0x8000) &&
            (GetKeyState(VK_MENU) & 0x8000)) {
            if (g.bar_open) { g.bar_pinned = false; bar_set_open(false); }
            else { bar_set_open(true); bar_schedule_hide(3000); }
            update_checks();
            return 0;
        }
        if (msg == WM_SYSKEYDOWN && wp == VK_F4 && !g.fullscreen) break; /* Alt+F4 closes locally */
        if (g.recon && !g.cs_visible) {     /* reconnecting: Esc cancels, nothing goes to the Mac */
            if (msg == WM_SYSKEYDOWN && wp == VK_F4) break;
            if (down && wp == VK_ESCAPE) on_command(ID_DISCONNECT);
            return 0;
        }
        if (g.cs_visible) {
            if (msg == WM_SYSKEYDOWN && wp == VK_F4) break;
            if (down) screen_action(cs_key(g.cs, hwnd, (UINT)wp, (GetKeyState(VK_CONTROL) & 0x8000) != 0,
                                           (GetKeyState(VK_SHIFT) & 0x8000) != 0), 0);
            return 0;
        }
        if (fx_visible()) {
            if (down) files_action(fx_key((UINT)wp, (GetKeyState(VK_CONTROL) & 0x8000) != 0, (GetKeyState(VK_SHIFT) & 0x8000) != 0,
                                          msg == WM_SYSKEYDOWN || (GetKeyState(VK_MENU) & 0x8000) != 0));
            return 0;
        }
        if (g.client && g.connected && !g.view_only) {
            key_dispatch(hwnd, (UINT)wp, lp, down);
            return 0;
        }
        break;
    }
    case WM_APP_HOOKKEY:
        if (g.client && g.connected && !g.view_only && !g.cs_visible && !fx_visible())
            key_dispatch(hwnd, (UINT)(wp & 0xffff), lp, (wp & 0x10000u) != 0);
        return 0;
    case WM_CHAR: case WM_SYSCHAR: case WM_DEADCHAR: case WM_SYSDEADCHAR:
        if (g.cs_visible) {
            if (msg == WM_CHAR) screen_action(cs_char(g.cs, (wchar_t)wp), 0);
            return 0;
        }
        if (fx_visible()) {
            if (msg == WM_CHAR) files_action(fx_char((wchar_t)wp));
            return 0;
        }
        if (g.connected) return 0;
        break;
    case WM_KILLFOCUS:
        release_input();
        return 0;
    case WM_DROPFILES:             /* files from Explorer onto the panel's Mac side */
        if (fx_visible()) {
            POINT pt;
            int x, y, w, h;
            DragQueryPoint((HDROP)wp, &pt);
            files_geom(&x, &y, &w, &h);
            files_action(fx_drop((HDROP)wp, pt.x - x, pt.y - y));
        } else {
            DragFinish((HDROP)wp);
        }
        return 0;
    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

/* ------------------------------------------------------------------ */
/* main window                                                         */

static void on_command(int id)
{
    static const u32 cmd_tab[] = { XK_Super_L, XK_Tab };
    static const u32 cmd_space[] = { XK_Super_L, XK_space };
    static const u32 mission[] = { XK_Control_L, XK_Up };
    static const u32 force_quit[] = { XK_Meta_L, XK_Super_L, XK_Escape };
    static const u32 cmd_q[] = { XK_Super_L, 'q' };
    static const u32 lock[] = { XK_Control_L, XK_Super_L, 'q' };

    switch (id) {
    case ID_CONNECT: screen_open(); break;
    case ID_DISCONNECT:
        if (g.fullscreen) set_fullscreen(false);
        disconnect();
        if (g.cs) cs_set_state(g.cs, CS_IDLE, L"Disconnesso.");
        break;
    case ID_EXIT: DestroyWindow(g.main); break;
    case ID_FULLSCREEN: set_fullscreen(!g.fullscreen); break;
    case ID_MINIMIZE: release_input(); ShowWindow(g.main, SW_MINIMIZE); break;
    case ID_BAR_PIN:
        g.bar_pinned = !g.bar_pinned;
        settings_save();
        if (g.bar_pinned) bar_set_open(true);
        else bar_schedule_hide(BAR_HIDE_MS);
        break;
    case ID_BAR_AUTO: g.bar_auto = !g.bar_auto; settings_save(); break;
    case ID_FS_ON_CONNECT: g.fs_on_connect = !g.fs_on_connect; settings_save(); break;
    case ID_SRV_PAIR: {
        char s[512];
        uint8_t pub[32], sec[32];
        if (!clipboard_utf8(s, sizeof s) || !rmcp_pairing_parse(s, pub, sec)) {
            bar_note(L"Negli appunti non c'è una stringa di abbinamento (rmc1:…): sul Mac esegui \"remmaccd pair\" e copiala", 8000);
        } else {
            status_text(L"Abbinamento con il server remmacc…");
            srv_check_start(s);
        }
        SecureZeroMemory(s, sizeof s);
        SecureZeroMemory(sec, sizeof sec);
        break;
    }
    case ID_SRV_VIDEO:
        g.srv_video = !g.srv_video;
        settings_save();
        if (!g.srv_video) {
            g.srv_retry_at = 0;
            srv_video_stop(true);
            bar_note(L"Immagine da Condivisione schermo", BAR_NOTE_MS);
        } else if (g.srv_ok) {
            srv_video_start();
        } else if (g.connected) {
            srv_check_start(NULL);           /* verifies the server, then starts the video */
        }
        break;
    case ID_SRV_FORGET: {
        char h[256];
        srv_video_stop(true);
        g.srv_ok = false;
        g.srv_retry_at = 0;
        to_utf8(g.host, h, sizeof h);
        bar_note(srvlink_forget(h) ? L"Server remmacc dimenticato: per riusarlo serve un nuovo abbinamento"
                                   : L"Nessun server remmacc da dimenticare", BAR_NOTE_MS);
        break;
    }
    case ID_AUDIO_PC: case ID_AUDIO_BOTH: case ID_AUDIO_OFF:
        g.audio_mode = id == ID_AUDIO_PC ? RMCP_AUDIO_CLIENT : id == ID_AUDIO_BOTH ? RMCP_AUDIO_BOTH : RMCP_AUDIO_OFF;
        settings_save();
        if (g.srv) srvs_set_audio(g.srv, g.audio_mode);
        if (g.audio_mode == RMCP_AUDIO_OFF) g.audio_on = false;
        bar_note(g.audio_mode == RMCP_AUDIO_CLIENT ? L"Audio del Mac sul PC (il Mac resta in silenzio)"
                 : g.audio_mode == RMCP_AUDIO_BOTH ? L"Audio del Mac sul PC e sul Mac" : L"Audio del Mac spento", BAR_NOTE_MS);
        break;
    case ID_SHOT:
        take_shot();
        break;
    case ID_REC: rec_toggle(); break;
    case ID_REC_MIC: g.rec_mic = !g.rec_mic; settings_save(); break;
    case ID_FILES:            /* the bar button and the menu: open or close the panel */
        if (fx_visible()) files_hide();
        else files_show();
        break;
    case ID_CLIPBOARD:
        g.clip_on = !g.clip_on;
        settings_save();
        clipsync_enable(g.clip_on);
        bar_note(g.clip_on ? L"Appunti condivisi con il Mac" : L"Appunti non condivisi", 2500);
        break;
    case ID_FSMON_AUTO: case ID_FSMON_FIRST + 0: case ID_FSMON_FIRST + 1: case ID_FSMON_FIRST + 2:
    case ID_FSMON_FIRST + 3: case ID_FSMON_FIRST + 4: case ID_FSMON_FIRST + 5: case ID_FSMON_FIRST + 6: {
        int i = id - ID_FSMON_FIRST;
        g.fs_monitor[0] = 0;
        if (id != ID_FSMON_AUTO && i < g.nmons)
            wcsncpy(g.fs_monitor, g.mons[i].szDevice, ARRAY_LEN(g.fs_monitor) - 1);
        g.fs_monitor[ARRAY_LEN(g.fs_monitor) - 1] = 0;
        settings_save();
        if (g.fullscreen && id != ID_FSMON_AUTO) { set_fullscreen(false); set_fullscreen(true); }   /* move now */
        break;
    }
    case ID_FIT_WINDOW: fit_window(); break;
    case ID_WHEEL_FIRST + 0: case ID_WHEEL_FIRST + 1: case ID_WHEEL_FIRST + 2: case ID_WHEEL_FIRST + 3:
        g.wheel_points = k_wheel[id - ID_WHEEL_FIRST];
        settings_save();
        break;
    case ID_FILTER_BICUBIC: case ID_FILTER_BILINEAR: case ID_FILTER_NEAREST:
        g.filter = id - ID_FILTER_BICUBIC;
        if (g.rnd) render_set_filter(g.rnd, g.filter);
        settings_save();
        InvalidateRect(g.view, NULL, FALSE);
        break;
    case ID_MENU: pop_open_at(POP_MAIN, ID_MENU); return;
    case ID_REFRESH:              /* the server's video: a new keyframe; Screen Sharing: the whole view */
        if (video_shown()) srvs_keyframe(g.srv);
        else if (g.client && g.connected) rfb_request_refresh(g.client);
        break;
    case ID_SWAP_CTRL_CMD: release_input(); g.kb.swap_ctrl_cmd = !g.kb.swap_ctrl_cmd; break;
    case ID_CAPTURE_KEYS: g.capture = !g.capture; break;
    case ID_VIEW_ONLY: release_input(); g.view_only = !g.view_only; break;
    case ID_IMGQ_FIRST + 0: case ID_IMGQ_FIRST + 1: case ID_IMGQ_FIRST + 2:
        g.srv_quality = id - ID_IMGQ_FIRST;
        settings_save();
        if (g.srv) srvs_set_quality(g.srv, g.srv_quality);
        break;
    case ID_FOCUS_ANIM:
        g.focus_anim = !g.focus_anim;
        settings_save();
        if (g.client) rfb_set_flow(g.client, RFB_MAX_FPS, g.focus_anim);
        break;
    case ID_SLOW_SCALE:
        g.slow_scale = !g.slow_scale;
        settings_save();
        if (!g.slow_scale) slow_reset(true);
        break;
    case ID_QUAL_ADAPTIVE: case ID_QUAL_THOUSANDS: case ID_QUAL_FULL:
        g.quality = id - ID_QUAL_ADAPTIVE;
        settings_save();
        if (g.client && g.connected && !video_shown()) rfb_set_quality(g.client, g.quality);
        break;
    case ID_SCALE_AUTO:
        g.scale_auto = true;
        g.auto_factor = 0;            /* apply now, whatever was there */
        settings_save();
        autoscale_apply();
        break;
    case ID_SCALE_FIRST + 0: case ID_SCALE_FIRST + 1: case ID_SCALE_FIRST + 2: case ID_SCALE_FIRST + 3:
    case ID_SCALE_FIRST + 4: case ID_SCALE_FIRST + 5: case ID_SCALE_FIRST + 6:
        g.server_scale_pct = k_scales[id - ID_SCALE_FIRST];
        g.scale_auto = false;
        slow_reset(false);
        settings_save();
        /* while the server's video is on screen, Screen Sharing stays reduced: applied when it comes back */
        if (!video_shown()) manual_scale_apply(true);
        break;
    case ID_SEND_CMD_TAB: send_combo(cmd_tab, 2); break;
    case ID_SEND_CMD_SPACE: send_combo(cmd_space, 2); break;
    case ID_SEND_MISSION: send_combo(mission, 2); break;
    case ID_SEND_FORCE_QUIT: send_combo(force_quit, 3); break;
    case ID_SEND_CMD_Q: send_combo(cmd_q, 2); break;
    case ID_SEND_LOCK: send_combo(lock, 3); break;
    case ID_ABOUT:
        bar_note(L"remmacc 0.1 · controllo remoto per macOS · server remmacc (HEVC / H.264, audio AAC, appunti, file; Noise) o Condivisione schermo "
                 L"(RFB 3.889, AES) · Direct3D 11", 8000);
        break;
    default:
        if (id >= ID_DISPLAY_FIRST && id < ID_DISPLAY_FIRST + g.ndisp && g.client) {
            const rfb_display_info *d = &g.disp[id - ID_DISPLAY_FIRST];
            rfb_select_display(g.client, d->main ? 0 : d->id);
            pop_close();
        }
        break;
    }
    update_checks();
    if (id != ID_CONNECT && id != ID_EXIT && g.view) SetFocus(g.view);
}

static LRESULT CALLBACK main_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg >= FX_MSG_FIRST && msg <= FX_MSG_LAST) {      /* the file panel's worker */
        LRESULT r;
        files_action(fx_wndmsg(msg, wp, lp, &r));
        return r;
    }
    switch (msg) {
    case WM_CREATE: {
        char err[256];
        g.main = hwnd;
        g.view = CreateWindowExW(0, L"RemmaccView", NULL, WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS, 0, 0, 1, 1,
                                 hwnd, NULL, g.inst, NULL);
        g.dock = fsbar_create(k_dock_items, (int)ARRAY_LEN(k_dock_items));
        if (g.dock) fsbar_set_dpi(g.dock, (int)GetDpiForWindow(hwnd));
        g.pop = menu_create();
        g.recon_card = notice_create();
        if (g.recon_card) notice_set_dpi(g.recon_card, (int)GetDpiForWindow(hwnd));
        g.dim_upload = true;
        wcscpy(g.disp_label, L"Schermo");
        layout();
        apply_window_theme();
        clipsync_init(hwnd);
        clipsync_enable(g.clip_on);
        g.bar = fsbar_create(k_bar_items, (int)ARRAY_LEN(k_bar_items));
        if (g.bar) fsbar_set_dpi(g.bar, (int)GetDpiForWindow(hwnd));
        g.bar_y = -10000;
        g.cs = cs_create();
        if (g.cs) cs_set_dpi(g.cs, (int)GetDpiForWindow(hwnd));
        macs_load();
        wcscpy(g.bar_stats, L"Non connesso");
        g.rnd = render_create(g.view, err, sizeof err);
        if (!g.rnd) {
            wchar_t w[256];
            MultiByteToWideChar(CP_UTF8, 0, err, -1, w, (int)ARRAY_LEN(w));
            MessageBoxW(hwnd, w, L"remmacc - Direct3D", MB_ICONERROR);
            return -1;
        }
        render_set_filter(g.rnd, g.filter);
        SetTimer(hwnd, TIMER_STATS, 1000, NULL);
        bar_update_label();
        update_checks();
        return 0;
    }
    case WM_SIZE:
        if (wp != SIZE_MINIMIZED) layout();
        return 0;
    case WM_SETFOCUS:
        SetFocus(g.view);
        return 0;
    case WM_ACTIVATE:
        if (LOWORD(wp) == WA_INACTIVE) release_input();
        else {
            SetFocus(g.view);
            if (g.connected) clip_push(false);      /* coming back to the Mac: bring the clipboard */
        }
        return 0;
    case WM_COMMAND:
        if (HIWORD(wp) == 0 || HIWORD(wp) == 1) on_command(LOWORD(wp));
        return 0;
    case WM_CLIPBOARDUPDATE:
        if (g.connected && GetForegroundWindow() == hwnd) clip_push(false);
        update_checks();                       /* the image button follows the clipboard */
        return 0;
    case WM_APP_SRVLINK:
        srv_job_done((srv_job *)lp);
        return 0;
    case WM_APP_SRVS:
        on_srvs_event(wp, lp);
        return 0;
    case WM_APP_REC: {
        wchar_t note[300];
        rec_finished(note, ARRAY_LEN(note));
        KillTimer(g.view, TIMER_REC);
        if (!g.quitting) { bar_note(note, 10000); update_checks(); }
        return 0;
    }
    case WM_APP_SHOT: {
        wchar_t note[260];
        shot_finished(lp, note, ARRAY_LEN(note));
        if (!g.quitting) bar_note(note, 4000);
        return 0;
    }
    case WM_APP_CLIPBIG:
        bar_note(wp ? L"Immagine degli appunti oltre 1 MB: non inviata al Mac (usa il trasferimento file)"
                    : L"Appunti del Mac oltre 1 MB: non copiati (per le immagini grandi usa il trasferimento file)", 8000);
        return 0;
    case WM_APP_CLIPSENT:
        if (!clipsync_sent(wp, lp)) SetTimer(hwnd, TIMER_CLIP_RETRY, 1000, NULL);
        return 0;
    case WM_RENDERFORMAT:
        clipsync_render((UINT)wp);
        return 0;
    case WM_RENDERALLFORMATS:
        clipsync_render_all();
        return 0;
    case WM_DESTROYCLIPBOARD:
        clipsync_destroyed();
        return 0;
    case WM_APP_RFB:
        on_rfb_event(wp, lp);
        return 0;
    case WM_TIMER:
        if (wp == TIMER_CLIP_RETRY) {
            KillTimer(hwnd, TIMER_CLIP_RETRY);
            if (g.connected && GetForegroundWindow() == hwnd) clip_push(false);
            return 0;
        }
        if (wp == TIMER_STATS) {
            static unsigned ticks;
            if (g.srv && ++ticks % 2 == 0) srvs_ping(g.srv);    /* the server closes after 30 s of silence */
            if (g.srv_retry_at && (LONG)(GetTickCount() - g.srv_retry_at) >= 0) {
                g.srv_retry_at = 0;
                srv_video_start();      /* a lost server session, tried again (1d) */
            }
            update_stats();
            if (g.recon) { recon_update(); draw(); }     /* elapsed seconds on the card */
        }
        return 0;
    case WM_ENTERSIZEMOVE:
        g.sizing = true;
        return 0;
    case WM_EXITSIZEMOVE:
        g.sizing = false;
        if (g.scale_auto || g.srv) SetTimer(g.view, TIMER_AUTOSCALE, AUTOSCALE_MS, NULL);
        return 0;
    case WM_DPICHANGED: {
        const RECT *r = (const RECT *)lp;
        SetWindowPos(hwnd, NULL, r->left, r->top, r->right - r->left, r->bottom - r->top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        if (g.bar) { fsbar_set_dpi(g.bar, (int)HIWORD(wp)); g.bar_upload = true; }
        if (g.cs) { cs_set_dpi(g.cs, (int)HIWORD(wp)); g.cs_upload = true; }
        if (g.dock) fsbar_set_dpi(g.dock, (int)HIWORD(wp));
        if (g.pop) { pop_close(); menu_set_dpi(g.pop, (int)HIWORD(wp)); }
        if (g.recon_card) notice_set_dpi(g.recon_card, (int)HIWORD(wp));
        fx_set_dpi((int)HIWORD(wp));
        g.fx_upload = true;
        compute_dst();
        return 0;
    }
    case WM_SETTINGCHANGE:
        if (lp && !wcscmp((const wchar_t *)lp, L"ImmersiveColorSet")) apply_window_theme();
        break;
    case WM_DESTROY:
        g.quitting = true;
        fx_close();
        shot_shutdown();
        rec_shutdown();
        clipsync_shutdown();
        KillTimer(hwnd, TIMER_STATS);
        disconnect();
        settings_save();
        render_destroy(g.rnd);
        g.rnd = NULL;
        fsbar_destroy(g.bar);
        g.bar = NULL;
        cs_destroy(g.cs);
        g.cs = NULL;
        fsbar_destroy(g.dock);
        g.dock = NULL;
        menu_destroy(g.pop);
        g.pop = NULL;
        notice_destroy(g.recon_card);
        g.recon_card = NULL;
        PostQuitMessage(0);
        return 0;
    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

/* ------------------------------------------------------------------ */
/* command line                                                        */

static bool parse_args(bool *auto_connect)
{
    int argc = 0;
    wchar_t **argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    *auto_connect = true;
    if (!argv) return true;
    for (int i = 1; i < argc; i++) {
        const wchar_t *a = argv[i];
        if ((!wcscmp(a, L"-u") || !wcscmp(a, L"--user")) && i + 1 < argc) {
            wcsncpy(g.user, argv[++i], ARRAY_LEN(g.user) - 1);
        } else if (!wcscmp(a, L"--log") && i + 1 < argc) {
            log_open(argv[++i]);
        } else if (!wcscmp(a, L"--scale") && i + 1 < argc) {
            double s = wcstod(argv[++i], NULL);
            if (s > 1) s /= 100.0;
            if (s >= 0.1 && s <= 1) g.server_scale_pct = (int)(s * 100 + 0.5);
        } else if (!wcscmp(a, L"--quality") && i + 1 < argc) {
            const wchar_t *q = argv[++i];
            g.quality = !_wcsicmp(q, L"full") ? RFB_QUALITY_FULL
                      : !_wcsicmp(q, L"thousands") ? RFB_QUALITY_THOUSANDS : RFB_QUALITY_ADAPTIVE;
        } else if (!wcscmp(a, L"--fullscreen")) {
            g.fs_once = true;
        } else if (!wcscmp(a, L"--no-focus")) {
            g.focus_anim = false;
        } else if (!wcscmp(a, L"--no-dialog")) {
            *auto_connect = false;
        } else if (a[0] != L'-') {
            wchar_t *colon;
            wcsncpy(g.host, a, ARRAY_LEN(g.host) - 1);
            colon = wcsrchr(g.host, L':');
            if (colon && !wcschr(g.host, L']') && wcschr(g.host, L':') == colon) {
                *colon = 0;
                g.port = (int)wcstol(colon + 1, NULL, 10);
                if (g.port <= 0 || g.port > 65535) g.port = 5900;
            }
        }
    }
    LocalFree(argv);
    return true;
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE prev, PWSTR cmd, int show)
{
    WNDCLASSEXW wc;
    HACCEL accel;
    ACCEL acc[] = { { FVIRTKEY | FCONTROL, 'N', ID_CONNECT } };
    MSG m;
    bool auto_connect;
    (void)prev; (void)cmd;

    /* Hardening: no DLL planting from the current directory, heap termination on corruption. */
    SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32);
    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);     /* WIC (clipboard images) */
    HeapSetInformation(NULL, HeapEnableTerminationOnCorruption, NULL, 0);

    g.inst = inst;
    settings_load();
    parse_args(&auto_connect);
    if (!net_global_init()) {
        MessageBoxW(NULL, L"Winsock non disponibile", APP_TITLE, MB_ICONERROR);
        return 1;
    }

    memset(&wc, 0, sizeof wc);
    wc.cbSize = sizeof wc;
    wc.lpfnWndProc = view_proc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.lpszClassName = L"RemmaccView";
    wc.style = CS_DBLCLKS;
    RegisterClassExW(&wc);

    wc.lpfnWndProc = main_proc;
    wc.lpszClassName = L"RemmaccMain";
    wc.style = 0;
    wc.hIcon = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(IDI_APP), IMAGE_ICON, GetSystemMetrics(SM_CXICON),
                                 GetSystemMetrics(SM_CYICON), LR_DEFAULTCOLOR);
    wc.hIconSm = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(IDI_APP), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON),
                                   GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR);
    wc.hbrBackground = CreateSolidBrush(RGB(0x20, 0x20, 0x22));     /* dark, like the UI (no white flash) */
    RegisterClassExW(&wc);

    g.dot_cursor = make_dot_cursor();
    if (!CreateWindowExW(0, L"RemmaccMain", APP_TITLE, WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, CW_USEDEFAULT,
                         CW_USEDEFAULT, 1280, 820, NULL, NULL, inst, NULL))
        return 1;
    update_checks();
    ShowWindow(g.main, show);
    UpdateWindow(g.main);
    g.kbhook = SetWindowsHookExW(WH_KEYBOARD_LL, ll_keyboard, inst, 0);
    accel = CreateAcceleratorTableW(acc, (int)ARRAY_LEN(acc));
    (void)auto_connect;    /* the connection screen is the home screen: always shown */
    PostMessageW(g.main, WM_COMMAND, ID_CONNECT, 0);

    while (GetMessageW(&m, NULL, 0, 0) > 0) {
        /* Ctrl+N is local only while not connected (otherwise it belongs to the Mac). */
        if (!g.connected && TranslateAcceleratorW(g.main, accel, &m)) continue;
        /* While connected, keys of the view are translated by keymap.c, never by Windows:
           this keeps dead-key state out of the kernel and avoids WM_CHAR traffic. */
        if (!(g.connected && !g.cs_visible && !fx_visible() && m.hwnd == g.view)) TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    if (g.kbhook) UnhookWindowsHookEx(g.kbhook);
    DestroyAcceleratorTable(accel);
    if (g.dot_cursor) DestroyCursor(g.dot_cursor);
    net_global_cleanup();
    CoUninitialize();
    log_close();
    return 0;
}
