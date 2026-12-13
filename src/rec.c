/* Screen recording (see rec.h): Media Foundation sink writer (H.264 + AAC in MP4), WASAPI capture. */
#define COBJMACROS
#include "rec.h"
#include "shot.h"
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <codecapi.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <objbase.h>
#include <shlobj.h>
#include <knownfolders.h>
#include <stdio.h>

#ifndef AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM
#define AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM 0x80000000
#endif
#ifndef AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY
#define AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY 0x08000000
#endif

#define FPS          30
#define MAX_W        3840
#define MAX_H        2160
#define RATE         48000
#define CHUNK        480                    /* 10 ms of sound per mixing step */
#define LATENCY      (RATE * 200 / 1000)    /* the mix runs 200 ms behind real time, for late packets */
#define REANCHOR     (RATE * 40 / 1000)     /* a packet this far from where it was expected starts anew */
#define SRC_FRAMES   (RATE * 2)             /* per-source queue: 2 s */
#define OUT_FRAMES   (RATE * 4)             /* mixed sound waiting for the writer: 4 s */
#define DISK_START   (2ull << 30)           /* free space needed to start */
#define DISK_STOP    (1ull << 30)           /* below this the recording stops */

static const CLSID k_clsid_enum = { 0xbcde0395, 0xe52f, 0x467c, { 0x8e, 0x3d, 0xc4, 0x57, 0x92, 0x91, 0x69, 0x2e } };
static const IID k_iid_enum = { 0xa95664d2, 0x9614, 0x4f35, { 0xa7, 0x46, 0xde, 0x8d, 0xb6, 0x36, 0x17, 0xe6 } };
static const IID k_iid_client = { 0x1cb9ad4c, 0xdbfa, 0x4c32, { 0xb1, 0x78, 0xc2, 0xf5, 0x68, 0xa7, 0x03, 0xb2 } };
static const IID k_iid_capture = { 0xc8adbd64, 0xe71e, 0x48a0, { 0xa4, 0xde, 0x18, 0x5c, 0x39, 0x5c, 0xd3, 0x17 } };
static const GUID k_float = { 0x00000003, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71 } };

/* One sound source (the PC's output, the microphone): float stereo, placed on the recording's timeline. */
typedef struct src {
    IAudioClient *ac;
    IAudioCaptureClient *cc;
    float *q;                  /* SRC_FRAMES * 2 */
    int64_t start;             /* timeline frame of q[0]; -1 = empty */
    int len;                   /* frames queued */
    int ch;                    /* channels of the device's stream (2, or the mix format's) */
    const char *what;
} src;

static struct {
    HWND owner;
    HANDLE writer, audio, audio_ready, wake;
    volatile LONG stop, active;
    CRITICAL_SECTION cs;
    bool cs_ok;
    int w, h;
    bool mic, sound;           /* microphone asked for; a sound track in the file */
    wchar_t dir[MAX_PATH], path[MAX_PATH], name[160];
    LARGE_INTEGER qpf, t0;
    volatile LONG started;     /* t0 is set: frames and sound may flow */
    /* frames: three buffers, UI's back one, the newest committed (pending), the writer's */
    u32 *buf[3];
    int back, pending, cur;
    int64_t next_cap;          /* UI: index of the next frame wanted */
    /* mixed sound for the writer: s16 stereo, a ring of OUT_FRAMES */
    short *out;
    int64_t out_w, out_r;      /* frames written by the audio thread / taken by the writer */
    /* result */
    bool init_ok, ok;
    wchar_t why[160];          /* why it stopped or failed (empty = asked to) */
    int64_t frames, dup_late;
    double secs;
    char sound_note[96];
} R;

static int64_t now_100ns(void)
{
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    t.QuadPart -= R.t0.QuadPart;
    return t.QuadPart / R.qpf.QuadPart * 10000000 + t.QuadPart % R.qpf.QuadPart * 10000000 / R.qpf.QuadPart;
}

static int64_t frame_time(int64_t n) { return n * 10000000 / FPS; }

static void set_why(const wchar_t *fmt, unsigned long v)
{
    EnterCriticalSection(&R.cs);
    if (!R.why[0]) { _snwprintf(R.why, ARRAY_LEN(R.why) - 1, fmt, v); R.why[ARRAY_LEN(R.why) - 1] = 0; }
    LeaveCriticalSection(&R.cs);
}

/* ---------- sound ---------- */

static bool src_open(src *s, IMMDeviceEnumerator *en, EDataFlow flow, bool loopback)
{
    IMMDevice *m = NULL;
    WAVEFORMATEXTENSIBLE wf;
    WAVEFORMATEX *mix = NULL;
    DWORD flags = loopback ? AUDCLNT_STREAMFLAGS_LOOPBACK : 0;
    HRESULT hr;
    if (FAILED(IMMDeviceEnumerator_GetDefaultAudioEndpoint(en, flow, eConsole, &m))) return false;
    hr = IMMDevice_Activate(m, &k_iid_client, CLSCTX_ALL, NULL, (void **)&s->ac);
    if (FAILED(hr)) { IMMDevice_Release(m); return false; }
    s->ch = 2;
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
    hr = IAudioClient_Initialize(s->ac, AUDCLNT_SHAREMODE_SHARED,
                                 flags | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                                 2000000, 0, (WAVEFORMATEX *)&wf, NULL);
    if (FAILED(hr)) {
        /* No conversion offered: the device's own mix format, if it is float at 48 kHz (the usual one). */
        IAudioClient_Release(s->ac);
        s->ac = NULL;
        if (SUCCEEDED(IMMDevice_Activate(m, &k_iid_client, CLSCTX_ALL, NULL, (void **)&s->ac)) &&
            SUCCEEDED(IAudioClient_GetMixFormat(s->ac, &mix)) && mix->nSamplesPerSec == RATE && mix->wBitsPerSample == 32 &&
            mix->nChannels >= 1 &&
            (mix->wFormatTag == WAVE_FORMAT_IEEE_FLOAT ||
             (mix->wFormatTag == WAVE_FORMAT_EXTENSIBLE && IsEqualGUID(&((WAVEFORMATEXTENSIBLE *)mix)->SubFormat, &k_float)))) {
            s->ch = mix->nChannels;
            hr = IAudioClient_Initialize(s->ac, AUDCLNT_SHAREMODE_SHARED, flags, 2000000, 0, mix, NULL);
            if (SUCCEEDED(hr)) LOG("rec: %s in its own format (%d channels)", s->what, s->ch);
        } else {
            hr = E_FAIL;
        }
        CoTaskMemFree(mix);
    }
    IMMDevice_Release(m);
    if (!s->ac || FAILED(hr) || FAILED(IAudioClient_GetService(s->ac, &k_iid_capture, (void **)&s->cc)) ||
        !(s->q = malloc(sizeof(float) * 2 * SRC_FRAMES)) || FAILED(IAudioClient_Start(s->ac))) {
        LOG("rec: %s refused the capture (0x%08lx)", s->what, (unsigned long)hr);
        return false;
    }
    s->start = -1;
    return true;
}

static void src_close(src *s)
{
    if (s->ac) IAudioClient_Stop(s->ac);
    if (s->cc) IAudioCaptureClient_Release(s->cc);
    if (s->ac) IAudioClient_Release(s->ac);
    free(s->q);
    memset(s, 0, sizeof *s);
}

/* Places n frames (NULL = silence) that start at timeline frame tf; mix_pos: frames already mixed. */
static void src_put(src *s, const float *px, int n, int64_t tf, int64_t mix_pos)
{
    int skip = 0;
    if (s->start >= 0) {
        int64_t expect = s->start + s->len;
        if (tf > expect + REANCHOR || tf < expect - REANCHOR) {
            if (tf > expect) {                                  /* a gap (nothing was playing): silence */
                int64_t gap = MIN(tf - expect, (int64_t)SRC_FRAMES);
                while (gap > 0 && s->len < SRC_FRAMES) {
                    s->q[s->len * 2] = s->q[s->len * 2 + 1] = 0;
                    s->len++;
                    gap--;
                }
            } else {                                            /* behind what is queued: drop the overlap */
                skip = (int)MIN((int64_t)n, expect - tf);
            }
        }
    } else {
        if (tf < mix_pos) skip = (int)MIN((int64_t)n, mix_pos - tf);
        s->start = MAX(tf, mix_pos);
        s->len = 0;
    }
    for (int i = skip; i < n && s->len < SRC_FRAMES; i++, s->len++) {   /* first two channels; mono to both */
        s->q[s->len * 2] = px ? px[i * s->ch] : 0.0f;
        s->q[s->len * 2 + 1] = px ? px[i * s->ch + (s->ch > 1)] : 0.0f;
    }
}

static void src_read(src *s, int64_t mix_pos)
{
    BYTE *data;
    UINT32 frames, next = 0;
    DWORD flags;
    UINT64 pos, qpc;
    LARGE_INTEGER t0_100;
    t0_100.QuadPart = R.t0.QuadPart / R.qpf.QuadPart * 10000000 + R.t0.QuadPart % R.qpf.QuadPart * 10000000 / R.qpf.QuadPart;
    while (s->cc && SUCCEEDED(IAudioCaptureClient_GetNextPacketSize(s->cc, &next)) && next > 0) {
        if (FAILED(IAudioCaptureClient_GetBuffer(s->cc, &data, &frames, &flags, &pos, &qpc))) break;
        if (frames > 0) {
            int64_t tf = ((int64_t)qpc - t0_100.QuadPart) * RATE / 10000000;
            src_put(s, (flags & AUDCLNT_BUFFERFLAGS_SILENT) ? NULL : (const float *)data, (int)frames, tf, mix_pos);
        }
        IAudioCaptureClient_ReleaseBuffer(s->cc, frames);
    }
}

/* Takes CHUNK frames of the source at mix_pos into mix (added). */
static void src_mix(src *s, float *mix, int64_t mix_pos)
{
    int drop;
    if (!s->ac || s->start < 0) return;
    for (int i = 0; i < CHUNK; i++) {
        int64_t k = mix_pos + i - s->start;
        if (k >= 0 && k < s->len) { mix[i * 2] += s->q[k * 2]; mix[i * 2 + 1] += s->q[k * 2 + 1]; }
    }
    drop = (int)MAX((int64_t)0, MIN((int64_t)s->len, mix_pos + CHUNK - s->start));
    if (drop > 0) {
        memmove(s->q, s->q + drop * 2, sizeof(float) * 2 * (size_t)(s->len - drop));
        s->len -= drop;
        s->start += drop;
    }
    if (s->len == 0) s->start = -1;
}

static DWORD WINAPI audio_thread(void *arg)
{
    IMMDeviceEnumerator *en = NULL;
    src out = { .what = "the PC's output" }, mic = { .what = "the microphone" };
    HRESULT co = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    int64_t mix_pos = 0;
    float mix[CHUNK * 2];
    bool any = false;
    (void)arg;
    if (SUCCEEDED(CoCreateInstance(&k_clsid_enum, NULL, CLSCTX_ALL, &k_iid_enum, (void **)&en))) {
        if (!src_open(&out, en, eRender, true)) src_close(&out);
        if (R.mic && !src_open(&mic, en, eCapture, false)) src_close(&mic);
    }
    any = out.ac || mic.ac;
    snprintf(R.sound_note, sizeof R.sound_note, "%s%s%s%s", out.ac ? "PC sound" : "", out.ac && mic.ac ? " + " : "",
             mic.ac ? "microphone" : "", R.mic && !mic.ac ? (any ? " (microphone refused)" : "microphone refused") : "");
    R.sound = any;
    SetEvent(R.audio_ready);                              /* the writer knows whether there is a sound track */
    while (any) {
        bool last = R.stop != 0;           /* stopping: one more pass, up to now, so the sound ends with the picture */
        int64_t target;
        if (!last) Sleep(10);
        if (!R.started) { if (last) break; continue; }
        src_read(&out, mix_pos);
        src_read(&mic, mix_pos);
        target = now_100ns() * RATE / 10000000 - (last ? 0 : LATENCY);
        while (mix_pos + CHUNK <= target) {
            memset(mix, 0, sizeof mix);
            src_mix(&out, mix, mix_pos);
            src_mix(&mic, mix, mix_pos);
            EnterCriticalSection(&R.cs);
            if (R.out_w - R.out_r + CHUNK <= OUT_FRAMES) {
                for (int i = 0; i < CHUNK; i++) {
                    int64_t k = (R.out_w + i) % OUT_FRAMES;
                    for (int ch = 0; ch < 2; ch++) {
                        float v = mix[i * 2 + ch] * 32767.0f;
                        R.out[k * 2 + ch] = (short)(v > 32767.0f ? 32767 : v < -32768.0f ? -32768 : (int)v);
                    }
                }
                R.out_w += CHUNK;
            }
            LeaveCriticalSection(&R.cs);
            mix_pos += CHUNK;
        }
        if (last) break;
    }
    src_close(&out);
    src_close(&mic);
    if (en) IMMDeviceEnumerator_Release(en);
    if (SUCCEEDED(co)) CoUninitialize();
    return 0;
}

/* ---------- the file ---------- */

static HRESULT set_size(IMFMediaType *t, const GUID *key, UINT32 a, UINT32 b)
{
    return IMFMediaType_SetUINT64(t, key, ((UINT64)a << 32) | b);
}

static HRESULT add_video(IMFSinkWriter *sw, DWORD *idx)
{
    IMFMediaType *o = NULL, *i = NULL;
    UINT32 rate = (UINT32)MIN(20000000.0, MAX(2000000.0, (double)R.w * R.h * FPS * 0.09));
    HRESULT hr = MFCreateMediaType(&o);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetGUID(o, &MF_MT_MAJOR_TYPE, &MFMediaType_Video);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetGUID(o, &MF_MT_SUBTYPE, &MFVideoFormat_H264);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetUINT32(o, &MF_MT_AVG_BITRATE, rate);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetUINT32(o, &MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetUINT32(o, &MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_High);
    if (SUCCEEDED(hr)) hr = set_size(o, &MF_MT_FRAME_SIZE, (UINT32)R.w, (UINT32)R.h);
    if (SUCCEEDED(hr)) hr = set_size(o, &MF_MT_FRAME_RATE, FPS, 1);
    if (SUCCEEDED(hr)) hr = set_size(o, &MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    if (SUCCEEDED(hr)) hr = IMFSinkWriter_AddStream(sw, o, idx);
    if (SUCCEEDED(hr)) hr = MFCreateMediaType(&i);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetGUID(i, &MF_MT_MAJOR_TYPE, &MFMediaType_Video);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetGUID(i, &MF_MT_SUBTYPE, &MFVideoFormat_RGB32);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetUINT32(i, &MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetUINT32(i, &MF_MT_DEFAULT_STRIDE, (UINT32)(R.w * 4));   /* top-down */
    if (SUCCEEDED(hr)) hr = set_size(i, &MF_MT_FRAME_SIZE, (UINT32)R.w, (UINT32)R.h);
    if (SUCCEEDED(hr)) hr = set_size(i, &MF_MT_FRAME_RATE, FPS, 1);
    if (SUCCEEDED(hr)) hr = set_size(i, &MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    if (SUCCEEDED(hr)) hr = IMFSinkWriter_SetInputMediaType(sw, *idx, i, NULL);
    if (SUCCEEDED(hr)) LOG("rec: H.264 %dx%d at %d fps, %u kbit/s", R.w, R.h, FPS, rate / 1000);
    if (o) IMFMediaType_Release(o);
    if (i) IMFMediaType_Release(i);
    return hr;
}

static HRESULT add_audio(IMFSinkWriter *sw, DWORD *idx)
{
    IMFMediaType *o = NULL, *i = NULL;
    HRESULT hr = MFCreateMediaType(&o);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetGUID(o, &MF_MT_MAJOR_TYPE, &MFMediaType_Audio);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetGUID(o, &MF_MT_SUBTYPE, &MFAudioFormat_AAC);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetUINT32(o, &MF_MT_AUDIO_SAMPLES_PER_SECOND, RATE);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetUINT32(o, &MF_MT_AUDIO_NUM_CHANNELS, 2);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetUINT32(o, &MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetUINT32(o, &MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 24000);   /* 192 kbit/s */
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetUINT32(o, &MF_MT_AAC_AUDIO_PROFILE_LEVEL_INDICATION, 0x29);
    if (SUCCEEDED(hr)) hr = IMFSinkWriter_AddStream(sw, o, idx);
    if (SUCCEEDED(hr)) hr = MFCreateMediaType(&i);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetGUID(i, &MF_MT_MAJOR_TYPE, &MFMediaType_Audio);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetGUID(i, &MF_MT_SUBTYPE, &MFAudioFormat_PCM);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetUINT32(i, &MF_MT_AUDIO_SAMPLES_PER_SECOND, RATE);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetUINT32(i, &MF_MT_AUDIO_NUM_CHANNELS, 2);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetUINT32(i, &MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetUINT32(i, &MF_MT_AUDIO_BLOCK_ALIGNMENT, 4);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetUINT32(i, &MF_MT_AUDIO_AVG_BYTES_PER_SECOND, RATE * 4);
    if (SUCCEEDED(hr)) hr = IMFSinkWriter_SetInputMediaType(sw, *idx, i, NULL);
    if (o) IMFMediaType_Release(o);
    if (i) IMFMediaType_Release(i);
    return hr;
}

static HRESULT write_buffer(IMFSinkWriter *sw, DWORD idx, IMFMediaBuffer *b, int64_t t, int64_t d)
{
    IMFSample *s = NULL;
    HRESULT hr = MFCreateSample(&s);
    if (SUCCEEDED(hr)) hr = IMFSample_AddBuffer(s, b);
    if (SUCCEEDED(hr)) hr = IMFSample_SetSampleTime(s, t);
    if (SUCCEEDED(hr)) hr = IMFSample_SetSampleDuration(s, d);
    if (SUCCEEDED(hr)) hr = IMFSinkWriter_WriteSample(sw, idx, s);
    if (s) IMFSample_Release(s);
    return hr;
}

/* A frame for the file: the newest committed one (copied), else NULL. */
static IMFMediaBuffer *take_frame(void)
{
    IMFMediaBuffer *b = NULL;
    BYTE *p;
    DWORD size = (DWORD)R.w * R.h * 4;
    int take;
    EnterCriticalSection(&R.cs);
    take = R.pending;
    if (take >= 0) { R.pending = -1; R.cur = take; }
    LeaveCriticalSection(&R.cs);
    if (take < 0) return NULL;
    if (FAILED(MFCreateMemoryBuffer(size, &b))) return NULL;
    if (SUCCEEDED(IMFMediaBuffer_Lock(b, &p, NULL, NULL))) {
        memcpy(p, R.buf[take], size);
        IMFMediaBuffer_Unlock(b);
        IMFMediaBuffer_SetCurrentLength(b, size);
    }
    return b;
}

static IMFMediaBuffer *black_frame(void)
{
    IMFMediaBuffer *b = NULL;
    BYTE *p;
    DWORD size = (DWORD)R.w * R.h * 4;
    if (FAILED(MFCreateMemoryBuffer(size, &b))) return NULL;
    if (SUCCEEDED(IMFMediaBuffer_Lock(b, &p, NULL, NULL))) {
        for (DWORD k = 0; k < size; k += 4) { p[k] = p[k + 1] = p[k + 2] = 0; p[k + 3] = 255; }
        IMFMediaBuffer_Unlock(b);
        IMFMediaBuffer_SetCurrentLength(b, size);
    }
    return b;
}

/* Mixed sound that is ready: one sample. */
static HRESULT write_sound(IMFSinkWriter *sw, DWORD idx)
{
    IMFMediaBuffer *b = NULL;
    BYTE *p;
    int64_t from, n;
    HRESULT hr = S_OK;
    EnterCriticalSection(&R.cs);
    from = R.out_r;
    n = R.out_w - R.out_r;
    LeaveCriticalSection(&R.cs);
    if (n <= 0) return S_OK;
    if (FAILED(hr = MFCreateMemoryBuffer((DWORD)(n * 4), &b))) return hr;
    if (SUCCEEDED(hr = IMFMediaBuffer_Lock(b, &p, NULL, NULL))) {
        for (int64_t i = 0; i < n; i++) memcpy(p + i * 4, R.out + ((from + i) % OUT_FRAMES) * 2, 4);
        IMFMediaBuffer_Unlock(b);
        IMFMediaBuffer_SetCurrentLength(b, (DWORD)(n * 4));
        hr = write_buffer(sw, idx, b, from * 10000000 / RATE, (from + n) * 10000000 / RATE - from * 10000000 / RATE);
    }
    IMFMediaBuffer_Release(b);
    EnterCriticalSection(&R.cs);
    R.out_r = from + n;
    LeaveCriticalSection(&R.cs);
    return hr;
}

static bool disk_low(void)
{
    ULARGE_INTEGER free_b;
    return GetDiskFreeSpaceExW(R.dir, &free_b, NULL, NULL) && free_b.QuadPart < DISK_STOP;
}

static DWORD WINAPI writer_thread(void *arg)
{
    IMFAttributes *a = NULL;
    IMFSinkWriter *sw = NULL;
    IMFMediaBuffer *last = NULL;
    DWORD vidx = 0, aidx = 0;
    bool mf = false, writing = false;
    int64_t n = 0, next_disk = 10000000LL * 10;
    HRESULT hr, co = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    (void)arg;
    hr = MFStartup(MF_VERSION, MFSTARTUP_LITE);
    mf = SUCCEEDED(hr);
    if (SUCCEEDED(hr)) hr = MFCreateAttributes(&a, 2);
    if (SUCCEEDED(hr)) hr = IMFAttributes_SetUINT32(a, &MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
    if (SUCCEEDED(hr)) hr = IMFAttributes_SetGUID(a, &MF_TRANSCODE_CONTAINERTYPE, &MFTranscodeContainerType_MPEG4);
    if (SUCCEEDED(hr)) hr = MFCreateSinkWriterFromURL(R.path, NULL, a, &sw);
    if (FAILED(hr)) set_why(L"File video non creato (errore 0x%08lx)", (unsigned long)hr);
    if (SUCCEEDED(hr) && FAILED(hr = add_video(sw, &vidx)))
        set_why(L"Codifica H.264 non disponibile su questo PC (errore 0x%08lx)", (unsigned long)hr);
    if (SUCCEEDED(hr)) {
        WaitForSingleObject(R.audio_ready, 5000);        /* the audio thread has opened its devices */
        if (R.sound && FAILED(add_audio(sw, &aidx))) {
            LOG("rec: no AAC encoder: the file has no sound");
            R.sound = false;
            snprintf(R.sound_note, sizeof R.sound_note, "no sound (no AAC encoder)");
        }
    }
    if (SUCCEEDED(hr) && FAILED(hr = IMFSinkWriter_BeginWriting(sw)))
        set_why(L"Registrazione non avviata (errore 0x%08lx)", (unsigned long)hr);
    R.init_ok = SUCCEEDED(hr);
    if (R.init_ok) {      /* which encoder Windows picked: the GPU's has a hardware URL */
        IMFTransform *enc = NULL;
        IMFAttributes *ea = NULL;
        wchar_t fname[128] = L"";
        bool hw = false;
        if (SUCCEEDED(IMFSinkWriter_GetServiceForStream(sw, vidx, &GUID_NULL, &IID_IMFTransform, (void **)&enc)) &&
            SUCCEEDED(IMFTransform_GetAttributes(enc, &ea))) {
            UINT32 len = 0;
            hw = SUCCEEDED(IMFAttributes_GetStringLength(ea, &MFT_ENUM_HARDWARE_URL_Attribute, &len));
            IMFAttributes_GetString(ea, &MFT_FRIENDLY_NAME_Attribute, fname, ARRAY_LEN(fname), NULL);
        }
        LOG("rec: H.264 encoder on the %s%s%ls", hw ? "GPU" : "processor (or unknown)", fname[0] ? ": " : "", fname);
        if (ea) IMFAttributes_Release(ea);
        if (enc) IMFTransform_Release(enc);
    }
    if (R.init_ok && !R.stop) {     /* stopped while starting: nothing recorded, the file goes */
        writing = true;
        QueryPerformanceCounter(&R.t0);
        InterlockedExchange(&R.started, 1);
        LOG("rec: recording to %ls (%s)", R.name, R.sound_note[0] ? R.sound_note : "no sound");
    }
    while (writing && !R.stop) {
        int64_t now = now_100ns(), wait_ms;
        /* video: one sample per frame time, the newest frame or the previous one again */
        while (frame_time(n) <= now && !R.stop) {
            IMFMediaBuffer *b = take_frame();
            if (b) { if (last) IMFMediaBuffer_Release(last); last = b; }
            else if (!last) last = black_frame();
            if (!last) { set_why(L"Memoria insufficiente per la registrazione", 0); R.stop = 1; break; }
            if (FAILED(hr = write_buffer(sw, vidx, last, frame_time(n), frame_time(n + 1) - frame_time(n)))) {
                set_why(L"Registrazione interrotta (errore 0x%08lx)", (unsigned long)hr);
                R.stop = 1;
                break;
            }
            R.frames++;
            n++;
            now = now_100ns();
            if (now - frame_time(n) > 10000000) {            /* more than 1 s behind: the encoder is too slow */
                int64_t skip = now * FPS / 10000000 - n;
                if (R.dup_late++ < 5) LOG("rec: the encoder is %lld frames behind: they are skipped", (long long)skip);
                n += skip;
            }
        }
        if (R.sound && FAILED(hr = write_sound(sw, aidx))) {
            LOG("rec: sound sample refused (0x%08lx)", (unsigned long)hr);
        }
        if (now >= next_disk) {
            next_disk = now + 10000000LL * 10;
            if (disk_low()) { set_why(L"Registrazione fermata: meno di 1 GB libero sul disco", 0); break; }
        }
        wait_ms = (frame_time(n) - now_100ns()) / 10000;
        WaitForSingleObject(R.wake, (DWORD)MAX(1, MIN(wait_ms, 50)));
    }
    InterlockedExchange(&R.active, 0);
    if (writing) {
        if (R.sound) {
            if (R.audio) WaitForSingleObject(R.audio, 3000);   /* its last pass, up to the stop */
            write_sound(sw, aidx);
        }
        R.secs = (double)frame_time(n) / 1e7;
        hr = IMFSinkWriter_Finalize(sw);
        R.ok = SUCCEEDED(hr);
        if (!R.ok) set_why(L"File video non chiuso correttamente (errore 0x%08lx)", (unsigned long)hr);
        LOG("rec: %s, %.1f s, %lld frames", R.ok ? "file closed" : "file NOT closed", R.secs, (long long)R.frames);
    }
    if (last) IMFMediaBuffer_Release(last);
    if (sw) IMFSinkWriter_Release(sw);
    if (a) IMFAttributes_Release(a);
    if (mf) MFShutdown();
    if (SUCCEEDED(co)) CoUninitialize();
    if (R.owner) PostMessageW(R.owner, WM_APP_REC, 0, 0);   /* finished, or failed to start: rec_finished tells */
    return 0;
}

/* ---------- UI side ---------- */

static wchar_t g_test_dir[MAX_PATH];

void rec_test_folder(const wchar_t *dir) { wcsncpy(g_test_dir, dir ? dir : L"", ARRAY_LEN(g_test_dir) - 1); }

const wchar_t *rec_path(void) { return R.path; }

static void release_all(void)
{
    InterlockedExchange(&R.stop, 1);
    /* the writer first: it waits for the audio thread's last pass itself */
    if (R.writer) { WaitForSingleObject(R.writer, 30000); CloseHandle(R.writer); R.writer = NULL; }
    if (R.audio) { WaitForSingleObject(R.audio, 5000); CloseHandle(R.audio); R.audio = NULL; }
    if (R.audio_ready) { CloseHandle(R.audio_ready); R.audio_ready = NULL; }
    if (R.wake) { CloseHandle(R.wake); R.wake = NULL; }
    for (int i = 0; i < 3; i++) { free(R.buf[i]); R.buf[i] = NULL; }
    free(R.out);
    R.out = NULL;
}

bool rec_start(HWND owner, int w, int h, bool mic, const wchar_t *mac, wchar_t *msg, size_t n)
{
    PWSTR vids = NULL;
    ULARGE_INTEGER free_b;
    wchar_t base[128];
    msg[0] = 0;
    if (R.writer) { _snwprintf(msg, n - 1, L"Registrazione precedente ancora in chiusura"); return false; }
    if (w <= 0 || h <= 0) { _snwprintf(msg, n - 1, L"Nessuna immagine del Mac da registrare"); return false; }
    if (!R.cs_ok) { InitializeCriticalSection(&R.cs); R.cs_ok = true; }
    /* Even sizes (the encoder's 4:2:0), 4K at most, the picture's shape kept. */
    if (w > MAX_W || h > MAX_H) {
        double s = MIN((double)MAX_W / w, (double)MAX_H / h);
        w = (int)(w * s);
        h = (int)(h * s);
    }
    w &= ~1;
    h &= ~1;
    if (w < 64 || h < 64) { _snwprintf(msg, n - 1, L"Immagine del Mac troppo piccola da registrare"); return false; }
    R.dir[0] = 0;
    if (g_test_dir[0]) wcsncpy(R.dir, g_test_dir, ARRAY_LEN(R.dir) - 1);
    else if (SUCCEEDED(SHGetKnownFolderPath(&FOLDERID_Videos, KF_FLAG_DONT_VERIFY, NULL, &vids)) && vids &&
        wcslen(vids) + 10 < ARRAY_LEN(R.dir))
        _snwprintf(R.dir, ARRAY_LEN(R.dir) - 1, L"%ls\\remmacc", vids);
    CoTaskMemFree(vids);
    if (!R.dir[0]) { _snwprintf(msg, n - 1, L"Cartella Video non disponibile"); return false; }
    CreateDirectoryW(R.dir, NULL);
    if (GetDiskFreeSpaceExW(R.dir, &free_b, NULL, NULL) && free_b.QuadPart < DISK_START) {
        _snwprintf(msg, n - 1, L"Meno di 2 GB liberi sul disco: registrazione non avviata");
        return false;
    }
    shot_base_name(mac, base, ARRAY_LEN(base));
    _snwprintf(R.name, ARRAY_LEN(R.name) - 1, L"%ls.mp4", base);
    for (int k = 2; k < 100; k++) {                      /* never overwrite */
        _snwprintf(R.path, ARRAY_LEN(R.path) - 1, L"%ls\\%ls", R.dir, R.name);
        if (GetFileAttributesW(R.path) == INVALID_FILE_ATTRIBUTES) break;
        _snwprintf(R.name, ARRAY_LEN(R.name) - 1, L"%ls-%d.mp4", base, k);
    }
    R.owner = owner;
    R.w = w;
    R.h = h;
    R.mic = mic;
    R.sound = false;
    R.stop = 0;
    R.started = 0;
    R.init_ok = R.ok = false;
    R.why[0] = 0;
    R.sound_note[0] = 0;
    R.frames = R.dup_late = 0;
    R.secs = 0;
    R.back = 0;
    R.pending = -1;
    R.cur = 2;
    R.next_cap = 0;
    R.out_w = R.out_r = 0;
    QueryPerformanceFrequency(&R.qpf);
    QueryPerformanceCounter(&R.t0);
    for (int i = 0; i < 3; i++) R.buf[i] = malloc((size_t)w * h * 4);
    R.out = malloc(sizeof(short) * 2 * OUT_FRAMES);
    R.audio_ready = CreateEventW(NULL, FALSE, FALSE, NULL);
    R.wake = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!R.buf[0] || !R.buf[1] || !R.buf[2] || !R.out || !R.audio_ready || !R.wake) {
        release_all();
        _snwprintf(msg, n - 1, L"Memoria insufficiente per la registrazione");
        return false;
    }
    InterlockedExchange(&R.active, 1);
    R.audio = CreateThread(NULL, 0, audio_thread, NULL, 0, NULL);
    if (!R.audio) SetEvent(R.audio_ready);                /* no sound: the writer must not wait */
    /* The encoder starts on the writer thread (up to a second or two) while the UI goes on; frames are
       taken once it runs (rec_frame_due), and WM_APP_REC comes, with the reason, if it cannot start. */
    R.writer = CreateThread(NULL, 0, writer_thread, NULL, 0, NULL);
    if (!R.writer) {
        InterlockedExchange(&R.active, 0);
        release_all();
        _snwprintf(msg, n - 1, L"Registrazione non avviata");
        return false;
    }
    _snwprintf(msg, n - 1, L"Registrazione avviata: Video\\remmacc\\%ls", R.name);
    return true;
}

bool rec_active(void) { return R.active != 0 && !R.stop; }

double rec_seconds(void)
{
    LARGE_INTEGER t;
    if (!rec_active() || !R.started) return 0;
    QueryPerformanceCounter(&t);
    return (double)(t.QuadPart - R.t0.QuadPart) / (double)R.qpf.QuadPart;
}

void rec_stop(void)
{
    if (!R.writer) return;
    InterlockedExchange(&R.stop, 1);
    if (R.wake) SetEvent(R.wake);
}

void rec_finished(wchar_t *msg, size_t n)
{
    unsigned mins, secs;
    WIN32_FILE_ATTRIBUTE_DATA fa;
    double mb = 0;
    release_all();
    if (!R.init_ok || !R.frames) {                        /* it did not start, or was stopped before it did */
        DeleteFileW(R.path);
        _snwprintf(msg, n - 1, L"%ls", R.why[0] ? R.why : R.init_ok ? L"Registrazione annullata" : L"Registrazione non avviata");
        msg[n - 1] = 0;
        return;
    }
    if (GetFileAttributesExW(R.path, GetFileExInfoStandard, &fa))
        mb = ((double)fa.nFileSizeHigh * 4294967296.0 + fa.nFileSizeLow) / (1024.0 * 1024.0);
    mins = (unsigned)(R.secs / 60);
    secs = (unsigned)R.secs % 60;
    if (R.ok && !R.why[0])
        _snwprintf(msg, n - 1, L"Registrazione salvata in Video\\remmacc: %ls (%u:%02u, %.0f MB)", R.name, mins, secs, mb);
    else if (R.ok)
        _snwprintf(msg, n - 1, L"%ls. Salvata in Video\\remmacc: %ls (%u:%02u)", R.why, R.name, mins, secs);
    else
        _snwprintf(msg, n - 1, L"%ls", R.why[0] ? R.why : L"Registrazione non salvata");
    msg[n - 1] = 0;
}

void rec_shutdown(void)
{
    if (!R.writer) return;
    rec_stop();
    release_all();                                        /* waits for the file to be closed */
}

bool rec_frame_due(void)
{
    LARGE_INTEGER t;
    int64_t idx;
    if (!rec_active() || !R.started) return false;
    QueryPerformanceCounter(&t);
    idx = (t.QuadPart - R.t0.QuadPart) * FPS / R.qpf.QuadPart;
    if (idx < R.next_cap) return false;
    R.next_cap = idx + 1;
    return true;
}

u32 *rec_frame_buffer(int *w, int *h)
{
    if (!rec_active()) return NULL;
    *w = R.w;
    *h = R.h;
    return R.buf[R.back];
}

void rec_frame_commit(void)
{
    if (!rec_active()) return;
    EnterCriticalSection(&R.cs);
    if (R.pending < 0) {
        R.pending = R.back;
        R.back = 3 - R.pending - R.cur;                   /* the one neither pending nor the writer's */
    } else {
        int t = R.pending;                                /* the older pending frame is dropped */
        R.pending = R.back;
        R.back = t;
    }
    LeaveCriticalSection(&R.cs);
    SetEvent(R.wake);
}
