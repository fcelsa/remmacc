/* Direct3D 11 presenter: one BGRA texture, partial uploads, scaled blit, flip-model swap chain. */
#ifndef REMMACC_RENDER_H
#define REMMACC_RENDER_H
#include "common.h"

typedef struct renderer renderer;

renderer *render_create(HWND hwnd, char *err, size_t errlen);
void render_destroy(renderer *r);
bool render_resize_target(renderer *r, int w, int h);      /* window client size changed */
bool render_set_source(renderer *r, int w, int h);         /* remote framebuffer size */
void render_upload(renderer *r, const u32 *px, int stride_px, const rect_t *rects, int n);
/* 0 = bicubic (sharp, when enlarging), 1 = bilinear, 2 = nearest */
void render_set_filter(renderer *r, int filter);
/* Draws the texture into dst (client coords, letterboxed by the caller) and presents. */
bool render_present(renderer *r, const rect_t *dst);       /* false = device lost */
/* UI layers drawn at 1:1 over the frame, lowest index first (premultiplied BGRA; px NULL removes). */
#define RENDER_LAYERS 5
enum { LAYER_DIM, LAYER_FILES, LAYER_PANEL, LAYER_BAR, LAYER_MENU };
bool render_set_layer(renderer *r, int i, const u32 *px, int w, int h);
void render_place_layer(renderer *r, int i, bool show, int x, int y);   /* client coords; y may be < 0 */
void render_place_layer_sized(renderer *r, int i, bool show, int x, int y, int w, int h);   /* stretched */
void render_set_clear(renderer *r, u32 rgb);                         /* background outside the frame */

/*
 * Video source (the remmacc server's stream, step 1b): an NV12 texture from vdec, whose top-left
 * w x h is the picture (tex_w x tex_h with the decoder's padding). It replaces the RGB texture in
 * render_present until it is set to NULL. The device is shared with the decoder.
 */
typedef struct ID3D11Device ID3D11Device;
typedef struct ID3D11Texture2D ID3D11Texture2D;
ID3D11Device *render_device(renderer *r);
bool render_set_video(renderer *r, ID3D11Texture2D *tex, int w, int h, int tex_w, int tex_h, bool full_range);

/*
 * Step 4: the picture as it is shown (the server's video, else the Screen Sharing texture) at its
 * own size, without the UI layers, read back from the GPU as BGRA with alpha 255. The caller frees
 * it. NULL when there is no picture.
 */
u32 *render_snapshot(renderer *r, int *w, int *h);

/* The size render_snapshot would return (the picture's own), false when there is no picture. */
bool render_source_size(renderer *r, int *w, int *h);

/*
 * Recording: the picture fitted (letterboxed, black bars) into ow x oh and read back one call
 * late, so the GPU is never waited for. Writes the previous call's frame into out (ow * oh BGRA,
 * alpha 255) and its picture rectangle into *pic, and returns true; false on the first call after
 * a size change, or on an error. render_capture_end frees the textures.
 */
bool render_capture(renderer *r, int ow, int oh, u32 *out, rect_t *pic);
void render_capture_end(renderer *r);

#endif
