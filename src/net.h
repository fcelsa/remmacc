/* Blocking TCP transport with a buffered reader. One reader thread, any writer thread. */
#ifndef REMMACC_NET_H
#define REMMACC_NET_H
#include "common.h"
#include "crypto.h"

/*
 * Apple record layer (RFB 3.889 after SetEncryption), one per direction:
 *   wire      u16be ciphertext_len | ciphertext
 *   plaintext u16be body_len | body | zero filler | SHA1(u32be seq | plaintext-before-trailer)
 *   AES-128-CBC, chain continues across records, seq starts at 0.
 */
#define NET_REC_MAX_CT   65520
#define NET_REC_MAX_BODY (NET_REC_MAX_CT - 2 - 20)

typedef struct net_rec_dir {
    aes_cbc aes;
    sha1_ctx sha;
    u32 seq;
} net_rec_dir;

typedef struct net_conn {
    SOCKET s;
    u8 *rbuf;                    /* raw socket buffer */
    size_t rpos, rlen, rcap;
    CRITICAL_SECTION wlock;      /* serialises writers (may be held during a blocking send) */
    CRITICAL_SECTION slock;      /* guards the socket handle for abort/close only */
    volatile LONG64 bytes_in, bytes_out;
    volatile LONG64 writes;      /* messages written (each one record + one TCP segment) */
    u64 consumed;                /* protocol bytes consumed by the reader (after decryption) */
    volatile LONG *abort_flag;   /* optional: checked during connect */

    bool records;                /* record layer active */
    net_rec_dir rin, rout;
    u8 *rec;                     /* current decrypted record */
    size_t ppos, pend;           /* unread body window inside rec */
    u8 *wrec;                    /* outgoing record buffer (under wlock) */
    char rec_err[96];
} net_conn;

/* Switch both directions to the record layer. Reader thread only. */
bool net_enable_records(net_conn *c, const u8 key[16], const u8 iv[16]);

bool net_global_init(void);
void net_global_cleanup(void);

void net_init(net_conn *c, volatile LONG *abort_flag);
bool net_connect(net_conn *c, const char *host, u16 port, int timeout_ms, char *err, size_t errlen);
void net_set_timeout(net_conn *c, int ms);     /* 0 = infinite */
bool net_read(net_conn *c, void *dst, size_t n);
bool net_skip(net_conn *c, size_t n);
bool net_write(net_conn *c, const void *src, size_t n);  /* thread-safe, all-or-nothing */
void net_abort(net_conn *c);                   /* unblocks a pending read from another thread */
bool net_rtt(net_conn *c, double *min_ms, double *cur_ms);  /* TCP round trip from the OS (any thread) */
void net_close(net_conn *c);                   /* only from the reader thread / after join */
void net_free(net_conn *c);                    /* releases the locks; after net_close */
int  net_last_error(void);

#endif
