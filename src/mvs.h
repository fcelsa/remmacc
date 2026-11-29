/*
 * Apple Screen Sharing "adaptive" codec (RFB encoding 1011, a.k.a. MVS): lossy 8x8 DCT tiles,
 * bilevel/solid tiles, tile copies and a 64,999-entry coefficient cache.
 * C port of Vesper's MvsDecoder (MIT), itself ported from ard-rs (MIT OR Apache-2.0).
 * See THIRD-PARTY-NOTICES.md.
 */
#ifndef REMMACC_MVS_H
#define REMMACC_MVS_H
#include "common.h"

typedef struct mvs_state mvs_state;

mvs_state *mvs_create(void);
void mvs_destroy(mvs_state *m);

/*
 * Decodes one 1011 rectangle body (already read: kind byte first) into fb.
 * fb/fb_w/fb_h describe the whole framebuffer; x,y,w,h the rect (validated by the caller).
 * Returns NULL on success or a static error message.
 */
const char *mvs_decode(mvs_state *m, const u8 *body, size_t len, u32 *fb, int fb_w, int fb_h,
                       int x, int y, int w, int h);

/* Exposed for self-tests. */
void mvs_idct(const int16_t *coef, const u16 *q, int *out);
u32  mvs_ycbcr(int y, int cb, int cr);

#endif
