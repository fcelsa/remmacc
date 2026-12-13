/* RFB session: handshake, message loop, framebuffer/crop, client messages. */
#include "rfb_internal.h"
#include "mvs.h"
#include <stdio.h>
#include <stdarg.h>
#include <wincrypt.h>
#include <dpapi.h>

const char *rfb_encoding_name(i32 enc)
{
    switch (enc) {
    case RFB_ENC_RAW: return "Raw";
    case RFB_ENC_ZLIB: return "Zlib";
    case RFB_ENC_ZRLE: return "ZRLE";
    case RFB_ENC_CURSOR: return "Cursor";
    case RFB_ENC_DESKTOPSIZE: return "DesktopSize";
    case RFB_ENC_LASTRECT: return "LastRect";
    case RFB_ENC_APPLE_ADAPTIVE: return "Apple adaptive";
    case RFB_ENC_APPLE_THOUSANDS: return "Apple thousands";
    case RFB_ENC_APPLE_GRAY4: return "Apple gray";
    default: return "?";
    }
}

void rfb_event_free(rfb_event *ev)
{
    if (!ev) return;
    if (ev->cursor) { free(ev->cursor->bgra); free(ev->cursor); }
    free(ev);
}

bool rfb_fail(rfb_client *c, const char *fmt, ...)
{
    if (!c->err[0]) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(c->err, sizeof c->err, fmt, ap);
        va_end(ap);
        LOG("ERROR: %s", c->err);
    }
    return false;
}

static bool io_fail(rfb_client *c)
{
    if (c->stop) return false;
    if (c->conn.rec_err[0]) return rfb_fail(c, "Canale cifrato: %s", c->conn.rec_err);
    if (!c->err[0]) c->io_error = true;
    return rfb_fail(c, "Connessione interrotta dal server (errore %d)", net_last_error());
}

/*
 * The session is up. The password stays encrypted (CryptProtectMemory) until the session ends,
 * so a dropped or stalled session can reconnect on its own (approved by the user 2026-11-22;
 * to be reviewed in the security audit).
 */
static void mark_established(rfb_client *c)
{
    c->established = true;
}

bool rfb_read(rfb_client *c, void *dst, size_t n) { return net_read(&c->conn, dst, n) || io_fail(c); }
bool rfb_skip(rfb_client *c, size_t n) { return net_skip(&c->conn, n) || io_fail(c); }
bool rfb_write(rfb_client *c, const void *src, size_t n) { return net_write(&c->conn, src, n) || io_fail(c); }

double rfb_now_ms(void)
{
    static LARGE_INTEGER f;
    LARGE_INTEGER t;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t);
    return (double)t.QuadPart * 1000.0 / (double)f.QuadPart;
}

u8 *rfb_scratch(rfb_client *c, size_t n)
{
    if (n > c->scratch_cap) {
        size_t nc = MAX(n, c->scratch_cap * 2);
        u8 *p = realloc(c->scratch, nc);
        if (!p) { rfb_fail(c, "Memoria insufficiente (%zu byte)", n); return NULL; }
        c->scratch = p;
        c->scratch_cap = nc;
    }
    return c->scratch;
}

void rfb_post(rfb_client *c, rfb_event *ev)
{
    ev->session = c->session;
    if (!PostMessageW(c->notify_hwnd, c->notify_msg, (WPARAM)ev->type, (LPARAM)ev)) rfb_event_free(ev);
}

void rfb_post_text(rfb_client *c, int type, const char *text)
{
    rfb_event *ev = calloc(1, sizeof *ev);
    if (!ev) return;
    ev->type = type;
    snprintf(ev->text, sizeof ev->text, "%s", text ? text : "");
    rfb_post(c, ev);
}

static void post_size(rfb_client *c, int type, int w, int h, const char *text)
{
    rfb_event *ev = calloc(1, sizeof *ev);
    if (!ev) return;
    ev->type = type;
    ev->w = w;
    ev->h = h;
    snprintf(ev->text, sizeof ev->text, "%s", text ? text : "");
    rfb_post(c, ev);
}

/* ---------- dirty tracking ---------- */

static void dirty_add(dirty_set *d, rect_t r)
{
    if (r.w <= 0 || r.h <= 0) return;
    if (d->n == DIRTY_MAX) {
        /* Collapse everything into one bounding box. */
        rect_t b = d->r[0];
        for (int i = 1; i < d->n; i++) {
            int x2 = MAX(b.x + b.w, d->r[i].x + d->r[i].w), y2 = MAX(b.y + b.h, d->r[i].y + d->r[i].h);
            b.x = MIN(b.x, d->r[i].x); b.y = MIN(b.y, d->r[i].y);
            b.w = x2 - b.x; b.h = y2 - b.y;
        }
        d->r[0] = b;
        d->n = 1;
    }
    d->r[d->n++] = r;
}

void rfb_mark_dirty(rfb_client *c, int x, int y, int w, int h)
{
    rect_t r = { x, y, w, h };
    dirty_add(&c->cur, r);
}

static void commit_frame(rfb_client *c)
{
    if (c->cur.n == 0) return;
    EnterCriticalSection(&c->dirty_cs);
    if (c->pending_t0 == 0) c->pending_t0 = rfb_now_ms();
    for (int i = 0; i < c->cur.n; i++) dirty_add(&c->pending, c->cur.r[i]);
    LeaveCriticalSection(&c->dirty_cs);
    c->cur.n = 0;
    /* Post at most one FRAME message until the UI consumed it. */
    if (InterlockedExchange(&c->frame_posted, 1) == 0)
        if (!PostMessageW(c->notify_hwnd, c->notify_msg, RFB_EV_FRAME, (LPARAM)c->session))
            InterlockedExchange(&c->frame_posted, 0);
}

static void set_full_dirty(rfb_client *c)
{
    EnterCriticalSection(&c->dirty_cs);
    c->pending.n = 0;
    c->pending_full = true;
    LeaveCriticalSection(&c->dirty_cs);
    c->cur.n = 0;
}

/*
 * A new size (scale or display change) starts black until the Mac's first frame arrives, a visible
 * dark flash on a slow link (2026-11-24). Until then show the old picture, resampled, provided it
 * is the same view: same aspect ratio within 2%.
 */
static void carry_over(const rfb_client *c, u32 *nfb, int w, int h)
{
    rect_t oc = c->crop;
    long long a = (long long)oc.w * h, b = (long long)w * oc.h;
    if (!c->fb || oc.w <= 0 || oc.h <= 0 || (a > b ? a - b : b - a) * 50 > b) return;
    for (int y = 0; y < h; y++) {
        const u32 *src = c->fb + (size_t)(oc.y + (int)((long long)y * oc.h / h)) * c->fb_w + oc.x;
        u32 *dst = nfb + (size_t)y * w;
        for (int x = 0; x < w; x++) dst[x] = src[(long long)x * oc.w / w];
    }
}

bool rfb_resize_fb(rfb_client *c, int w, int h)
{
    u32 *nfb;
    if (w <= 0 || h <= 0 || w > RFB_MAX_DIM || h > RFB_MAX_DIM)
        return rfb_fail(c, "Dimensione schermo non valida (%dx%d)", w, h);
    if (c->fb && w == c->fb_w && h == c->fb_h) return true;
    nfb = calloc((size_t)w * h, 4);
    if (!nfb) return rfb_fail(c, "Memoria insufficiente per lo schermo %dx%d", w, h);
    carry_over(c, nfb, w, h);      /* protocol thread: the only writer, reading needs no lock */
    AcquireSRWLockExclusive(&c->fb_lock);
    free(c->fb);
    c->fb = nfb;
    c->fb_w = w;
    c->fb_h = h;
    c->crop = (rect_t){ 0, 0, w, h };
    ReleaseSRWLockExclusive(&c->fb_lock);
    InterlockedExchange(&c->crop_x, 0);
    InterlockedExchange(&c->crop_y, 0);
    set_full_dirty(c);
    LOG("framebuffer %dx%d", w, h);
    post_size(c, RFB_EV_RESIZE, w, h, NULL);
    return true;
}

void rfb_set_crop(rfb_client *c, rect_t r)
{
    bool changed;
    r.x = MAX(0, MIN(r.x, c->fb_w - 1));
    r.y = MAX(0, MIN(r.y, c->fb_h - 1));
    r.w = MAX(1, MIN(r.w, c->fb_w - r.x));
    r.h = MAX(1, MIN(r.h, c->fb_h - r.y));
    AcquireSRWLockExclusive(&c->fb_lock);
    changed = memcmp(&r, &c->crop, sizeof r) != 0;
    c->crop = r;
    ReleaseSRWLockExclusive(&c->fb_lock);
    InterlockedExchange(&c->crop_x, r.x);
    InterlockedExchange(&c->crop_y, r.y);
    if (!changed) return;
    LOG("visible area %dx%d at %d,%d of %dx%d", r.w, r.h, r.x, r.y, c->fb_w, c->fb_h);
    set_full_dirty(c);
    post_size(c, RFB_EV_RESIZE, r.w, r.h, NULL);
}

static bool crop_is_full(const rfb_client *c)
{
    return c->crop.x == 0 && c->crop.y == 0 && c->crop.w == c->fb_w && c->crop.h == c->fb_h;
}

bool rfb_fb_acquire(rfb_client *c, rfb_fb_view *v, bool want_full)
{
    rect_t cr;
    InterlockedExchange(&c->frame_posted, 0);
    AcquireSRWLockShared(&c->fb_lock);
    if (!c->fb) { ReleaseSRWLockShared(&c->fb_lock); return false; }
    cr = c->crop;
    v->px = c->fb + (size_t)cr.y * c->fb_w + cr.x;
    v->stride = c->fb_w;
    v->w = cr.w;
    v->h = cr.h;
    v->ndirty = 0;
    EnterCriticalSection(&c->dirty_cs);
    if (want_full || c->pending_full) {
        v->dirty[0] = (rect_t){ 0, 0, cr.w, cr.h };
        v->ndirty = 1;
    } else {
        for (int i = 0; i < c->pending.n; i++) {
            /* clip to the visible area and make relative to it */
            rect_t d = c->pending.r[i];
            int x1 = MAX(d.x, cr.x), y1 = MAX(d.y, cr.y);
            int x2 = MIN(d.x + d.w, cr.x + cr.w), y2 = MIN(d.y + d.h, cr.y + cr.h);
            if (x2 > x1 && y2 > y1) v->dirty[v->ndirty++] = (rect_t){ x1 - cr.x, y1 - cr.y, x2 - x1, y2 - y1 };
        }
    }
    c->pending.n = 0;
    c->pending_full = false;
    v->t_oldest = c->pending_t0;
    c->pending_t0 = 0;
    LeaveCriticalSection(&c->dirty_cs);
    return true;
}

double rfb_time_ms(void) { return rfb_now_ms(); }

void rfb_fb_release(rfb_client *c) { ReleaseSRWLockShared(&c->fb_lock); }

/* ---------- client messages ---------- */

bool rfb_send_fbur(rfb_client *c, bool incremental, rect_t r)
{
    u8 m[10];
    if (r.w <= 0 || r.h <= 0) return true;   /* a 0x0 request can hang the Mac encoder */
    c->flow.last_req_ms = rfb_now_ms();
    m[0] = 3;
    m[1] = incremental ? 1 : 0;
    wr16(m + 2, (u16)r.x); wr16(m + 4, (u16)r.y);
    wr16(m + 6, (u16)r.w); wr16(m + 8, (u16)r.h);
    return net_write(&c->conn, m, sizeof m);
}

/* Protocol thread (the only writer of crop / fb size): request the whole visible area. */
bool rfb_send_update_request(rfb_client *c, bool incremental)
{
    rect_t r = crop_is_full(c) ? (rect_t){ 0, 0, c->fb_w, c->fb_h } : c->crop;
    if (c->fb_w <= 0 || c->fb_h <= 0) return true;
    return rfb_send_fbur(c, incremental, r);
}

bool rfb_get_view(rfb_client *c, rect_t *view)
{
    bool ok;
    AcquireSRWLockShared(&c->fb_lock);
    ok = c->fb && c->fb_w > 0 && c->fb_h > 0 && c->crop.w > 0 && c->crop.h > 0;
    if (ok) *view = c->crop;
    ReleaseSRWLockShared(&c->fb_lock);
    return ok;
}

/* Writes from outside the protocol thread: only while the encrypted session is up. */
bool rfb_send_gated(rfb_client *c, const void *m, size_t n)
{
    bool ok = false;
    AcquireSRWLockShared(&c->flow.gate);
    if (c->flow.active) ok = net_write(&c->conn, m, n);
    ReleaseSRWLockShared(&c->flow.gate);
    return ok;
}

/*
 * Pointer coalescing. The cursor is drawn locally, so the Mac needs pointer positions only for
 * hover effects. Every move is a record and a TCP segment of its own (about 130 bytes on the wire over
 * Tailscale, plus the Mac's ACK), and every intermediate hover makes the Mac redraw. Moves with
 * no button held therefore go out at most once per pacing interval, clamped to 33-60 ms; a button
 * change, a drag or a wheel event sends the latest position at once.
 */
#define PTR_GAP_MIN 33.0
#define PTR_GAP_MAX 60.0

static double ptr_gap(const rfb_client *c)
{
    double iv = c->flow.interval_ms;     /* pacer's value; a stale read only shifts the gap */
    return MAX(PTR_GAP_MIN, MIN(PTR_GAP_MAX, iv));
}

/* Caller holds the gate (session up) and ptr_cs. */
static void ptr_emit(rfb_client *c)
{
    u8 m[6];
    m[0] = 5;
    m[1] = (u8)c->last_buttons;
    wr16(m + 2, (u16)c->last_ptr_x);
    wr16(m + 4, (u16)c->last_ptr_y);
    if (net_write(&c->conn, m, sizeof m)) InterlockedIncrement64(&c->ptr_sent);
    c->ptr_sent_ms = rfb_now_ms();
    c->ptr_pending = false;
}

double rfb_ptr_flush_due(rfb_client *c, double now)
{
    double wait = 1e9;
    EnterCriticalSection(&c->ptr_cs);
    if (c->ptr_pending) {
        double due = c->ptr_sent_ms + ptr_gap(c);
        if (now >= due) ptr_emit(c);
        else wait = due - now;
    }
    LeaveCriticalSection(&c->ptr_cs);
    return wait;
}

/* Any thread: send a held-back move now (before a wheel event, so it scrolls where the pointer is). */
static void ptr_flush_now(rfb_client *c)
{
    AcquireSRWLockShared(&c->flow.gate);
    if (c->flow.active) {
        EnterCriticalSection(&c->ptr_cs);
        if (c->ptr_pending) ptr_emit(c);
        LeaveCriticalSection(&c->ptr_cs);
    }
    ReleaseSRWLockShared(&c->flow.gate);
}

static void pointer_out(rfb_client *c, int x, int y, u8 buttons);

void rfb_send_pointer(rfb_client *c, int x, int y, u8 buttons)
{
    double scale;
    if (!c || c->cfg.view_only) return;
    x += (int)c->crop_x;
    y += (int)c->crop_y;
    /* With server-side scaling the Mac still expects unscaled coordinates. */
    scale = c->ptr_scale_milli > 0 ? c->ptr_scale_milli / 1000.0 : 1.0;
    if (scale > 0 && scale < 1) {
        x = (int)(x / scale + 0.5);
        y = (int)(y / scale + 0.5);
    }
    pointer_out(c, x, y, buttons);
}

void rfb_send_pointer_native(rfb_client *c, int x, int y, u8 buttons)
{
    double scale;
    if (!c || c->cfg.view_only) return;
    scale = c->ptr_scale_milli > 0 ? c->ptr_scale_milli / 1000.0 : 1.0;
    if (!(scale > 0 && scale <= 1)) scale = 1;
    x += (int)(c->crop_x / scale + 0.5);
    y += (int)(c->crop_y / scale + 0.5);
    pointer_out(c, x, y, buttons);
}

/* x, y: unscaled coordinates of the whole remote desktop. */
static void pointer_out(rfb_client *c, int x, int y, u8 buttons)
{
    u8 mask, old;
    mask = buttons;
    if (c->apple) {
        /* Apple swaps middle and right compared with standard RFB. */
        mask = (u8)(buttons & ~(RFB_BTN_MIDDLE | RFB_BTN_RIGHT));
        if (buttons & RFB_BTN_RIGHT) mask |= 2;
        if (buttons & RFB_BTN_MIDDLE) mask |= 4;
    }
    x = MAX(0, MIN(x, 65535));
    y = MAX(0, MIN(y, 65535));
    InterlockedExchange(&c->last_ptr_x, x);
    InterlockedExchange(&c->last_ptr_y, y);
    old = (u8)InterlockedExchange(&c->last_buttons, mask);
    if (mask & ~old & 7) attn_note_input(c, ATTN_CLICK);
    flow_note_pointer(c, x, y, buttons);
    /* Gate first, then ptr_cs: the same order as the pacer, which flushes with the gate held. */
    AcquireSRWLockShared(&c->flow.gate);
    if (c->flow.active) {
        bool wake = false;
        EnterCriticalSection(&c->ptr_cs);
        if (mask == old && !mask && rfb_now_ms() - c->ptr_sent_ms < ptr_gap(c)) {
            wake = !c->ptr_pending;
            c->ptr_pending = true;
            InterlockedIncrement64(&c->ptr_merged);
        } else {
            ptr_emit(c);
        }
        LeaveCriticalSection(&c->ptr_cs);
        if (wake) SetEvent(c->flow.wake);
    }
    ReleaseSRWLockShared(&c->flow.gate);
}

static bool srv_accepts(const rfb_client *c, u8 type)
{
    return (c->srv_msgs[type / 8] & (0x80u >> (type % 8))) != 0;
}

/* Apple precise scroll (0x17, kind 11): line, 16.16 line and point deltas per axis (x, y, z). */
static void send_precise_scroll(rfb_client *c, int px, int py)
{
    u8 m[58];
    int axes[3] = { px, py, 0 };
    memset(m, 0, sizeof m);
    m[0] = 0x17;
    wr16(m + 2, 54);
    wr16(m + 4, 1);
    wr16(m + 6, 11);
    for (int i = 0; i < 3; i++) {
        wr16(m + 8 + 2 * i, (u16)(int16_t)(axes[i] / 10));            /* lines */
        wr32(m + 14 + 4 * i, (u32)(i32)((int64_t)axes[i] * 65536 / 10)); /* lines, 16.16 */
        wr32(m + 26 + 4 * i, (u32)(i32)axes[i]);                       /* points */
    }
    wr32(m + 50, 2);                                                   /* continuous */
    wr16(m + 54, (u16)c->last_ptr_x);
    wr16(m + 56, (u16)c->last_ptr_y);
    rfb_send_gated(c, m, sizeof m);
}

void rfb_send_scroll(rfb_client *c, int dx, int dy, int points_per_notch)
{
    int px, py;
    if (!c || c->cfg.view_only || (!dx && !dy)) return;
    if (points_per_notch <= 0) points_per_notch = 120;
    ptr_flush_now(c);
    flow_note_scroll(c);
    attn_note_input(c, ATTN_WHEEL);
    EnterCriticalSection(&c->scroll_cs);
    /* Accumulate in points*120 so high-resolution wheels and touchpads keep their fractions.
       On the wire the Mac counts up and left as positive. */
    c->scroll_rem_y += dy * points_per_notch;
    c->scroll_rem_x += -dx * points_per_notch;
    if (c->apple && srv_accepts(c, 0x17)) {
        py = c->scroll_rem_y / WHEEL_DELTA;
        px = c->scroll_rem_x / WHEEL_DELTA;
        c->scroll_rem_y -= py * WHEEL_DELTA;
        c->scroll_rem_x -= px * WHEEL_DELTA;
        LeaveCriticalSection(&c->scroll_cs);
        if (px || py) send_precise_scroll(c, px, py);
        return;
    }
    /* Classic wheel buttons: one press per 40 points. */
    {
        const int step = 40 * WHEEL_DELTA;
        u8 base = (u8)c->last_buttons, m[12];
        while (c->scroll_rem_y >= step || c->scroll_rem_y <= -step || c->scroll_rem_x >= step || c->scroll_rem_x <= -step) {
            u8 b;
            if (c->scroll_rem_y >= step) { b = RFB_BTN_WHEEL_UP; c->scroll_rem_y -= step; }
            else if (c->scroll_rem_y <= -step) { b = RFB_BTN_WHEEL_DOWN; c->scroll_rem_y += step; }
            else if (c->scroll_rem_x >= step) { b = RFB_BTN_WHEEL_LEFT; c->scroll_rem_x -= step; }
            else { b = RFB_BTN_WHEEL_RIGHT; c->scroll_rem_x += step; }
            m[0] = 5; m[1] = (u8)(base | b);
            wr16(m + 2, (u16)c->last_ptr_x); wr16(m + 4, (u16)c->last_ptr_y);
            m[6] = 5; m[7] = base;
            wr16(m + 8, (u16)c->last_ptr_x); wr16(m + 10, (u16)c->last_ptr_y);
            rfb_send_gated(c, m, sizeof m);
        }
    }
    LeaveCriticalSection(&c->scroll_cs);
}

void rfb_send_key(rfb_client *c, u32 keysym, bool down)
{
    u8 m[8];
    if (!c || c->cfg.view_only || !keysym) return;
    /* Modifiers change nothing on screen by themselves: not an input to time. */
    if (down && !(keysym >= 0xffe1 && keysym <= 0xffee)) attn_note_input(c, ATTN_KEY);
    m[0] = 4;
    m[1] = down ? 1 : 0;
    m[2] = m[3] = 0;
    wr32(m + 4, keysym);
    rfb_send_gated(c, m, sizeof m);
}

void rfb_request_refresh(rfb_client *c)
{
    rect_t v;
    if (!c || !rfb_get_view(c, &v)) return;
    AcquireSRWLockShared(&c->flow.gate);
    if (c->flow.active) rfb_send_fbur(c, false, v);
    ReleaseSRWLockShared(&c->flow.gate);
}

void rfb_set_server_scale(rfb_client *c, double factor)
{
    if (!c || !c->apple) return;
    if (c->no_server_scale) factor = 1;          /* see apple_scaling_broken */
    c->cfg.server_scale = factor;
    AcquireSRWLockShared(&c->flow.gate);
    if (c->flow.active && apple_send_scaling(c, factor)) flow_note_scale(c, factor);
    ReleaseSRWLockShared(&c->flow.gate);
}

void rfb_set_quality(rfb_client *c, int quality)
{
    rect_t v;
    if (!c || !c->apple) return;
    c->cfg.quality = quality;
    AcquireSRWLockShared(&c->flow.gate);
    if (c->flow.active && apple_send_encodings(c) && rfb_get_view(c, &v)) rfb_send_fbur(c, false, v);
    ReleaseSRWLockShared(&c->flow.gate);
}

void rfb_set_paused(rfb_client *c, bool paused)
{
    if (!c) return;
    if (InterlockedExchange(&c->flow.paused, paused ? 1 : 0) != (paused ? 1 : 0) && c->flow.wake) SetEvent(c->flow.wake);
}

void rfb_set_flow(rfb_client *c, int max_fps, bool focus_anim)
{
    if (!c) return;
    InterlockedExchange(&c->flow.max_fps, max_fps > 0 ? max_fps : 30);
    InterlockedExchange(&c->flow.focus_enabled, focus_anim);
    if (c->flow.wake) SetEvent(c->flow.wake);
}

void rfb_get_stats(rfb_client *c, rfb_stats *st)
{
    memset(st, 0, sizeof *st);
    if (!c) return;
    st->bytes_in = (u64)c->conn.bytes_in;
    st->bytes_out = (u64)c->conn.bytes_out;
    st->updates = (u64)c->updates;
    st->rects = (u64)c->rects;
    st->last_encoding = (i32)c->last_encoding;
    st->width = c->crop.w;
    st->height = c->crop.h;
    st->encrypted = c->conn.records;
    st->focus = c->flow.focus;
    st->reqmode = c->flow.reqmode;
    st->interval_ms = c->flow.interval_ms;       /* pacer-owned doubles: a torn read only skews one tick */
    st->link_mbit = c->flow.bw * 8.0 / 1000.0;
    {
        double mn, cur;
        st->rtt_min_ms = net_rtt(&c->conn, &mn, &cur) ? mn : 0;
    }
}

/* ---------- handshake ---------- */

static bool read_reason(rfb_client *c, const char *prefix)
{
    u8 lb[4];
    char msg[256];
    u32 len, keep;
    if (!rfb_read(c, lb, 4)) return false;
    len = rd32(lb);
    keep = MIN(len, (u32)sizeof msg - 1);
    if (!rfb_read(c, msg, keep) || !rfb_skip(c, len - keep)) return false;
    msg[keep] = 0;
    return rfb_fail(c, "%s: %s", prefix, msg);
}

static bool handshake(rfb_client *c)
{
    u8 buf[24], ntypes, types[255], chosen = 0;
    char ver[13];
    int major, minor;

    /* ProtocolVersion */
    if (!rfb_read(c, ver, 12)) return false;
    ver[12] = 0;
    if (sscanf(ver, "RFB %3d.%3d\n", &major, &minor) != 2 || major != 3)
        return rfb_fail(c, "Server non RFB o versione non supportata");
    c->server_minor = minor;
    c->greeted = true;
    net_set_timeout(&c->conn, 20000);    /* the rest of the handshake */
    LOG("server version: RFB %03d.%03d", major, minor);
    /*
     * Only Apple's dialect (RFB 3.889): an encrypted session, Apple authentication (type 30)
     * only. Plain VNC (3.3-3.8: no encryption, DES or no authentication) was removed on
     * 2026-11-28: nothing on the screen or the keyboard may ever travel in clear.
     */
    if (minor != 889)
        return rfb_fail(c, "Il server parla RFB 3.%d, non il protocollo Apple (3.889): serve la Condivisione schermo di macOS", minor);
    c->apple = true;
    c->minor = 889;
    snprintf(ver, sizeof ver, "RFB 003.%03d\n", c->minor);
    if (!rfb_write(c, ver, 12)) return false;

    /* Security: type 30 (Apple Diffie-Hellman, user name and password) or nothing. */
    if (!rfb_read(c, &ntypes, 1)) return false;
    if (ntypes == 0) return read_reason(c, "Connessione rifiutata dal server");
    if (!rfb_read(c, types, ntypes)) return false;
    {
        char list[255 * 4 + 1];
        size_t k = 0;
        list[0] = 0;
        for (int i = 0; i < ntypes; i++) k += (size_t)snprintf(list + k, sizeof list - k, "%u ", types[i]);
        LOG("security types offered: %s", list);
    }
    if (!c->cfg.user[0]) return rfb_fail(c, "Serve il nome utente del Mac");
    for (int i = 0; i < ntypes; i++)
        if (types[i] == 30) chosen = 30;
    if (!chosen) return rfb_fail(c, "Il Mac non offre l'autenticazione Apple (tipo 30)");
    if (!rfb_write(c, &chosen, 1)) return false;

    rfb_post_text(c, RFB_EV_STATUS, "Autenticazione...");
    if (!rfb_auth_ard(c)) return false;
    secure_zero(c->cfg.pass, sizeof c->cfg.pass);

    /* SecurityResult: 3.889 sends the word alone, without a reason string. */
    {
        u32 res;
        if (!rfb_read(c, buf, 4)) return false;
        res = rd32(buf);
        LOG("security result: 0x%08x", res);
        if (res != 0) return rfb_fail(c, "Autenticazione fallita: utente o password errati, o utente non abilitato");
        c->authenticated = true;
    }

    /* ClientInit: shared, bit 0x80 asks for the extended ServerInit. */
    buf[0] = 0x81;
    if (!rfb_write(c, buf, 1)) return false;

    /* ServerInit */
    {
        int w, h;
        u32 nlen;
        char name[256];
        u8 *field;
        if (!rfb_read(c, buf, 24)) return false;
        w = rd16(buf);
        h = rd16(buf + 2);
        LOG("server init: %dx%d bpp=%u depth=%u be=%u tc=%u max=%u/%u/%u shift=%u/%u/%u", w, h, buf[4],
            buf[5], buf[6], buf[7], rd16(buf + 8), rd16(buf + 10), rd16(buf + 12), buf[14], buf[15], buf[16]);
        nlen = rd32(buf + 20);
        if (nlen > 65536) return rfb_fail(c, "ServerInit troppo grande");
        field = rfb_scratch(c, nlen + 1);
        if (!field || !rfb_read(c, field, nlen)) return false;
        if (nlen >= 22 && field[0] == 0 && field[1] == 0) {
            u32 flags = rd32(field + 2);
            LOG("extended server init: flags=0x%08x%s", flags, (flags & 1) ? " (solo osservazione)" : "");
            log_hex("client message bitmap", field + 6, 16);
            memcpy(c->srv_msgs, field + 6, 16);
            /*
             * 2026-12-11: Monterey's Mac-side scaling is broken (see apple_scaling_broken), and it
             * shows from the start: flags 0x02, against 0x52 on macOS 26. Without bits 0x50 the Mac
             * is asked for 1.0 from the prelude on, so not even the first seconds flash black.
             * Provisional: macOS 13-15 still to be checked.
             */
            if (c->apple && !(flags & 0x50) && !InterlockedExchange(&c->no_server_scale, 1))
                LOG("apple: an older Screen Sharing (flags 0x%x): no Mac-side scaling, the PC scales the picture", flags);
            snprintf(name, sizeof name, "%.*s", (int)MIN(nlen - 22, (u32)sizeof name - 1), (const char *)field + 22);
        } else {
            snprintf(name, sizeof name, "%.*s", (int)MIN(nlen, (u32)sizeof name - 1), (const char *)field);
        }
        LOG("desktop name: %s", name);
        if (w <= 0 || h <= 0) return rfb_fail(c, "Lo schermo del Mac non è pronto (dimensione 0)");
        if (!rfb_resize_fb(c, w, h)) return false;
        post_size(c, RFB_EV_READY, w, h, name);
    }

    rfb_post_text(c, RFB_EV_STATUS, "Attivazione cifratura...");
    if (!apple_start_encryption(c)) return false;

    /* SetPixelFormat: 32bpp, depth 24, little-endian, true colour, BGRX */
    {
        u8 m[20] = { 0, 0, 0, 0, 32, 24, 0, 1, 0, 255, 0, 255, 0, 255, 16, 8, 0, 0, 0, 0 };
        if (!rfb_write(c, m, sizeof m)) return false;
    }
    return apple_send_encodings_and_init(c);
}

/* ---------- message loop ---------- */

/* The last rect of this update is done: how many bytes it took, header included. */
static void seen_close(rfb_client *c, u64 bytes0)
{
    if (c->nseen) {
        u32 k = (c->nseen - 1) % 16;
        c->seen[k].len = (u32)(c->conn.consumed - bytes0 - c->seen[k].at);
    }
}

/*
 * The stream went out of step: the last 16 rect headers across updates, then the next 48 bytes of
 * the stream (the session ends anyway). 2026-12-11, Monterey: three times the same bad header, always
 * the first of its update, right after a layout and a Raw rect in the update before.
 */
static void log_seen(rfb_client *c, u32 nrects, u32 i)
{
    u8 next[48];
    if (!log_enabled()) return;
    LOG("update %u of %u rects went out of step at rect %u; last headers (update, rects, offset, bytes):",
        c->nupd, nrects, i + 1);
    for (u32 k = c->nseen > 16 ? c->nseen - 16 : 0; k < c->nseen; k++) {
        char label[64];
        snprintf(label, sizeof label, "  upd %u/%u at +%u, %u bytes", c->seen[k % 16].upd, c->seen[k % 16].nrects,
                 c->seen[k % 16].at, c->seen[k % 16].len);
        log_hex(label, c->seen[k % 16].hdr, 12);
    }
    if (rfb_read(c, next, sizeof next)) log_hex("  the next 48 bytes", next, sizeof next);
}

/*
 * 2026-12-11: on Monterey the picture flashes black for a moment, several times a session. Logs
 * every rect of a quarter of the picture or more that decoded (almost) all black, to tell whether
 * the black comes from the Mac and after what. 16x16 samples; protocol thread (the fb's only writer).
 */
static void dark_check(rfb_client *c, int x, int y, int w, int h, i32 enc, u32 i, u32 nrects)
{
    int dark = 0;
    if (!log_enabled() || (double)w * h < 0.25 * c->fb_w * c->fb_h || c->dark_rects >= 30) return;
    for (int j = 0; j < 16; j++)
        for (int k = 0; k < 16; k++) {
            u32 p = c->fb[(size_t)(y + (h - 1) * j / 15) * c->fb_w + (x + (w - 1) * k / 15)];
            if ((p & 0xFF) < 12 && ((p >> 8) & 0xFF) < 12 && ((p >> 16) & 0xFF) < 12) dark++;
        }
    if (dark < 243) return;                         /* 95% of 256 */
    c->dark_rects++;
    LOG("dark rect: %dx%d at %d,%d, enc %d, %d/256 samples black (update %u, rect %u of %u)", w, h, x, y,
        (int)enc, dark, c->nupd, i + 1, nrects);
}

static bool handle_update(rfb_client *c)
{
    u8 hdr[12];
    u32 nrects;
    bool layout_changed = false;
    double t_start = rfb_now_ms(), cost;
    u64 bytes0 = c->conn.consumed;
    c->cpu_ms = 0;
    if (!rfb_read(c, hdr, 3)) return false;
    nrects = rd16(hdr + 1);

    /* The next request is paced by the flow controller (rfb_flow.c) once this update is in. */

    c->nupd++;
    for (u32 i = 0; i < nrects; i++) {
        int x, y, w, h;
        i32 enc;
        bool ok;
        u64 before = c->conn.consumed;
        if (i) seen_close(c, bytes0);
        if (!rfb_read(c, hdr, 12)) return false;
        {
            u32 k = c->nseen++ % 16;
            c->seen[k].upd = c->nupd;
            c->seen[k].nrects = nrects;
            c->seen[k].at = (u32)(before - bytes0);
            c->seen[k].len = 0;
            memcpy(c->seen[k].hdr, hdr, 12);
        }
        x = rd16(hdr); y = rd16(hdr + 2); w = rd16(hdr + 4); h = rd16(hdr + 6);
        enc = (i32)rd32(hdr + 8);

        if (enc == RFB_ENC_LASTRECT) break;
        if (enc == RFB_ENC_CURSOR) { if (!rfb_dec_cursor(c, x, y, w, h)) return false; continue; }
        if (enc == RFB_ENC_DESKTOPSIZE) {
            LOG("desktop resized to %dx%d", w, h);
            commit_frame(c);
            if (!rfb_resize_fb(c, w, h)) return false;
            if (!rfb_send_update_request(c, false)) return io_fail(c);
            continue;
        }
        {
            int r = apple_handle_rect(c, x, y, w, h, enc, &layout_changed);
            if (r < 0) return false;
            if (r > 0) continue;
        }
        if ((u32)x + (u32)w > (u32)c->fb_w || (u32)y + (u32)h > (u32)c->fb_h) {
            /*
             * 2026-12-08, M4 at scale 0.250 (1280x720): a 1011 rect at 1272,24 with width 0xFFF9 (-7),
             * the codec's last tile column. The body is length-prefixed: skip it and keep going.
             */
            if (enc == RFB_ENC_APPLE_ADAPTIVE) {
                u8 lb[4];
                u32 len;
                if (!rfb_read(c, lb, 4)) return false;
                len = rd32(lb);
                if (len <= RFB_MAX_CHUNK) {
                    if (!rfb_skip(c, len)) return false;
                    if (c->bad_rects++ < 5)
                        LOG("apple: 1011 rect outside the %dx%d picture skipped (%d,%d %dx%d, %u bytes)",
                            c->fb_w, c->fb_h, x, y, w, h, len);
                    continue;
                }
            }
            log_seen(c, nrects, i);
            return rfb_fail(c, "Rettangolo fuori schermo (%d,%d %dx%d, enc %d)", x, y, w, h, (int)enc);
        }
        /*
         * Only the encodings remmacc asks for (rfb_apple.c): the adaptive codec, thousands of
         * colours, ZRLE / zlib / raw for full quality. Anything else ends the session.
         * Empty rects still go through the decoder: zlib streams must stay in sync.
         */
        switch (enc) {
        case RFB_ENC_RAW:
            /*
             * Monterey, 2026-12-11: after a layout or a cursor it sends an all-zero header (Raw, 0x0 at
             * 0,0) followed by a u32 length and that many bytes (9, the same 9 each time), then a normal
             * update. Read as a bodyless Raw rect, the next bytes went out of step (3 times out of 3;
             * macOS 15 and 26 never send Raw). On Apple's dialect a 0x0 Raw rect is skipped by its length.
             */
            if (c->apple && w == 0 && h == 0) {
                u8 lb[4], body[32];
                u32 len;
                if (!rfb_read(c, lb, 4)) return false;
                len = rd32(lb);
                if (len > 65536) {
                    log_seen(c, nrects, i);
                    return rfb_fail(c, "Rettangolo Apple vuoto con %u byte di dati", len);
                }
                if (!rfb_read(c, body, MIN(len, (u32)sizeof body)) || !rfb_skip(c, len - MIN(len, (u32)sizeof body)))
                    return false;
                if (c->empty_raw >= 1 && c->cfg.server_scale < 1) apple_scaling_broken(c, "empty Raw rects");
                if (c->empty_raw++ < 50) {
                    char label[64];
                    snprintf(label, sizeof label, "apple: empty Raw rect with %u bytes (update %u)", len, c->nupd);
                    log_hex(label, body, MIN(len, (u32)sizeof body));
                }
                continue;
            }
            LOG("raw rect %dx%d at %d,%d (update %u, rect %u of %u)", w, h, x, y, c->nupd, i + 1, nrects);
            ok = rfb_dec_raw(c, x, y, w, h);
            break;
        case RFB_ENC_ZLIB:            ok = rfb_dec_zlib(c, x, y, w, h); break;
        case RFB_ENC_ZRLE:            ok = rfb_dec_zrle(c, x, y, w, h); break;
        case RFB_ENC_APPLE_ADAPTIVE:  ok = rfb_dec_apple_adaptive(c, x, y, w, h); break;
        case RFB_ENC_APPLE_THOUSANDS: ok = rfb_dec_apple_rgb555(c, x, y, w, h); break;
        default:
            log_seen(c, nrects, i);
            return rfb_fail(c, "Encoding sconosciuto %d (0x%x)", (int)enc, (unsigned)enc);
        }
        if (!ok) return false;
        attn_scan(c, x, y, w, h);
        if (c->last_encoding != enc) LOG("encoding in use: %s (%d)", rfb_encoding_name(enc), (int)enc);
        InterlockedExchange(&c->last_encoding, enc);
        InterlockedIncrement64(&c->rects);
        rfb_mark_dirty(c, x, y, w, h);
        if (w > 0 && h > 0) dark_check(c, x, y, w, h, enc, i, nrects);
        c->sum_px += (u64)w * (u64)h;
        if (w && h) mark_established(c);
    }
    if (nrects) seen_close(c, bytes0);
    if (layout_changed) { mark_established(c); flow_on_layout(c); }
    InterlockedIncrement64(&c->updates);
    commit_frame(c);
    attn_end_update(c, bytes0, c->conn.consumed);
    cost = rfb_now_ms() - t_start;
    c->sum_cpu_ms += c->cpu_ms;
    c->sum_net_ms += MAX(0.0, cost - c->cpu_ms);
    flow_on_update(c, c->conn.consumed - bytes0, MAX(0.0, cost - c->cpu_ms), c->cpu_ms);
    if (log_enabled()) {
        /* Every 5 s, not per update: up to 50 lines a second slowed the tests down (2026-11-28). */
        double now = rfb_now_ms();
        if (c->sum_t0 == 0) c->sum_t0 = now;
        if (now - c->sum_t0 >= 5000) {
            double secs = (now - c->sum_t0) / 1000.0;
            LOG("summary %.1fs: %.1f updates/s, %.0f KB/s (%.2f Mbit/s), %.1f Mpx/s, decode %.0f ms/s (%.0f%% of one core), "
                "1011 base %.0f KB, refine %.0f KB; out %.1f KB/s, %.0f msg/s, pointer %.0f/s sent + %.0f/s held back",
                secs, (double)(c->updates - c->sum_updates0) / secs,
                (double)(c->conn.consumed - c->sum_bytes0) / 1024.0 / secs,
                (double)(c->conn.consumed - c->sum_bytes0) * 8.0 / 1e6 / secs,
                (double)c->sum_px / 1e6 / secs, c->sum_cpu_ms / secs, c->sum_cpu_ms / secs / 10.0,
                (double)(c->kind_bytes[0] - c->sum_kind0[0]) / 1024.0, (double)(c->kind_bytes[1] - c->sum_kind0[1]) / 1024.0,
                (double)((u64)c->conn.bytes_out - c->sum_out0) / 1024.0 / secs, (double)((u64)c->conn.writes - c->sum_writes0) / secs,
                (double)((u64)c->ptr_sent - c->sum_ptr0) / secs, (double)((u64)c->ptr_merged - c->sum_merged0) / secs);
            memcpy(c->sum_kind0, c->kind_bytes, sizeof c->sum_kind0);
            c->sum_out0 = (u64)c->conn.bytes_out;
            c->sum_writes0 = (u64)c->conn.writes;
            c->sum_ptr0 = (u64)c->ptr_sent;
            c->sum_merged0 = (u64)c->ptr_merged;
            c->sum_t0 = now;
            c->sum_updates0 = (u64)c->updates;
            c->sum_bytes0 = c->conn.consumed;
            c->sum_px = 0;
            c->sum_cpu_ms = c->sum_net_ms = 0;
        }
    }
    return true;
}

static bool message_loop(rfb_client *c)
{
    u8 t, b[8];
    while (!c->stop) {
        if (!rfb_read(c, &t, 1)) return false;
        switch (t) {
        case 0:
            if (!handle_update(c)) return false;
            break;
        case 1: /* SetColourMapEntries: ignored, we use true colour */
            if (!rfb_read(c, b, 5) || !rfb_skip(c, (size_t)rd16(b + 3) * 6)) return false;
            break;
        case 2:
            rfb_post_text(c, RFB_EV_BELL, NULL);
            break;
        case 3: { /* ServerCutText: clipboard arrives in a later phase, skip safely */
            u32 len;
            if (!rfb_read(c, b, 7)) return false;
            len = rd32(b + 3);
            if (len & 0x80000000u) len = (u32)(-(i32)len); /* extended clipboard */
            if (len > RFB_MAX_CHUNK) return rfb_fail(c, "Testo appunti troppo grande");
            if (!rfb_skip(c, len)) return false;
            break;
        }
        default: {
            bool handled = false;
            if (c->apple && !apple_handle_message(c, t, &handled)) return false;
            if (!handled) return rfb_fail(c, "Messaggio del server sconosciuto (tipo %u / 0x%02x)", t, t);
            break;
        }
        }
    }
    return false;
}

/* Clears per-connection protocol state before a retry; restores the protected password. */
static void reset_attempt(rfb_client *c)
{
    c->err[0] = 0;
    c->conn.rec_err[0] = 0;
    c->authenticated = c->established = c->io_error = c->greeted = c->clip_abort = false;
    c->cursor_hidden_ms = 0;
    InterlockedExchange(&c->stalled, 0);
    c->apple = false;
    c->have_wrap_key = false;
    secure_zero(c->wrap_key, sizeof c->wrap_key);
    memset(c->srv_msgs, 0, sizeof c->srv_msgs);
    c->ndisplays = 0;
    c->current_display = 0;
    c->layout_sig_len = 0;
    c->layout_same = c->layout_idle_same = 0;
    c->layout_ms = c->scale_sent_ms = 0;
    c->dark_rects = 0;
    c->requested_display = 0;
    c->scroll_rem_x = c->scroll_rem_y = 0;
    c->ptr_pending = false;
    c->ptr_sent_ms = 0;
    inflater_reset(&c->zrle);
    inflater_reset(&c->zlib);
    inflater_reset(&c->rgb555);
    mvs_destroy(c->mvs);
    c->mvs = NULL;
    if (c->pass_saved) {
        u8 tmp[sizeof c->pass_prot];
        memcpy(tmp, c->pass_prot, sizeof tmp);
        if (CryptUnprotectMemory(tmp, sizeof tmp, CRYPTPROTECTMEMORY_SAME_PROCESS))
            memcpy(c->cfg.pass, tmp, sizeof c->cfg.pass);
        secure_zero(tmp, sizeof tmp);
    }
}

static const char k_no_greeting_err[] =
    "Il Mac accetta la connessione ma Condivisione schermo non risponde. Se dura, sul Mac disattiva e "
    "riattiva Condivisione schermo (Impostazioni di Sistema > Generali > Condivisione).";

static DWORD WINAPI rfb_thread(void *arg)
{
    rfb_client *c = arg;
    rfb_event *ev;
    char msg[300];
    bool switching = false;    /* reconnecting after a stall that followed a session change */
    double lost_ms = 0;        /* when the last working session ended */
    int greet_tries = 0;       /* first connection: fresh tries after a missing greeting */
    int conn_tries = 0;
    int greet_waits = 0;       /* reconnecting: connections in a row the Mac did not greet */
    bool unlocking = false;    /* the session was lost during an unlock */        /* first connection: retries after a failed TCP connect */

    for (int attempt = 0, fails = 0;; attempt++) {
        double t_attempt;
        bool connect_failed = false, no_greeting;
        int delay_ms;
        snprintf(msg, sizeof msg, "Connessione a %s:%u...", c->cfg.host, c->cfg.port);
        if (!c->ever_established) rfb_post_text(c, RFB_EV_STATUS, msg);
        LOG("connecting to %s:%u%s", c->cfg.host, c->cfg.port, attempt ? " (retry)" : "");
        t_attempt = rfb_now_ms();
        if (!net_connect(&c->conn, c->cfg.host, c->cfg.port, 8000, c->err, sizeof c->err)) {
            connect_failed = true;
            LOG("connect failed after %.0f ms: %s", rfb_now_ms() - t_attempt, c->stop ? "cancelled" : c->err);
            if (c->stop) c->err[0] = 0;
        } else {
            /*
             * Handshake must not hang forever, but be patient with a busy Mac: it accepts TCP at once
             * and may greet only seconds later. Fresh connections every 6 s (18:59 test, ~50 of them)
             * coincided with the M4's Screen Sharing not greeting anyone for over 5 minutes, so one
             * connection waits up to 20 s, and the next one comes only after a pause.
             */
            net_set_timeout(&c->conn, RFB_GREETING_WAIT_MS);
            if (!c->ever_established) rfb_post_text(c, RFB_EV_STATUS, "Negoziazione protocollo...");
            if (handshake(c)) {
                net_set_timeout(&c->conn, 0);
                rfb_post_text(c, c->ever_established ? RFB_EV_RECONNECTED : RFB_EV_STATUS,
                              "Connesso (protocollo Apple, cifrato)");
                flow_set_active(c, true);
                message_loop(c);
            }
            flow_set_active(c, false);   /* before the socket goes away */
            attn_session_end(c);
            /* A paste waiting for the Mac's pasteboard gives up now instead of at its timeout. */
            EnterCriticalSection(&c->clip_cs);
            free(c->clip_data);
            c->clip_data = NULL;
            c->clip_len = 0;
            c->clip_too_big = c->clip_abort;    /* keep "too big" for the paste that caused it */
            c->clip_seq++;
            LeaveCriticalSection(&c->clip_cs);
            SetEvent(c->clip_event);
        }
        if (c->established) c->ever_established = true;
        if (c->stop || c->server_closed || !c->pass_saved) break;

        if (c->ever_established) {
            /*
             * The session had been up: reconnect on a closed socket, a stalled Mac (liveness probe)
             * or a failed connect, never on authentication or protocol errors.
             */
            if (!(c->io_error || c->stalled || connect_failed || c->clip_abort)) break;
            /* Stuck right after an unlock / login: the Mac then needs 10-45 s before it answers again. */
            if (c->established) {
                switching = c->stalled == 2;
                lost_ms = rfb_now_ms();
                /* Lost while the password was being typed: the unlock is under way, let it finish. */
                unlocking = c->cursor_hidden_ms > 0 && rfb_now_ms() - c->cursor_hidden_ms < 20000;
                greet_waits = 0;
            }
            /* Connected but not greeted: the Mac is still busy. Waiting for it is not a failure. */
            no_greeting = !connect_failed && !c->greeted && !c->established;
            if (c->established) fails = 0;
            else if (!no_greeting) fails++;
            if (fails >= RFB_RECONNECT_TRIES || rfb_now_ms() - lost_ms > RFB_RECONNECT_BUDGET_MS) {
                if (no_greeting) snprintf(c->err, sizeof c->err, "%s", k_no_greeting_err);
                break;
            }
            if (no_greeting) greet_waits++;
            delay_ms = c->established ? (unlocking ? 5000 : 500)
                     : no_greeting ? MIN(3000 * greet_waits, 10000) : MIN(1000 << fails, 8000);
            LOG("session lost (%s) after %.0f ms: reconnecting in %d ms (%d/%d, %.0f s since the session ended)",
                c->clip_abort ? "oversized pasteboard cut off" : c->stalled ? "the Mac stopped answering" : connect_failed ? "connect failed"
                : no_greeting ? "no greeting yet" : "socket closed",
                rfb_now_ms() - t_attempt, delay_ms, fails + 1, RFB_RECONNECT_TRIES, (rfb_now_ms() - lost_ms) / 1000.0);
            /* The reason only: the UI's reconnect card shows the elapsed time itself. */
            snprintf(msg, sizeof msg, "%s",
                     switching ? "Il Mac sta cambiando sessione (sblocco o login): mi ricollego appena risponde."
                     : c->clip_abort ? "Appunti del Mac troppo grandi: trasferimento interrotto, mi ricollego."
                     : c->stalled ? "Il Mac ha smesso di rispondere: mi ricollego."
                     : no_greeting ? "Il Mac non risponde ancora: nuovo tentativo."
                     : "La connessione al Mac si è interrotta: mi ricollego.");
        } else if (!connect_failed && !c->greeted && c->io_error && greet_tries < RFB_GREETING_TRIES) {
            /* First connection, TCP accepted but no "RFB 003.889": the Mac is busy, try a fresh one. */
            greet_tries++;
            LOG("no greeting %.0f ms after connecting: retrying (%d/%d)", rfb_now_ms() - t_attempt,
                greet_tries, RFB_GREETING_TRIES);
            snprintf(msg, sizeof msg, "Il Mac non risponde ancora, nuovo tentativo (%d/%d)...", greet_tries,
                     RFB_GREETING_TRIES);
            delay_ms = 3000;
        } else if (connect_failed && conn_tries < RFB_CONNECT_TRIES) {
            /*
             * First connection, TCP itself failed: a sleeping Mac needs a few seconds to wake for the
             * network (17:48 test: one 8 s timeout, then the user's retry worked).
             */
            conn_tries++;
            LOG("connect failed: retrying (%d/%d)", conn_tries, RFB_CONNECT_TRIES);
            snprintf(msg, sizeof msg, "Il Mac non risponde (forse è in stop), nuovo tentativo (%d/%d)...", conn_tries,
                     RFB_CONNECT_TRIES);
            delay_ms = 1000;
        } else {
            /*
             * First connection: the Mac often closes it right after authentication, before sending
             * anything (typically its displays waking from sleep). Retry only that case.
             */
            if (!connect_failed && !c->greeted && c->io_error) {     /* greeting tries used up */
                snprintf(c->err, sizeof c->err, "%s", k_no_greeting_err);
                break;
            }
            if (!c->authenticated || !c->io_error || attempt - greet_tries - conn_tries >= 2) break;
            LOG("early close %.0f ms after connecting (authenticated, nothing received): retrying",
                rfb_now_ms() - t_attempt);
            snprintf(msg, sizeof msg, "Il Mac si sta riattivando, nuovo tentativo (%d/2)...", attempt - greet_tries - conn_tries + 1);
            delay_ms = 2000;   /* let the displays wake */
        }
        rfb_post_text(c, c->ever_established ? RFB_EV_RECONNECTING : RFB_EV_STATUS, msg);
        net_close(&c->conn);
        for (int i = 0; i < delay_ms / 100 && !c->stop; i++) Sleep(100);
        if (c->stop) break;
        reset_attempt(c);
    }
    secure_zero(c->cfg.pass, sizeof c->cfg.pass);
    secure_zero(c->pass_prot, sizeof c->pass_prot);
    c->pass_saved = false;
    secure_zero(c->wrap_key, sizeof c->wrap_key);
    net_close(&c->conn);

    ev = calloc(1, sizeof *ev);
    if (ev) {
        ev->type = RFB_EV_CLOSED;
        snprintf(ev->text, sizeof ev->text, "%s", c->stop ? "" : c->err);
        rfb_post(c, ev);
    }
    return 0;
}

/* ---------- lifecycle ---------- */

rfb_client *rfb_create(const rfb_config *cfg, HWND notify_hwnd, UINT notify_msg, u32 session)
{
    rfb_client *c = calloc(1, sizeof *c);
    if (!c) return NULL;
    c->cfg = *cfg;
    c->want_display = (LONG)cfg->display_id;
    if (!(c->cfg.server_scale > 0 && c->cfg.server_scale <= 1)) c->cfg.server_scale = 1;
    c->notify_hwnd = notify_hwnd;
    c->notify_msg = notify_msg;
    c->session = session;
    c->last_encoding = 0x7fffffff;
    c->ptr_scale_milli = 1000;
    /* Keep an encrypted copy of the password (DPAPI, this process only) for an early retry. */
    memcpy(c->pass_prot, c->cfg.pass, sizeof c->pass_prot);
    c->pass_saved = c->cfg.pass[0] &&
                    CryptProtectMemory(c->pass_prot, sizeof c->pass_prot, CRYPTPROTECTMEMORY_SAME_PROCESS);
    if (!c->pass_saved) secure_zero(c->pass_prot, sizeof c->pass_prot);
    InitializeSRWLock(&c->fb_lock);
    InitializeCriticalSection(&c->clip_cs);
    c->clip_event = CreateEventW(NULL, FALSE, FALSE, NULL);
    InitializeCriticalSection(&c->dirty_cs);
    InitializeCriticalSection(&c->scroll_cs);
    InitializeCriticalSection(&c->ptr_cs);
    net_init(&c->conn, &c->stop);
    inflater_init(&c->zrle);
    inflater_init(&c->zlib);
    inflater_init(&c->rgb555);
    flow_init(c);
    attn_init(c);
    return c;
}

bool rfb_start(rfb_client *c)
{
    if (!flow_start(c)) return false;
    c->thread = CreateThread(NULL, 0, rfb_thread, c, 0, NULL);
    return c->thread != NULL;
}

void rfb_stop(rfb_client *c)
{
    if (!c) return;
    if (!c->thread) { flow_stop(c); return; }
    InterlockedExchange(&c->stop, 1);
    net_abort(&c->conn);
    WaitForSingleObject(c->thread, INFINITE);
    CloseHandle(c->thread);
    c->thread = NULL;
    flow_stop(c);
}

void rfb_destroy(rfb_client *c)
{
    if (!c) return;
    rfb_stop(c);
    secure_zero(&c->cfg, sizeof c->cfg);
    secure_zero(c->wrap_key, sizeof c->wrap_key);
    secure_zero(c->pass_prot, sizeof c->pass_prot);
    inflater_free(&c->zrle);
    inflater_free(&c->zlib);
    inflater_free(&c->rgb555);
    mvs_destroy(c->mvs);
    free(c->scratch);
    free(c->fb);
    DeleteCriticalSection(&c->dirty_cs);
    free(c->clip_data);
    if (c->clip_event) CloseHandle(c->clip_event);
    DeleteCriticalSection(&c->clip_cs);
    DeleteCriticalSection(&c->scroll_cs);
    DeleteCriticalSection(&c->ptr_cs);
    flow_free(c);
    attn_free(c);
    net_free(&c->conn);
    free(c);
}

u32 rfb_session(const rfb_client *c) { return c ? c->session : 0; }
