/*
 * Hardware video decoding for the remmacc server's stream (step 1b): Media Foundation's H.264 /
 * HEVC decoder with DXVA on the renderer's D3D11 device. Input: one Annex B access unit at a time
 * (parameter sets with each keyframe). Output: an NV12 texture on the GPU, never copied to the CPU.
 *
 * vdec_decode runs on the session thread; vdec_acquire on the UI thread. The device must be
 * multithread-protected (render_create does it): both threads use its immediate context, and the
 * GPU then executes the decoder's copy and the renderer's draws in submission order.
 */
#ifndef REMMACC_VDEC_H
#define REMMACC_VDEC_H
#include "common.h"
#include <d3d11.h>

typedef struct vdec vdec;

bool vdec_available(int codec);         /* RMCP_CODEC_H264 / RMCP_CODEC_HEVC: a decoder is installed */
vdec *vdec_create(ID3D11Device *dev, int codec, char *err, size_t errlen);
void vdec_destroy(vdec *d);
int  vdec_codec(const vdec *d);          /* the codec it was created for */
bool vdec_hw(const vdec *d);             /* decoding on the GPU (DXVA); false before the first picture or in system memory */
/* 1 = a new picture is ready, 0 = the decoder needs more input, -1 = error (ask for a keyframe). */
int vdec_decode(vdec *d, const uint8_t *au, size_t len, int64_t pts_100ns, int w, int h);
/*
 * The latest picture: an NV12 texture (AddRef'd: release it) whose top-left w x h pixels are the
 * picture; tex_w x tex_h is the texture's (padded) size. full_range: 0-255 instead of 16-235.
 */
bool vdec_acquire(vdec *d, ID3D11Texture2D **tex, int *w, int *h, int *tex_w, int *tex_h, bool *full_range);

#endif
