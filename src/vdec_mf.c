/*
 * Media Foundation H.264 / HEVC decoder on the renderer's D3D11 device: see vdec.h.
 *
 *   - the synchronous Microsoft decoder MFT (MFTEnumEx, sync + local), told about the device
 *     through an IMFDXGIDeviceManager, so it decodes with DXVA and hands out D3D11 textures;
 *   - MF_LOW_LATENCY: a picture comes out for every access unit, no reorder buffering (the
 *     server encodes without B-frames anyway);
 *   - the decoded picture (a subresource of the decoder's texture array) is copied into one NV12
 *     texture of our own, which the renderer samples through R8 / R8G8 views;
 *   - a decoder that only offers system memory still works: the picture is uploaded instead.
 * The caller's thread must have COM initialised (multithreaded apartment).
 */
#define COBJMACROS
#include "vdec.h"
#include "rmcp.h"
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <mferror.h>
#include <stdio.h>

struct vdec {
    ID3D11Device *dev;
    ID3D11DeviceContext *ctx;
    IMFDXGIDeviceManager *mgr;
    UINT token;
    IMFTransform *mft;
    int codec, in_w, in_h;
    bool full_range;
    volatile bool hw;                /* the configured decoder uses DXVA */
    SRWLOCK lock;                    /* guards the picture fields below */
    ID3D11Texture2D *tex;
    int pic_w, pic_h, tex_w, tex_h;
    bool have_pic;
};

static volatile LONG g_mf_refs;

/*
 * The HEVC decoder of Microsoft's HEVC Video Extensions returns with the x87 register stack
 * left full (MMX code without EMMS, 2026-11-28): SSE arithmetic stays right, but everything that
 * goes through x87 afterwards, such as printf formatting a double for the log, reads NaN. EMMS
 * after every call into a decoder empties it again.
 */
static void fpu_clean(void)
{
#if defined(__x86_64__) || defined(__i386__)
    __asm__ __volatile__("emms");
#endif
}

static bool mf_up(void)
{
    if (InterlockedIncrement(&g_mf_refs) == 1 && FAILED(MFStartup(MF_VERSION, MFSTARTUP_LITE))) {
        InterlockedDecrement(&g_mf_refs);
        return false;
    }
    return true;
}

static void mf_down(void)
{
    if (InterlockedDecrement(&g_mf_refs) == 0) MFShutdown();
}

static IMFTransform *find_decoder(int codec)
{
    MFT_REGISTER_TYPE_INFO in = { MFMediaType_Video, codec == RMCP_CODEC_HEVC ? MFVideoFormat_HEVC : MFVideoFormat_H264 };
    IMFActivate **acts = NULL;
    UINT32 n = 0;
    IMFTransform *t = NULL;
    if (FAILED(MFTEnumEx(MFT_CATEGORY_VIDEO_DECODER, MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_LOCALMFT | MFT_ENUM_FLAG_SORTANDFILTER,
                         &in, NULL, &acts, &n)))
        return NULL;
    for (UINT32 i = 0; i < n; i++) {
        if (!t && FAILED(IMFActivate_ActivateObject(acts[i], &IID_IMFTransform, (void **)&t))) t = NULL;
        IMFActivate_Release(acts[i]);
    }
    CoTaskMemFree(acts);
    return t;
}

bool vdec_available(int codec)
{
    IMFTransform *t;
    if (!mf_up()) return false;
    t = find_decoder(codec);
    if (t) IMFTransform_Release(t);
    mf_down();
    fpu_clean();
    return t != NULL;
}

static bool set_output_type(vdec *d)
{
    for (DWORD i = 0;; i++) {
        IMFMediaType *t = NULL;
        GUID sub;
        HRESULT hr = IMFTransform_GetOutputAvailableType(d->mft, 0, i, &t);
        if (FAILED(hr)) return false;
        if (SUCCEEDED(IMFMediaType_GetGUID(t, &MF_MT_SUBTYPE, &sub)) && IsEqualGUID(&sub, &MFVideoFormat_NV12)) {
            UINT32 range = MFNominalRange_16_235;
            hr = IMFTransform_SetOutputType(d->mft, 0, t, 0);
            if (SUCCEEDED(IMFMediaType_GetUINT32(t, &MF_MT_VIDEO_NOMINAL_RANGE, &range))) d->full_range = range == MFNominalRange_0_255;
            IMFMediaType_Release(t);
            return SUCCEEDED(hr);
        }
        IMFMediaType_Release(t);
    }
}

/* A fresh decoder for this stream size (a new size always comes with a keyframe). */
static bool configure(vdec *d, int w, int h, char *err, size_t errlen)
{
    IMFAttributes *attr = NULL;
    IMFMediaType *in = NULL;
    UINT32 aware = 0;
    bool ok = false;
    if (d->mft) {
        IMFTransform_Release(d->mft);
        d->mft = NULL;
    }
    d->mft = find_decoder(d->codec);
    if (!d->mft) { snprintf(err, errlen, "nessun decoder %s in Windows", d->codec == RMCP_CODEC_HEVC ? "HEVC" : "H.264"); return false; }
    if (SUCCEEDED(IMFTransform_GetAttributes(d->mft, &attr)) && attr) {
        IMFAttributes_SetUINT32(attr, &MF_LOW_LATENCY, TRUE);
        if (FAILED(IMFAttributes_GetUINT32(attr, &MF_SA_D3D11_AWARE, &aware))) aware = 0;
        IMFAttributes_Release(attr);
    }
    if (aware && d->mgr && FAILED(IMFTransform_ProcessMessage(d->mft, MFT_MESSAGE_SET_D3D_MANAGER, (ULONG_PTR)d->mgr))) aware = 0;
    if (SUCCEEDED(MFCreateMediaType(&in))) {
        IMFMediaType_SetGUID(in, &MF_MT_MAJOR_TYPE, &MFMediaType_Video);
        IMFMediaType_SetGUID(in, &MF_MT_SUBTYPE, d->codec == RMCP_CODEC_HEVC ? &MFVideoFormat_HEVC : &MFVideoFormat_H264);
        IMFMediaType_SetUINT64(in, &MF_MT_FRAME_SIZE, (UINT64)(UINT32)w << 32 | (UINT32)h);
        IMFMediaType_SetUINT32(in, &MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        ok = SUCCEEDED(IMFTransform_SetInputType(d->mft, 0, in, 0)) && set_output_type(d);
        IMFMediaType_Release(in);
    }
    if (!ok) { snprintf(err, errlen, "il decoder rifiuta il formato %dx%d", w, h); return false; }
    IMFTransform_ProcessMessage(d->mft, MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    IMFTransform_ProcessMessage(d->mft, MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    d->in_w = w;
    d->in_h = h;
    d->hw = aware != 0;
    LOG("vdec: %s decoder ready for %dx%d (%s, %s range)", d->codec == RMCP_CODEC_HEVC ? "HEVC" : "H.264", w, h,
        aware ? "D3D11 / DXVA" : "system memory", d->full_range ? "full" : "video");
    return true;
}

vdec *vdec_create(ID3D11Device *dev, int codec, char *err, size_t errlen)
{
    vdec *d = calloc(1, sizeof *d);
    if (!d) { snprintf(err, errlen, "memoria insufficiente"); return NULL; }
    if (!mf_up()) { snprintf(err, errlen, "Media Foundation non disponibile"); free(d); return NULL; }
    InitializeSRWLock(&d->lock);
    d->codec = codec;
    d->dev = dev;
    ID3D11Device_AddRef(dev);
    ID3D11Device_GetImmediateContext(dev, &d->ctx);
    if (FAILED(MFCreateDXGIDeviceManager(&d->token, &d->mgr)) ||
        FAILED(IMFDXGIDeviceManager_ResetDevice(d->mgr, (IUnknown *)dev, d->token))) {
        if (d->mgr) IMFDXGIDeviceManager_Release(d->mgr);
        d->mgr = NULL;     /* system-memory decoding still works */
    }
    return d;
}

int vdec_codec(const vdec *d) { return d ? d->codec : 0; }
bool vdec_hw(const vdec *d) { return d && d->hw; }

void vdec_destroy(vdec *d)
{
    if (!d) return;
    if (d->mft) IMFTransform_Release(d->mft);
    if (d->mgr) IMFDXGIDeviceManager_Release(d->mgr);
    if (d->tex) ID3D11Texture2D_Release(d->tex);
    if (d->ctx) ID3D11DeviceContext_Release(d->ctx);
    if (d->dev) ID3D11Device_Release(d->dev);
    mf_down();
    free(d);
    fpu_clean();
}

static bool ensure_tex(vdec *d, int w, int h)
{
    D3D11_TEXTURE2D_DESC td;
    ID3D11Texture2D *t = NULL;
    if (d->tex && d->tex_w == w && d->tex_h == h) return true;
    memset(&td, 0, sizeof td);
    td.Width = (UINT)w;
    td.Height = (UINT)h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_NV12;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(ID3D11Device_CreateTexture2D(d->dev, &td, NULL, &t))) return false;
    AcquireSRWLockExclusive(&d->lock);
    if (d->tex) ID3D11Texture2D_Release(d->tex);      /* the renderer holds its own reference */
    d->tex = t;
    d->tex_w = w;
    d->tex_h = h;
    ReleaseSRWLockExclusive(&d->lock);
    return true;
}

/* Copies the decoded picture into our texture. */
static bool take_picture(vdec *d, IMFSample *s)
{
    IMFMediaBuffer *buf = NULL;
    IMFDXGIBuffer *dx = NULL;
    bool ok = false;
    if (FAILED(IMFSample_GetBufferByIndex(s, 0, &buf))) return false;
    if (SUCCEEDED(IMFMediaBuffer_QueryInterface(buf, &IID_IMFDXGIBuffer, (void **)&dx))) {
        ID3D11Texture2D *src = NULL;
        UINT sub = 0;
        D3D11_TEXTURE2D_DESC sd;
        if (SUCCEEDED(IMFDXGIBuffer_GetResource(dx, &IID_ID3D11Texture2D, (void **)&src)) &&
            SUCCEEDED(IMFDXGIBuffer_GetSubresourceIndex(dx, &sub))) {
            ID3D11Texture2D_GetDesc(src, &sd);
            if (ensure_tex(d, (int)sd.Width, (int)sd.Height)) {
                ID3D11DeviceContext_CopySubresourceRegion(d->ctx, (ID3D11Resource *)d->tex, 0, 0, 0, 0, (ID3D11Resource *)src, sub, NULL);
                ok = true;
            }
        }
        if (src) ID3D11Texture2D_Release(src);
        IMFDXGIBuffer_Release(dx);
    } else {
        /* System memory: NV12 rows at the decoder's stride (the MF_MT_DEFAULT_STRIDE, else the width). */
        BYTE *p = NULL;
        DWORD len = 0;
        int tw = (d->in_w + 15) & ~15, th = (d->in_h + 15) & ~15;
        if (SUCCEEDED(IMFMediaBuffer_Lock(buf, &p, NULL, &len))) {
            UINT stride = (UINT)tw;
            if ((size_t)len >= (size_t)stride * (size_t)th * 3 / 2 && ensure_tex(d, tw, th)) {
                ID3D11DeviceContext_UpdateSubresource(d->ctx, (ID3D11Resource *)d->tex, 0, NULL, p, stride, stride * (UINT)th);
                ok = true;
            }
            IMFMediaBuffer_Unlock(buf);
        }
    }
    IMFMediaBuffer_Release(buf);
    if (ok) {
        AcquireSRWLockExclusive(&d->lock);
        d->pic_w = d->in_w;
        d->pic_h = d->in_h;
        d->have_pic = true;
        ReleaseSRWLockExclusive(&d->lock);
    }
    return ok;
}

static int drain(vdec *d)
{
    int got = 0;
    for (;;) {
        MFT_OUTPUT_STREAM_INFO si;
        MFT_OUTPUT_DATA_BUFFER ob;
        IMFSample *own = NULL;
        DWORD status = 0;
        HRESULT hr;
        memset(&ob, 0, sizeof ob);
        if (FAILED(IMFTransform_GetOutputStreamInfo(d->mft, 0, &si))) return -1;
        if (!(si.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES))) {
            IMFMediaBuffer *mb = NULL;
            if (FAILED(MFCreateSample(&own)) || FAILED(MFCreateMemoryBuffer(si.cbSize ? si.cbSize : 1, &mb))) {
                if (own) IMFSample_Release(own);
                return -1;
            }
            IMFSample_AddBuffer(own, mb);
            IMFMediaBuffer_Release(mb);
            ob.pSample = own;
        }
        hr = IMFTransform_ProcessOutput(d->mft, 0, 1, &ob, &status);
        if (ob.pEvents) IMFCollection_Release(ob.pEvents);
        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
            if (own) IMFSample_Release(own);
            return got;
        }
        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
            if (own) IMFSample_Release(own);
            if (!set_output_type(d)) return -1;
            continue;
        }
        if (FAILED(hr)) {
            if (own) IMFSample_Release(own);
            else if (ob.pSample) IMFSample_Release(ob.pSample);
            return -1;
        }
        if (ob.pSample && take_picture(d, ob.pSample)) got = 1;
        if (own) IMFSample_Release(own);
        else if (ob.pSample) IMFSample_Release(ob.pSample);
    }
}

static int decode_au(vdec *d, const uint8_t *au, size_t len, int64_t pts_100ns, int w, int h);

int vdec_decode(vdec *d, const uint8_t *au, size_t len, int64_t pts_100ns, int w, int h)
{
    int r = decode_au(d, au, len, pts_100ns, w, h);
    fpu_clean();
    return r;
}

static int decode_au(vdec *d, const uint8_t *au, size_t len, int64_t pts_100ns, int w, int h)
{
    IMFSample *s = NULL;
    IMFMediaBuffer *mb = NULL;
    BYTE *p;
    HRESULT hr;
    int got;
    char err[160];
    if (!len || len > RMCP_MAX_FRAME) return -1;
    if ((!d->mft || w != d->in_w || h != d->in_h) && !configure(d, w, h, err, sizeof err)) {
        LOG("vdec: %s", err);
        return -1;
    }
    if (FAILED(MFCreateMemoryBuffer((DWORD)len, &mb))) return -1;
    if (FAILED(IMFMediaBuffer_Lock(mb, &p, NULL, NULL))) { IMFMediaBuffer_Release(mb); return -1; }
    memcpy(p, au, len);
    IMFMediaBuffer_Unlock(mb);
    IMFMediaBuffer_SetCurrentLength(mb, (DWORD)len);
    if (FAILED(MFCreateSample(&s))) { IMFMediaBuffer_Release(mb); return -1; }
    IMFSample_AddBuffer(s, mb);
    IMFMediaBuffer_Release(mb);
    IMFSample_SetSampleTime(s, pts_100ns);
    hr = IMFTransform_ProcessInput(d->mft, 0, s, 0);
    if (hr == MF_E_NOTACCEPTING) {
        got = drain(d);
        if (got < 0) { IMFSample_Release(s); return -1; }
        hr = IMFTransform_ProcessInput(d->mft, 0, s, 0);
    }
    IMFSample_Release(s);
    if (FAILED(hr)) {
        LOG("vdec: ProcessInput failed (0x%08lx)", (unsigned long)hr);
        return -1;
    }
    got = drain(d);
    if (got < 0) LOG("vdec: ProcessOutput failed");
    return got;
}

bool vdec_acquire(vdec *d, ID3D11Texture2D **tex, int *w, int *h, int *tex_w, int *tex_h, bool *full_range)
{
    bool ok;
    AcquireSRWLockShared(&d->lock);
    ok = d->have_pic && d->tex;
    if (ok) {
        *tex = d->tex;
        ID3D11Texture2D_AddRef(d->tex);
        *w = d->pic_w;
        *h = d->pic_h;
        *tex_w = d->tex_w;
        *tex_h = d->tex_h;
        *full_range = d->full_range;
    }
    ReleaseSRWLockShared(&d->lock);
    return ok;
}
