/*
 * Recording round trip (step 4c): rec.c records 4 s of synthetic frames (a moving bar on a
 * gradient, then a size the picture never had) with the PC's sound into a temporary folder, and
 * Media Foundation's source reader checks the file: an H.264 track at the expected size, about
 * 30 frames per second, an AAC track when the PC has an output device, the right duration.
 * The file is deleted afterwards unless --keep is given; --tone plays a quiet 440 Hz tone from 1 to
 * 2 s, to find it in the file (ffmpeg, by hand).
 */
#define COBJMACROS
#include "rec.h"
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <stdio.h>
#include <math.h>
#include <mmsystem.h>

#ifndef TEST_W                     /* -DTEST_W=2560 -DTEST_H=1440 for a load test at a Mac's size */
#define TEST_W 1280
#define TEST_H 720
#endif

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL: " __VA_ARGS__); printf("\n"); } else { printf("ok: " __VA_ARGS__); printf("\n"); } } while (0)

static void fill(u32 *px, int w, int h, int t)
{
    int bar = (t * 7) % w;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
            px[(size_t)y * w + x] = (x >= bar && x < bar + 40) ? 0xFFFFFFFFu
                                                               : 0xFF000000u | (u32)(x * 255 / w) << 16 | (u32)(y * 255 / h) << 8 | 0x40;
}

int wmain(int argc, wchar_t **argv)
{
    wchar_t dir[MAX_PATH], msg[300];
    bool keep = false, tone = false;
    for (int i = 1; i < argc; i++) {
        if (!wcscmp(argv[i], L"--keep")) keep = true;
        if (!wcscmp(argv[i], L"--tone")) tone = true;     /* plays a quiet 1 s tone on the PC */
    }
    int w = 0, h = 0, frames = 0;
    DWORD t0;
    if (_wgetenv(L"REC_TEST_LOG")) log_open(_wgetenv(L"REC_TEST_LOG"));     /* rec.c's own lines, by hand */
    GetTempPathW(MAX_PATH, dir);
    wcscat(dir, L"remmacc_rec_test");
    CreateDirectoryW(dir, NULL);
    rec_test_folder(dir);

    /* Stopped while the encoder is still starting: nothing is left on disk. */
    {
        wchar_t first[MAX_PATH];
        CHECK(rec_start(NULL, 640, 360, false, L"test Mac", msg, ARRAY_LEN(msg)), "start (to cancel): %ls", msg);
        wcsncpy(first, rec_path(), MAX_PATH - 1);
        first[MAX_PATH - 1] = 0;
        rec_stop();
        rec_shutdown();
        rec_finished(msg, ARRAY_LEN(msg));
        CHECK(GetFileAttributesW(first) == INVALID_FILE_ATTRIBUTES, "stopped while starting: no file (%ls)", msg);
    }

    t0 = GetTickCount();
    CHECK(rec_start(NULL, TEST_W + 1, TEST_H + 1, false, L"test Mac", msg, ARRAY_LEN(msg)), "start: %ls", msg);
    if (!rec_active()) return 1;
    CHECK(GetTickCount() - t0 < 100, "rec_start returns at once (%lu ms)", (unsigned long)(GetTickCount() - t0));
    while (rec_active() && rec_seconds() <= 0 && GetTickCount() - t0 < 15000) Sleep(5);   /* the encoder starts */
    printf("note: encoder running after %lu ms\n", (unsigned long)(GetTickCount() - t0));
    /* A quiet 440 Hz tone from 1.0 to 2.0 s on the PC's output: the loopback must catch it there. */
    static struct { char riff[4]; DWORD size; char wave[4], fmt[4]; DWORD fmt_len; WORD tag, ch; DWORD rate, bps; WORD align, bits;
                    char data[4]; DWORD data_len; short s[48000]; } wav;
    memcpy(wav.riff, "RIFF", 4); memcpy(wav.wave, "WAVE", 4); memcpy(wav.fmt, "fmt ", 4); memcpy(wav.data, "data", 4);
    wav.size = sizeof wav - 8; wav.fmt_len = 16; wav.tag = 1; wav.ch = 1; wav.rate = 48000; wav.bps = 96000; wav.align = 2;
    wav.bits = 16; wav.data_len = sizeof wav.s;
    for (int i = 0; i < 48000; i++) wav.s[i] = (short)(3000 * sin(i * 2 * 3.14159265 * 440 / 48000));
    bool played = !tone;
    t0 = GetTickCount();
    while (GetTickCount() - t0 < 4000) {
        if (!played && GetTickCount() - t0 >= 1000) { PlaySoundA((const char *)&wav, NULL, SND_MEMORY | SND_ASYNC); played = true; }
        if (rec_frame_due()) {
            u32 *b = rec_frame_buffer(&w, &h);
            if (b) { fill(b, w, h, frames++); rec_frame_commit(); }
        }
        Sleep(5);
    }
    CHECK(w == TEST_W && h == TEST_H, "size rounded to even: %dx%d", w, h);
    rec_stop();
    rec_shutdown();
    rec_finished(msg, ARRAY_LEN(msg));
    printf("note: %ls\n", msg);
    printf("file: %ls (%d frames given)\n", rec_path(), frames);

    /* Read it back. */
    {
        IMFSourceReader *r = NULL;
        PROPVARIANT pv;
        HRESULT hr;
        int vframes = 0;
        bool audio = false;
        LONGLONG last = 0;
        CoInitializeEx(NULL, COINIT_MULTITHREADED);
        MFStartup(MF_VERSION, MFSTARTUP_LITE);
        hr = MFCreateSourceReaderFromURL(rec_path(), NULL, &r);
        CHECK(SUCCEEDED(hr), "the file opens (0x%08lx)", (unsigned long)hr);
        if (SUCCEEDED(hr)) {
            IMFMediaType *t = NULL;
            GUID sub;
            UINT64 fs = 0;
            PropVariantInit(&pv);
            if (SUCCEEDED(IMFSourceReader_GetPresentationAttribute(r, (DWORD)MF_SOURCE_READER_MEDIASOURCE, &MF_PD_DURATION, &pv))) {
                double secs = pv.uhVal.QuadPart / 1e7;
                CHECK(secs > 3.5 && secs < 4.6, "duration %.2f s", secs);
            }
            PropVariantClear(&pv);
            if (SUCCEEDED(IMFSourceReader_GetNativeMediaType(r, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &t))) {
                IMFMediaType_GetGUID(t, &MF_MT_SUBTYPE, &sub);
                IMFMediaType_GetUINT64(t, &MF_MT_FRAME_SIZE, &fs);
                CHECK(IsEqualGUID(&sub, &MFVideoFormat_H264), "video is H.264");
                CHECK((fs >> 32) == TEST_W && (fs & 0xffffffff) == TEST_H, "video %ux%u", (unsigned)(fs >> 32), (unsigned)(fs & 0xffffffff));
                IMFMediaType_Release(t);
            } else {
                CHECK(false, "a video track");
            }
            if (SUCCEEDED(IMFSourceReader_GetNativeMediaType(r, (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, &t))) {
                IMFMediaType_GetGUID(t, &MF_MT_SUBTYPE, &sub);
                audio = IsEqualGUID(&sub, &MFAudioFormat_AAC);
                CHECK(audio, "audio is AAC");
                IMFMediaType_Release(t);
            } else {
                printf("note: no audio track (no output device on this PC?)\n");
            }
            IMFSourceReader_SetStreamSelection(r, (DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
            IMFSourceReader_SetStreamSelection(r, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE);
            for (;;) {
                IMFSample *s = NULL;
                DWORD flags = 0;
                LONGLONG ts = 0;
                if (FAILED(IMFSourceReader_ReadSample(r, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, NULL, &flags, &ts, &s)) ||
                    (flags & MF_SOURCE_READERF_ENDOFSTREAM)) { if (s) IMFSample_Release(s); break; }
                if (s) { vframes++; last = ts; IMFSample_Release(s); }
            }
            CHECK(vframes >= 105 && vframes <= 135, "%d video frames (about 30 per second)", vframes);
            CHECK(last > 34000000, "last frame at %.2f s", last / 1e7);
            IMFSourceReader_Release(r);
        }
        MFShutdown();
    }
    if (!keep) { DeleteFileW(rec_path()); RemoveDirectoryW(dir); }
    printf(fails ? "%d check(s) FAILED\n" : "rec_test: all checks passed\n", fails);
    return fails ? 1 : 0;
}
