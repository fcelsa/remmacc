/*
 * remmaccd UDP media channel (see udp.h and docs/UDP_TRANSPORT.md). Two threads: one reads the
 * socket, one sends the queue at the paced rate. Everything shared is under g_mx; the feedback
 * callback runs without it (it queues retransmissions through udp_send).
 */
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include "remmaccd.h"
#include "udp.h"

#define QUEUE_MAX (4u << 20)     /* bytes of video fragments waiting to be paced out */
#define URGENT_MAX 1024          /* retransmissions and hello acks waiting */
#define BUCKET_PACKETS 4         /* the pacer may send this many packets back to back */
#define PING_MS 500.0            /* a U_PING when nothing else went out for this long (video over UDP) */
#define MIN_RATE 50000.0         /* bytes/s */

typedef struct pkt {
    struct pkt *next;
    uint8_t type;
    bool urgent;
    uint16_t n;
    uint8_t pt[];
} pkt;

static int g_fd = -1;
static uint16_t g_port;
static pthread_mutex_t g_mx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cv = PTHREAD_COND_INITIALIZER;      /* the sender: something to send */
static pthread_cond_t g_fb_cv = PTHREAD_COND_INITIALIZER;   /* udp_disarm: no feedback call runs */

static bool g_armed, g_have_peer, g_active;
static rmcp_udp_keys g_keys;
static uint64_t g_tx_counter;    /* never reset while the same keys are in use: a nonce is never reused */
static uint64_t g_counter_id;    /* the session id g_tx_counter belongs to */
static rmcp_replay g_replay;
static struct sockaddr_storage g_peer;
static socklen_t g_peer_len;
static udp_feedback_fn g_fb;
static void *g_fb_ctx;
static int g_fb_running;

static pkt *g_uq, *g_uq_tail, *g_q, *g_q_tail;
static size_t g_q_bytes;
static int g_uq_n;
static double g_rate = 250000.0, g_tokens, g_fill_ms;
static double g_last_tx_ms, g_last_rx_ms;
/* for the log at the end of a session */
static long g_st_sent, g_st_sent_bytes, g_st_errors, g_st_received, g_st_rejected, g_st_dropped;

static double now_ms(void) { return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e6; }

static void addr_text(const struct sockaddr_storage *ss, char *t, size_t cap)
{
    char a[INET6_ADDRSTRLEN] = "?";
    unsigned port = 0;
    if (ss->ss_family == AF_INET6) {
        const struct sockaddr_in6 *s6 = (const struct sockaddr_in6 *)ss;
        inet_ntop(AF_INET6, &s6->sin6_addr, a, sizeof a);
        port = ntohs(s6->sin6_port);
    } else if (ss->ss_family == AF_INET) {
        const struct sockaddr_in *s4 = (const struct sockaddr_in *)ss;
        inet_ntop(AF_INET, &s4->sin_addr, a, sizeof a);
        port = ntohs(s4->sin_port);
    }
    snprintf(t, cap, "%s port %u", a, port);
}

static bool same_addr(const struct sockaddr_storage *a, socklen_t al, const struct sockaddr_storage *b, socklen_t bl)
{
    return al == bl && !memcmp(a, b, al);
}

static void free_list(pkt **head, pkt **tail)
{
    for (pkt *p = *head, *nx; p; p = nx) {
        nx = p->next;
        free(p);
    }
    *head = *tail = NULL;
}

static void flush_locked(void)
{
    for (pkt *p = g_q; p; p = p->next) g_st_dropped++;
    free_list(&g_q, &g_q_tail);
    free_list(&g_uq, &g_uq_tail);
    g_q_bytes = 0;
    g_uq_n = 0;
}

static bool enqueue_locked(uint8_t type, const uint8_t *pt, size_t n, bool urgent)
{
    pkt *p;
    if (!g_armed || !g_have_peer || n > RMCP_UDP_MAX_PT) return false;
    if (urgent ? g_uq_n >= URGENT_MAX : g_q_bytes + n > QUEUE_MAX) {
        g_st_dropped++;
        return false;
    }
    p = malloc(sizeof *p + n);
    if (!p) return false;
    p->next = NULL;
    p->type = type;
    p->urgent = urgent;
    p->n = (uint16_t)n;
    if (n) memcpy(p->pt, pt, n);
    if (urgent) {
        if (g_uq_tail) g_uq_tail->next = p; else g_uq = p;
        g_uq_tail = p;
        g_uq_n++;
    } else {
        if (g_q_tail) g_q_tail->next = p; else g_q = p;
        g_q_tail = p;
        g_q_bytes += n;
    }
    pthread_cond_signal(&g_cv);
    return true;
}

/* ---------- receiving ---------- */

static void *recv_thread(void *arg)
{
    static uint8_t d[RMCP_UDP_MAX + 64], pt[RMCP_UDP_MAX];
    (void)arg;
    for (;;) {
        struct sockaddr_storage ss;
        socklen_t sl = sizeof ss;
        uint8_t type;
        uint64_t id, counter;
        size_t pn;
        ssize_t n = recvfrom(g_fd, d, sizeof d, 0, (struct sockaddr *)&ss, &sl);
        if (n < 0) {
            if (errno != EINTR) usleep(10000);
            continue;
        }
        /* nothing from an address the TCP listener would refuse, nothing that does not verify */
        if (!server_addr_allowed(&ss) || !rmcp_udp_peek(d, (size_t)n, &type, &id, &counter)) {
            pthread_mutex_lock(&g_mx);
            g_st_rejected++;
            pthread_mutex_unlock(&g_mx);
            continue;
        }
        pthread_mutex_lock(&g_mx);
        if (!g_armed || id != g_keys.id || !rmcp_replay_check(&g_replay, counter) ||
            !rmcp_udp_open(g_keys.c2s, d, (size_t)n, pt, &pn)) {
            g_st_rejected++;
            pthread_mutex_unlock(&g_mx);
            continue;
        }
        rmcp_replay_accept(&g_replay, counter);
        g_st_received++;
        g_last_rx_ms = now_ms();
        if (!g_have_peer || !same_addr(&g_peer, g_peer_len, &ss, sl)) {
            char t[96];
            addr_text(&ss, t, sizeof t);
            rlog("udp: client %s %s", g_have_peer ? "moved to" : "at", t);   /* only ever after a verified packet */
            g_peer = ss;
            g_peer_len = sl;
            g_have_peer = true;
        }
        if (type == RMCP_U_HELLO && pn == 4) {
            enqueue_locked(RMCP_U_HELLO_ACK, pt, 4, true);         /* the client's sequence number back */
        } else if (type == RMCP_U_FEEDBACK && g_fb) {
            udp_feedback_fn fb = g_fb;
            void *ctx = g_fb_ctx;
            g_fb_running++;
            pthread_mutex_unlock(&g_mx);
            fb(ctx, pt, pn);
            pthread_mutex_lock(&g_mx);
            if (--g_fb_running == 0) pthread_cond_broadcast(&g_fb_cv);
        }
        pthread_mutex_unlock(&g_mx);
    }
    return NULL;
}

/* ---------- sending, paced ---------- */

static void wait_ms(double ms)
{
    struct timespec ts;
    if (ms < 0.2) ms = 0.2;
    ts.tv_sec = (time_t)(ms / 1000.0);
    ts.tv_nsec = (long)((ms - ts.tv_sec * 1000.0) * 1e6);
    pthread_cond_timedwait_relative_np(&g_cv, &g_mx, &ts);
}

static void *send_thread(void *arg)
{
    static uint8_t out[RMCP_UDP_MAX];
    static const uint8_t none[1];
    (void)arg;
    pthread_mutex_lock(&g_mx);
    for (;;) {
        double t = now_ms(), cap = BUCKET_PACKETS * (double)RMCP_UDP_MAX;
        pkt *p = NULL;
        bool ping = false;
        size_t len;
        struct sockaddr_storage to;
        socklen_t tl;
        if (!g_armed || !g_have_peer) {
            wait_ms(1000);
            continue;
        }
        g_tokens += (t - g_fill_ms) * g_rate / 1000.0;
        if (g_tokens > cap) g_tokens = cap;
        g_fill_ms = t;
        if (g_uq) {                                    /* retransmissions first, whatever the bucket says */
            p = g_uq;
            g_uq = p->next;
            if (!g_uq) g_uq_tail = NULL;
            g_uq_n--;
        } else if (g_q) {
            double need = g_q->n + RMCP_UDP_HDR + NOISE_TAG;
            if (g_tokens < need) {
                wait_ms((need - g_tokens) * 1000.0 / g_rate);
                continue;
            }
            p = g_q;
            g_q = p->next;
            if (!g_q) g_q_tail = NULL;
            g_q_bytes -= p->n;
        } else if (g_active && t - g_last_tx_ms >= PING_MS) {
            ping = true;
        } else {
            wait_ms(g_active ? PING_MS - (t - g_last_tx_ms) : 1000);
            continue;
        }
        len = rmcp_udp_seal(g_keys.s2c, ping ? RMCP_U_PING : p->type, g_keys.id, g_tx_counter++,
                            ping || !p->n ? none : p->pt, ping ? 0 : p->n, out);
        g_tokens -= (double)len;
        g_last_tx_ms = t;
        to = g_peer;
        tl = g_peer_len;
        pthread_mutex_unlock(&g_mx);
        free(p);
        if (len) {
            ssize_t r = sendto(g_fd, out, len, 0, (struct sockaddr *)&to, tl);
            pthread_mutex_lock(&g_mx);
            if (r == (ssize_t)len) {
                g_st_sent++;
                g_st_sent_bytes += (long)len;
            } else {
                g_st_errors++;
            }
        } else {
            pthread_mutex_lock(&g_mx);
        }
    }
    return NULL;
}

/* ---------- public ---------- */

bool udp_init(void)
{
    int zero = 0, buf = 1 << 20;
    struct sockaddr_in6 a;
    pthread_t th;
    g_fd = socket(AF_INET6, SOCK_DGRAM, 0);
    if (g_fd < 0) {
        rlog("udp: socket: %s: video over TCP only", strerror(errno));
        return false;
    }
    setsockopt(g_fd, IPPROTO_IPV6, IPV6_V6ONLY, &zero, sizeof zero);
    setsockopt(g_fd, SOL_SOCKET, SO_SNDBUF, &buf, sizeof buf);
    buf = 256 << 10;
    setsockopt(g_fd, SOL_SOCKET, SO_RCVBUF, &buf, sizeof buf);
    memset(&a, 0, sizeof a);
    a.sin6_family = AF_INET6;
    a.sin6_port = htons(RMCP_PORT);
    a.sin6_addr = in6addr_any;
    for (int tries = 0;; tries++) {          /* an older instance may still hold the port for a moment */
        if (bind(g_fd, (struct sockaddr *)&a, sizeof a) == 0) break;
        if (errno != EADDRINUSE || tries >= 5) {
            rlog("udp: cannot bind port %d: %s: video over TCP only", RMCP_PORT, strerror(errno));
            close(g_fd);
            g_fd = -1;
            return false;
        }
        sleep(1);
    }
    if (pthread_create(&th, NULL, recv_thread, NULL) != 0) goto fail;
    pthread_detach(th);
    if (pthread_create(&th, NULL, send_thread, NULL) != 0) goto fail;    /* the receiver idles: harmless */
    pthread_detach(th);
    g_port = RMCP_PORT;
    rlog("udp: listening on port %d", RMCP_PORT);
    return true;
fail:
    rlog("udp: cannot start its threads: video over TCP only");
    return false;
}

uint16_t udp_port(void) { return g_port; }

void udp_arm(const rmcp_udp_keys *k, udp_feedback_fn fb, void *ctx)
{
    pthread_mutex_lock(&g_mx);
    if (!g_armed || g_keys.id != k->id) {
        g_keys = *k;
        memset(&g_replay, 0, sizeof g_replay);
        g_have_peer = g_active = false;
        if (g_counter_id != k->id) {           /* new keys: a fresh counter; the same keys: carry on */
            g_counter_id = k->id;
            g_tx_counter = 0;
        }
        flush_locked();
        g_st_sent = g_st_sent_bytes = g_st_errors = g_st_received = g_st_rejected = g_st_dropped = 0;
        g_last_rx_ms = 0;
        g_tokens = 0;
        g_fill_ms = g_last_tx_ms = now_ms();
    }
    g_fb = fb;
    g_fb_ctx = ctx;
    g_armed = true;
    pthread_mutex_unlock(&g_mx);
}

void udp_disarm(void)
{
    pthread_mutex_lock(&g_mx);
    if (g_armed && (g_st_sent || g_st_received))
        rlog("udp: %ld packet(s) sent (%ld KB, %ld error(s), %ld dropped from the queue), %ld received, %ld refused",
             g_st_sent, g_st_sent_bytes / 1024, g_st_errors, g_st_dropped, g_st_received, g_st_rejected);
    g_armed = g_have_peer = g_active = false;
    flush_locked();
    nc_wipe(&g_keys, sizeof g_keys);
    g_fb = NULL;
    g_fb_ctx = NULL;
    while (g_fb_running > 0) pthread_cond_wait(&g_fb_cv, &g_mx);
    pthread_mutex_unlock(&g_mx);
}

bool udp_peer(void)
{
    bool r;
    pthread_mutex_lock(&g_mx);
    r = g_armed && g_have_peer;
    pthread_mutex_unlock(&g_mx);
    return r;
}

void udp_set_active(bool on)
{
    pthread_mutex_lock(&g_mx);
    g_active = on && g_armed && g_have_peer;
    if (g_active) g_last_tx_ms = now_ms();
    pthread_cond_signal(&g_cv);
    pthread_mutex_unlock(&g_mx);
}

bool udp_active(void)
{
    bool r;
    pthread_mutex_lock(&g_mx);
    r = g_active;
    pthread_mutex_unlock(&g_mx);
    return r;
}

bool udp_send(uint8_t type, const uint8_t *pt, size_t n, bool urgent)
{
    bool r;
    pthread_mutex_lock(&g_mx);
    r = enqueue_locked(type, pt, n, urgent);
    pthread_mutex_unlock(&g_mx);
    return r;
}

void udp_flush(void)
{
    pthread_mutex_lock(&g_mx);
    flush_locked();
    pthread_mutex_unlock(&g_mx);
}

void udp_set_rate(double bytes_per_s)
{
    pthread_mutex_lock(&g_mx);
    g_rate = bytes_per_s < MIN_RATE ? MIN_RATE : bytes_per_s;
    pthread_mutex_unlock(&g_mx);
}

double udp_last_rx_ms(void)
{
    double r;
    pthread_mutex_lock(&g_mx);
    r = g_last_rx_ms;
    pthread_mutex_unlock(&g_mx);
    return r;
}
