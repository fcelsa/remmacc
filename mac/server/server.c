/*
 * remmaccd listener and sessions: authenticated handshake, pairing, Hello -> ServerInfo (1a);
 * then StartVideo, frame acknowledgements and keyframe requests drive video.m (1b); pointer,
 * wheel and keys go to input.m when the Accessibility permission is granted (1c); Ping/Pong.
 * Step 3: the clipboard (clip.m) and the system audio (audio.m) when the client asks for them,
 * and file transfer (files.c) on a connection of its own that starts with FILES_HELLO.
 * UDP (docs/UDP_TRANSPORT.md): the video may go over udp.c's socket on the same port, with keys
 * from this connection's handshake; the session asks for it (UDP_WANT) and switches (UDP_READY).
 *
 *   - one dual-stack TCP socket on RMCP_PORT; connections only from loopback, private,
 *     link-local, Tailscale (100.64/10) and unique-local IPv6 addresses;
 *   - at most 2 handshakes at once, one session and 2 file-transfer connections at a time;
 *   - a peer that does not complete the Noise handshake within 5 s is dropped. The PSK is chosen
 *     by the initiator's static key: a paired client's long-term PSK, or the pending one-time
 *     pairing secret for an unknown key. The paired clients are read from the keychain once, at
 *     start; a successful pairing stores the client, adds it in memory and consumes the secret;
 *   - every frame length and every message is validated (shared/rmcp.c).
 */
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include "remmaccd.h"
#include "video.h"
#include "input.h"
#include "clip.h"
#include "audio.h"
#include "files.h"
#include "udp.h"

#define HANDSHAKE_MS 5000
#define IDLE_MS 30000
#define MAX_HANDSHAKES 2
#define MAX_FILE_SESSIONS 2
#define MBUF NOISE_MAX_MSG          /* a session's receive buffer: clipboard chunks are 16 KB */

static uint8_t g_priv[32];
/*
 * Paired clients, read from the keychain at start. A connection never waits on the keychain:
 * a new binary (rebuild) makes macOS ask once for each item, and a dialog nobody answers
 * held a connection for 8 s, so the client gave up after 5 (2026-11-27 22:13).
 */
#define MAX_CLIENTS 32
static pthread_mutex_t g_clients_mx = PTHREAD_MUTEX_INITIALIZER;
static uint8_t g_client_pub[MAX_CLIENTS][32], g_client_psk[MAX_CLIENTS][32];
static int g_nclients;
static atomic_int g_handshakes, g_sessions, g_files;

typedef struct conn {
    int fd;
    char peer[64];
    uint8_t rs[32];               /* the client's static key, once the handshake is done */
    bool pairing;                 /* the handshake used the one-time pairing secret */
    noise_cipher tx, rx;
    rmcp_udp_keys ukeys;          /* for the UDP channel, from the handshake hash */
    bool udp_armed;
    pthread_mutex_t send_mx;      /* the session thread and the encoder's thread both send */
    pthread_mutex_t video_mx;     /* `video` replaced (session thread) vs UDP feedback (udp.c's thread) */
    video *video;
    bool input_ok;                /* Accessibility granted: input is injected (step 1c) */
    long input_ignored;           /* input that arrived without the permission, or while locked */
    uint8_t last_buttons;         /* pointer buttons last seen: a change is a click (video_input) */
    /* 1d: the session monitor tells the client when the session state or the displays change */
    pthread_t mon;
    bool mon_running;
    atomic_bool mon_stop;
    atomic_int state;             /* enum rmcp_session, as last seen by the monitor */
    rmcp_info last;               /* what the client was told last (monitor thread only) */
    /* step 3 */
    clip *clip;
    struct actl *audio;           /* the audio thread's control block, created on the first AUDIO_SET */
} conn;

/* ---------- status for the menu bar app (app.m) ----------
 * The app reads a copy of g_st and is told when it changes (from any thread). It can close the
 * current connections and forget a paired client. Lock order: an audio gate, then g_st_mx, then
 * g_clients_mx; never the other way round. */
static pthread_mutex_t g_st_mx = PTHREAD_MUTEX_INITIALIZER;
static rd_status g_st;
static void (*g_observer)(void);
static conn *g_active;                         /* the session's connection (one at a time) */
static struct { conn *c; } g_file_conns[MAX_FILE_SESSIONS + 2];

static void st_changed(void)
{
    void (*fn)(void);
    pthread_mutex_lock(&g_st_mx);
    fn = g_observer;
    pthread_mutex_unlock(&g_st_mx);
    if (fn) fn();
}

#define ST_SET(stmt) do { pthread_mutex_lock(&g_st_mx); stmt; pthread_mutex_unlock(&g_st_mx); st_changed(); } while (0)

void server_set_observer(void (*fn)(void))
{
    pthread_mutex_lock(&g_st_mx);
    g_observer = fn;
    pthread_mutex_unlock(&g_st_mx);
}

void server_get_status(rd_status *st)
{
    pthread_mutex_lock(&g_st_mx);
    *st = g_st;
    pthread_mutex_unlock(&g_st_mx);
}

/* Closes the session and the file transfers: their threads see the socket end and clean up. */
static void shutdown_matching(const uint8_t *pub)
{
    pthread_mutex_lock(&g_st_mx);
    if (g_active && (!pub || !memcmp(g_active->rs, pub, 32))) shutdown(g_active->fd, SHUT_RDWR);
    for (size_t i = 0; i < sizeof g_file_conns / sizeof g_file_conns[0]; i++)
        if (g_file_conns[i].c && (!pub || !memcmp(g_file_conns[i].c->rs, pub, 32))) shutdown(g_file_conns[i].c->fd, SHUT_RDWR);
    pthread_mutex_unlock(&g_st_mx);
}

/* After "Disconnetti il PC" the client would reconnect within seconds: new connections are
   refused for a minute (the PC falls back to Screen Sharing, which is Apple's and not ours). */
#define BLOCK_SECONDS 60
static atomic_long g_block_until;

void server_disconnect(void)
{
    rlog("disconnect asked from the menu: new connections refused for %d s", BLOCK_SECONDS);
    atomic_store(&g_block_until, (long)time(NULL) + BLOCK_SECONDS);
    shutdown_matching(NULL);
}

/* ---------- socket helpers ---------- */

static void set_timeout(int fd, int ms)
{
    struct timeval tv = { ms / 1000, (ms % 1000) * 1000 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
}

static bool read_full(int fd, uint8_t *p, size_t n)
{
    while (n) {
        ssize_t r = recv(fd, p, n, 0);
        if (r <= 0) {
            if (r < 0 && errno == EINTR) continue;
            return false;
        }
        p += r;
        n -= (size_t)r;
    }
    return true;
}

static bool write_full(int fd, const uint8_t *p, size_t n)
{
    while (n) {
        ssize_t r = send(fd, p, n, 0);
        if (r <= 0) {
            if (r < 0 && errno == EINTR) continue;
            return false;
        }
        p += r;
        n -= (size_t)r;
    }
    return true;
}

/* u16be length | bytes */
static bool recv_frame(int fd, uint8_t *buf, size_t cap, size_t *n)
{
    uint8_t h[2];
    if (!read_full(fd, h, 2)) return false;
    *n = (size_t)h[0] << 8 | h[1];
    return *n > 0 && *n <= cap && read_full(fd, buf, *n);
}

static bool send_frame(int fd, const uint8_t *p, size_t n)
{
    uint8_t h[2] = { (uint8_t)(n >> 8), (uint8_t)n };
    return n > 0 && n <= NOISE_MAX_MSG && write_full(fd, h, 2) && write_full(fd, p, n);
}

static bool send_msg(conn *c, const uint8_t *pt, size_t n)
{
    static _Thread_local uint8_t ct[NOISE_MAX_MSG];
    bool ok;
    if (n + NOISE_TAG > NOISE_MAX_MSG) return false;
    pthread_mutex_lock(&c->send_mx);      /* the nonce order must be the wire order */
    ok = noise_encrypt(&c->tx, NULL, 0, pt, n, ct) && send_frame(c->fd, ct, n + NOISE_TAG);
    pthread_mutex_unlock(&c->send_mx);
    return ok;
}

static bool video_send(void *ctx, const uint8_t *m, size_t n) { return send_msg(ctx, m, n); }

/* ---------- audio control (step 3) ----------
 * audio_start can take seconds (Core Audio builds the tap and the aggregate device), and the first
 * time it waits in AudioDeviceStart until the user answers macOS's "System Audio Recording"
 * request. On the session thread that froze everything else: on 2026-11-29 the request held the
 * session for 90 s (no new picture, no pongs) and an ordinary start for 3.5 s. So each session
 * has one audio thread that applies the client's latest AUDIO_SET and reports AUDIO_STATE.
 *
 * The session may end while that thread is still waiting on macOS. The thread then outlives the
 * connection: what it sends goes through the gate below, closed when the session ends, and the
 * last of the two to let go of the control block frees it. */
typedef struct actl {
    pthread_mutex_t mx;           /* want, gen, closed, done, refs */
    pthread_cond_t cv;
    uint8_t want;                 /* the mode the client asked for last */
    uint32_t gen;                 /* bumped by every AUDIO_SET */
    bool closed;                  /* the session is over: stop the audio and end */
    bool done;                    /* the thread has stopped the audio and is ending */
    int refs;                     /* the session and the thread */
    pthread_mutex_t gate_mx;      /* held around every send: no send into a connection that is gone */
    conn *c;                      /* NULL once the session is over */
    char peer[64];
} actl;

static void actl_unref(actl *a)
{
    bool last;
    pthread_mutex_lock(&a->mx);
    last = --a->refs == 0;
    pthread_mutex_unlock(&a->mx);
    if (!last) return;
    pthread_cond_destroy(&a->cv);
    pthread_mutex_destroy(&a->mx);
    pthread_mutex_destroy(&a->gate_mx);
    free(a);
}

static bool actl_send(void *ctx, const uint8_t *m, size_t n)
{
    actl *a = ctx;
    bool ok = false;
    pthread_mutex_lock(&a->gate_mx);
    if (a->c) ok = send_msg(a->c, m, n);
    pthread_mutex_unlock(&a->gate_mx);
    return ok;
}

static void *audio_thread(void *arg)
{
    actl *a = arg;
    audio *cur = NULL;
    uint32_t seen = 0;
    pthread_mutex_lock(&a->mx);
    for (;;) {
        uint8_t mode, st = RMCP_AUDIO_STOPPED, m[8];
        size_t n;
        while (!a->closed && a->gen == seen) pthread_cond_wait(&a->cv, &a->mx);
        if (a->closed) break;
        seen = a->gen;
        mode = a->want;
        pthread_mutex_unlock(&a->mx);
        if (cur) { audio_stop(cur); cur = NULL; }
        if (mode != RMCP_AUDIO_OFF) cur = audio_start(mode, actl_send, a, a->peer, &st);
        n = rmcp_put_u8(m, sizeof m, RMCP_AUDIO_STATE, st);
        actl_send(a, m, n);       /* a newer request is applied on the next turn */
        pthread_mutex_lock(&a->gate_mx);
        if (a->c) ST_SET(g_st.audio = st == RMCP_AUDIO_RUNNING);     /* not after the session's end */
        pthread_mutex_unlock(&a->gate_mx);
        pthread_mutex_lock(&a->mx);
    }
    pthread_mutex_unlock(&a->mx);
    if (cur) audio_stop(cur);     /* the Mac's sound is back */
    pthread_mutex_lock(&a->mx);
    a->done = true;
    pthread_cond_broadcast(&a->cv);
    pthread_mutex_unlock(&a->mx);
    actl_unref(a);
    return NULL;
}

/* Session thread: apply mode asynchronously. false only when the thread cannot be created. */
static bool actl_set(conn *c, actl **pa, uint8_t mode)
{
    actl *a = *pa;
    if (!a) {
        pthread_t th;
        if (mode == RMCP_AUDIO_OFF) {          /* nothing running: answer at once */
            uint8_t m[8];
            size_t n = rmcp_put_u8(m, sizeof m, RMCP_AUDIO_STATE, RMCP_AUDIO_STOPPED);
            return send_msg(c, m, n);
        }
        if (!(a = calloc(1, sizeof *a))) return false;
        pthread_mutex_init(&a->mx, NULL);
        pthread_cond_init(&a->cv, NULL);
        pthread_mutex_init(&a->gate_mx, NULL);
        a->c = c;
        a->refs = 2;
        snprintf(a->peer, sizeof a->peer, "%s", c->peer);
        if (pthread_create(&th, NULL, audio_thread, a) != 0) {
            a->refs = 1;
            actl_unref(a);
            return false;
        }
        pthread_detach(th);
        *pa = a;
    }
    pthread_mutex_lock(&a->mx);
    a->want = mode;
    a->gen++;
    pthread_cond_signal(&a->cv);
    pthread_mutex_unlock(&a->mx);
    return true;
}

/* Session end: close the gate, ask the thread to stop the audio, wait a little for it to finish
   (the usual case), and otherwise leave it to finish on its own. */
static void actl_end(actl *a)
{
    struct timespec ts;
    bool done;
    if (!a) return;
    pthread_mutex_lock(&a->gate_mx);
    a->c = NULL;                  /* from here on nothing is sent into this connection */
    pthread_mutex_unlock(&a->gate_mx);
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += 5;
    pthread_mutex_lock(&a->mx);
    a->closed = true;
    pthread_cond_broadcast(&a->cv);
    while (!a->done && pthread_cond_timedwait(&a->cv, &a->mx, &ts) == 0) {}
    done = a->done;
    pthread_mutex_unlock(&a->mx);
    if (!done) rlog("%s: audio still starting (waiting for macOS?): it stops by itself when macOS answers", a->peer);
    actl_unref(a);
}

static bool recv_msg(conn *c, uint8_t *pt, size_t cap, size_t *n)
{
    static _Thread_local uint8_t ct[NOISE_MAX_MSG];
    size_t len;
    if (!recv_frame(c->fd, ct, sizeof ct, &len) || len < NOISE_TAG || len - NOISE_TAG > cap) return false;
    if (!noise_decrypt(&c->rx, NULL, 0, ct, len, pt)) return false;
    *n = len - NOISE_TAG;
    return true;
}

/* ---------- who may connect ---------- */

static bool allowed_v4(uint32_t a)    /* host byte order */
{
    return (a >> 24) == 127 || (a >> 24) == 10 || (a >> 20) == (172u << 4 | 1) || (a >> 16) == (192u << 8 | 168) ||
           (a >> 16) == (169u << 8 | 254) || (a >> 22) == (100u << 2 | 1);    /* 100.64.0.0/10: Tailscale */
}

static bool allowed(const struct sockaddr_storage *ss, char *text, size_t cap)
{
    if (ss->ss_family == AF_INET) {
        const struct sockaddr_in *s4 = (const struct sockaddr_in *)ss;
        inet_ntop(AF_INET, &s4->sin_addr, text, (socklen_t)cap);
        return allowed_v4(ntohl(s4->sin_addr.s_addr));
    }
    if (ss->ss_family == AF_INET6) {
        const struct sockaddr_in6 *s6 = (const struct sockaddr_in6 *)ss;
        const uint8_t *b = s6->sin6_addr.s6_addr;
        inet_ntop(AF_INET6, &s6->sin6_addr, text, (socklen_t)cap);
        if (IN6_IS_ADDR_V4MAPPED(&s6->sin6_addr))
            return allowed_v4((uint32_t)b[12] << 24 | (uint32_t)b[13] << 16 | (uint32_t)b[14] << 8 | b[15]);
        return IN6_IS_ADDR_LOOPBACK(&s6->sin6_addr) || (b[0] == 0xfe && (b[1] & 0xc0) == 0x80) ||   /* fe80::/10 */
               (b[0] & 0xfe) == 0xfc;                                                                 /* fc00::/7 */
    }
    snprintf(text, cap, "?");
    return false;
}

bool server_addr_allowed(const struct sockaddr_storage *ss)
{
    char text[64];
    return allowed(ss, text, sizeof text);
}

/* ---------- handshake ---------- */

static bool psk_for(void *ctx, const uint8_t rs[32], uint8_t psk[32])
{
    conn *c = ctx;
    bool found = false;
    pthread_mutex_lock(&g_clients_mx);
    for (int i = 0; i < g_nclients; i++) {
        uint8_t d = 0;
        for (int k = 0; k < 32; k++) d |= g_client_pub[i][k] ^ rs[k];
        if (!d && !found) {
            memcpy(psk, g_client_psk[i], 32);
            found = true;
        }
    }
    pthread_mutex_unlock(&g_clients_mx);
    if (found) return true;
    if (store_pairing_get(psk)) {
        c->pairing = true;
        return true;
    }
    rlog("%s: unknown client key and no pairing pending: refused", c->peer);
    return false;
}

static bool handshake(conn *c, uint8_t rs[32])
{
    noise_hs hs;
    uint8_t buf[512], pl[64], hash[32];
    size_t n, pn;
    bool ok;
    noise_init(&hs, false, (const uint8_t *)RMCP_PROLOGUE, sizeof RMCP_PROLOGUE - 1, g_priv);
    noise_set_psk_fn(&hs, psk_for, c);
    ok = recv_frame(c->fd, buf, sizeof buf, &n) && noise_read(&hs, buf, n, pl, sizeof pl, &pn) &&
         noise_write(&hs, NULL, 0, buf, sizeof buf, &n) && send_frame(c->fd, buf, n) &&
         recv_frame(c->fd, buf, sizeof buf, &n) && noise_read(&hs, buf, n, pl, sizeof pl, &pn);
    if (ok) {
        memcpy(rs, hs.rs, 32);
        ok = noise_split(&hs, &c->tx, &c->rx, hash);
        if (ok) rmcp_udp_keys_derive(hash, &c->ukeys);
    }
    noise_wipe_hs(&hs);
    if (ok && c->pairing) {
        uint8_t ltk[32];
        rmcp_long_term_psk(hash, ltk);
        ok = store_client_add(rs, ltk);
        if (ok) {
            int i;
            pthread_mutex_lock(&g_clients_mx);
            for (i = 0; i < g_nclients && memcmp(g_client_pub[i], rs, 32); i++) {}
            if (i < MAX_CLIENTS) {                 /* a client pairing again replaces its old PSK */
                memcpy(g_client_pub[i], rs, 32);
                memcpy(g_client_psk[i], ltk, 32);
                if (i == g_nclients) g_nclients++;
            }
            pthread_mutex_unlock(&g_clients_mx);
        }
        nc_wipe(ltk, sizeof ltk);
        if (ok) {
            store_pairing_clear();
            rlog("%s: client paired (key %02x%02x%02x%02x...), the pairing string is used up", c->peer, rs[0], rs[1], rs[2], rs[3]);
        }
    }
    nc_wipe(hash, sizeof hash);
    return ok;
}

/* ---------- paired clients, for the menu ---------- */

int server_clients(rd_client *out, int max)
{
    int n;
    pthread_mutex_lock(&g_clients_mx);
    n = g_nclients < max ? g_nclients : max;
    for (int i = 0; i < n; i++) memcpy(out[i].pub, g_client_pub[i], 32);
    pthread_mutex_unlock(&g_clients_mx);
    for (int i = 0; i < n; i++)          /* names: keychain attributes only, never the secret */
        if (!store_client_name(out[i].pub, out[i].name, sizeof out[i].name)) out[i].name[0] = 0;
    return n;
}

/* Forgets one paired client: out of memory and the keychain, and its connections are closed. */
bool server_forget(const uint8_t pub[32])
{
    bool found = false;
    pthread_mutex_lock(&g_clients_mx);
    for (int i = 0; i < g_nclients; i++) {
        if (memcmp(g_client_pub[i], pub, 32)) continue;
        g_nclients--;
        memcpy(g_client_pub[i], g_client_pub[g_nclients], 32);
        memcpy(g_client_psk[i], g_client_psk[g_nclients], 32);
        nc_wipe(g_client_psk[g_nclients], 32);
        found = true;
        break;
    }
    pthread_mutex_unlock(&g_clients_mx);
    store_client_forget(pub);
    shutdown_matching(pub);
    rlog("paired client %02x%02x%02x%02x... forgotten from the menu", pub[0], pub[1], pub[2], pub[3]);
    st_changed();
    return found;
}

typedef struct name_job { uint8_t pub[32]; char name[RMCP_MAX_NAME + 1]; } name_job;

/* The keychain may ask (a new binary): never on a connection's thread. */
static void *name_thread(void *arg)
{
    name_job *j = arg;
    store_client_set_name(j->pub, j->name);
    free(j);
    st_changed();
    return NULL;
}

static void remember_name(const uint8_t pub[32], const char *name)
{
    pthread_t th;
    name_job *j = calloc(1, sizeof *j);
    if (!j) return;
    memcpy(j->pub, pub, 32);
    snprintf(j->name, sizeof j->name, "%s", name);
    if (pthread_create(&th, NULL, name_thread, j) != 0) { free(j); return; }
    pthread_detach(th);
}

/* ---------- session monitor (1d) ---------- */

static bool info_differs(const rmcp_info *a, const rmcp_info *b)
{
    if (a->session != b->session || a->ndisplays != b->ndisplays) return true;
    for (int i = 0; i < a->ndisplays; i++)
        if (a->displays[i].id != b->displays[i].id || a->displays[i].w != b->displays[i].w ||
            a->displays[i].h != b->displays[i].h || a->displays[i].main != b->displays[i].main)
            return true;
    return false;
}

/*
 * Once a second: the GUI session state (active, locked, another user) and the displays. A change
 * goes to the client as a new ServerInfo: at the lock screen it switches to Screen Sharing (the
 * password field takes no injected keys, and capture shows nothing useful), and back after it.
 */
static void *monitor_thread(void *arg)
{
    conn *c = arg;
    while (!atomic_load(&c->mon_stop)) {
        rmcp_info now;
        for (int i = 0; i < 10 && !atomic_load(&c->mon_stop); i++) usleep(100000);
        if (atomic_load(&c->mon_stop)) break;
        sysinfo_fill(&now);
        atomic_store(&c->state, now.session);
        if (info_differs(&now, &c->last)) {
            uint8_t m[1024];
            size_t n = rmcp_put_info(m, sizeof m, &now);
            static const char *const names[3] = { "active", "locked", "no user at the console" };
            rlog("%s: session %s, %d display(s): told the client", c->peer, names[now.session < 3 ? now.session : 0],
                 now.ndisplays);
            c->last = now;
            if (!n || !send_msg(c, m, n)) break;
        }
    }
    return NULL;
}

/* ---------- session ---------- */

/* hello: the connection's first message, already read. */
/* Replaces the session's video (session thread): the old one is stopped once no UDP feedback can
   reach it any more. */
static void set_video(conn *c, video *v)
{
    video *old;
    pthread_mutex_lock(&c->video_mx);
    old = c->video;
    c->video = v;
    pthread_mutex_unlock(&c->video_mx);
    if (old) video_stop(old);
}

/* udp.c's receive thread: the client's feedback on the frames sent over UDP. */
static void udp_feedback(void *ctx, const uint8_t *m, size_t n)
{
    conn *c = ctx;
    pthread_mutex_lock(&c->video_mx);
    if (c->video) video_udp_feedback(c->video, m, n);
    pthread_mutex_unlock(&c->video_mx);
}

static void session(conn *c, const uint8_t *hello, size_t hn)
{
    uint8_t *m = malloc(MBUF);
    size_t n;
    uint16_t ver;
    char name[RMCP_MAX_NAME + 1];
    rmcp_info info;
    if (!m) return;
    if (!rmcp_get_hello(hello, hn, &ver, name)) {
        rlog("%s: no valid Hello", c->peer);
        free(m);
        return;
    }
    if (ver != RMCP_VERSION) {
        rlog("%s: client protocol version %u, server %u", c->peer, ver, RMCP_VERSION);
        n = rmcp_put_bye(m, MBUF, RMCP_BYE_VERSION);
        send_msg(c, m, n);
        free(m);
        return;
    }
    sysinfo_fill(&info);
    n = rmcp_put_info(m, MBUF, &info);
    if (!n || !send_msg(c, m, n)) { free(m); return; }
    rlog("%s: session with \"%s\": %d display(s), session state %u", c->peer, name, info.ndisplays, info.session);
    remember_name(c->rs, name);
    ST_SET((g_active = c, g_st.session = true, g_st.video = g_st.input = g_st.audio = g_st.clip = false,
            snprintf(g_st.client, sizeof g_st.client, "%s", name), snprintf(g_st.peer, sizeof g_st.peer, "%s", c->peer)));
    set_timeout(c->fd, IDLE_MS);
    video_session_begin();
    c->last = info;
    atomic_store(&c->state, info.session);
    atomic_store(&c->mon_stop, false);
    c->mon_running = pthread_create(&c->mon, NULL, monitor_thread, c) == 0;
    for (;;) {
        uint64_t v;
        if (!recv_msg(c, m, MBUF, &n) || n == 0) break;
        if (m[0] == RMCP_PING && rmcp_get_u64(m, n, RMCP_PING, &v)) {
            n = rmcp_put_u64(m, MBUF, RMCP_PONG, v);
            if (!send_msg(c, m, n)) break;
            /* the client pings every 2 s: the moment to notice a permission granted meanwhile */
            if (c->video && !c->input_ok && input_allowed(false)) {
                c->input_ok = true;
                ST_SET(g_st.input = true);
                rlog("%s: Accessibility permission granted: input through the server", c->peer);
                n = rmcp_put_u8(m, MBUF, RMCP_INPUT_STATE, RMCP_INPUT_OK);
                if (!send_msg(c, m, n)) break;
            }
        } else if (m[0] == RMCP_START_VIDEO) {
            rmcp_start st;
            uint8_t reason;
            char err[256];
            if (!rmcp_get_start(m, n, &st)) {
                rlog("%s: invalid StartVideo", c->peer);
                break;
            }
            set_video(c, NULL);
            set_video(c, video_start(&st, video_send, c, &reason, err, sizeof err));
            ST_SET(g_st.video = c->video != NULL);
            if (!c->video) {
                rlog("%s: video: %s", c->peer, err);
                n = rmcp_put_bye(m, MBUF, reason);
                send_msg(c, m, n);
                break;
            }
            {
                bool was = c->input_ok;
                c->input_ok = input_allowed(true);
                ST_SET(g_st.input = c->input_ok);
                if (c->input_ok != was || !was)
                    rlog("%s: input %s", c->peer, c->input_ok ? "through the server" : "refused: no Accessibility permission");
                n = rmcp_put_u8(m, MBUF, RMCP_INPUT_STATE, c->input_ok ? RMCP_INPUT_OK : RMCP_INPUT_NO_PERMISSION);
                if (!send_msg(c, m, n)) break;
            }
            if (udp_active()) video_transport(c->video, true);    /* a restart stays on UDP */
        } else if (m[0] == RMCP_UDP_WANT) {
            uint8_t on;
            if (!rmcp_get_u8(m, n, RMCP_UDP_WANT, &on) || on > 1) break;
            if (on && !udp_port()) {
                rlog("%s: the client asked for UDP, not available here: video over TCP", c->peer);
            } else if (on) {
                udp_arm(&c->ukeys, udp_feedback, c);
                c->udp_armed = true;
                n = rmcp_put_udp_offer(m, MBUF, udp_port());
                if (!send_msg(c, m, n)) break;
            } else if (c->udp_armed) {
                udp_set_active(false);
                if (c->video) video_transport(c->video, false);
                rlog("%s: the client gave UDP up: video over TCP", c->peer);
            }
        } else if (m[0] == RMCP_UDP_READY && n == 1) {
            if (c->udp_armed && udp_peer()) {
                udp_set_active(true);
                if (c->video) video_transport(c->video, true);
                rlog("%s: video over UDP", c->peer);
            } else {
                rlog("%s: UDP ready, but no verified packet came here: video over TCP", c->peer);
            }
        } else if (m[0] == RMCP_POINTER || m[0] == RMCP_WHEEL || m[0] == RMCP_KEY) {
            rmcp_pointer p = { 0, 0, 0, 0 };
            int16_t dx = 0, dy = 0;
            uint16_t code = 0;
            bool down = false;
            bool ok = m[0] == RMCP_POINTER ? rmcp_get_pointer(m, n, &p)
                    : m[0] == RMCP_WHEEL ? rmcp_get_wheel(m, n, &dx, &dy) : rmcp_get_key(m, n, &code, &down);
            if (!ok) {
                rlog("%s: invalid input message (type %u): closing", c->peer, m[0]);
                break;
            }
            if (c->video)                    /* a key press, a click or the wheel: a picture is expected */
                video_input(c->video, (m[0] == RMCP_KEY && down) || m[0] == RMCP_WHEEL ||
                                      (m[0] == RMCP_POINTER && p.buttons != c->last_buttons));
            if (m[0] == RMCP_POINTER) c->last_buttons = p.buttons;
            if (!c->video || !c->input_ok || atomic_load(&c->state) != RMCP_SESSION_ACTIVE) {
                c->input_ignored++;          /* only while the client sees the screen, with the permission, unlocked */
            } else if (m[0] == RMCP_POINTER) {
                input_pointer(&p);
            } else if (m[0] == RMCP_WHEEL) {
                input_wheel(dx, dy);
            } else {
                input_key(code, down);
            }
        } else if (m[0] == RMCP_FRAME_ACK) {
            uint32_t frame, dec;
            if (!rmcp_get_ack(m, n, &frame, &dec)) break;
            if (c->video) video_ack(c->video, frame, dec);
        } else if (m[0] == RMCP_STOP_VIDEO && n == 1) {
            if (c->input_ok) input_release_all();
            if (c->video) {
                set_video(c, NULL);
                rlog("%s: video stopped by the client (session kept)", c->peer);
            }
            ST_SET(g_st.video = false);
        } else if (m[0] == RMCP_CLIP_ENABLE) {
            uint8_t on;
            if (!rmcp_get_u8(m, n, RMCP_CLIP_ENABLE, &on) || on > 1) break;
            if (on && !c->clip) c->clip = clip_start(video_send, c, c->peer);
            else if (!on && c->clip) { clip_stop(c->clip); c->clip = NULL; }
            ST_SET(g_st.clip = c->clip != NULL);
        } else if (m[0] == RMCP_CLIP_OFFER || m[0] == RMCP_CLIP_DATA) {
            if (c->clip && !clip_receive(c->clip, m, n)) {
                rlog("%s: invalid clipboard message: closing", c->peer);
                break;
            }
        } else if (m[0] == RMCP_AUDIO_SET) {
            uint8_t mode;
            if (!rmcp_get_u8(m, n, RMCP_AUDIO_SET, &mode) || mode > RMCP_AUDIO_BOTH) break;
            if (!actl_set(c, &c->audio, mode)) {      /* AUDIO_STATE follows from the audio thread */
                n = rmcp_put_u8(m, MBUF, RMCP_AUDIO_STATE, RMCP_AUDIO_FAILED);
                if (!send_msg(c, m, n)) break;
            }
        } else if (m[0] == RMCP_KEYFRAME_REQ && n == 1) {
            if (c->video) video_keyframe(c->video);
        } else if (m[0] == RMCP_BYE) {
            break;
        } else {
            rlog("%s: unexpected message type %u: closing", c->peer, m[0]);
            n = rmcp_put_bye(m, MBUF, RMCP_BYE_PROTOCOL);
            send_msg(c, m, n);
            break;
        }
    }
    if (c->mon_running) {
        atomic_store(&c->mon_stop, true);
        pthread_join(c->mon, NULL);
        c->mon_running = false;
    }
    if (c->clip) { clip_stop(c->clip); c->clip = NULL; }
    actl_end(c->audio);           /* the Mac's sound is back (or will be, once macOS answers) */
    c->audio = NULL;
    if (c->input_ok) input_release_all();
    if (c->input_ignored) rlog("%s: %ld input message(s) ignored (no video or no permission)", c->peer, c->input_ignored);
    if (c->udp_armed) {           /* no feedback reaches the video after this */
        udp_disarm();
        c->udp_armed = false;
    }
    set_video(c, NULL);
    ST_SET((g_active = NULL, g_st.session = g_st.video = g_st.input = g_st.audio = g_st.clip = false,
            g_st.client[0] = g_st.peer[0] = 0));
    rlog("%s: session ended", c->peer);
    free(m);
}

/* ---------- file transfer connection (step 3) ---------- */

static bool files_recv(void *ctx, uint8_t *buf, size_t cap, size_t *n) { return recv_msg(ctx, buf, cap, n); }

static void files_conn(conn *c, const uint8_t *hello, size_t hn)
{
    uint8_t m[1024];
    size_t n;
    uint16_t ver;
    char name[RMCP_MAX_NAME + 1];
    rmcp_info info;
    if (!rmcp_get_files_hello(hello, hn, &ver, name)) { rlog("%s: invalid file-transfer hello", c->peer); return; }
    if (ver != RMCP_VERSION) {
        n = rmcp_put_bye(m, sizeof m, RMCP_BYE_VERSION);
        send_msg(c, m, n);
        return;
    }
    if (atomic_fetch_add(&g_files, 1) >= MAX_FILE_SESSIONS) {
        atomic_fetch_sub(&g_files, 1);
        rlog("%s: too many file-transfer connections: busy", c->peer);
        n = rmcp_put_bye(m, sizeof m, RMCP_BYE_BUSY);
        send_msg(c, m, n);
        return;
    }
    sysinfo_fill(&info);
    n = rmcp_put_info(m, sizeof m, &info);
    if (n && send_msg(c, m, n)) {
        size_t slot = SIZE_MAX;
        pthread_mutex_lock(&g_st_mx);
        for (size_t i = 0; i < sizeof g_file_conns / sizeof g_file_conns[0] && slot == SIZE_MAX; i++)
            if (!g_file_conns[i].c) { g_file_conns[i].c = c; slot = i; }
        g_st.files++;
        pthread_mutex_unlock(&g_st_mx);
        st_changed();
        set_timeout(c->fd, IDLE_MS);        /* the client pings every 10 s */
        files_session(c, video_send, files_recv, rlog, c->peer);
        pthread_mutex_lock(&g_st_mx);
        if (slot != SIZE_MAX) g_file_conns[slot].c = NULL;
        g_st.files--;
        pthread_mutex_unlock(&g_st_mx);
        st_changed();
    }
    atomic_fetch_sub(&g_files, 1);
}

static void *conn_thread(void *arg)
{
    conn *c = arg;
    uint8_t rs[32];
    int one = 1;
    setsockopt(c->fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    setsockopt(c->fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
    set_timeout(c->fd, HANDSHAKE_MS);
    {
        /* `remmaccd status` only checks that the port answers: a connection closed before sending
           anything is not a failed handshake (it was logged as one on 2026-11-25). */
        uint8_t b;
        if (recv(c->fd, &b, 1, MSG_PEEK) == 0) {
            atomic_fetch_sub(&g_handshakes, 1);
            goto out;
        }
    }
    if (!handshake(c, rs)) {
        atomic_fetch_sub(&g_handshakes, 1);
        rlog("%s: handshake failed", c->peer);
    } else {
        uint8_t first[1024];
        size_t fn;
        atomic_fetch_sub(&g_handshakes, 1);
        memcpy(c->rs, rs, 32);
        if (!recv_msg(c, first, sizeof first, &fn) || fn == 0) {
            rlog("%s: no valid Hello", c->peer);
        } else if (first[0] == RMCP_FILES_HELLO) {
            files_conn(c, first, fn);
        } else {
            if (atomic_fetch_add(&g_sessions, 1) > 0) {
                uint8_t m[8];
                size_t n = rmcp_put_bye(m, sizeof m, RMCP_BYE_BUSY);
                rlog("%s: another session is active: busy", c->peer);
                send_msg(c, m, n);
            } else {
                session(c, first, fn);
            }
            atomic_fetch_sub(&g_sessions, 1);
        }
    }
out:
    nc_wipe(&c->tx, sizeof c->tx);
    nc_wipe(&c->rx, sizeof c->rx);
    nc_wipe(&c->ukeys, sizeof c->ukeys);
    close(c->fd);
    pthread_mutex_destroy(&c->send_mx);
    pthread_mutex_destroy(&c->video_mx);
    free(c);
    return NULL;
}

int server_run(void)
{
    int fd, one = 1, zero = 0;
    struct sockaddr_in6 a;
    signal(SIGPIPE, SIG_IGN);
    if (!store_server_key(g_priv, true)) {
        rlog("cannot load or create the server key (keychain)");
        ST_SET(snprintf(g_st.error, sizeof g_st.error, "chiave del server non leggibile dal portachiavi"));
        return 1;
    }
    {
        uint8_t pub[32];
        nc_x25519_pub(g_priv, pub);       /* the same fingerprint as `remmaccd status`: a change shows in the log */
        rlog("server key %02x%02x%02x%02x-%02x%02x%02x%02x", pub[0], pub[1], pub[2], pub[3], pub[4], pub[5], pub[6], pub[7]);
    }
    fd = socket(AF_INET6, SOCK_STREAM, 0);
    if (fd < 0) { rlog("socket: %s", strerror(errno)); return 1; }
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &zero, sizeof zero);
    memset(&a, 0, sizeof a);
    a.sin6_family = AF_INET6;
    a.sin6_port = htons(RMCP_PORT);
    a.sin6_addr = in6addr_any;
    /* A handover (the app opened from Finder giving way to the login agent, or a restart after a
       rebuild) can leave the old instance on the port for a moment: wait up to 15 s for it. */
    for (int tries = 0;; tries++) {
        if (bind(fd, (struct sockaddr *)&a, sizeof a) == 0 && listen(fd, 8) == 0) break;
        if (errno != EADDRINUSE || tries >= 15) {
            int e = errno;
            rlog("cannot listen on port %d: %s", RMCP_PORT, strerror(e));
            ST_SET(snprintf(g_st.error, sizeof g_st.error, "porta %d non disponibile (%s)", RMCP_PORT, strerror(e)));
            close(fd);
            return 1;
        }
        if (tries == 0) rlog("port %d still in use (an older instance closing?): waiting", RMCP_PORT);
        sleep(1);
    }
    pthread_mutex_lock(&g_clients_mx);
    g_nclients = store_client_load(g_client_pub, g_client_psk, MAX_CLIENTS);
    pthread_mutex_unlock(&g_clients_mx);
    rlog("listening on port %d, %d paired client(s) loaded", RMCP_PORT, g_nclients);
    ST_SET((g_st.listening = true, g_st.error[0] = 0));
    udp_init();
    for (;;) {
        struct sockaddr_storage ss;
        socklen_t sl = sizeof ss;
        char text[64];
        pthread_t th;
        conn *c;
        int cfd = accept(fd, (struct sockaddr *)&ss, &sl);
        if (cfd < 0) {
            if (errno != EINTR) rlog("accept: %s", strerror(errno));
            continue;
        }
        if (!allowed(&ss, text, sizeof text)) {
            rlog("%s: not a private, link-local or Tailscale address: closed", text);
            close(cfd);
            continue;
        }
        if ((long)time(NULL) < atomic_load(&g_block_until)) {
            rlog("%s: refused (disconnected from the menu less than %d s ago)", text, BLOCK_SECONDS);
            close(cfd);
            continue;
        }
        if (atomic_fetch_add(&g_handshakes, 1) >= MAX_HANDSHAKES) {
            atomic_fetch_sub(&g_handshakes, 1);
            rlog("%s: too many handshakes in progress: closed", text);
            close(cfd);
            continue;
        }
        c = calloc(1, sizeof *c);
        if (!c) { atomic_fetch_sub(&g_handshakes, 1); close(cfd); continue; }
        c->fd = cfd;
        pthread_mutex_init(&c->send_mx, NULL);
        pthread_mutex_init(&c->video_mx, NULL);
        snprintf(c->peer, sizeof c->peer, "%s", text);
        if (pthread_create(&th, NULL, conn_thread, c) != 0) {
            atomic_fetch_sub(&g_handshakes, 1);
            close(cfd);
            free(c);
            continue;
        }
        pthread_detach(th);
    }
}
