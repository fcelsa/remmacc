/*
 * Audio test (build.ps1 -Test): a 1 kHz tone encoded as raw AAC-LC 48 kHz stereo by the Windows
 * AAC encoder (what the Mac's AudioToolbox sends), decoded by src/audio.c's decoder; the level and
 * the frequency must come back. Then the playback path opens the default device with silence only
 * (skipped without an audio device).
 */
#define COBJMACROS
#include "common.h"
#include "audio.h"
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <mferror.h>
#include <math.h>
#include <stdio.h>

#define RATE 48000
#define SECONDS 2

static IMFTransform *encoder(void)
{
    MFT_REGISTER_TYPE_INFO out = { MFMediaType_Audio, MFAudioFormat_AAC };
    IMFActivate **a = NULL;
    UINT32 n = 0;
    IMFTransform *t = NULL;
    MFTEnumEx(MFT_CATEGORY_AUDIO_ENCODER, MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_LOCALMFT | MFT_ENUM_FLAG_SORTANDFILTER, NULL, &out, &a, &n);
    for (UINT32 i = 0; i < n; i++) { if (!t) IMFActivate_ActivateObject(a[i], &IID_IMFTransform, (void **)&t); IMFActivate_Release(a[i]); }
    CoTaskMemFree(a);
    return t;
}

typedef struct au { uint8_t *p; size_t n; } au;

int wmain(void)
{
    static int16_t pcm[RATE * SECONDS * 2];
    static au aus[400];
    static float out[RATE * SECONDS * 2 + 8192];
    int naus = 0, frames = 0, fail = 0;
    IMFTransform *enc;
    IMFMediaType *t;
    adec *d;
    char err[120];
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    MFStartup(MF_VERSION, MFSTARTUP_LITE);
    for (int i = 0; i < RATE * SECONDS; i++) {
        int16_t v = (int16_t)(sin(2 * 3.14159265358979 * 1000.0 * i / RATE) * 16384);
        pcm[2 * i] = v;
        pcm[2 * i + 1] = (int16_t)-v;            /* right channel inverted: channels must not be swapped or mixed */
    }
    if (!(enc = encoder())) { printf("skip audio: no AAC encoder on this PC\n"); return 0; }
    MFCreateMediaType(&t);
    IMFMediaType_SetGUID(t, &MF_MT_MAJOR_TYPE, &MFMediaType_Audio);
    IMFMediaType_SetGUID(t, &MF_MT_SUBTYPE, &MFAudioFormat_AAC);
    IMFMediaType_SetUINT32(t, &MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    IMFMediaType_SetUINT32(t, &MF_MT_AUDIO_SAMPLES_PER_SECOND, RATE);
    IMFMediaType_SetUINT32(t, &MF_MT_AUDIO_NUM_CHANNELS, 2);
    IMFMediaType_SetUINT32(t, &MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 16000);
    IMFMediaType_SetUINT32(t, &MF_MT_AAC_PAYLOAD_TYPE, 0);
    if (FAILED(IMFTransform_SetOutputType(enc, 0, t, 0))) { printf("FAIL: AAC encoder output type\n"); return 1; }
    IMFMediaType_Release(t);
    MFCreateMediaType(&t);
    IMFMediaType_SetGUID(t, &MF_MT_MAJOR_TYPE, &MFMediaType_Audio);
    IMFMediaType_SetGUID(t, &MF_MT_SUBTYPE, &MFAudioFormat_PCM);
    IMFMediaType_SetUINT32(t, &MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    IMFMediaType_SetUINT32(t, &MF_MT_AUDIO_SAMPLES_PER_SECOND, RATE);
    IMFMediaType_SetUINT32(t, &MF_MT_AUDIO_NUM_CHANNELS, 2);
    IMFMediaType_SetUINT32(t, &MF_MT_AUDIO_BLOCK_ALIGNMENT, 4);
    IMFMediaType_SetUINT32(t, &MF_MT_AUDIO_AVG_BYTES_PER_SECOND, RATE * 4);
    if (FAILED(IMFTransform_SetInputType(enc, 0, t, 0))) { printf("FAIL: AAC encoder input type\n"); return 1; }
    IMFMediaType_Release(t);
    IMFTransform_ProcessMessage(enc, MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    for (int pos = 0; pos <= RATE * SECONDS; pos += 1024) {
        if (pos < RATE * SECONDS) {
            IMFSample *s;
            IMFMediaBuffer *b;
            BYTE *p;
            int nf = MIN(1024, RATE * SECONDS - pos);
            MFCreateMemoryBuffer((DWORD)nf * 4, &b);
            IMFMediaBuffer_Lock(b, &p, NULL, NULL);
            memcpy(p, pcm + 2 * pos, (size_t)nf * 4);
            IMFMediaBuffer_Unlock(b);
            IMFMediaBuffer_SetCurrentLength(b, (DWORD)nf * 4);
            MFCreateSample(&s);
            IMFSample_AddBuffer(s, b);
            IMFMediaBuffer_Release(b);
            IMFSample_SetSampleTime(s, (LONGLONG)pos * 10000000 / RATE);
            IMFSample_SetSampleDuration(s, (LONGLONG)nf * 10000000 / RATE);
            IMFTransform_ProcessInput(enc, 0, s, 0);
            IMFSample_Release(s);
        } else {
            IMFTransform_ProcessMessage(enc, MFT_MESSAGE_COMMAND_DRAIN, 0);
        }
        for (;;) {
            MFT_OUTPUT_STREAM_INFO si;
            MFT_OUTPUT_DATA_BUFFER ob = { 0 };
            DWORD st;
            IMFSample *s;
            IMFMediaBuffer *b;
            HRESULT hr;
            IMFTransform_GetOutputStreamInfo(enc, 0, &si);
            MFCreateSample(&s);
            MFCreateMemoryBuffer(si.cbSize ? si.cbSize : 8192, &b);
            IMFSample_AddBuffer(s, b);
            ob.pSample = s;
            hr = IMFTransform_ProcessOutput(enc, 0, 1, &ob, &st);
            if (ob.pEvents) IMFCollection_Release(ob.pEvents);
            if (SUCCEEDED(hr) && naus < (int)ARRAY_LEN(aus)) {
                BYTE *p;
                DWORD len;
                IMFMediaBuffer_Lock(b, &p, NULL, &len);
                aus[naus].p = malloc(len);
                memcpy(aus[naus].p, p, len);
                aus[naus++].n = len;
                IMFMediaBuffer_Unlock(b);
            }
            IMFMediaBuffer_Release(b);
            IMFSample_Release(s);
            if (FAILED(hr)) break;
        }
    }
    IMFTransform_Release(enc);
    if (!(d = adec_create(err, sizeof err))) { printf("FAIL: adec_create: %s\n", err); return 1; }
    for (int i = 0; i < naus; i++) {
        int r = adec_decode(d, aus[i].p, aus[i].n, false, out + 2 * frames, (int)(ARRAY_LEN(out) / 2) - frames);
        if (r < 0) { printf("FAIL: access unit %d did not decode\n", i); fail++; break; }
        frames += r;
    }
    adec_destroy(d);
    {
        /* level and frequency over the middle second (away from the encoder's priming) */
        double sl = 0, sr = 0, corr = 0;
        int zc = 0, a = RATE / 2, b = a + RATE;
        if (frames < b) { printf("FAIL: only %d frames decoded from %d access units\n", frames, naus); return 1; }
        for (int i = a; i < b; i++) {
            sl += (double)out[2 * i] * out[2 * i];
            sr += (double)out[2 * i + 1] * out[2 * i + 1];
            corr += (double)out[2 * i] * out[2 * i + 1];
            if (i > a && (out[2 * i - 2] < 0) != (out[2 * i] < 0)) zc++;
        }
        sl = sqrt(sl / RATE);
        sr = sqrt(sr / RATE);
        printf("audio: %d access units, %d frames decoded, RMS %.3f / %.3f (sent 0.354), %d zero crossings/s (sent 2000)\n",
               naus, frames, sl, sr, zc);
        {
            size_t bytes = 0;
            for (int i = 0; i < naus; i++) bytes += aus[i].n;
            printf("audio: %.0f kbit/s of AAC\n", bytes * 8.0 / SECONDS / 1000.0);
        }
        if (fabs(sl - 0.354) > 0.06 || fabs(sr - 0.354) > 0.06) { printf("FAIL: level\n"); fail++; }
        if (zc < 1960 || zc > 2040) { printf("FAIL: frequency\n"); fail++; }
        if (corr > -0.5 * sl * sr * RATE) { printf("FAIL: the channels are not left and right as sent\n"); fail++; }
    }
    {   /* playback: the device opens and closes, with silence */
        aout *o = aout_create();
        if (o) {
            Sleep(300);
            aout_destroy(o);
            printf("audio: playback thread started and stopped\n");
        } else {
            printf("FAIL: aout_create\n");
            fail++;
        }
    }
    for (int i = 0; i < naus; i++) free(aus[i].p);
    printf("%s AAC decode (Media Foundation) and playback path\n", fail ? "FAIL" : "ok  ");
    MFShutdown();
    return fail ? 1 : 0;
}
