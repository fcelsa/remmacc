/* The remmacc server's video session on the client: see srv_session.h and docs/SERVER_STEP1.md. */
#define COBJMACROS
#include "srv_session.h"
#include "srv_link.h"
#include "vdec.h"
#include "rfb.h"
#include "audio.h"
#include <objbase.h>
#include <stdio.h>

#define KEY_REQ_MS 1000.0          /* at most one keyframe request per second */
#define STOP_WAIT_MS 500           /* srvs_stop waits this long; a thread still connecting frees itself */
#define PTR_GAP_MS 16.0            /* pointer moves without a button change: at most one per 16 ms */
#define LAT_N 256
/*
 * Image quality (2026-12-02, docs/PERF_5K.md): the bitrate ceiling sent with StartVideo, in kbit/s
 * per megapixel of the picture, HEVC (the server adds 30% when it has to use H.264). The server
 * sizes every frame from it (target / 30 fps) and lowers it only when the link queues. A 1440p
 * picture: 2.2 / 3.7 / 6.3 Mbit/s.
 */
static const double k_kbps_per_mpx[SRVS_QUALITIES] = { 600.0, 1000.0, 1700.0 };
#define SRV_FPS 60                 /* capture at most this often; the server paces by its budget */
#define CEILING_MIN 800
#define CEILING_MAX 20000
#define CLIP_PACE_MS 25               /* between clipboard chunks: about 640 KB/s at most */
/* UDP (docs/UDP_TRANSPORT.md) */
#define UDP_SLOTS 8                   /* frames being reassembled at once */
#define HELLO_EVERY_MS 200.0
#define HELLO_GIVE_UP_MS 3000.0       /* no answer: UDP does not pass, the video stays on TCP */
#define FEEDBACK_EVERY_MS 200.0       /* acknowledgement repeated: the server sees the path alive */
#define UDP_SILENT_MS 2500.0          /* nothing from the server for this long: back to TCP */
#define TAIL_WAIT_MS 30.0             /* a frame's fragments stopped this long ago: its tail is lost */
#define NACK_MIN_MS 40.0              /* the same frame is asked for again after max(this, 1.2 round trips) */
#define NACK_MAX_MS 250.0
#define BLOCKED_MIN_MS 400.0          /* a frame incomplete for max(this, 3 round trips): a keyframe is asked for */
#define KEY_WAIT_MS 3000.0            /* and asked for again only after this */

struct srv_session {
    char host[256];
    ID3D11Device *dev;
    HWND hwnd;
    UINT msg;
    uint32_t id;
    int quality, codec;            /* SRVS_QUALITY_*, RMCP_CODEC_* */
    HANDLE thread;
    volatile LONG stop, posted;
    volatile LONG refs;            /* the UI and the thread: the last one frees */
    SRWLOCK lock;                  /* guards conn, dec and the requested video below */
    srv_conn *conn;
    vdec *dec;
    uint32_t display;
    int w, h;
    char err[200];
    uint8_t msgbuf[NOISE_MAX_MSG];
    uint8_t *frame;                /* the frame being reassembled */
    size_t frame_cap;
    /* input (step 1c), UI thread except input_state */
    volatile LONG input_state;     /* -1 unknown, else enum rmcp_input */
    double ptr_sent_ms;
    bool ptr_pending;
    rmcp_pointer ptr, ptr_last;
    int wheel_rem_x, wheel_rem_y;
    rfb_cursor *cursor;            /* latest from the server, not yet taken (under lock) */
    /* latency, input -> first new frame (log): the input time in us, 0 = none waiting */
    volatile LONG64 lat_in_us;
    float lat[LAT_N], lat_all[LAT_N];
    int lat_n, lat_all_n;
    double frame_t0;               /* first chunk of the frame being reassembled */
    volatile double rtt_ms;        /* last ping round trip, for the UI's quality dot */
    /* 1d */
    volatile bool suspended;       /* no video asked for (the Mac is locked): StopVideo sent */
    volatile bool hold;            /* the decoder's picture is from before the suspend: not shown until a new one */
    bool retry;                    /* after SRVS_EV_CLOSED: a new attempt may work (network, busy, capture) */
    rmcp_info info;                /* the server's latest ServerInfo (under lock) */
    int hevc_bad;                  /* HEVC keyframes in a row that did not decode */
    /* step 3 */
    volatile LONG level;           /* the server's ServerInfo.version, once connected */
    volatile LONG want_clip;       /* CLIP_ENABLE wanted */
    volatile LONG want_audio;      /* enum rmcp_audio wanted */
    volatile LONG audio_state;     /* -1 unknown, else enum rmcp_audio_state */
    aout *audio;                   /* session thread only */
    SRWLOCK clip_lock;             /* the clipboard fields below */
    CONDITION_VARIABLE clip_cv;
    uint32_t cin_seq;              /* the Mac's latest clipboard */
    uint8_t cin_kinds;
    uint8_t *cin;
    uint32_t cin_total, cin_filled;
    bool cin_done, cin_closed;
    uint8_t *cout_next;            /* the Windows clipboard waiting to be sent */
    size_t cout_len;
    uint8_t cout_kinds;
    bool csending;                 /* the send thread runs */
    uint32_t cout_seq;
    /* decoding, from the session thread (TCP) and the UDP thread: under dec_cs */
    CRITICAL_SECTION dec_cs;
    bool have_last;
    uint32_t last_done;            /* the last frame decoded (or passed over while suspended) */
    double last_key_req;
    long st_frames, st_bytes, st_keys, st_refines, st_udp_frames, st_nacks, st_lost, st_keyreqs;
    double dec_ms;
    /* UDP */
    volatile LONG transport;       /* SRVS_TRANSPORT_* */
    volatile LONG udp_on;          /* the server sends the video over UDP (UDP_STATE) */
    volatile LONG udp_stop;        /* the UDP thread ends */
    HANDLE udp_thread;             /* session thread only (read by the UI: set once) */
    srv_udp *udp;
};

static void session_unref(srv_session *s)
{
    if (InterlockedDecrement(&s->refs) != 0) return;
    if (s->thread) CloseHandle(s->thread);
    if (s->cursor) { free(s->cursor->bgra); free(s->cursor); }
    if (s->cin) { SecureZeroMemory(s->cin, s->cin_total); free(s->cin); }
    if (s->cout_next) { SecureZeroMemory(s->cout_next, s->cout_len); free(s->cout_next); }
    srvlink_close(s->conn);
    ID3D11Device_Release(s->dev);
    DeleteCriticalSection(&s->dec_cs);
    free(s->frame);
    free(s);
}

static double now_ms(void)
{
    static LARGE_INTEGER f;
    LARGE_INTEGER t;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t);
    return (double)t.QuadPart * 1000.0 / (double)f.QuadPart;
}

static void post(srv_session *s, int ev);

static int cmp_float(const void *a, const void *b)
{
    float x = *(const float *)a, y = *(const float *)b;
    return (x > y) - (x < y);
}

/* "p50 / p90 / max" of n samples (sorted in place). */
static void lat_text(float *v, int n, char *out, size_t cap)
{
    if (n <= 0) { snprintf(out, cap, "none"); return; }
    qsort(v, (size_t)n, sizeof *v, cmp_float);
    snprintf(out, cap, "p50 %.0f / p90 %.0f / max %.0f ms (%d)", v[n / 2], v[n * 9 / 10], v[n - 1], n);
}

static void cursor_received(srv_session *s, const uint8_t *m, size_t n)
{
    int w, h, hx, hy;
    const uint8_t *px;
    rfb_cursor *c;
    if (!rmcp_get_cursor(m, n, &w, &h, &hx, &hy, &px)) return;
    c = calloc(1, sizeof *c);
    if (!c) return;
    c->w = w;
    c->h = h;
    c->hot_x = hx;
    c->hot_y = hy;
    if (w > 0) {
        c->bgra = malloc((size_t)w * h * 4);
        if (!c->bgra) { free(c); return; }
        memcpy(c->bgra, px, (size_t)w * h * 4);
    }
    AcquireSRWLockExclusive(&s->lock);
    if (s->cursor) { free(s->cursor->bgra); free(s->cursor); }
    s->cursor = c;
    ReleaseSRWLockExclusive(&s->lock);
    post(s, SRVS_EV_CURSOR);
}

static void post(srv_session *s, int ev)
{
    PostMessageW(s->hwnd, s->msg, (WPARAM)ev, (LPARAM)s->id);
}

int srvs_ceiling_kbps(int w, int h, int quality)
{
    double k = k_kbps_per_mpx[MAX(0, MIN(SRVS_QUALITIES - 1, quality))] * (double)MAX(0, w) * MAX(0, h) / 1e6;
    return (int)MAX(CEILING_MIN, MIN(CEILING_MAX, k));
}

static bool send_start(srv_session *s, srv_conn *c)
{
    static const char *const qn[SRVS_QUALITIES] = { "fast", "balanced", "best" };
    uint8_t m[32];
    rmcp_start st;
    size_t n;
    int q;
    AcquireSRWLockShared(&s->lock);
    st.display = s->display;
    st.w = (uint16_t)(s->w & ~1);
    st.h = (uint16_t)(s->h & ~1);
    q = s->quality;
    ReleaseSRWLockShared(&s->lock);
    st.fps = SRV_FPS;
    st.codec = (uint8_t)s->codec;
    st.max_kbps = (uint32_t)srvs_ceiling_kbps(st.w, st.h, q);
    n = rmcp_put_start(m, sizeof m, &st);
    LOG("srv: StartVideo display %u, %ux%u, %s, quality %s: up to %u kbit/s", st.display, st.w, st.h,
        st.codec == RMCP_CODEC_HEVC ? "HEVC" : "H.264", qn[q], st.max_kbps);
    return n && srvlink_send(c, m, n);
}

static const char *bye_text(uint8_t r)
{
    switch (r) {
    case RMCP_BYE_BUSY: return "il server ha già una sessione attiva";
    case RMCP_BYE_PERMISSION: return "il server non ha il permesso Registrazione schermo (Impostazioni di Sistema > Privacy e sicurezza)";
    case RMCP_BYE_CAPTURE: return "il server non riesce a catturare lo schermo (Mac bloccato o schermi spenti?)";
    case RMCP_BYE_VERSION: return "versione del protocollo diversa";
    default: return "sessione chiusa dal server";
    }
}

/*
 * Under dec_cs, from either thread: one complete frame to the decoder, then the statistics, the
 * keyframe request after a frame that does not decode, the latency and the UI. Returns
 * vdec_decode's result, or -3 when the session must end (s->err says why); *dt_ms the decode time.
 */
static int deliver(srv_session *s, srv_conn *c, const uint8_t *data, size_t total, uint32_t frame, uint8_t flags,
                   uint16_t w, uint16_t h, double frame_t0, double *dt_ms)
{
    double t0, dt;
    int r, fc = (flags & RMCP_VF_HEVC) ? RMCP_CODEC_HEVC : RMCP_CODEC_H264;
    vdec *dec = s->dec;
    char err[200];
    *dt_ms = 0;
    s->have_last = true;
    s->last_done = frame;
    if (!dec) return -2;
    if (fc != vdec_codec(dec) && (flags & RMCP_VF_KEY)) {
        /* the server encodes another codec (it fell back to H.264, or we asked): follow it */
        vdec *nd = vdec_create(s->dev, fc, err, sizeof err), *old;
        if (!nd) { snprintf(s->err, sizeof s->err, "decoder: %s", err); return -3; }
        LOG("srv: the server sends %s: decoder switched", fc == RMCP_CODEC_HEVC ? "HEVC" : "H.264");
        AcquireSRWLockExclusive(&s->lock);
        old = s->dec;
        s->dec = dec = nd;
        ReleaseSRWLockExclusive(&s->lock);
        vdec_destroy(old);
    }
    t0 = now_ms();
    r = vdec_decode(dec, data, total, (int64_t)frame * 333333, w, h);
    dt = now_ms() - t0;
    *dt_ms = dt;
    s->st_frames++;
    s->st_bytes += (long)total;
    s->st_keys += (flags & RMCP_VF_KEY) != 0;
    s->st_refines += (flags & RMCP_VF_REFINE) != 0;
    s->dec_ms += dt;
    if (fc == RMCP_CODEC_HEVC && (flags & RMCP_VF_KEY))
        s->hevc_bad = r < 0 ? s->hevc_bad + 1 : 0;
    if (s->hevc_bad >= 2 && s->codec == RMCP_CODEC_HEVC) {
        /* the HEVC decoder does not work here (no extension, or this GPU refuses the size) */
        LOG("srv: HEVC frames do not decode on this PC: asking for H.264");
        s->codec = RMCP_CODEC_H264;
        s->hevc_bad = 0;
        send_start(s, c);
    } else if (r < 0 && t0 - s->last_key_req > KEY_REQ_MS) {
        uint8_t k = RMCP_KEYFRAME_REQ;
        LOG("srv: frame %u not decodable: asking for a keyframe", frame);
        srvlink_send(c, &k, 1);
        s->last_key_req = t0;
    }
    if (r == 1 && !(flags & RMCP_VF_REFINE)) {
        /* input -> first new picture: only a frame that started arriving after the input */
        LONG64 in = s->lat_in_us;
        if (in && frame_t0 * 1000.0 >= (double)in && InterlockedCompareExchange64(&s->lat_in_us, 0, in) == in) {
            float ms = (float)(now_ms() - (double)in / 1000.0);
            s->lat[s->lat_n++ % LAT_N] = ms;
            s->lat_all[s->lat_all_n++ % LAT_N] = ms;
        }
    }
    if (r == 1 && !s->suspended) s->hold = false;      /* a picture from after the resume */
    if (r == 1 && !s->hold && InterlockedExchange(&s->posted, 1) == 0) post(s, SRVS_EV_FRAME);
    return r;
}

/* ---------- UDP: reassembly, acknowledgements, losses (docs/UDP_TRANSPORT.md) ---------- */

typedef struct uframe {
    bool used;
    rmcp_uvideo v;                 /* frame, prev, flags, size, total, count (index unused) */
    uint8_t *data, *have;          /* the frame; one byte per fragment: arrived */
    size_t cap, have_cap;
    uint16_t got, hi;              /* fragments arrived; highest index arrived + 1 */
    double t_first, t_last, nack_ms, prev_nack_ms;
} uframe;

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

static bool newer(uint32_t a, uint32_t b) { return (int32_t)(a - b) > 0; }

static uframe *uf_find(uframe *fs, uint32_t frame)
{
    for (int i = 0; i < UDP_SLOTS; i++)
        if (fs[i].used && fs[i].v.frame == frame) return &fs[i];
    return NULL;
}

/* A slot for a new frame: a free one, else the oldest frame's. NULL without memory. */
static uframe *uf_take(uframe *fs, const rmcp_uvideo *v, double t)
{
    uframe *f = NULL;
    for (int i = 0; i < UDP_SLOTS && !f; i++)
        if (!fs[i].used) f = &fs[i];
    if (!f) {
        f = &fs[0];
        for (int i = 1; i < UDP_SLOTS; i++)
            if (newer(f->v.frame, fs[i].v.frame)) f = &fs[i];
    }
    if (f->cap < v->total) {
        uint8_t *nb = realloc(f->data, v->total);
        if (!nb) return NULL;
        f->data = nb;
        f->cap = v->total;
    }
    if (f->have_cap < v->count) {
        uint8_t *nb = realloc(f->have, v->count);
        if (!nb) return NULL;
        f->have = nb;
        f->have_cap = v->count;
    }
    memset(f->have, 0, v->count);
    f->v = *v;
    f->got = f->hi = 0;
    f->t_first = f->t_last = t;
    f->nack_ms = f->prev_nack_ms = -1e9;
    f->used = true;
    return f;
}

/* Adds the ranges of fragments missing in [0, end) of f; false when the feedback is full. */
static bool nack_ranges(rmcp_ufeedback *fb, const uframe *f, uint16_t end, long *lost)
{
    for (uint16_t i = 0; i < end;) {
        uint16_t j;
        if (f->have[i]) { i++; continue; }
        for (j = i; j < end && !f->have[j]; j++) {}
        if (fb->n >= RMCP_FB_MAX_RANGES) return false;
        fb->r[fb->n].frame = f->v.frame;
        fb->r[fb->n].first = i;
        fb->r[fb->n].count = (uint16_t)(j - i);
        fb->n++;
        *lost += j - i;
        i = j;
    }
    return true;
}

typedef struct udp_ctx {
    srv_session *s;
    srv_conn *c;
    srv_udp *u;
    uframe f[UDP_SLOTS];
    uint8_t pt[RMCP_UDP_MAX];
    double last_rx, last_fb;
} udp_ctx;

/*
 * Feedback to the server: the last frame decoded (cumulative), DECODED with its decode time when
 * it was decoded just now, and the fragments and frames found missing whose turn has come.
 * Sent when there is news, or with force (the repeat that keeps the path alive).
 */
static void udp_feedback_send(udp_ctx *x, uint8_t extra, uint32_t decode_us, bool force)
{
    srv_session *s = x->s;
    rmcp_ufeedback fb;
    uint8_t m[RMCP_UDP_MAX_PT];
    size_t n;
    double t = now_ms(), rtt = s->rtt_ms > 0 ? s->rtt_ms : 100.0;
    double gap = MIN(NACK_MAX_MS, MAX(NACK_MIN_MS, 1.2 * rtt));
    long lost = 0;
    int nacked = 0;
    memset(&fb, 0, sizeof fb);
    EnterCriticalSection(&s->dec_cs);
    if (s->have_last) {
        fb.flags = RMCP_FB_DONE | extra;
        fb.done = s->last_done;
        fb.decode_us = decode_us;
    }
    for (int i = 0; i < UDP_SLOTS; i++) {
        uframe *f = &x->f[i];
        bool later = false;
        if (!f->used) continue;
        /* a frame whose predecessor never showed up at all: the whole predecessor */
        if (!(f->v.flags & RMCP_VF_KEY) && f->v.prev != RMCP_U_NO_PREV && s->have_last && newer(f->v.prev, s->last_done) &&
            !uf_find(x->f, f->v.prev) && t - f->prev_nack_ms >= gap && fb.n < RMCP_FB_MAX_RANGES) {
            fb.r[fb.n].frame = f->v.prev;
            fb.r[fb.n].first = 0;
            fb.r[fb.n].count = RMCP_FB_ALL;
            fb.n++;
            f->prev_nack_ms = t;
            nacked++;
        }
        if (f->got == f->v.count || t - f->nack_ms < gap) continue;
        for (int k = 0; k < UDP_SLOTS; k++)
            if (x->f[k].used && newer(x->f[k].v.frame, f->v.frame)) later = true;
        {
            /* gaps below the highest fragment arrived (they come in order); the tail too once a
               later frame has started or nothing came for a while */
            long before = lost;
            nack_ranges(&fb, f, later || t - f->t_last > TAIL_WAIT_MS ? f->v.count : f->hi, &lost);
            if (lost > before) {
                f->nack_ms = t;
                nacked++;
            }
        }
    }
    s->st_nacks += nacked;
    s->st_lost += lost;
    LeaveCriticalSection(&s->dec_cs);
    if (!force && !extra && !fb.n) return;
    if (!fb.flags && !fb.n) return;               /* nothing decoded yet and nothing missing */
    n = rmcp_put_ufeedback(m, sizeof m, &fb);
    if (n && srvlink_udp_send(x->u, RMCP_U_FEEDBACK, m, n)) x->last_fb = t;
}

/* Decodes every frame that can be: complete, newer than the last one decoded, and a keyframe or
   the successor of the last one decoded. False when the session must end. */
static bool udp_deliver(udp_ctx *x)
{
    srv_session *s = x->s;
    for (;;) {
        uframe *best = NULL;
        double dt = 0;
        int r = 0;
        uint32_t frame;
        EnterCriticalSection(&s->dec_cs);
        for (int i = 0; i < UDP_SLOTS; i++) {
            uframe *f = &x->f[i];
            if (!f->used) continue;
            if (s->have_last && !newer(f->v.frame, s->last_done)) {     /* passed over */
                f->used = false;
                continue;
            }
            if (f->got == f->v.count && ((f->v.flags & RMCP_VF_KEY) || (s->have_last && f->v.prev == s->last_done)) &&
                (!best || newer(best->v.frame, f->v.frame)))
                best = f;
        }
        if (!best) {
            LeaveCriticalSection(&s->dec_cs);
            return true;
        }
        frame = best->v.frame;
        if (s->suspended) {                       /* frames still on their way after StopVideo */
            s->have_last = true;
            s->last_done = frame;
        } else {
            r = deliver(s, x->c, best->data, best->v.total, frame, best->v.flags, best->v.w, best->v.h, best->t_first, &dt);
            s->st_udp_frames++;
        }
        best->used = false;
        LeaveCriticalSection(&s->dec_cs);
        if (r == -3) return false;
        udp_feedback_send(x, RMCP_FB_DECODED, (uint32_t)(dt * 1000.0), true);
    }
}

/* A frame that cannot be decoded for too long (a lost fragment the server no longer has, or a
   predecessor lost for good): a keyframe is asked for over TCP, at most once a second. */
static void udp_check_blocked(udp_ctx *x)
{
    srv_session *s = x->s;
    double t = now_ms(), rtt = s->rtt_ms > 0 ? s->rtt_ms : 100.0;
    uframe *oldest = NULL;
    EnterCriticalSection(&s->dec_cs);
    for (int i = 0; i < UDP_SLOTS; i++)
        if (x->f[i].used && (!oldest || newer(oldest->v.frame, x->f[i].v.frame))) oldest = &x->f[i];
    /* after a request the keyframe is on its way: a second one would only delay it (KEY_WAIT_MS) */
    if (oldest && t - oldest->t_first > MAX(BLOCKED_MIN_MS, 3 * rtt) && t - s->last_key_req > KEY_WAIT_MS) {
        uint8_t k = RMCP_KEYFRAME_REQ;
        LOG("srv: UDP: frame %u not decodable after %.0f ms (%u of %u fragments): asking for a keyframe", oldest->v.frame,
            t - oldest->t_first, oldest->got, oldest->v.count);
        srvlink_send(x->c, &k, 1);
        s->last_key_req = t;
        s->st_keyreqs++;
    }
    LeaveCriticalSection(&s->dec_cs);
}

static void udp_fragment(udp_ctx *x, const uint8_t *m, size_t n)
{
    srv_session *s = x->s;
    rmcp_uvideo v;
    const uint8_t *frag;
    size_t fl;
    uframe *f;
    double t = now_ms();
    bool old;
    if (!rmcp_get_uvideo(m, n, &v, &frag, &fl)) return;
    EnterCriticalSection(&s->dec_cs);
    old = s->have_last && !newer(v.frame, s->last_done);
    LeaveCriticalSection(&s->dec_cs);
    if (old) return;                              /* a retransmission that came late, or a stale frame */
    f = uf_find(x->f, v.frame);
    if (f && (f->v.total != v.total || f->v.prev != v.prev || f->v.flags != v.flags)) return;   /* cannot be */
    if (!f && !(f = uf_take(x->f, &v, t))) return;
    if (f->have[v.index]) return;                 /* a duplicate (a retransmission that was not needed) */
    memcpy(f->data + (size_t)v.index * RMCP_U_FRAG, frag, fl);
    f->have[v.index] = 1;
    f->got++;
    f->hi = (uint16_t)MAX(f->hi, v.index + 1u);
    f->t_last = t;
}

static DWORD WINAPI udp_thread(void *arg)
{
    udp_ctx *x = arg;
    srv_session *s = x->s;
    uint8_t type, m[8];
    size_t n;
    double t0 = now_ms(), last_hello = -1e9, t;
    uint32_t seq = 0;
    bool passed = false;
    /* the path first: hellos until one is answered */
    while (!s->udp_stop && !passed) {
        int r;
        t = now_ms();
        if (t - t0 > HELLO_GIVE_UP_MS) break;
        if (t - last_hello >= HELLO_EVERY_MS) {
            uint8_t b[4];
            seq++;
            b[0] = (uint8_t)(seq >> 24); b[1] = (uint8_t)(seq >> 16); b[2] = (uint8_t)(seq >> 8); b[3] = (uint8_t)seq;
            srvlink_udp_send(x->u, RMCP_U_HELLO, b, 4);
            last_hello = t;
        }
        r = srvlink_udp_recv(x->u, 50, &type, x->pt, &n);
        if (r < 0) break;
        if (r == 1 && type == RMCP_U_HELLO_ACK && n == 4 && be32(x->pt) >= 1 && be32(x->pt) <= seq) passed = true;
    }
    if (s->udp_stop) goto out;
    if (!passed) {
        LOG("srv: UDP does not pass (no answer in %.0f s: a firewall, or the network): video over TCP", HELLO_GIVE_UP_MS / 1000);
        srvlink_send(x->c, m, rmcp_put_u8(m, sizeof m, RMCP_UDP_WANT, 0));
        goto out;
    }
    LOG("srv: UDP passes (answered in %.0f ms): video over UDP from the server's next frame", now_ms() - t0);
    m[0] = RMCP_UDP_READY;
    srvlink_send(x->c, m, 1);
    x->last_rx = x->last_fb = now_ms();
    while (!s->udp_stop) {
        bool pending = false;
        int r;
        for (int i = 0; i < UDP_SLOTS; i++) pending |= x->f[i].used;
        r = srvlink_udp_recv(x->u, pending ? 10 : 50, &type, x->pt, &n);
        t = now_ms();
        if (r < 0) {
            LOG("srv: UDP: receive error %d: back to TCP", WSAGetLastError());
            srvlink_send(x->c, m, rmcp_put_u8(m, sizeof m, RMCP_UDP_WANT, 0));
            break;
        }
        if (r == 1) {
            x->last_rx = t;
            if (type == RMCP_U_VIDEO) udp_fragment(x, x->pt, n);
        }
        if (!udp_deliver(x)) {
            srvlink_abort(x->c);                  /* the session thread ends the session (s->err) */
            break;
        }
        if (!s->udp_on) continue;                 /* not switched yet, or back on TCP */
        if (t - x->last_rx > UDP_SILENT_MS) {
            LOG("srv: UDP: nothing from the server for %.1f s: back to TCP", (t - x->last_rx) / 1000);
            srvlink_send(x->c, m, rmcp_put_u8(m, sizeof m, RMCP_UDP_WANT, 0));
            break;
        }
        udp_check_blocked(x);
        udp_feedback_send(x, 0, 0, t - x->last_fb >= FEEDBACK_EVERY_MS);
    }
out:
    for (int i = 0; i < UDP_SLOTS; i++) {
        free(x->f[i].data);
        free(x->f[i].have);
    }
    free(x);
    return 0;
}

/* The server offered UDP on port: the socket and its thread (session thread). */
static void udp_begin(srv_session *s, srv_conn *c, uint16_t port)
{
    char err[160];
    uint8_t m[4];
    udp_ctx *x;
    srv_udp *u = srvlink_udp_open(c, port, err, sizeof err);
    if (u) {
        snprintf(err, sizeof err, "no thread");
        if ((x = calloc(1, sizeof *x))) {
            x->s = s;
            x->c = c;
            x->u = u;
            s->udp = u;
            InterlockedExchange(&s->udp_stop, 0);
            s->udp_thread = CreateThread(NULL, 0, udp_thread, x, 0, NULL);
            if (s->udp_thread) return;
            free(x);
        }
    }
    LOG("srv: UDP not available here (%s): video over TCP", err);
    srvlink_udp_close(u);
    s->udp = NULL;
    srvlink_send(c, m, rmcp_put_u8(m, sizeof m, RMCP_UDP_WANT, 0));
}

static DWORD WINAPI session_thread(void *arg)
{
    srv_session *s = arg;
    rmcp_info info;
    srv_conn *c;
    vdec *dec;
    uint32_t cur = 0;
    size_t total = 0, filled = 0;
    bool assembling = false;
    double st_t0, rtt_ms = 0;
    char err[200];

    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    c = srvlink_connect(s->host, &info, err, sizeof err);
    if (!c) {
        snprintf(s->err, sizeof s->err, "%s", err);
        s->retry = true;
        goto out;
    }
    AcquireSRWLockExclusive(&s->lock);
    s->conn = c;
    s->info = info;
    ReleaseSRWLockExclusive(&s->lock);
    if (s->stop) goto out;
    dec = vdec_create(s->dev, s->codec, err, sizeof err);
    if (!dec) {
        snprintf(s->err, sizeof s->err, "decoder: %s", err);
        s->retry = false;
        goto out;
    }
    AcquireSRWLockExclusive(&s->lock);
    s->dec = dec;
    ReleaseSRWLockExclusive(&s->lock);
    LOG("srv: session with \"%s\" (%s), %d display(s)%s", info.name, info.model, info.ndisplays,
        s->suspended ? ", the Mac is locked: video once it is unlocked" : "");
    if (!s->suspended && !send_start(s, c)) {
        snprintf(s->err, sizeof s->err, "richiesta video non inviata");
        goto out;
    }
    InterlockedExchange(&s->level, info.version);
    if (info.version >= RMCP_LEVEL_STEP3) {        /* step 3: only to a server that knows the messages */
        uint8_t m[4];
        if (s->want_clip) srvlink_send(c, m, rmcp_put_u8(m, sizeof m, RMCP_CLIP_ENABLE, 1));
        if (s->want_audio != RMCP_AUDIO_OFF) srvlink_send(c, m, rmcp_put_u8(m, sizeof m, RMCP_AUDIO_SET, (uint8_t)s->want_audio));
    }
    if (info.version >= RMCP_LEVEL_UDP && s->transport == SRVS_TRANSPORT_AUTO) {
        uint8_t m[4];
        srvlink_send(c, m, rmcp_put_u8(m, sizeof m, RMCP_UDP_WANT, 1));    /* the server answers UDP_OFFER */
    } else if (s->transport == SRVS_TRANSPORT_AUTO) {
        LOG("srv: the server does not know UDP yet (level %u): video over TCP", info.version);
    }
    post(s, SRVS_EV_READY);
    srvlink_set_timeout(c, 0);       /* frames come when the screen changes; srvs_stop aborts the read */
    st_t0 = now_ms();

    while (!s->stop) {
        size_t n;
        if (!srvlink_recv(c, s->msgbuf, sizeof s->msgbuf, &n) || n == 0) {
            if (!s->stop && !s->err[0]) snprintf(s->err, sizeof s->err, "connessione con il server interrotta");
            s->retry = true;
            break;
        }
        if (s->msgbuf[0] == RMCP_VIDEO_DATA) {
            rmcp_video v;
            const uint8_t *chunk;
            size_t clen;
            if (!rmcp_get_video(s->msgbuf, n, &v, &chunk, &clen)) {
                snprintf(s->err, sizeof s->err, "dati video non validi");
                break;
            }
            if (s->suspended) continue;      /* frames still on their way after StopVideo */
            if (v.offset == 0) {
                s->frame_t0 = now_ms();
                if (v.total > s->frame_cap) {
                    uint8_t *nb = realloc(s->frame, v.total);
                    if (!nb) { snprintf(s->err, sizeof s->err, "memoria insufficiente"); break; }
                    s->frame = nb;
                    s->frame_cap = v.total;
                }
                cur = v.frame;
                total = v.total;
                filled = 0;
                assembling = true;
            } else if (!assembling || v.frame != cur || v.offset != filled || v.total != total) {
                assembling = false;      /* cannot happen over TCP; if it does, start over from a keyframe */
                continue;
            }
            memcpy(s->frame + filled, chunk, clen);
            filled += clen;
            if (filled == total) {
                uint8_t m[16];
                double dt;
                int r;
                assembling = false;
                EnterCriticalSection(&s->dec_cs);
                r = deliver(s, c, s->frame, total, cur, v.flags, v.w, v.h, s->frame_t0, &dt);
                LeaveCriticalSection(&s->dec_cs);
                if (r == -3) break;
                srvlink_send(c, m, rmcp_put_ack(m, sizeof m, cur, (uint32_t)(dt * 1000.0)));
            }
        } else if (s->msgbuf[0] == RMCP_UDP_OFFER) {
            uint16_t port;
            if (!rmcp_get_udp_offer(s->msgbuf, n, &port)) {
                snprintf(s->err, sizeof s->err, "offerta UDP non valida dal server");
                break;
            }
            if (!s->udp_thread && s->transport == SRVS_TRANSPORT_AUTO) udp_begin(s, c, port);
        } else if (s->msgbuf[0] == RMCP_UDP_STATE) {
            bool on;
            uint32_t from;
            if (!rmcp_get_udp_state(s->msgbuf, n, &on, &from)) {
                snprintf(s->err, sizeof s->err, "stato UDP non valido dal server");
                break;
            }
            InterlockedExchange(&s->udp_on, on);
            LOG("srv: the server sends the video over %s from frame %u", on ? "UDP" : "TCP", from);
        } else if (s->msgbuf[0] == RMCP_CURSOR) {
            cursor_received(s, s->msgbuf, n);
        } else if (s->msgbuf[0] == RMCP_INPUT_STATE) {
            uint8_t st;
            if (rmcp_get_u8(s->msgbuf, n, RMCP_INPUT_STATE, &st)) {
                LOG("srv: input %s", st == RMCP_INPUT_OK ? "through the server" : "not allowed on the Mac (Accessibility permission for remmaccd)");
                if (InterlockedExchange(&s->input_state, st) != st) post(s, SRVS_EV_INPUT);
            }
        } else if (s->msgbuf[0] == RMCP_SERVER_INFO) {
            rmcp_info ni;
            if (!rmcp_get_info(s->msgbuf, n, &ni)) {
                snprintf(s->err, sizeof s->err, "stato del server non valido");
                break;
            }
            AcquireSRWLockExclusive(&s->lock);
            s->info = ni;
            ReleaseSRWLockExclusive(&s->lock);
            LOG("srv: server state: session %u, %d display(s)", ni.session, ni.ndisplays);
            post(s, SRVS_EV_INFO);
        } else if (s->msgbuf[0] == RMCP_CLIP_OFFER) {
            uint32_t seq, ctotal;
            uint8_t kinds, *nb;
            if (!rmcp_get_clip_offer(s->msgbuf, n, &seq, &kinds, &ctotal)) {
                snprintf(s->err, sizeof s->err, "appunti non validi dal server");
                break;
            }
            nb = malloc(ctotal);
            AcquireSRWLockExclusive(&s->clip_lock);
            if (s->cin) { SecureZeroMemory(s->cin, s->cin_total); free(s->cin); }
            s->cin = nb;
            s->cin_seq = seq;
            s->cin_kinds = kinds;
            s->cin_total = nb ? ctotal : 0;
            s->cin_filled = 0;
            s->cin_done = false;
            WakeAllConditionVariable(&s->clip_cv);        /* a paste waiting for the previous one gives up */
            ReleaseSRWLockExclusive(&s->clip_lock);
            if (nb) post(s, SRVS_EV_CLIP);
        } else if (s->msgbuf[0] == RMCP_CLIP_DATA) {
            uint32_t seq, off;
            const uint8_t *ch;
            size_t cl;
            if (!rmcp_get_clip_data(s->msgbuf, n, &seq, &off, &ch, &cl)) {
                snprintf(s->err, sizeof s->err, "appunti non validi dal server");
                break;
            }
            AcquireSRWLockExclusive(&s->clip_lock);
            if (s->cin && seq == s->cin_seq && !s->cin_done) {
                if (off == s->cin_filled && cl <= s->cin_total - s->cin_filled) {
                    memcpy(s->cin + off, ch, cl);
                    s->cin_filled += (uint32_t)cl;
                    if (s->cin_filled == s->cin_total) { s->cin_done = true; WakeAllConditionVariable(&s->clip_cv); }
                } else {                                   /* out of order: this clipboard is lost */
                    SecureZeroMemory(s->cin, s->cin_total);
                    free(s->cin);
                    s->cin = NULL;
                    s->cin_total = s->cin_filled = 0;
                    WakeAllConditionVariable(&s->clip_cv);
                }
            }
            ReleaseSRWLockExclusive(&s->clip_lock);
        } else if (s->msgbuf[0] == RMCP_AUDIO_DATA) {
            uint32_t seq;
            const uint8_t *au;
            size_t al;
            if (!rmcp_get_audio(s->msgbuf, n, &seq, &au, &al)) {
                snprintf(s->err, sizeof s->err, "audio non valido dal server");
                break;
            }
            if (s->want_audio != RMCP_AUDIO_OFF) {
                if (!s->audio) s->audio = aout_create();
                if (s->audio) aout_push(s->audio, seq, au, al);
            }
        } else if (s->msgbuf[0] == RMCP_AUDIO_STATE) {
            uint8_t st;
            if (rmcp_get_u8(s->msgbuf, n, RMCP_AUDIO_STATE, &st)) {
                static const char *const names[4] = { "running", "stopped", "not supported by this macOS (14.2 or later)", "could not start" };
                LOG("srv: audio %s", names[st < 4 ? st : 3]);
                if (st != RMCP_AUDIO_RUNNING && s->audio) { aout_destroy(s->audio); s->audio = NULL; }
                InterlockedExchange(&s->audio_state, st);
                post(s, SRVS_EV_AUDIO);
            }
        } else if (s->msgbuf[0] == RMCP_PONG) {
            uint64_t sent;
            if (rmcp_get_u64(s->msgbuf, n, RMCP_PONG, &sent)) s->rtt_ms = rtt_ms = now_ms() - (double)sent / 1000.0;
        } else if (s->msgbuf[0] == RMCP_BYE) {
            uint8_t why = n >= 2 ? s->msgbuf[1] : 0;
            snprintf(s->err, sizeof s->err, "%s", bye_text(why));
            /* busy (an older session of ours still closing) and capture (a display asleep) can pass */
            s->retry = why == RMCP_BYE_BUSY || why == RMCP_BYE_CAPTURE || why == RMCP_BYE_NORMAL;
            break;
        } else {
            snprintf(s->err, sizeof s->err, "messaggio inatteso dal server (%u)", s->msgbuf[0]);
            break;
        }
        if (now_ms() - st_t0 >= 5000) {
            double secs = (now_ms() - st_t0) / 1000.0;
            char lt[96], ut[128] = "";
            EnterCriticalSection(&s->dec_cs);
            lat_text(s->lat, MIN(s->lat_n, LAT_N), lt, sizeof lt);
            s->lat_n = 0;
            if (s->udp_on || s->st_udp_frames || s->st_nacks || s->st_keyreqs)
                snprintf(ut, sizeof ut, "; UDP: %ld frame(s), %ld NACK(s) for %ld fragment(s), %ld keyframe request(s)",
                         s->st_udp_frames, s->st_nacks, s->st_lost, s->st_keyreqs);
            LOG("srv: %.1f fps, %.2f Mbit/s, %ld keyframe(s), %ld refinement(s), decode %.1f ms per frame, "
                "ping %.0f ms (behind the video), input -> new picture %s%s",
                s->st_frames / secs, s->st_bytes * 8.0 / 1e6 / secs, s->st_keys, s->st_refines,
                s->st_frames ? s->dec_ms / s->st_frames : 0.0, rtt_ms, lt, ut);
            s->st_frames = s->st_bytes = s->st_keys = s->st_refines = 0;
            s->st_udp_frames = s->st_nacks = s->st_lost = s->st_keyreqs = 0;
            s->dec_ms = 0;
            LeaveCriticalSection(&s->dec_cs);
            st_t0 = now_ms();
        }
    }
    if (!s->stop) {
        uint8_t m[4];
        size_t bn = rmcp_put_bye(m, sizeof m, RMCP_BYE_NORMAL);
        srvlink_send(c, m, bn);
    }

out:
    if (s->lat_all_n > 0) {
        char lt[96];
        lat_text(s->lat_all, MIN(s->lat_all_n, LAT_N), lt, sizeof lt);
        LOG("srv: session: input -> new picture %s (last %d inputs)", lt, MIN(s->lat_all_n, LAT_N));
    }
    if (s->udp_thread) {                  /* it decodes too: done before the decoder goes */
        InterlockedExchange(&s->udp_stop, 1);
        WaitForSingleObject(s->udp_thread, INFINITE);
        if (srvlink_udp_refused(s->udp)) LOG("srv: UDP: %ld datagram(s) refused (did not verify)", srvlink_udp_refused(s->udp));
        srvlink_udp_close(s->udp);
        s->udp = NULL;
    }
    LOG("srv: video session ended%s%s", s->err[0] ? ": " : "", s->err);
    if (s->audio) { aout_destroy(s->audio); s->audio = NULL; }
    AcquireSRWLockExclusive(&s->clip_lock);
    s->cin_closed = true;                 /* a paste waiting for the Mac's clipboard gives up */
    WakeAllConditionVariable(&s->clip_cv);
    ReleaseSRWLockExclusive(&s->clip_lock);
    AcquireSRWLockExclusive(&s->lock);
    dec = s->dec;
    s->dec = NULL;                 /* the UI keeps its own reference to the last texture */
    ReleaseSRWLockExclusive(&s->lock);
    vdec_destroy(dec);
    if (!s->stop) post(s, SRVS_EV_CLOSED);
    CoUninitialize();
    session_unref(s);
    return 0;
}

srv_session *srvs_start(const char *host, ID3D11Device *dev, uint32_t display, int w, int h, int quality,
                        int transport, bool video, HWND hwnd, UINT msg, uint32_t id)
{
    srv_session *s = calloc(1, sizeof *s);
    if (!s || !dev) { free(s); return NULL; }
    snprintf(s->host, sizeof s->host, "%s", host);
    s->dev = dev;
    ID3D11Device_AddRef(dev);
    s->hwnd = hwnd;
    s->msg = msg;
    s->id = id;
    s->display = display;
    s->w = w;
    s->h = h;
    s->quality = MAX(0, MIN(SRVS_QUALITIES - 1, quality));
    s->codec = vdec_available(RMCP_CODEC_HEVC) ? RMCP_CODEC_HEVC : RMCP_CODEC_H264;   /* HEVC if Windows has it */
    s->suspended = !video;
    s->transport = transport == SRVS_TRANSPORT_TCP ? SRVS_TRANSPORT_TCP : SRVS_TRANSPORT_AUTO;
    s->last_key_req = -1e9;
    InitializeCriticalSection(&s->dec_cs);
    InitializeSRWLock(&s->lock);
    InitializeSRWLock(&s->clip_lock);
    InitializeConditionVariable(&s->clip_cv);
    s->refs = 2;
    s->input_state = -1;
    s->audio_state = -1;
    s->thread = CreateThread(NULL, 0, session_thread, s, 0, NULL);
    if (!s->thread) {
        ID3D11Device_Release(dev);
        DeleteCriticalSection(&s->dec_cs);
        free(s);
        return NULL;
    }
    return s;
}

void srvs_stop(srv_session *s)
{
    if (!s) return;
    InterlockedExchange(&s->stop, 1);
    AcquireSRWLockShared(&s->lock);
    if (s->conn) srvlink_abort(s->conn);
    ReleaseSRWLockShared(&s->lock);
    /* Still in the connect or the handshake (up to 7 s): do not hold the UI, the thread frees s. */
    if (WaitForSingleObject(s->thread, STOP_WAIT_MS) == WAIT_TIMEOUT) LOG("srv: video session still connecting: left to finish");
    session_unref(s);
}

void srvs_resize(srv_session *s, uint32_t display, int w, int h)
{
    srv_conn *c;
    if (!s) return;
    AcquireSRWLockExclusive(&s->lock);
    if (s->display == display && s->w == w && s->h == h) {
        ReleaseSRWLockExclusive(&s->lock);
        return;
    }
    s->display = display;
    s->w = w;
    s->h = h;
    /* before the decoder exists the thread sends StartVideo itself; while suspended, srvs_resume does */
    c = s->dec && !s->suspended ? s->conn : NULL;
    ReleaseSRWLockExclusive(&s->lock);
    if (c) send_start(s, c);
}

void srvs_ping(srv_session *s)
{
    uint8_t m[16];
    size_t n;
    if (!s) return;
    n = rmcp_put_u64(m, sizeof m, RMCP_PING, (uint64_t)(now_ms() * 1000.0));
    AcquireSRWLockShared(&s->lock);
    if (s->conn && s->dec) srvlink_send(s->conn, m, n);
    ReleaseSRWLockShared(&s->lock);
}

double srvs_rtt_ms(srv_session *s) { return s ? s->rtt_ms : 0; }

void srvs_keyframe(srv_session *s)
{
    uint8_t k = RMCP_KEYFRAME_REQ;
    if (!s) return;
    AcquireSRWLockShared(&s->lock);
    if (s->conn && s->dec && !s->suspended) srvlink_send(s->conn, &k, 1);
    ReleaseSRWLockShared(&s->lock);
}

void srvs_suspend(srv_session *s)
{
    uint8_t m = RMCP_STOP_VIDEO;
    if (!s || s->suspended) return;
    s->suspended = true;
    s->hold = true;          /* else draw() would put the last picture back on every repaint */
    AcquireSRWLockShared(&s->lock);
    if (s->conn && s->dec) srvlink_send(s->conn, &m, 1);
    ReleaseSRWLockShared(&s->lock);
    LOG("srv: video stopped (the Mac is not on its user's desktop); session kept");
}

void srvs_resume(srv_session *s)
{
    srv_conn *c;
    if (!s || !s->suspended) return;
    s->suspended = false;
    AcquireSRWLockShared(&s->lock);
    c = s->dec ? s->conn : NULL;
    ReleaseSRWLockShared(&s->lock);
    if (c) send_start(s, c);
}

bool srvs_suspended(srv_session *s) { return s && s->suspended; }

bool srvs_info(srv_session *s, rmcp_info *out)
{
    bool ok;
    if (!s) return false;
    AcquireSRWLockShared(&s->lock);
    ok = s->info.version != 0;
    if (ok) *out = s->info;
    ReleaseSRWLockShared(&s->lock);
    return ok;
}

bool srvs_retryable(srv_session *s) { return s && s->retry; }

bool srvs_decoder_hw(srv_session *s)
{
    bool hw = false;
    if (!s) return false;
    AcquireSRWLockShared(&s->lock);
    hw = vdec_hw(s->dec);
    ReleaseSRWLockShared(&s->lock);
    return hw;
}

void srvs_set_quality(srv_session *s, int quality)
{
    srv_conn *c;
    if (!s) return;
    quality = MAX(0, MIN(SRVS_QUALITIES - 1, quality));
    AcquireSRWLockExclusive(&s->lock);
    if (s->quality == quality) { ReleaseSRWLockExclusive(&s->lock); return; }
    s->quality = quality;
    c = s->dec && !s->suspended ? s->conn : NULL;
    ReleaseSRWLockExclusive(&s->lock);
    if (c) send_start(s, c);       /* a new stream at the new ceiling */
}

bool srvs_acquire(srv_session *s, ID3D11Texture2D **tex, int *w, int *h, int *tex_w, int *tex_h, bool *full_range)
{
    bool ok = false;
    if (!s) return false;
    AcquireSRWLockShared(&s->lock);
    if (s->dec && !s->hold) ok = vdec_acquire(s->dec, tex, w, h, tex_w, tex_h, full_range);
    ReleaseSRWLockShared(&s->lock);
    return ok;
}

void srvs_frame_done(srv_session *s)
{
    if (s) InterlockedExchange(&s->posted, 0);
}

const char *srvs_error(srv_session *s) { return s ? s->err : ""; }

/* ---------- input (step 1c) ---------- */

static bool input_send(srv_session *s, const uint8_t *m, size_t n)
{
    bool ok = false;
    AcquireSRWLockShared(&s->lock);
    if (s->conn && s->dec && n) ok = srvlink_send(s->conn, m, n);
    ReleaseSRWLockShared(&s->lock);
    return ok;
}

static void note_input(srv_session *s)
{
    if (!s->lat_in_us) InterlockedExchange64(&s->lat_in_us, (LONG64)(now_ms() * 1000.0));
}

int srvs_input_state(srv_session *s) { return s ? (int)s->input_state : -1; }

static void ptr_send(srv_session *s, const rmcp_pointer *p)
{
    uint8_t m[16];
    if (input_send(s, m, rmcp_put_pointer(m, sizeof m, p))) {
        s->ptr_last = *p;
        s->ptr_sent_ms = now_ms();
    }
    s->ptr_pending = false;
}

bool srvs_pointer(srv_session *s, uint32_t display, uint16_t x, uint16_t y, uint8_t buttons)
{
    rmcp_pointer p = { display, x, y, buttons };
    if (!s || s->input_state != RMCP_INPUT_OK) return false;
    if (buttons != s->ptr_last.buttons) {
        if (buttons & ~s->ptr_last.buttons) note_input(s);      /* a press */
        ptr_send(s, &p);
        return false;
    }
    if (now_ms() - s->ptr_sent_ms >= PTR_GAP_MS) {
        ptr_send(s, &p);
        return false;
    }
    s->ptr = p;
    s->ptr_pending = true;
    return true;
}

void srvs_pointer_flush(srv_session *s)
{
    if (s && s->ptr_pending) ptr_send(s, &s->ptr);
}

void srvs_wheel(srv_session *s, int dx, int dy, int points_per_notch)
{
    uint8_t m[8];
    int px, py;
    if (!s || s->input_state != RMCP_INPUT_OK || (!dx && !dy)) return;
    if (points_per_notch <= 0) points_per_notch = 120;
    srvs_pointer_flush(s);          /* it scrolls where the pointer is */
    /* in points x 120, so high-resolution wheels and touchpads keep their fractions */
    s->wheel_rem_x += dx * points_per_notch;
    s->wheel_rem_y += dy * points_per_notch;
    px = s->wheel_rem_x / WHEEL_DELTA;
    py = s->wheel_rem_y / WHEEL_DELTA;
    s->wheel_rem_x -= px * WHEEL_DELTA;
    s->wheel_rem_y -= py * WHEEL_DELTA;
    if (!px && !py) return;
    note_input(s);
    input_send(s, m, rmcp_put_wheel(m, sizeof m, (int16_t)MAX(-32767, MIN(32767, px)), (int16_t)MAX(-32767, MIN(32767, py))));
}

void srvs_key(srv_session *s, uint16_t code, bool down)
{
    uint8_t m[8];
    if (!s || s->input_state != RMCP_INPUT_OK) return;
    if (down) note_input(s);
    srvs_pointer_flush(s);
    input_send(s, m, rmcp_put_key(m, sizeof m, code, down));
}

rfb_cursor *srvs_take_cursor(srv_session *s)
{
    rfb_cursor *c;
    if (!s) return NULL;
    AcquireSRWLockExclusive(&s->lock);
    c = s->cursor;
    s->cursor = NULL;
    ReleaseSRWLockExclusive(&s->lock);
    return c;
}

/* The codec of the frames being decoded (the server may have fallen back to H.264). */
const char *srvs_codec(srv_session *s)
{
    int c = 0;
    if (!s) return "H.264";
    AcquireSRWLockShared(&s->lock);
    c = s->dec ? vdec_codec(s->dec) : s->codec;
    ReleaseSRWLockShared(&s->lock);
    return c == RMCP_CODEC_HEVC ? "HEVC" : "H.264";
}

/* ---------- step 3: clipboard and audio ---------- */

int srvs_level(srv_session *s) { return s ? (int)s->level : 0; }

/* A small message now, if the session is up with a step-3 server (else at connect, see the thread). */
static void send_now(srv_session *s, uint8_t type, uint8_t v)
{
    uint8_t m[4];
    size_t n = rmcp_put_u8(m, sizeof m, type, v);
    AcquireSRWLockShared(&s->lock);
    if (s->conn && s->level >= RMCP_LEVEL_STEP3) srvlink_send(s->conn, m, n);
    ReleaseSRWLockShared(&s->lock);
}

void srvs_set_clip(srv_session *s, bool on)
{
    if (!s || InterlockedExchange(&s->want_clip, on) == (LONG)on) return;
    send_now(s, RMCP_CLIP_ENABLE, on ? 1 : 0);
}

void srvs_set_audio(srv_session *s, int mode)
{
    if (!s || mode < RMCP_AUDIO_OFF || mode > RMCP_AUDIO_BOTH || InterlockedExchange(&s->want_audio, mode) == mode) return;
    send_now(s, RMCP_AUDIO_SET, (uint8_t)mode);
}

int srvs_audio_state(srv_session *s) { return s ? (int)s->audio_state : -1; }

void srvs_set_transport(srv_session *s, int transport)
{
    uint8_t m[4];
    size_t n;
    if (!s || transport < 0 || transport >= SRVS_TRANSPORTS || InterlockedExchange(&s->transport, transport) == transport) return;
    if (transport == SRVS_TRANSPORT_TCP) {
        InterlockedExchange(&s->udp_stop, 1);    /* the UDP thread ends; the server goes back at a keyframe */
        n = rmcp_put_u8(m, sizeof m, RMCP_UDP_WANT, 0);
    } else if (!s->udp_thread) {
        n = rmcp_put_u8(m, sizeof m, RMCP_UDP_WANT, 1);
    } else {
        return;
    }
    AcquireSRWLockShared(&s->lock);
    if (s->conn && s->level >= RMCP_LEVEL_UDP) srvlink_send(s->conn, m, n);
    ReleaseSRWLockShared(&s->lock);
}

/* Sends the pending Windows clipboards one after the other: offer, then paced chunks. */
static DWORD WINAPI clip_send_thread(void *arg)
{
    srv_session *s = arg;
    uint8_t *m = malloc(RMCP_CLIP_CHUNK + 32);
    for (;;) {
        uint8_t *p, kinds;
        size_t len, n;
        uint32_t seq;
        bool ok = true;
        AcquireSRWLockExclusive(&s->clip_lock);
        p = s->cout_next;
        len = s->cout_len;
        kinds = s->cout_kinds;
        s->cout_next = NULL;
        seq = ++s->cout_seq;
        if (!p || !m || s->stop) {
            s->csending = false;
            ReleaseSRWLockExclusive(&s->clip_lock);
            if (p) { SecureZeroMemory(p, len); free(p); }
            break;
        }
        ReleaseSRWLockExclusive(&s->clip_lock);
        n = rmcp_put_clip_offer(m, RMCP_CLIP_CHUNK + 32, seq, kinds, (uint32_t)len);
        ok = n && input_send(s, m, n);
        for (size_t off = 0; ok && off < len && !s->stop;) {
            size_t cl = MIN(len - off, (size_t)RMCP_CLIP_CHUNK), h = rmcp_put_clip_data_hdr(m, RMCP_CLIP_CHUNK + 32, seq, (uint32_t)off);
            memcpy(m + h, p + off, cl);
            ok = input_send(s, m, h + cl);
            off += cl;
            if (ok && off < len) Sleep(CLIP_PACE_MS);
        }
        LOG("srv: clipboard to the Mac: %zu bytes%s", len, ok ? "" : " (not sent: session closed)");
        SecureZeroMemory(p, len);
        free(p);
    }
    free(m);
    session_unref(s);
    return 0;
}

bool srvs_clip_send(srv_session *s, const uint8_t *payload, size_t n, uint8_t kinds)
{
    uint8_t *copy;
    bool start = false;
    if (!s || !n || n > RMCP_CLIP_MAX_TOTAL || s->level < RMCP_LEVEL_STEP3 || !s->conn) return false;
    if (!(copy = malloc(n))) return false;
    memcpy(copy, payload, n);
    AcquireSRWLockExclusive(&s->clip_lock);
    if (s->cout_next) { SecureZeroMemory(s->cout_next, s->cout_len); free(s->cout_next); }    /* only the newest counts */
    s->cout_next = copy;
    s->cout_len = n;
    s->cout_kinds = kinds;
    if (!s->csending) {
        HANDLE th;
        s->csending = true;
        InterlockedIncrement(&s->refs);
        th = CreateThread(NULL, 0, clip_send_thread, s, 0, NULL);
        if (th) { CloseHandle(th); start = true; }
        else { s->csending = false; InterlockedDecrement(&s->refs); }
    } else {
        start = true;
    }
    ReleaseSRWLockExclusive(&s->clip_lock);
    return start;
}

bool srvs_clip_offer(srv_session *s, uint32_t *seq, uint8_t *kinds)
{
    bool ok;
    if (!s) return false;
    AcquireSRWLockShared(&s->clip_lock);
    ok = s->cin != NULL || s->cin_done;
    *seq = s->cin_seq;
    *kinds = s->cin_kinds;
    ReleaseSRWLockShared(&s->clip_lock);
    return ok;
}

bool srvs_clip_wait(srv_session *s, uint32_t seq, DWORD timeout_ms, uint8_t **data, size_t *len)
{
    ULONGLONG end = GetTickCount64() + timeout_ms;
    bool ok = false;
    if (!s) return false;
    AcquireSRWLockExclusive(&s->clip_lock);
    for (;;) {
        ULONGLONG now = GetTickCount64();
        if (s->cin_seq != seq || !s->cin || s->cin_closed) break;          /* superseded, lost or closed */
        if (s->cin_done) {
            *data = s->cin;
            *len = s->cin_total;
            s->cin = NULL;                 /* the caller owns it now */
            s->cin_total = s->cin_filled = 0;
            ok = true;
            break;
        }
        if (now >= end || !SleepConditionVariableSRW(&s->clip_cv, &s->clip_lock, (DWORD)(end - now), 0)) {
            if (GetTickCount64() >= end) break;
        }
    }
    ReleaseSRWLockExclusive(&s->clip_lock);
    return ok;
}
