#include "net.h"
#include <stdio.h>

#define RBUF_SIZE (256u * 1024u)

bool net_global_init(void)
{
    WSADATA wsa;
    return WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
}

void net_global_cleanup(void) { WSACleanup(); }

int net_last_error(void) { return WSAGetLastError(); }

void net_init(net_conn *c, volatile LONG *abort_flag)
{
    memset(c, 0, sizeof *c);
    c->s = INVALID_SOCKET;
    c->abort_flag = abort_flag;
    InitializeCriticalSection(&c->wlock);
    InitializeCriticalSection(&c->slock);
}

static bool aborted(net_conn *c) { return c->abort_flag && *c->abort_flag; }

static bool try_connect(net_conn *c, const struct addrinfo *ai, int timeout_ms)
{
    SOCKET s = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
    u_long nb = 1;
    int waited = 0;

    if (s == INVALID_SOCKET) return false;
    {
        /*
         * Receive window: 512 KB, set before connect so the window scale fits it. It caps the data
         * the Mac can have on its way: with the old 4 MB, frames pushed faster than a slow link
         * carries queued up for seconds (2026-11-23). 512 KB still covers 44 Mbit/s at 90 ms RTT,
         * and a 1 Gbit LAN at sub-millisecond RTT many times over.
         */
        int rcv = 512 << 10;
        setsockopt(s, SOL_SOCKET, SO_RCVBUF, (const char *)&rcv, sizeof rcv);
    }
    ioctlsocket(s, FIONBIO, &nb);
    if (connect(s, ai->ai_addr, (int)ai->ai_addrlen) != 0 && WSAGetLastError() != WSAEWOULDBLOCK) {
        closesocket(s);
        return false;
    }
    /* Wait in short slices so that a user abort is honoured quickly. */
    for (;;) {
        fd_set wfds, efds;
        struct timeval tv = { 0, 200 * 1000 };
        int r;
        FD_ZERO(&wfds); FD_ZERO(&efds);
        FD_SET(s, &wfds); FD_SET(s, &efds);
        r = select(0, NULL, &wfds, &efds, &tv);
        if (r > 0) {
            int soerr = 0, len = sizeof soerr;
            getsockopt(s, SOL_SOCKET, SO_ERROR, (char *)&soerr, &len);
            if (FD_ISSET(s, &efds) || soerr != 0) {
                closesocket(s);
                WSASetLastError(soerr ? soerr : WSAECONNREFUSED);
                return false;
            }
            break;
        }
        if (r < 0) { closesocket(s); return false; }
        waited += 200;
        if (aborted(c) || waited >= timeout_ms) {
            closesocket(s);
            WSASetLastError(WSAETIMEDOUT);
            return false;
        }
    }
    nb = 0;
    ioctlsocket(s, FIONBIO, &nb);
    {
        BOOL one = TRUE;
        int snd = 512 << 10;
        setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof one);
        setsockopt(s, SOL_SOCKET, SO_KEEPALIVE, (const char *)&one, sizeof one);
        setsockopt(s, SOL_SOCKET, SO_SNDBUF, (const char *)&snd, sizeof snd);
    }
    c->s = s;
    return true;
}

bool net_connect(net_conn *c, const char *host, u16 port, int timeout_ms, char *err, size_t errlen)
{
    struct addrinfo hints, *res = NULL, *ai;
    char portstr[8];
    int rc;

    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    snprintf(portstr, sizeof portstr, "%u", port);
    rc = getaddrinfo(host, portstr, &hints, &res);
    if (rc != 0) {
        snprintf(err, errlen, "Impossibile risolvere \"%s\" (errore %d)", host, rc);
        return false;
    }
    for (ai = res; ai && !aborted(c); ai = ai->ai_next)
        if (try_connect(c, ai, timeout_ms)) break;
    rc = WSAGetLastError();
    freeaddrinfo(res);
    if (c->s == INVALID_SOCKET) {
        snprintf(err, errlen, "Connessione a %s:%u fallita (errore %d)", host, port, rc);
        return false;
    }
    c->rbuf = malloc(RBUF_SIZE);
    if (!c->rbuf) { snprintf(err, errlen, "Memoria insufficiente"); return false; }
    c->rcap = RBUF_SIZE;
    c->rpos = c->rlen = 0;
    return true;
}

void net_set_timeout(net_conn *c, int ms)
{
    DWORD t = (DWORD)ms;
    if (c->s != INVALID_SOCKET)
        setsockopt(c->s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&t, sizeof t);
}

static bool fill(net_conn *c)
{
    int n = recv(c->s, (char *)c->rbuf, (int)c->rcap, 0);
    if (n <= 0) return false;
    c->rpos = 0;
    c->rlen = (size_t)n;
    InterlockedAdd64(&c->bytes_in, n);
    return true;
}

/* Exact read from the raw socket stream. */
static bool raw_read(net_conn *c, void *dst, size_t n)
{
    u8 *d = dst;
    while (n) {
        size_t avail = c->rlen - c->rpos;
        if (avail) {
            size_t k = MIN(avail, n);
            memcpy(d, c->rbuf + c->rpos, k);
            c->rpos += k; d += k; n -= k;
            continue;
        }
        if (n >= c->rcap) {
            /* Large read: bypass the buffer. */
            int chunk = (int)MIN(n, (size_t)(8u << 20));
            int r = recv(c->s, (char *)d, chunk, 0);
            if (r <= 0) return false;
            InterlockedAdd64(&c->bytes_in, r);
            d += r; n -= (size_t)r;
            continue;
        }
        if (!fill(c)) return false;
    }
    return true;
}

static bool rec_fail(net_conn *c, const char *msg)
{
    snprintf(c->rec_err, sizeof c->rec_err, "%s", msg);
    WSASetLastError(WSAECONNABORTED);
    return false;
}

/* Reads, decrypts and authenticates the next record; exposes its body. */
static bool next_record(net_conn *c)
{
    u8 lb[2], mac[20], seq[4];
    size_t len, body;
    if (!raw_read(c, lb, 2)) return false;
    len = rd16(lb);
    if (len < 32 || len > NET_REC_MAX_CT || (len % 16)) return rec_fail(c, "record di lunghezza non valida");
    if (!raw_read(c, c->rec, len)) return false;
    if (!aes_cbc_decrypt(&c->rin.aes, c->rec, len)) return rec_fail(c, "decifratura record fallita");
    wr32(seq, c->rin.seq);
    if (!sha1_2(&c->rin.sha, seq, 4, c->rec, len - 20, mac)) return rec_fail(c, "SHA-1 non disponibile");
    if (!crypto_equal(mac, c->rec + len - 20, 20)) return rec_fail(c, "integrità del record violata");
    c->rin.seq++;
    body = rd16(c->rec);
    if (2 + body + 20 > len) return rec_fail(c, "corpo del record oltre i limiti");
    c->ppos = 2;
    c->pend = 2 + body;
    return true;
}

bool net_read(net_conn *c, void *dst, size_t n)
{
    u8 *d = dst;
    c->consumed += n;
    if (!c->records) return raw_read(c, dst, n);
    while (n) {
        size_t avail = c->pend - c->ppos;
        if (avail) {
            size_t k = MIN(avail, n);
            memcpy(d, c->rec + c->ppos, k);
            c->ppos += k; d += k; n -= k;
            continue;
        }
        if (!next_record(c)) return false;
    }
    return true;
}

bool net_skip(net_conn *c, size_t n)
{
    c->consumed += n;
    while (n) {
        size_t avail = c->records ? c->pend - c->ppos : c->rlen - c->rpos;
        if (avail) {
            size_t k = MIN(avail, n);
            if (c->records) c->ppos += k; else c->rpos += k;
            n -= k;
            continue;
        }
        if (c->records ? !next_record(c) : !fill(c)) return false;
    }
    return true;
}

static bool send_all(net_conn *c, const void *src, size_t n)
{
    const char *p = src;
    while (n) {
        int r = send(c->s, p, (int)MIN(n, (size_t)(1u << 20)), 0);
        if (r <= 0) return false;
        InterlockedAdd64(&c->bytes_out, r);
        p += r; n -= (size_t)r;
    }
    return true;
}

/* Frames one message into records (caller holds wlock). */
static bool send_records(net_conn *c, const u8 *src, size_t n)
{
    do {
        size_t body = MIN(n, (size_t)NET_REC_MAX_BODY);
        size_t filler = (16 - (2 + body + 20) % 16) % 16;
        size_t total = 2 + body + filler + 20;
        u8 *pt = c->wrec + 2, seq[4];
        wr16(c->wrec, (u16)total);
        wr16(pt, (u16)body);
        memcpy(pt + 2, src, body);
        memset(pt + 2 + body, 0, filler);
        wr32(seq, c->rout.seq);
        if (!sha1_2(&c->rout.sha, seq, 4, pt, total - 20, pt + total - 20)) return false;
        if (!aes_cbc_encrypt(&c->rout.aes, pt, total)) return false;
        c->rout.seq++;
        if (!send_all(c, c->wrec, 2 + total)) return false;
        src += body;
        n -= body;
    } while (n);
    return true;
}

bool net_write(net_conn *c, const void *src, size_t n)
{
    bool ok;
    EnterCriticalSection(&c->wlock);
    if (c->s == INVALID_SOCKET) ok = false;
    else if (c->records) ok = send_records(c, src, n);
    else ok = send_all(c, src, n);
    if (ok) InterlockedIncrement64(&c->writes);
    LeaveCriticalSection(&c->wlock);
    return ok;
}

bool net_enable_records(net_conn *c, const u8 key[16], const u8 iv[16])
{
    bool ok;
    EnterCriticalSection(&c->wlock);
    c->rec = malloc(NET_REC_MAX_CT);
    c->wrec = malloc(NET_REC_MAX_CT + 2);
    ok = c->rec && c->wrec &&
         aes_cbc_init(&c->rin.aes, key, iv) && sha1_init(&c->rin.sha) &&
         aes_cbc_init(&c->rout.aes, key, iv) && sha1_init(&c->rout.sha);
    c->rin.seq = c->rout.seq = 0;
    c->ppos = c->pend = 0;
    c->records = ok;
    LeaveCriticalSection(&c->wlock);
    return ok;
}

/*
 * Windows 10 1703+: the kernel's own RTT figures for this connection (SIO_TCP_INFO). MinGW hides
 * TCP_INFO_v0 behind NTDDI_WIN10_RS2, so the documented layout is repeated here.
 */
#define NET_SIO_TCP_INFO _WSAIORW(IOC_VENDOR, 39)
typedef struct net_tcp_info_v0 {
    int State;
    ULONG Mss;
    ULONG64 ConnectionTimeMs;
    BOOLEAN TimestampsEnabled;
    ULONG RttUs, MinRttUs, BytesInFlight, Cwnd, SndWnd, RcvWnd, RcvBuf;
    ULONG64 BytesOut, BytesIn;
    ULONG BytesReordered, BytesRetrans, FastRetrans, DupAcksIn, TimeoutEpisodes;
    UCHAR SynRetrans;
} net_tcp_info_v0;
bool net_rtt(net_conn *c, double *min_ms, double *cur_ms)
{
    DWORD ver = 0, got = 0;
    net_tcp_info_v0 ti;
    bool ok = false;
    EnterCriticalSection(&c->slock);
    if (c->s != INVALID_SOCKET)
        ok = WSAIoctl(c->s, NET_SIO_TCP_INFO, &ver, sizeof ver, &ti, sizeof ti, &got, NULL, NULL) == 0 && got >= sizeof ti;
    LeaveCriticalSection(&c->slock);
    if (!ok) return false;
    *min_ms = ti.MinRttUs / 1000.0;
    *cur_ms = ti.RttUs / 1000.0;
    return true;
}

void net_abort(net_conn *c)
{
    /* On Windows shutdown() alone does not wake a recv() blocked in another thread:
       cancel the pending I/O explicitly. Never takes wlock (a writer may be blocked). */
    EnterCriticalSection(&c->slock);
    if (c->s != INVALID_SOCKET) {
        shutdown(c->s, SD_BOTH);
        CancelIoEx((HANDLE)c->s, NULL);
    }
    LeaveCriticalSection(&c->slock);
}

void net_close(net_conn *c)
{
    /* Close first (fails any blocked writer), then free the record state under wlock. */
    EnterCriticalSection(&c->slock);
    if (c->s != INVALID_SOCKET) { closesocket(c->s); c->s = INVALID_SOCKET; }
    LeaveCriticalSection(&c->slock);
    EnterCriticalSection(&c->wlock);
    c->records = false;
    aes_cbc_free(&c->rin.aes);
    aes_cbc_free(&c->rout.aes);
    sha1_free(&c->rin.sha);
    sha1_free(&c->rout.sha);
    if (c->rec) { secure_zero(c->rec, NET_REC_MAX_CT); free(c->rec); c->rec = NULL; }
    if (c->wrec) { secure_zero(c->wrec, NET_REC_MAX_CT + 2); free(c->wrec); c->wrec = NULL; }
    LeaveCriticalSection(&c->wlock);
    free(c->rbuf);
    c->rbuf = NULL;
    c->rcap = c->rlen = c->rpos = 0;
}

void net_free(net_conn *c)
{
    DeleteCriticalSection(&c->wlock);
    DeleteCriticalSection(&c->slock);
}
