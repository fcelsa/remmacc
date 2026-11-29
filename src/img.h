/*
 * Image conversions for the clipboard, with the Windows Imaging Component (WIC, a system COM
 * component loaded from System32 through its registration). UI thread (COM apartment) only.
 * Decoding accepts PNG, TIFF, BMP...; every image is bounded before any buffer is allocated.
 */
#ifndef REMMACC_IMG_H
#define REMMACC_IMG_H
#include "common.h"

#define IMG_MAX_PIXELS (40u * 1000u * 1000u)   /* 40 Mpx: a 5K (14.7 Mpx) image with margin */

/* Any WIC-readable image -> 32-bit BGRA (straight alpha). The caller frees *px. */
bool img_decode(const u8 *data, size_t len, u32 **px, int *w, int *h);
/* 32-bit BGRA -> PNG file bytes. The caller frees. */
u8 *img_encode_png(const u32 *px, int w, int h, size_t *outlen);
/* The same with alpha ignored (a 24-bit PNG), on any thread where COM is initialised: it makes a
   WIC factory of its own (screenshots, shot.c). */
u8 *img_encode_png_opaque(const u32 *px, int w, int h, size_t *outlen);
/* Windows DIB (CF_DIB / CF_DIBV5 contents) -> PNG file bytes. The caller frees. */
u8 *img_dib_to_png(const u8 *dib, size_t len, size_t *outlen);
/* 32-bit BGRA -> CF_DIB global memory (bottom-up, BI_RGB). NULL on failure. */
HGLOBAL img_to_dib(const u32 *px, int w, int h);

#endif
