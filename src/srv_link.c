/* remmacc server, client side: pairing, handshake, records (see srv_link.h and docs/SERVER_STEP1.md). */
#include "srv_link.h"
#include "net.h"
#include "noise.h"
#include <wincrypt.h>
#include <dpapi.h>
#include <stdio.h>

#define REG_ROOT L"Software\\remmacc"
#define REG_SERVERS REG_ROOT L"\\Servers"
#define TIMEOUT_MS 5000
#define CONNECT_MS 2000

/* ---------- storage ---------- */

static bool dpapi(bool protect, const BYTE *in, DWORD n, DATA_BLOB *out)
{
    DATA_BLOB src = { n, (BYTE *)in };
    return protect ? CryptProtectData(&src, L"remmacc", NULL, NULL, NULL, CRYPTPROTECT_UI_FORBIDDEN, out) != 0
                   : CryptUnprotectData(&src, NULL, NULL, NULL, NULL, CRYPTPROTECT_UI_FORBIDDEN, out) != 0;
}

static bool reg_read(const wchar_t *path, const wchar_t *name, BYTE *buf, DWORD cap, DWORD *n)
{
    HKEY k;
    DWORD type = 0;
    LSTATUS st;
    *n = cap;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, path, 0, KEY_READ, &k) != ERROR_SUCCESS) return false;
    st = RegQueryValueExW(k, name, NULL, &type, buf, n);
    RegCloseKey(k);
    return st == ERROR_SUCCESS && type == REG_BINARY;
}

static bool reg_write(const wchar_t *path, const wchar_t *name, const BYTE *buf, DWORD n)
{
    HKEY k;
    LSTATUS st;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, path, 0, NULL, 0, KEY_WRITE, NULL, &k, NULL) != ERROR_SUCCESS) return false;
    st = RegSetValueExW(k, name, 0, REG_BINARY, buf, n);
    RegCloseKey(k);
    return st == ERROR_SUCCESS;
}

/* A DPAPI-protected 32-byte secret. */
static bool secret_load(const wchar_t *path, const wchar_t *name, uint8_t out[32])
{
    BYTE buf[1024];
    DWORD n;
    DATA_BLOB plain = { 0, NULL };
    bool ok = reg_read(path, name, buf, sizeof buf, &n) && dpapi(false, buf, n, &plain) && plain.cbData == 32;
    if (ok) memcpy(out, plain.pbData, 32);
    if (plain.pbData) {
        SecureZeroMemory(plain.pbData, plain.cbData);
        LocalFree(plain.pbData);
    }
    return ok;
}

static bool secret_save(const wchar_t *path, const wchar_t *name, const uint8_t in[32])
{
    DATA_BLOB blob = { 0, NULL };
    bool ok = dpapi(true, in, 32, &blob) && reg_write(path, name, blob.pbData, blob.cbData);
    if (blob.pbData) LocalFree(blob.pbData);
    return ok;
}

static bool client_key(uint8_t priv[32])
{
    if (secret_load(REG_ROOT, L"ServerClientKey", priv)) return true;
    return nc_random(priv, 32) && secret_save(REG_ROOT, L"ServerClientKey", priv);
}

/* HKCU\Software\remmacc\Servers\<host>; backslashes in a host name cannot reach the registry path. */
static bool server_path(const char *host, wchar_t *out, size_t cap)
{
    wchar_t h[256];
    if (!host[0] || strchr(host, '\\') || !MultiByteToWideChar(CP_UTF8, 0, host, -1, h, (int)ARRAY_LEN(h))) return false;
    return _snwprintf(out, cap, L"%ls\\%ls", REG_SERVERS, h) > 0;
}

bool srvlink_paired(const char *host)
{
    wchar_t path[320];
    BYTE pub[32];
    DWORD n;
    return server_path(host, path, ARRAY_LEN(path)) && reg_read(path, L"Pub", pub, sizeof pub, &n) && n == 32;
}

bool srvlink_forget(const char *host)
{
    wchar_t path[320];
    return server_path(host, path, ARRAY_LEN(path)) && RegDeleteKeyW(HKEY_CURRENT_USER, path) == ERROR_SUCCESS;
}

/* ---------- wire ---------- */

struct srv_conn {
    net_conn conn;
    volatile LONG abort;
    noise_cipher tx, rx;
    rmcp_udp_keys ukeys;               /* for the UDP channel, from the handshake hash */
    CRITICAL_SECTION send_cs;          /* the nonce order must be the wire order */
    uint8_t rbuf[NOISE_MAX_MSG];       /* one received record (ciphertext) */
    uint8_t sbuf[NOISE_MAX_MSG];       /* one record being sent */
};

static bool send_frame(net_conn *c, const uint8_t *p, size_t n)
{
    uint8_t h[2] = { (uint8_t)(n >> 8), (uint8_t)n };
    return n > 0 && n <= NOISE_MAX_MSG && net_write(c, h, 2) && net_write(c, p, n);
}

static bool recv_frame(net_conn *c, uint8_t *buf, size_t cap, size_t *n)
{
    uint8_t h[2];
    if (!net_read(c, h, 2)) return false;
    *n = (size_t)h[0] << 8 | h[1];
    return *n > 0 && *n <= cap && net_read(c, buf, *n);
}

bool srvlink_send(srv_conn *l, const uint8_t *m, size_t n)
{
    bool ok;
    if (n + NOISE_TAG > NOISE_MAX_MSG) return false;
    EnterCriticalSection(&l->send_cs);
    ok = noise_encrypt(&l->tx, NULL, 0, m, n, l->sbuf) && send_frame(&l->conn, l->sbuf, n + NOISE_TAG);
    LeaveCriticalSection(&l->send_cs);
    return ok;
}

bool srvlink_recv(srv_conn *l, uint8_t *m, size_t cap, size_t *n)
{
    size_t len;
    if (!recv_frame(&l->conn, l->rbuf, sizeof l->rbuf, &len) || len < NOISE_TAG || len - NOISE_TAG > cap) return false;
    if (!noise_decrypt(&l->rx, NULL, 0, l->rbuf, len, m)) return false;
    *n = len - NOISE_TAG;
    return true;
}

void srvlink_set_timeout(srv_conn *l, int ms) { net_set_timeout(&l->conn, ms); }

void srvlink_abort(srv_conn *l)
{
    InterlockedExchange(&l->abort, 1);
    net_abort(&l->conn);
}

void srvlink_close(srv_conn *l)
{
    if (!l) return;
    net_close(&l->conn);
    net_free(&l->conn);
    DeleteCriticalSection(&l->send_cs);
    SecureZeroMemory(l, sizeof *l);
    free(l);
}

/* ---------- connection: handshake, pinned key, Hello / ServerInfo ---------- */

static srv_conn *link_open(const char *host, const char *pairing, bool files, rmcp_info *info, bool *paired_now, char *err, size_t errlen)
{
    srv_conn *l;
    noise_hs hs;
    uint8_t priv[32], server_pub[32], psk[32], buf[512], pl[64], hash[32];
    size_t n, pn;
    wchar_t path[320];
    bool ok = false;

    *paired_now = false;
    err[0] = 0;
    if (!server_path(host, path, ARRAY_LEN(path))) { snprintf(err, errlen, "indirizzo non valido"); return NULL; }
    if (pairing) {
        if (!rmcp_pairing_parse(pairing, server_pub, psk)) { snprintf(err, errlen, "stringa di abbinamento non valida"); return NULL; }
    } else {
        DWORD pn32;
        if (!reg_read(path, L"Pub", server_pub, sizeof server_pub, &pn32) || pn32 != 32 || !secret_load(path, L"Ltk", psk)) {
            snprintf(err, errlen, "server non abbinato");
            return NULL;
        }
    }
    l = calloc(1, sizeof *l);
    if (!l) { snprintf(err, errlen, "memoria insufficiente"); SecureZeroMemory(psk, sizeof psk); return NULL; }
    InitializeCriticalSection(&l->send_cs);
    net_init(&l->conn, &l->abort);
    memset(&hs, 0, sizeof hs);
    if (!client_key(priv)) { snprintf(err, errlen, "chiave del client non disponibile"); goto done; }
    if (!net_connect(&l->conn, host, RMCP_PORT, CONNECT_MS, err, errlen)) {
        snprintf(err, errlen, "il server non risponde sulla porta %d", RMCP_PORT);
        goto done;
    }
    net_set_timeout(&l->conn, TIMEOUT_MS);

    noise_init(&hs, true, (const uint8_t *)RMCP_PROLOGUE, sizeof RMCP_PROLOGUE - 1, priv);
    noise_set_psk(&hs, psk);
    if (!noise_write(&hs, NULL, 0, buf, sizeof buf, &n) || !send_frame(&l->conn, buf, n) ||
        !recv_frame(&l->conn, buf, sizeof buf, &n) || !noise_read(&hs, buf, n, pl, sizeof pl, &pn)) {
        snprintf(err, errlen, "handshake non riuscito");
        goto done;
    }
    /* The server's static key must be the pinned one (or the one in the pairing string). */
    if (memcmp(hs.rs, server_pub, 32) != 0) {
        snprintf(err, errlen, "la chiave del server non corrisponde a quella abbinata: connessione rifiutata. Se sul Mac il server ha davvero una chiave nuova (remmaccd status), abbinalo di nuovo");
        goto done;
    }
    if (!noise_write(&hs, NULL, 0, buf, sizeof buf, &n) || !send_frame(&l->conn, buf, n) ||
        !noise_split(&hs, &l->tx, &l->rx, hash)) {
        snprintf(err, errlen, "handshake non riuscito");
        goto done;
    }
    rmcp_udp_keys_derive(hash, &l->ukeys);
    {
        char name[RMCP_MAX_NAME + 1] = "PC";
        wchar_t wn[64];
        DWORD wl = ARRAY_LEN(wn);
        if (GetComputerNameW(wn, &wl)) WideCharToMultiByte(CP_UTF8, 0, wn, -1, name, sizeof name, NULL, NULL);
        n = files ? rmcp_put_files_hello(buf, sizeof buf, name) : rmcp_put_hello(buf, sizeof buf, name);
    }
    /* The server refuses a wrong PSK when it reads message 3, so its first answer is the proof. */
    {
        ULONGLONG t0 = GetTickCount64();
        if (!n || !srvlink_send(l, buf, n) || !srvlink_recv(l, buf, sizeof buf, &n)) {
            /* No answer in time is not a refusal: a refusing server closes at once (2026-11-27: the
               server waited 8 s on a keychain dialog for the new binary, and this said "revoked"). */
            if (GetTickCount64() - t0 >= TIMEOUT_MS - 250)
                snprintf(err, errlen, "il server non ha risposto entro %d s (sul Mac c'è una richiesta del portachiavi "
                                      "per remmaccd? scegli Consenti sempre)", TIMEOUT_MS / 1000);
            else
                snprintf(err, errlen, pairing ? "abbinamento rifiutato dal server (stringa scaduta o già usata?)"
                                              : "il server ha rifiutato il client (abbinamento revocato?)");
            goto done;
        }
    }
    if (n >= 2 && buf[0] == RMCP_BYE) {
        snprintf(err, errlen, buf[1] == RMCP_BYE_BUSY ? "il server ha già una sessione attiva"
                            : buf[1] == RMCP_BYE_VERSION ? "versione del protocollo diversa" : "chiuso dal server");
        goto done;
    }
    if (!rmcp_get_info(buf, n, info)) {
        snprintf(err, errlen, "risposta del server non valida");
        goto done;
    }
    if (pairing) {
        uint8_t ltk[32];
        rmcp_long_term_psk(hash, ltk);
        ok = reg_write(path, L"Pub", server_pub, 32) && secret_save(path, L"Ltk", ltk);
        SecureZeroMemory(ltk, sizeof ltk);
        if (!ok) {
            snprintf(err, errlen, "abbinamento riuscito ma non salvato nel registro");
            goto done;
        }
        *paired_now = true;
    }
    ok = true;

done:
    noise_wipe_hs(&hs);
    SecureZeroMemory(priv, sizeof priv);
    SecureZeroMemory(psk, sizeof psk);
    SecureZeroMemory(hash, sizeof hash);
    if (!ok) {
        srvlink_close(l);
        return NULL;
    }
    return l;
}

bool srvlink_check(const char *host, const char *pairing, rmcp_info *info, bool *paired_now, char *err, size_t errlen)
{
    uint8_t m[8];
    size_t n;
    srv_conn *l = link_open(host, pairing, false, info, paired_now, err, errlen);
    if (!l) return false;
    n = rmcp_put_bye(m, sizeof m, RMCP_BYE_NORMAL);
    srvlink_send(l, m, n);
    srvlink_close(l);
    return true;
}

srv_conn *srvlink_connect(const char *host, rmcp_info *info, char *err, size_t errlen)
{
    bool paired_now;
    return link_open(host, NULL, false, info, &paired_now, err, errlen);
}

srv_conn *srvlink_connect_files(const char *host, rmcp_info *info, char *err, size_t errlen)
{
    bool paired_now;
    return link_open(host, NULL, true, info, &paired_now, err, errlen);
}

/* ---------- UDP channel ---------- */

#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif

struct srv_udp {
    SOCKET s;
    rmcp_udp_keys k;
    CRITICAL_SECTION send_cs;          /* one counter per datagram, never reused */
    uint64_t counter;
    rmcp_replay replay;                /* receiving thread only */
    volatile LONG refused;
    uint8_t rbuf[RMCP_UDP_MAX + 64];
};

srv_udp *srvlink_udp_open(srv_conn *l, uint16_t port, char *err, size_t errlen)
{
    struct sockaddr_storage ss;
    int sl = sizeof ss, buf = 1 << 20;
    BOOL off = FALSE;
    DWORD ret = 0;
    srv_udp *u;
    if (!port || getpeername(l->conn.s, (struct sockaddr *)&ss, &sl) != 0) {
        snprintf(err, errlen, "indirizzo del server non disponibile");
        return NULL;
    }
    if (ss.ss_family == AF_INET) ((struct sockaddr_in *)&ss)->sin_port = htons(port);
    else if (ss.ss_family == AF_INET6) ((struct sockaddr_in6 *)&ss)->sin6_port = htons(port);
    else { snprintf(err, errlen, "famiglia di indirizzi non gestita"); return NULL; }
    u = calloc(1, sizeof *u);
    if (!u) { snprintf(err, errlen, "memoria insufficiente"); return NULL; }
    u->s = socket(ss.ss_family, SOCK_DGRAM, IPPROTO_UDP);
    if (u->s == INVALID_SOCKET) {
        snprintf(err, errlen, "socket UDP: errore %d", WSAGetLastError());
        free(u);
        return NULL;
    }
    /* an ICMP "port unreachable" would otherwise fail the next receive with WSAECONNRESET */
    WSAIoctl(u->s, SIO_UDP_CONNRESET, &off, sizeof off, NULL, 0, &ret, NULL, NULL);
    setsockopt(u->s, SOL_SOCKET, SO_RCVBUF, (const char *)&buf, sizeof buf);
    /* connected: the system passes only datagrams from the server's address and port */
    if (connect(u->s, (struct sockaddr *)&ss, sl) != 0) {
        snprintf(err, errlen, "connect UDP: errore %d", WSAGetLastError());
        closesocket(u->s);
        free(u);
        return NULL;
    }
    u->k = l->ukeys;
    InitializeCriticalSection(&u->send_cs);
    return u;
}

bool srvlink_udp_send(srv_udp *u, uint8_t type, const uint8_t *pt, size_t n)
{
    static const uint8_t none[1];
    uint8_t out[RMCP_UDP_MAX];
    size_t len;
    bool ok;
    EnterCriticalSection(&u->send_cs);
    len = rmcp_udp_seal(u->k.c2s, type, u->k.id, u->counter++, n ? pt : none, n, out);
    ok = len && send(u->s, (const char *)out, (int)len, 0) == (int)len;
    LeaveCriticalSection(&u->send_cs);
    return ok;
}

int srvlink_udp_recv(srv_udp *u, int timeout_ms, uint8_t *type, uint8_t *pt, size_t *n)
{
    fd_set rd;
    struct timeval tv = { timeout_ms / 1000, (timeout_ms % 1000) * 1000 };
    uint64_t id, counter;
    int r;
    FD_ZERO(&rd);
    FD_SET(u->s, &rd);
    r = select(0, &rd, NULL, NULL, &tv);
    if (r < 0) return -1;
    if (r == 0) return 0;
    r = recv(u->s, (char *)u->rbuf, sizeof u->rbuf, 0);
    if (r < 0) {
        int e = WSAGetLastError();
        return e == WSAECONNRESET || e == WSAEMSGSIZE || e == WSAEWOULDBLOCK ? 0 : -1;
    }
    if (!rmcp_udp_peek(u->rbuf, (size_t)r, type, &id, &counter) || id != u->k.id || !rmcp_replay_check(&u->replay, counter) ||
        !rmcp_udp_open(u->k.s2c, u->rbuf, (size_t)r, pt, n)) {
        InterlockedIncrement(&u->refused);
        return 0;
    }
    rmcp_replay_accept(&u->replay, counter);
    return 1;
}

long srvlink_udp_refused(srv_udp *u) { return u ? u->refused : 0; }

void srvlink_udp_close(srv_udp *u)
{
    if (!u) return;
    closesocket(u->s);
    DeleteCriticalSection(&u->send_cs);
    SecureZeroMemory(u, sizeof *u);
    free(u);
}
