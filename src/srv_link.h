/*
 * The remmacc server on the Mac, client side: pairing, a verified handshake with the pinned key,
 * and the encrypted records the session (srv_session.c) runs on. Blocking calls: run them on a
 * worker thread.
 *
 * Stored in HKCU\Software\remmacc:
 *   ServerClientKey          this PC's X25519 static private key, DPAPI-protected (user scope);
 *   Servers\<host>  Pub      the paired server's static public key (pinned);
 *                   Ltk      the long-term PSK agreed at pairing, DPAPI-protected.
 */
#ifndef REMMACC_SRV_LINK_H
#define REMMACC_SRV_LINK_H
#include "common.h"
#include "rmcp.h"

bool srvlink_paired(const char *host);
/*
 * Connects to host:RMCP_PORT, runs the Noise handshake (pairing with `pairing` if given, else the
 * stored pairing), sends Hello and reads ServerInfo. On a first pairing the server's key and the
 * long-term PSK are stored. *paired_now is set on success of a pairing.
 */
bool srvlink_check(const char *host, const char *pairing, rmcp_info *info, bool *paired_now, char *err, size_t errlen);
bool srvlink_forget(const char *host);

/*
 * A session that stays open (step 1b): handshake with the stored pairing, Hello, ServerInfo.
 * srvlink_recv on one thread; srvlink_send from any thread (serialised); srvlink_abort from any
 * thread unblocks a pending receive; srvlink_close after the receiving thread is done.
 */
typedef struct srv_conn srv_conn;
srv_conn *srvlink_connect(const char *host, rmcp_info *info, char *err, size_t errlen);
/* The same for a file-transfer connection (step 3): FILES_HELLO instead of HELLO. */
srv_conn *srvlink_connect_files(const char *host, rmcp_info *info, char *err, size_t errlen);
bool srvlink_send(srv_conn *l, const uint8_t *m, size_t n);
bool srvlink_recv(srv_conn *l, uint8_t *m, size_t cap, size_t *n);
void srvlink_set_timeout(srv_conn *l, int ms);       /* 0 = none */
void srvlink_abort(srv_conn *l);
void srvlink_close(srv_conn *l);

/*
 * The UDP channel of a session (docs/UDP_TRANSPORT.md): a datagram socket connected to the
 * session's server address at the port it offered, with keys from this connection's handshake.
 * Only datagrams that verify (session id, replay window, AES-GCM) are returned. srvlink_udp_recv
 * on one thread; srvlink_udp_send from any thread; srvlink_udp_close after both are done.
 */
typedef struct srv_udp srv_udp;
srv_udp *srvlink_udp_open(srv_conn *l, uint16_t port, char *err, size_t errlen);
bool srvlink_udp_send(srv_udp *u, uint8_t type, const uint8_t *pt, size_t n);
/* 1: a verified datagram; 0: nothing within timeout_ms (or one that did not verify); -1: error */
int srvlink_udp_recv(srv_udp *u, int timeout_ms, uint8_t *type, uint8_t *pt, size_t *n);
long srvlink_udp_refused(srv_udp *u);               /* datagrams that did not verify */
void srvlink_udp_close(srv_udp *u);

#endif
