/*
 * remmaccd UDP media channel (docs/UDP_TRANSPORT.md, step U1): one socket on RMCP_PORT/udp for
 * the one session the server has at a time. The TCP session stays for everything else.
 *
 *   - a datagram is looked at only if it comes from an allowed address (as the TCP listener's),
 *     carries the armed session's id and a counter the replay window has not seen; it is decrypted
 *     with the client's key, and only then may it change anything (the client's address, the
 *     window). Nothing is ever sent in answer to a datagram that did not verify;
 *   - the server sends only to the address of the last verified datagram, through a paced queue:
 *     urgent packets (retransmissions, hello acks) first, then the frames' fragments, at the rate
 *     the video sets (no burst after a pause, unlike TCP's restart after idle);
 *   - a U_PING goes out when nothing else did for a while, so the client sees the path alive on a
 *     still screen.
 */
#ifndef REMMACCD_UDP_H
#define REMMACCD_UDP_H
#include <stdbool.h>
#include <stdint.h>
#include <sys/socket.h>
#include "rmcp.h"

typedef void (*udp_feedback_fn)(void *ctx, const uint8_t *m, size_t n);

bool udp_init(void);                 /* binds the socket, starts its threads; false: the video stays on TCP */
uint16_t udp_port(void);             /* 0 when UDP is not available */
/* A session asked for UDP: its keys; U_FEEDBACK plaintexts go to fb on the receive thread. */
void udp_arm(const rmcp_udp_keys *k, udp_feedback_fn fb, void *ctx);
/* The session ends (or gives UDP up): keys wiped, queue emptied; returns once no fb call runs. */
void udp_disarm(void);
bool udp_peer(void);                 /* a verified U_HELLO came: the client's address is known */
/* The video goes over UDP for this session (set by the session, cleared by a failure). */
void udp_set_active(bool on);
bool udp_active(void);
/* Queues one plaintext of `type`; false when there is no peer or the queue is full. */
bool udp_send(uint8_t type, const uint8_t *pt, size_t n, bool urgent);
void udp_flush(void);                /* drops everything queued (the video went back to TCP) */
void udp_set_rate(double bytes_per_s);
double udp_last_rx_ms(void);         /* CLOCK_UPTIME_RAW ms when the client was last heard; 0 never */

/* server.c: the same address rule as the TCP listener. */
bool server_addr_allowed(const struct sockaddr_storage *ss);

#endif
