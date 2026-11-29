/*
 * Streaming zlib (RFC 1950/1951) decompressor, written for RFB:
 * one persistent stream per encoding, fed one length-prefixed chunk at a time.
 * Every chunk must end on a deflate block boundary (servers use Z_SYNC_FLUSH).
 */
#ifndef REMMACC_INFLATE_H
#define REMMACC_INFLATE_H
#include "common.h"

#define INF_FAST_BITS 10

typedef struct inf_huff {
    u16 fast[1u << INF_FAST_BITS]; /* sym | (len << 9); 0 = use slow path */
    u16 count[16];
    u16 symbol[288];
} inf_huff;

typedef struct inflater {
    u8 *buf;          /* [history (<=32K) | output of the current call] */
    size_t cap, pos, hist;
    bool header_done, stream_end;
    u64 bitbuf;                      /* bits carried between chunks */
    unsigned bitcnt;
    inf_huff lit, dist;             /* scratch for dynamic blocks */
} inflater;

void inflater_init(inflater *z);
void inflater_reset(inflater *z);
void inflater_free(inflater *z);

/*
 * Decompress a complete chunk. On success out / outlen describe the produced bytes,
 * valid until the next call. max_out bounds the output size (protects memory).
 */
bool inflater_run(inflater *z, const u8 *in, size_t inlen, size_t max_out, const u8 **out,
                  size_t *outlen, const char **err);

#endif
