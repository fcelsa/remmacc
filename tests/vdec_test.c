/*
 * GPU decode test (build.ps1 -Test): a Windows encoder -> src/vdec_mf.c -> NV12 texture; checks the
 * pictures and their luma PSNR. H.264 always (Baseline, no B-frames, like the server); HEVC too when
 * Windows has both an HEVC encoder and decoder (HEVC Video Extensions), else it is reported as skipped.
 */
#define COBJMACROS
#include "common.h"
#include "vdec.h"
#include "rmcp.h"
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <mferror.h>
#include <d3d11_4.h>
#include <math.h>
#include <stdio.h>

#define W 1280
#define H 720
#define FRAMES 30

static void make_frame(uint8_t *nv12, int f)
{
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) {
            int v = ((x + f * 8) / 16 + y / 16) & 1 ? 200 : 40;          /* moving checkerboard */
            if (y > 400 && y < 440 && (x / 3 + f) % 7 < 3) v = 16;       /* "text" strip */
            nv12[y * W + x] = (uint8_t)(v + (x * 20 / W));
        }
    for (int y = 0; y < H / 2; y++)
        for (int x = 0; x < W / 2; x++) {
            nv12[W * H + y * W + 2 * x] = (uint8_t)(100 + y * 50 / (H / 2));
            nv12[W * H + y * W + 2 * x + 1] = (uint8_t)(150 - x * 40 / (W / 2));
        }
}

static IMFTransform *encoder(int codec)
{
    MFT_REGISTER_TYPE_INFO out = { MFMediaType_Video, codec == RMCP_CODEC_HEVC ? MFVideoFormat_HEVC : MFVideoFormat_H264 };
    IMFActivate **a = NULL; UINT32 n = 0; IMFTransform *t = NULL;
    MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_LOCALMFT, NULL, &out, &a, &n);
    for (UINT32 i = 0; i < n; i++) { if (!t) IMFActivate_ActivateObject(a[i], &IID_IMFTransform, (void **)&t); IMFActivate_Release(a[i]); }
    CoTaskMemFree(a);
    return t;
}

static uint8_t src[FRAMES][W * H * 3 / 2];

/* 0 = passed, 1 = failed, 2 = skipped (no encoder for this codec on this PC). */
static int run(ID3D11Device *dev, ID3D11DeviceContext *ctx, int codec)
{
    const char *name = codec == RMCP_CODEC_HEVC ? "HEVC" : "H.264";
    IMFTransform *enc; IMFMediaType *t; vdec *d; char err[160];
    int pictures = 0; double psnr_sum = 0; int bytes = 0;
    enc = encoder(codec);
    if (!enc) { printf("%s: no encoder on this PC, decoding not tested\n", name); return codec == RMCP_CODEC_HEVC ? 2 : 1; }
    MFCreateMediaType(&t);
    IMFMediaType_SetGUID(t, &MF_MT_MAJOR_TYPE, &MFMediaType_Video);
    IMFMediaType_SetGUID(t, &MF_MT_SUBTYPE, codec == RMCP_CODEC_HEVC ? &MFVideoFormat_HEVC : &MFVideoFormat_H264);
    IMFMediaType_SetUINT32(t, &MF_MT_AVG_BITRATE, 4000000);
    /* H.264 Baseline: no B-frames, like the server's stream; HEVC Main (1) */
    IMFMediaType_SetUINT32(t, &MF_MT_MPEG2_PROFILE, codec == RMCP_CODEC_HEVC ? 1 : 66);
    IMFMediaType_SetUINT64(t, &MF_MT_FRAME_SIZE, (UINT64)W << 32 | H);
    IMFMediaType_SetUINT64(t, &MF_MT_FRAME_RATE, (UINT64)30 << 32 | 1); IMFMediaType_SetUINT32(t, &MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    if (FAILED(IMFTransform_SetOutputType(enc, 0, t, 0))) {
        printf("%s: the encoder refuses %dx%d, decoding not tested\n", name, W, H);
        IMFMediaType_Release(t); IMFTransform_Release(enc);
        return codec == RMCP_CODEC_HEVC ? 2 : 1;
    }
    IMFMediaType_Release(t);
    MFCreateMediaType(&t);
    IMFMediaType_SetGUID(t, &MF_MT_MAJOR_TYPE, &MFMediaType_Video); IMFMediaType_SetGUID(t, &MF_MT_SUBTYPE, &MFVideoFormat_NV12);
    IMFMediaType_SetUINT64(t, &MF_MT_FRAME_SIZE, (UINT64)W << 32 | H); IMFMediaType_SetUINT64(t, &MF_MT_FRAME_RATE, (UINT64)30 << 32 | 1);
    IMFMediaType_SetUINT32(t, &MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    if (FAILED(IMFTransform_SetInputType(enc, 0, t, 0))) {
        printf("%s: the encoder refuses NV12 input, decoding not tested\n", name);
        IMFMediaType_Release(t); IMFTransform_Release(enc);
        return codec == RMCP_CODEC_HEVC ? 2 : 1;
    }
    IMFMediaType_Release(t);
    IMFTransform_ProcessMessage(enc, MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    d = vdec_create(dev, codec, err, sizeof err);
    if (!d) { printf("%s: vdec_create: %s\n", name, err); return 1; }
    for (int f = 0; f < FRAMES + 10; f++) {
        if (f < FRAMES) {
            IMFSample *s; IMFMediaBuffer *b; BYTE *p;
            MFCreateMemoryBuffer(W * H * 3 / 2, &b); IMFMediaBuffer_Lock(b, &p, NULL, NULL); memcpy(p, src[f], W * H * 3 / 2);
            IMFMediaBuffer_Unlock(b); IMFMediaBuffer_SetCurrentLength(b, W * H * 3 / 2);
            MFCreateSample(&s); IMFSample_AddBuffer(s, b); IMFMediaBuffer_Release(b);
            IMFSample_SetSampleTime(s, (LONGLONG)f * 333333); IMFSample_SetSampleDuration(s, 333333);
            IMFTransform_ProcessInput(enc, 0, s, 0); IMFSample_Release(s);
        } else if (f == FRAMES) IMFTransform_ProcessMessage(enc, MFT_MESSAGE_COMMAND_DRAIN, 0);
        for (;;) {
            MFT_OUTPUT_STREAM_INFO si; MFT_OUTPUT_DATA_BUFFER ob = { 0 }; DWORD st; IMFSample *s; IMFMediaBuffer *b; BYTE *p; DWORD len; HRESULT hr;
            IMFTransform_GetOutputStreamInfo(enc, 0, &si);
            MFCreateSample(&s); MFCreateMemoryBuffer(si.cbSize ? si.cbSize : 4 << 20, &b); IMFSample_AddBuffer(s, b); ob.pSample = s;
            hr = IMFTransform_ProcessOutput(enc, 0, 1, &ob, &st);
            if (ob.pEvents) IMFCollection_Release(ob.pEvents);
            if (FAILED(hr)) { IMFMediaBuffer_Release(b); IMFSample_Release(s); break; }
            IMFMediaBuffer_Lock(b, &p, NULL, &len);
            {
                LONGLONG pts = 0; int fn; int r;
                IMFSample_GetSampleTime(s, &pts); fn = (int)((pts + 1000) / 333333);
                bytes += len;
                r = vdec_decode(d, p, len, pts, W, H);
                if (r < 0) printf("%s frame %d: decode error\n", name, fn);
                if (r == 1 && fn >= 0 && fn < FRAMES) {
                    ID3D11Texture2D *tex, *stg; int w, h, tw, th; bool full; D3D11_TEXTURE2D_DESC td; D3D11_MAPPED_SUBRESOURCE m;
                    if (vdec_acquire(d, &tex, &w, &h, &tw, &th, &full)) {
                        double se = 0;
                        ID3D11Texture2D_GetDesc(tex, &td); td.Usage = D3D11_USAGE_STAGING; td.BindFlags = 0; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                        ID3D11Device_CreateTexture2D(dev, &td, NULL, &stg);
                        ID3D11DeviceContext_CopyResource(ctx, (ID3D11Resource *)stg, (ID3D11Resource *)tex);
                        ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)stg, 0, D3D11_MAP_READ, 0, &m);
                        for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) { int e = ((uint8_t *)m.pData)[y * m.RowPitch + x] - src[fn][y * W + x]; se += e * e; }
                        ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)stg, 0);
                        if (pictures == 0) printf("%s first picture: frame %d, %dx%d in a %dx%d NV12 texture, %s range, %s\n", name, fn, w, h, tw, th,
                                                  full ? "full" : "video", vdec_hw(d) ? "GPU" : "system memory");
                        {
                            double db = 10 * log10(255.0 * 255.0 * W * H / (se + 1e-9));
                            if (getenv("VDEC_DEBUG")) printf("%s frame %d: %.2f dB\n", name, fn, db);
                            psnr_sum += db;
                            pictures++;
                        }
                        ID3D11Texture2D_Release(stg); ID3D11Texture2D_Release(tex);
                    }
                }
            }
            IMFMediaBuffer_Unlock(b); IMFMediaBuffer_Release(b); IMFSample_Release(s);
        }
    }
    printf("%s: encoded %d KB, decoded %d pictures, average luma PSNR %.1f dB\n", name, bytes / 1024, pictures, pictures ? psnr_sum / pictures : 0);
    vdec_destroy(d);
    IMFTransform_Release(enc);
    return pictures >= FRAMES - 2 && psnr_sum / pictures > 30 ? 0 : 1;
}

int wmain(void)
{
    ID3D11Device *dev = NULL; ID3D11DeviceContext *ctx = NULL;
    int r264, r265;
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    MFStartup(MF_VERSION, MFSTARTUP_LITE);
    if (FAILED(D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
                                 NULL, 0, D3D11_SDK_VERSION, &dev, NULL, &ctx))) { printf("no D3D11 video device\n"); return 1; }
    { static const GUID iid_mt = { 0x9b7e4e00, 0x342c, 0x4106, { 0xa1, 0x9f, 0x4f, 0x27, 0x04, 0xf6, 0x89, 0xf0 } };
      ID3D11Multithread *mt; if (SUCCEEDED(ID3D11Device_QueryInterface(dev, &iid_mt, (void **)&mt))) { ID3D11Multithread_SetMultithreadProtected(mt, TRUE); ID3D11Multithread_Release(mt); } }
    printf("decoders: H.264 %s, HEVC %s\n", vdec_available(RMCP_CODEC_H264) ? "yes" : "no", vdec_available(RMCP_CODEC_HEVC) ? "yes" : "no");
    for (int f = 0; f < FRAMES; f++) make_frame(src[f], f);
    r264 = run(dev, ctx, RMCP_CODEC_H264);
    r265 = vdec_available(RMCP_CODEC_HEVC) ? run(dev, ctx, RMCP_CODEC_HEVC) : 2;
    return r264 == 0 && r265 != 1 ? 0 : 1;
}
