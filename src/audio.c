/* The Mac's sound on the PC: AAC decoder (Media Foundation) and WASAPI playback (see audio.h). */
#define COBJMACROS
#include "audio.h"
#include "rmcp.h"
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <mferror.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <stdio.h>

#ifndef AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM
#define AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM 0x80000000
#endif
#ifndef AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY
#define AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY 0x08000000
#endif

#define RATE RMCP_AUDIO_RATE
#define RING_FRAMES RATE                 /* 1 s */
#define TARGET_FRAMES (RATE * 60 / 1000) /* start playing with 60 ms queued */
#define HIGH_FRAMES (RATE * 250 / 1000)  /* above 250 ms: drop back to the target */
#define IDLE_MS 3000                     /* nothing for this long: the device is let go to sleep */
#define DEVICE_BUF_HNS 500000            /* 50 ms shared-mode buffer */
#define AU_FRAMES 1024
#define DEC_MAX_FRAMES 4096

static const CLSID k_clsid_enum = { 0xbcde0395, 0xe52f, 0x467c, { 0x8e, 0x3d, 0xc4, 0x57, 0x92, 0x91, 0x69, 0x2e } };
static const IID k_iid_enum = { 0xa95664d2, 0x9614, 0x4f35, { 0xa7, 0x46, 0xde, 0x8d, 0xb6, 0x36, 0x17, 0xe6 } };
static const IID k_iid_client = { 0x1cb9ad4c, 0xdbfa, 0x4c32, { 0xb1, 0x78, 0xc2, 0xf5, 0x68, 0xa7, 0x03, 0xb2 } };
static const IID k_iid_render = { 0xf294acfc, 0x3146, 0x4483, { 0xa7, 0xbf, 0xad, 0xdc, 0xa7, 0xc2, 0x60, 0xe2 } };
static const GUID k_float = { 0x00000003, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71 } };

/* ---------- decoder ---------- */

struct adec {
    bool mf;                       /* MFStartup done (reference counted by Media Foundation) */
    IMFTransform *t;
    bool float_out;
    int out_ch;
    LONGLONG pts;
};

static bool pick_output(adec *d)
{
    IMFMediaType *best = NULL, *t;
    bool best_float = false;
    for (DWORD i = 0; SUCCEEDED(IMFTransform_GetOutputAvailableType(d->t, 0, i, &t)); i++) {
        GUID sub;
        UINT32 bits = 0, ch = 0;
        IMFMediaType_GetGUID(t, &MF_MT_SUBTYPE, &sub);
        IMFMediaType_GetUINT32(t, &MF_MT_AUDIO_BITS_PER_SAMPLE, &bits);
        IMFMediaType_GetUINT32(t, &MF_MT_AUDIO_NUM_CHANNELS, &ch);
        if ((IsEqualGUID(&sub, &MFAudioFormat_Float) && bits == 32 && !best_float) || (!best && IsEqualGUID(&sub, &MFAudioFormat_PCM) && bits == 16)) {
            if (best) IMFMediaType_Release(best);
            best = t;
            best_float = IsEqualGUID(&sub, &MFAudioFormat_Float);
            d->out_ch = (int)(ch ? ch : 2);
            continue;
        }
        IMFMediaType_Release(t);
    }
    if (!best) return false;
    d->float_out = best_float;
    {
        HRESULT hr = IMFTransform_SetOutputType(d->t, 0, best, 0);
        IMFMediaType_Release(best);
        return SUCCEEDED(hr);
    }
}

adec *adec_create(char *err, size_t errlen)
{
    MFT_REGISTER_TYPE_INFO in = { MFMediaType_Audio, MFAudioFormat_AAC };
    IMFActivate **acts = NULL;
    UINT32 n = 0;
    IMFMediaType *mt = NULL;
    /* HEAACWAVEINFO after its WAVEFORMATEX: payload type 0 (raw), profile 0x29, then the
       AudioSpecificConfig of AAC-LC 48 kHz stereo (object 2, frequency index 3, 2 channels). */
    static const UINT8 user[14] = { 0, 0, 0x29, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x11, 0x90 };
    adec *d = calloc(1, sizeof *d);
    if (!d) { snprintf(err, errlen, "memoria"); return NULL; }
    if (FAILED(MFStartup(MF_VERSION, MFSTARTUP_LITE))) { snprintf(err, errlen, "Media Foundation non disponibile"); free(d); return NULL; }
    d->mf = true;
    MFTEnumEx(MFT_CATEGORY_AUDIO_DECODER, MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_LOCALMFT | MFT_ENUM_FLAG_SORTANDFILTER, &in, NULL, &acts, &n);
    for (UINT32 i = 0; i < n; i++) {
        if (!d->t) IMFActivate_ActivateObject(acts[i], &IID_IMFTransform, (void **)&d->t);
        IMFActivate_Release(acts[i]);
    }
    CoTaskMemFree(acts);
    if (!d->t) { snprintf(err, errlen, "nessun decoder AAC in Windows"); adec_destroy(d); return NULL; }
    MFCreateMediaType(&mt);
    IMFMediaType_SetGUID(mt, &MF_MT_MAJOR_TYPE, &MFMediaType_Audio);
    IMFMediaType_SetGUID(mt, &MF_MT_SUBTYPE, &MFAudioFormat_AAC);
    IMFMediaType_SetUINT32(mt, &MF_MT_AUDIO_NUM_CHANNELS, 2);
    IMFMediaType_SetUINT32(mt, &MF_MT_AUDIO_SAMPLES_PER_SECOND, RATE);
    IMFMediaType_SetUINT32(mt, &MF_MT_AAC_PAYLOAD_TYPE, 0);
    IMFMediaType_SetUINT32(mt, &MF_MT_AAC_AUDIO_PROFILE_LEVEL_INDICATION, 0x29);
    IMFMediaType_SetBlob(mt, &MF_MT_USER_DATA, user, sizeof user);
    if (FAILED(IMFTransform_SetInputType(d->t, 0, mt, 0)) || !pick_output(d)) {
        snprintf(err, errlen, "il decoder AAC rifiuta il formato");
        IMFMediaType_Release(mt);
        adec_destroy(d);
        return NULL;
    }
    IMFMediaType_Release(mt);
    IMFTransform_ProcessMessage(d->t, MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    return d;
}

/* One output buffer into interleaved float stereo. */
static int convert(adec *d, const BYTE *p, DWORD bytes, float *out, int max_frames)
{
    int ch = d->out_ch < 1 ? 1 : d->out_ch, frames;
    int bps = d->float_out ? 4 : 2;
    frames = (int)(bytes / (DWORD)(ch * bps));
    if (frames > max_frames) frames = max_frames;
    for (int i = 0; i < frames; i++) {
        float l, r;
        if (d->float_out) {
            const float *f = (const float *)p + (size_t)i * ch;
            l = f[0];
            r = ch > 1 ? f[1] : f[0];
        } else {
            const int16_t *s = (const int16_t *)p + (size_t)i * ch;
            l = s[0] / 32768.0f;
            r = (ch > 1 ? s[1] : s[0]) / 32768.0f;
        }
        out[2 * i] = l;
        out[2 * i + 1] = r;
    }
    return frames;
}

int adec_decode(adec *d, const uint8_t *au, size_t len, bool discontinuity, float *out, int max_frames)
{
    IMFSample *s = NULL;
    IMFMediaBuffer *b = NULL;
    BYTE *p;
    HRESULT hr;
    int frames = 0;
    if (!d || !len) return -1;
    if (FAILED(MFCreateMemoryBuffer((DWORD)len, &b))) return -1;
    IMFMediaBuffer_Lock(b, &p, NULL, NULL);
    memcpy(p, au, len);
    IMFMediaBuffer_Unlock(b);
    IMFMediaBuffer_SetCurrentLength(b, (DWORD)len);
    MFCreateSample(&s);
    IMFSample_AddBuffer(s, b);
    IMFMediaBuffer_Release(b);
    IMFSample_SetSampleTime(s, d->pts);
    IMFSample_SetSampleDuration(s, (LONGLONG)AU_FRAMES * 10000000 / RATE);
    if (discontinuity) IMFSample_SetUINT32(s, &MFSampleExtension_Discontinuity, TRUE);
    d->pts += (LONGLONG)AU_FRAMES * 10000000 / RATE;
    hr = IMFTransform_ProcessInput(d->t, 0, s, 0);
    IMFSample_Release(s);
    if (FAILED(hr)) return -1;
    for (;;) {
        MFT_OUTPUT_STREAM_INFO si;
        MFT_OUTPUT_DATA_BUFFER ob = { 0 };
        DWORD st = 0;
        IMFSample *os = NULL;
        IMFMediaBuffer *obuf = NULL;
        bool own;
        IMFTransform_GetOutputStreamInfo(d->t, 0, &si);
        own = !(si.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES));
        if (own) {
            DWORD cap = si.cbSize > 0 ? si.cbSize : DEC_MAX_FRAMES * 8 * 2;
            if (cap < AU_FRAMES * 2 * 4 * 2) cap = AU_FRAMES * 2 * 4 * 2;
            MFCreateSample(&os);
            MFCreateMemoryBuffer(cap, &obuf);
            IMFSample_AddBuffer(os, obuf);
            ob.pSample = os;
        }
        hr = IMFTransform_ProcessOutput(d->t, 0, 1, &ob, &st);
        if (ob.pEvents) IMFCollection_Release(ob.pEvents);
        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
            if (obuf) IMFMediaBuffer_Release(obuf);
            if (os) IMFSample_Release(os);
            if (!pick_output(d)) return -1;
            continue;
        }
        if (SUCCEEDED(hr) && ob.pSample) {
            IMFMediaBuffer *cb = NULL;
            if (SUCCEEDED(IMFSample_ConvertToContiguousBuffer(ob.pSample, &cb))) {
                BYTE *q;
                DWORD qlen = 0;
                if (SUCCEEDED(IMFMediaBuffer_Lock(cb, &q, NULL, &qlen))) {
                    frames += convert(d, q, qlen, out + 2 * frames, max_frames - frames);
                    IMFMediaBuffer_Unlock(cb);
                }
                IMFMediaBuffer_Release(cb);
            }
            if (!own) IMFSample_Release(ob.pSample);
        }
        if (obuf) IMFMediaBuffer_Release(obuf);
        if (os) IMFSample_Release(os);
        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) break;
        if (FAILED(hr)) return frames ? frames : -1;
        if (frames >= max_frames) break;
    }
    return frames;
}

void adec_destroy(adec *d)
{
    if (!d) return;
    if (d->t) IMFTransform_Release(d->t);
    if (d->mf) MFShutdown();
    free(d);
}

/* ---------- playback ---------- */

struct aout {
    adec *dec;                     /* session thread */
    uint32_t next_seq;
    bool have_seq, dec_failed;
    float *pcm;                    /* decoder output, session thread */
    SRWLOCK lock;                  /* ring and counters */
    float *ring;
    size_t head, count;
    bool playing;
    ULONGLONG last_push;
    long packets, lost, underruns;
    size_t dropped;
    HANDLE thread, data_ev, stop_ev;
};

static void ring_push(aout *a, const float *p, int frames)
{
    AcquireSRWLockExclusive(&a->lock);
    for (int i = 0; i < frames; i++) {
        size_t pos;
        if (a->count == RING_FRAMES) { a->head = (a->head + 1) % RING_FRAMES; a->count--; a->dropped++; }
        pos = (a->head + a->count) % RING_FRAMES;
        a->ring[2 * pos] = p[2 * i];
        a->ring[2 * pos + 1] = p[2 * i + 1];
        a->count++;
    }
    a->last_push = GetTickCount64();
    ReleaseSRWLockExclusive(&a->lock);
}

/* Fills n frames of the device buffer: queued sound once enough is there, else silence. */
static void fill(aout *a, float *dst, UINT32 n)
{
    UINT32 got = 0;
    AcquireSRWLockExclusive(&a->lock);
    if (!a->playing && a->count >= TARGET_FRAMES) a->playing = true;
    if (a->playing && a->count > HIGH_FRAMES) {          /* a burst: back to the target delay */
        size_t drop = a->count - TARGET_FRAMES;
        a->head = (a->head + drop) % RING_FRAMES;
        a->count -= drop;
        a->dropped += drop;
    }
    if (a->playing) {
        got = (UINT32)MIN((size_t)n, a->count);
        for (UINT32 i = 0; i < got; i++) {
            size_t pos = (a->head + i) % RING_FRAMES;
            dst[2 * i] = a->ring[2 * pos];
            dst[2 * i + 1] = a->ring[2 * pos + 1];
        }
        a->head = (a->head + got) % RING_FRAMES;
        a->count -= got;
        if (got < n) { a->playing = false; a->underruns++; }   /* refill to the target before going on */
    }
    ReleaseSRWLockExclusive(&a->lock);
    if (got < n) memset(dst + 2 * got, 0, (size_t)(n - got) * 2 * sizeof(float));
}

typedef struct dev {
    IMMDeviceEnumerator *en;
    IAudioClient *ac;
    IAudioRenderClient *rc;
    HANDLE ev;
    UINT32 frames;
    wchar_t *id;
    bool running;
} dev;

static void dev_close(dev *d)
{
    if (d->ac && d->running) IAudioClient_Stop(d->ac);
    if (d->rc) IAudioRenderClient_Release(d->rc);
    if (d->ac) IAudioClient_Release(d->ac);
    if (d->id) CoTaskMemFree(d->id);
    d->rc = NULL;
    d->ac = NULL;
    d->id = NULL;
    d->running = false;
}

static wchar_t *default_id(dev *d)
{
    IMMDevice *m = NULL;
    wchar_t *id = NULL;
    if (SUCCEEDED(IMMDeviceEnumerator_GetDefaultAudioEndpoint(d->en, eRender, eConsole, &m))) {
        IMMDevice_GetId(m, &id);
        IMMDevice_Release(m);
    }
    return id;
}

static bool dev_open(dev *d)
{
    IMMDevice *m = NULL;
    WAVEFORMATEXTENSIBLE wf;
    HRESULT hr;
    if (FAILED(IMMDeviceEnumerator_GetDefaultAudioEndpoint(d->en, eRender, eConsole, &m))) return false;
    IMMDevice_GetId(m, &d->id);
    hr = IMMDevice_Activate(m, &k_iid_client, CLSCTX_ALL, NULL, (void **)&d->ac);
    IMMDevice_Release(m);
    if (FAILED(hr)) { dev_close(d); return false; }
    memset(&wf, 0, sizeof wf);
    wf.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    wf.Format.nChannels = 2;
    wf.Format.nSamplesPerSec = RATE;
    wf.Format.wBitsPerSample = 32;
    wf.Format.nBlockAlign = 8;
    wf.Format.nAvgBytesPerSec = RATE * 8;
    wf.Format.cbSize = sizeof wf - sizeof wf.Format;
    wf.Samples.wValidBitsPerSample = 32;
    wf.dwChannelMask = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;
    wf.SubFormat = k_float;
    hr = IAudioClient_Initialize(d->ac, AUDCLNT_SHAREMODE_SHARED,
                                 AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                                 DEVICE_BUF_HNS, 0, (WAVEFORMATEX *)&wf, NULL);
    if (FAILED(hr) || FAILED(IAudioClient_SetEventHandle(d->ac, d->ev)) || FAILED(IAudioClient_GetBufferSize(d->ac, &d->frames)) ||
        FAILED(IAudioClient_GetService(d->ac, &k_iid_render, (void **)&d->rc))) {
        LOG("audio: the output device refused the stream (0x%08lx)", (unsigned long)hr);
        dev_close(d);
        return false;
    }
    LOG("audio: playing on the default output device (%u-frame buffer)", (unsigned)d->frames);
    return true;
}

static DWORD WINAPI render_thread(void *arg)
{
    aout *a = arg;
    dev d = { 0 };
    ULONGLONG check = 0;
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    d.ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (FAILED(CoCreateInstance(&k_clsid_enum, NULL, CLSCTX_ALL, &k_iid_enum, (void **)&d.en)) || !d.ev) {
        LOG("audio: no audio devices (MMDeviceEnumerator)");
        WaitForSingleObject(a->stop_ev, INFINITE);
    }
    while (d.en && WaitForSingleObject(a->stop_ev, 0) != WAIT_OBJECT_0) {
        ULONGLONG idle;
        AcquireSRWLockShared(&a->lock);
        idle = GetTickCount64() - a->last_push;
        ReleaseSRWLockShared(&a->lock);
        if (!d.ac) {
            HANDLE w[2] = { a->stop_ev, a->data_ev };
            if (idle > IDLE_MS) { WaitForMultipleObjects(2, w, FALSE, INFINITE); continue; }     /* nothing to play */
            if (!dev_open(&d)) { WaitForSingleObject(a->stop_ev, 1000); continue; }
        }
        if (!d.running) {
            HANDLE w[2] = { a->stop_ev, a->data_ev };
            if (idle > IDLE_MS) { WaitForMultipleObjects(2, w, FALSE, INFINITE); continue; }
            IAudioClient_Reset(d.ac);
            if (FAILED(IAudioClient_Start(d.ac))) { dev_close(&d); continue; }
            d.running = true;
        }
        {
            HANDLE w[2] = { a->stop_ev, d.ev };
            UINT32 pad = 0, n;
            BYTE *buf;
            HRESULT hr;
            if (WaitForMultipleObjects(2, w, FALSE, 200) == WAIT_OBJECT_0) break;
            hr = IAudioClient_GetCurrentPadding(d.ac, &pad);
            if (SUCCEEDED(hr) && (n = d.frames - pad) > 0 && SUCCEEDED(hr = IAudioRenderClient_GetBuffer(d.rc, n, &buf))) {
                fill(a, (float *)buf, n);
                hr = IAudioRenderClient_ReleaseBuffer(d.rc, n, 0);
            }
            if (FAILED(hr)) {                              /* device gone (unplugged, changed): open the default again */
                LOG("audio: output device lost (0x%08lx): reopening", (unsigned long)hr);
                dev_close(&d);
                continue;
            }
            if (idle > IDLE_MS) {                          /* the Mac is silent: let the device rest */
                IAudioClient_Stop(d.ac);
                d.running = false;
            }
            if (GetTickCount64() - check > 2000) {         /* the default output changed: follow it */
                wchar_t *id = default_id(&d);
                check = GetTickCount64();
                if (id && d.id && wcscmp(id, d.id)) { LOG("audio: the default output device changed"); dev_close(&d); }
                if (id) CoTaskMemFree(id);
            }
        }
    }
    dev_close(&d);
    if (d.en) IMMDeviceEnumerator_Release(d.en);
    if (d.ev) CloseHandle(d.ev);
    CoUninitialize();
    return 0;
}

aout *aout_create(void)
{
    aout *a = calloc(1, sizeof *a);
    if (!a) return NULL;
    InitializeSRWLock(&a->lock);
    a->ring = calloc((size_t)RING_FRAMES * 2, sizeof(float));
    a->pcm = calloc((size_t)DEC_MAX_FRAMES * 2, sizeof(float));
    a->data_ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    a->stop_ev = CreateEventW(NULL, TRUE, FALSE, NULL);
    a->last_push = GetTickCount64();
    if (!a->ring || !a->pcm || !a->data_ev || !a->stop_ev || !(a->thread = CreateThread(NULL, 0, render_thread, a, 0, NULL))) {
        if (a->data_ev) CloseHandle(a->data_ev);
        if (a->stop_ev) CloseHandle(a->stop_ev);
        free(a->ring);
        free(a->pcm);
        free(a);
        return NULL;
    }
    return a;
}

void aout_push(aout *a, uint32_t seq, const uint8_t *au, size_t len)
{
    int frames;
    bool gap;
    if (!a || a->dec_failed) return;
    if (!a->dec) {
        char err[120];
        if (!(a->dec = adec_create(err, sizeof err))) {
            LOG("audio: %s", err);
            a->dec_failed = true;
            return;
        }
    }
    gap = a->have_seq && seq != a->next_seq;
    if (gap) a->lost += (long)(seq - a->next_seq);
    a->have_seq = true;
    a->next_seq = seq + 1;
    a->packets++;
    frames = adec_decode(a->dec, au, len, gap, a->pcm, DEC_MAX_FRAMES);
    if (frames > 0) ring_push(a, a->pcm, frames);
    SetEvent(a->data_ev);
}

void aout_destroy(aout *a)
{
    if (!a) return;
    SetEvent(a->stop_ev);
    WaitForSingleObject(a->thread, INFINITE);
    CloseHandle(a->thread);
    CloseHandle(a->data_ev);
    CloseHandle(a->stop_ev);
    LOG("audio: %ld packet(s), %ld lost, %ld refill(s), %.0f ms dropped to keep the delay short", a->packets, a->lost, a->underruns,
        (double)a->dropped * 1000.0 / RATE);
    adec_destroy(a->dec);
    free(a->ring);
    free(a->pcm);
    free(a);
}
