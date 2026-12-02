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

static DWORD WINAPI session_thread(void *arg)
{
    srv_session *s = arg;
    rmcp_info info;
    srv_conn *c;
    vdec *dec;
    uint32_t cur = 0;
    size_t total = 0, filled = 0;
    bool assembling = false;
    double last_key_req = -1e9, st_t0, dec_ms = 0, rtt_ms = 0;
    long st_frames = 0, st_bytes = 0, st_keys = 0, st_refines = 0;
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
                double t0, dt;
                int r, fc = (v.flags & RMCP_VF_HEVC) ? RMCP_CODEC_HEVC : RMCP_CODEC_H264;
                if (fc != vdec_codec(dec) && (v.flags & RMCP_VF_KEY)) {
                    /* the server encodes another codec (it fell back to H.264, or we asked): follow it */
                    vdec *nd = vdec_create(s->dev, fc, err, sizeof err), *old;
                    if (!nd) { snprintf(s->err, sizeof s->err, "decoder: %s", err); break; }
                    LOG("srv: the server sends %s: decoder switched", fc == RMCP_CODEC_HEVC ? "HEVC" : "H.264");
                    AcquireSRWLockExclusive(&s->lock);
                    old = s->dec;
                    s->dec = dec = nd;
                    ReleaseSRWLockExclusive(&s->lock);
                    vdec_destroy(old);
                }
                t0 = now_ms();
                r = vdec_decode(dec, s->frame, total, (int64_t)cur * 333333, v.w, v.h);
                uint8_t m[16];
                size_t an;
                dt = now_ms() - t0;
                assembling = false;
                an = rmcp_put_ack(m, sizeof m, cur, (uint32_t)(dt * 1000.0));
                srvlink_send(c, m, an);
                st_frames++;
                st_bytes += (long)total;
                st_keys += (v.flags & RMCP_VF_KEY) != 0;
                st_refines += (v.flags & RMCP_VF_REFINE) != 0;
                dec_ms += dt;
                if (fc == RMCP_CODEC_HEVC && (v.flags & RMCP_VF_KEY))
                    s->hevc_bad = r < 0 ? s->hevc_bad + 1 : 0;
                if (s->hevc_bad >= 2 && s->codec == RMCP_CODEC_HEVC) {
                    /* the HEVC decoder does not work here (no extension, or this GPU refuses the size) */
                    LOG("srv: HEVC frames do not decode on this PC: asking for H.264");
                    s->codec = RMCP_CODEC_H264;
                    s->hevc_bad = 0;
                    send_start(s, c);
                } else if (r < 0 && t0 - last_key_req > KEY_REQ_MS) {
                    uint8_t k = RMCP_KEYFRAME_REQ;
                    LOG("srv: frame %u not decodable: asking for a keyframe", cur);
                    srvlink_send(c, &k, 1);
                    last_key_req = t0;
                }
                if (r == 1 && !(v.flags & RMCP_VF_REFINE)) {
                    /* input -> first new picture: only a frame that started arriving after the input */
                    LONG64 in = s->lat_in_us;
                    if (in && s->frame_t0 * 1000.0 >= (double)in && InterlockedCompareExchange64(&s->lat_in_us, 0, in) == in) {
                        float ms = (float)(now_ms() - (double)in / 1000.0);
                        s->lat[s->lat_n++ % LAT_N] = ms;
                        s->lat_all[s->lat_all_n++ % LAT_N] = ms;
                    }
                }
                if (r == 1 && !s->suspended) s->hold = false;      /* a picture from after the resume */
                if (r == 1 && !s->hold && InterlockedExchange(&s->posted, 1) == 0) post(s, SRVS_EV_FRAME);
            }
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
            char lt[96];
            lat_text(s->lat, MIN(s->lat_n, LAT_N), lt, sizeof lt);
            s->lat_n = 0;
            LOG("srv: %.1f fps, %.2f Mbit/s, %ld keyframe(s), %ld refinement(s), decode %.1f ms per frame, "
                "ping %.0f ms (behind the video), input -> new picture %s",
                st_frames / secs, st_bytes * 8.0 / 1e6 / secs, st_keys, st_refines, st_frames ? dec_ms / st_frames : 0.0, rtt_ms, lt);
            st_frames = st_bytes = st_keys = st_refines = 0;
            dec_ms = 0;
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
                        bool video, HWND hwnd, UINT msg, uint32_t id)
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
    InitializeSRWLock(&s->lock);
    InitializeSRWLock(&s->clip_lock);
    InitializeConditionVariable(&s->clip_cv);
    s->refs = 2;
    s->input_state = -1;
    s->audio_state = -1;
    s->thread = CreateThread(NULL, 0, session_thread, s, 0, NULL);
    if (!s->thread) {
        ID3D11Device_Release(dev);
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
