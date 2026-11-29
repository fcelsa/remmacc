/*
 * RFB client session for the macOS Screen Sharing server, Apple's dialect only (RFB 3.889):
 * Apple authentication, encrypted record layer, display layout and selection, server-side
 * scaling, push updates. Plain VNC (unencrypted) was removed on 2026-11-28.
 * The protocol runs on its own thread; the UI receives events through
 * PostMessage(notify_hwnd, notify_msg, RFB_EV_*, payload).
 */
#ifndef REMMACC_RFB_H
#define REMMACC_RFB_H
#include "common.h"

/* RFB encodings / pseudo-encodings */
enum {
    RFB_ENC_RAW = 0, RFB_ENC_ZLIB = 6, RFB_ENC_ZRLE = 16,
    RFB_ENC_CURSOR = -239, RFB_ENC_DESKTOPSIZE = -223, RFB_ENC_LASTRECT = -224,
    /* Apple (3.889) */
    RFB_ENC_APPLE_GRAY4 = 1001, RFB_ENC_APPLE_THOUSANDS = 1002, RFB_ENC_APPLE_ADAPTIVE = 1011,
    RFB_ENC_APPLE_CURSORPOS = 1100, RFB_ENC_APPLE_DISPLAYINFO = 1101, RFB_ENC_APPLE_REKEY = 1103,
    RFB_ENC_APPLE_CURSOR = 1104, RFB_ENC_APPLE_LAYOUT = 1105, RFB_ENC_APPLE_KEYSYMS = 1107,
    RFB_ENC_APPLE_KBSOURCE = 1109, RFB_ENC_APPLE_DEVICEINFO = 1110,
};

/* Pointer button bits as the UI produces them (standard RFB numbering). */
enum {
    RFB_BTN_LEFT = 1, RFB_BTN_MIDDLE = 2, RFB_BTN_RIGHT = 4,
    RFB_BTN_WHEEL_UP = 8, RFB_BTN_WHEEL_DOWN = 16,
    RFB_BTN_WHEEL_LEFT = 32, RFB_BTN_WHEEL_RIGHT = 64,
};

enum rfb_event_type {
    RFB_EV_STATUS,   /* payload: rfb_event (text) */
    RFB_EV_READY,    /* payload: rfb_event (w,h,text = desktop name) */
    RFB_EV_RESIZE,   /* payload: rfb_event (w,h = visible area) */
    RFB_EV_FRAME,    /* payload: none (lParam = session id) */
    RFB_EV_CURSOR,   /* payload: rfb_event (cursor) */
    RFB_EV_BELL,     /* payload: rfb_event */
    RFB_EV_DISPLAYS, /* payload: rfb_event (text = human readable display summary) */
    RFB_EV_CLOSED,   /* payload: rfb_event (text = error or empty) */
    RFB_EV_RECONNECTING, /* payload: rfb_event (text): a working session was lost, retrying */
    RFB_EV_RECONNECTED,  /* payload: rfb_event (text): the session is back */
    RFB_EV_CLIP_CHANGED, /* the Mac's pasteboard changed (fetch it with rfb_clip_fetch when needed) */
    RFB_EV_CLIP_NEEDED,  /* the Mac asks for our clipboard */
};

typedef struct rfb_cursor {
    int w, h, hot_x, hot_y;
    u32 *bgra;           /* BGRA, alpha 0 or 255 */
} rfb_cursor;

typedef struct rfb_event {
    int type;
    u32 session;
    int w, h;
    rfb_cursor *cursor;
    char text[512];
} rfb_event;

void rfb_event_free(rfb_event *ev);

#define RFB_MAX_DISPLAYS  25

/* Apple colour quality (what the Mac encodes with). */
enum rfb_quality {
    RFB_QUALITY_ADAPTIVE = 0,   /* lossy DCT codec 1011, as between Macs */
    RFB_QUALITY_THOUSANDS = 1,  /* RGB 5-5-5 + zlib (1002) */
    RFB_QUALITY_FULL = 2,       /* lossless 24-bit (ZRLE) */
};

typedef struct rfb_config {
    char host[256];
    u16 port;
    char user[128];           /* UTF-8 */
    char pass[128];           /* UTF-8, wiped as soon as authentication ends */
    bool view_only;
    u32 display_id;           /* display to show; 0 = the Mac's main display */
    double server_scale;      /* (0,1], 1 = native */
    int quality;              /* enum rfb_quality */
    int max_fps;              /* upper bound on updates per second (0 = 30) */
    bool focus_anim;          /* while the whole screen animates, prioritise the area around the pointer */
    bool input_first;         /* while typing, ask only for the area where keystrokes are answered */
} rfb_config;

typedef struct rfb_stats {
    u64 bytes_in, bytes_out;
    u64 updates, rects;
    i32 last_encoding;
    int width, height;        /* visible area */
    bool encrypted;
    bool focus;               /* focus mode active (full-screen animation detected) */
    bool reqmode;             /* slow link: updates driven by one request in flight */
    double interval_ms;       /* flow control: current pacing interval (grows when the link is slow) */
    double link_mbit;         /* flow control: link estimate, Mbit/s (0 = unknown) */
    double rtt_min_ms;        /* TCP round trip, minimum over the connection (0 = unknown) */
} rfb_stats;

typedef struct rfb_client rfb_client;

rfb_client *rfb_create(const rfb_config *cfg, HWND notify_hwnd, UINT notify_msg, u32 session);
bool rfb_start(rfb_client *c);
void rfb_stop(rfb_client *c);          /* aborts the connection and joins the thread */
void rfb_destroy(rfb_client *c);       /* implies rfb_stop */
u32  rfb_session(const rfb_client *c);

/*
 * Framebuffer access for the renderer (UI thread). The view covers only the visible
 * area (the selected display); dirty rects are relative to it.
 */
typedef struct rfb_fb_view {
    const u32 *px;     /* BGRX, top-left of the visible area */
    int stride;        /* in pixels */
    int w, h;
    rect_t dirty[64];
    int ndirty;
    double t_oldest;   /* rfb_time_ms() when the oldest of these changes was decoded (0 = none) */
} rfb_fb_view;
/* Locks the framebuffer for reading and moves out the pending dirty rects. */
bool rfb_fb_acquire(rfb_client *c, rfb_fb_view *v, bool want_full);
void rfb_fb_release(rfb_client *c);
double rfb_time_ms(void);     /* the protocol's clock (QPC, ms), for latency measurements */

/* Input (any thread). x,y are relative to the visible area. */
void rfb_send_pointer(rfb_client *c, int x, int y, u8 buttons);
/* x, y in unscaled pixels of the shown display (remmacc server video: no loss from Mac-side scaling). */
void rfb_send_pointer_native(rfb_client *c, int x, int y, u8 buttons);
void rfb_send_key(rfb_client *c, u32 keysym, bool down);
/*
 * Wheel input in Windows units (WHEEL_DELTA = 120 per notch): dy > 0 scrolls up, dx > 0 right.
 * points_per_notch sets the speed. Uses Apple precise scrolling (0x17) when the Mac offers it,
 * otherwise classic wheel buttons (one press per 40 points).
 */
void rfb_send_scroll(rfb_client *c, int dx, int dy, int points_per_notch);
void rfb_request_refresh(rfb_client *c);
void rfb_set_server_scale(rfb_client *c, double factor);   /* Apple only */
void rfb_set_quality(rfb_client *c, int quality);          /* Apple only */
/* Flow control: maximum updates per second, focus mode during full-screen animations, input first. */
void rfb_set_flow(rfb_client *c, int max_fps, bool focus_anim, bool input_first);
/*
 * Paused: the picture comes from elsewhere (the remmacc server's video). No requests and no
 * frame pushes, only one push every 30 s and the small liveness probes, so a Mac that stops
 * answering is still noticed. Input, clipboard and the rest keep working. Unpausing asks for
 * the whole view again.
 */
void rfb_set_paused(rfb_client *c, bool paused);
void rfb_get_stats(rfb_client *c, rfb_stats *st);
const char *rfb_encoding_name(i32 enc);

/* Remote displays (Apple): the layout as last announced, refreshed on every RFB_EV_DISPLAYS. */
typedef struct rfb_display_info {
    u32 id;
    bool main;
    int w, h;                 /* pixels as encoded (after Mac-side scaling) */
    double scale;             /* Mac-side scaling in effect: native size = w / scale */
} rfb_display_info;
int  rfb_get_displays(rfb_client *c, rfb_display_info *out, int max, u32 *shown);   /* returns the count */
void rfb_select_display(rfb_client *c, u32 id);            /* 0 = the main display; kept across reconnects */

/* Clipboard (Apple pasteboard, 3.889 only). Archives are built and parsed by clip.c. */
#define RFB_CLIP_MAX_IN (49u << 20)       /* decompressed pasteboard accepted from the Mac */
#define RFB_CLIP_MAX_COMP_IN (1u << 20)   /* compressed: the Mac streams pasteboards at ~90 KB/s, so ~10 s at most */
enum { RFB_CLIP_OK, RFB_CLIP_TIMEOUT, RFB_CLIP_TOO_BIG, RFB_CLIP_FAILED };
/* Asks the Mac for its pasteboard and waits up to timeout_ms; on RFB_CLIP_OK the caller frees *data. */
int  rfb_clip_fetch(rfb_client *c, DWORD timeout_ms, u8 **data, size_t *len);
bool rfb_clip_send(rfb_client *c, const u8 *archive, size_t len);   /* any thread; blocks while sending */

#endif
