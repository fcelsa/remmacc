/*
 * remmaccd audio (step 3): what the Mac plays, captured with a Core Audio process tap (macOS 14.2
 * and later), encoded as AAC-LC 48 kHz stereo at 128 kbit/s with AudioToolbox, sent as
 * RMCP_AUDIO_DATA. The client decodes it with Media Foundation and plays it with WASAPI.
 *
 *   - The tap is global (every process). Mode RMCP_AUDIO_CLIENT makes it "muted when tapped": the
 *     Mac's own speakers are silent while remmacc listens, which is the default (user,
 *     2026-11-28: sounds on the client, on the Mac only when asked). RMCP_AUDIO_BOTH leaves them
 *     playing. Nothing in the Mac's settings is changed: when the tap goes (audio_stop, the end of
 *     the session, or remmaccd itself ending), the Mac's sound is back by itself.
 *   - macOS asks once for "System Audio Recording" (Privacy & Security). The text of that
 *     request comes from the Info.plist that build.sh embeds in the binary.
 *   - The tap feeds a private aggregate device; its IO block only copies the samples into a ring.
 *     An encoder thread drains the ring every 10 ms. Digital silence lasting over a second is not
 *     encoded or sent at all.
 */
#import <Foundation/Foundation.h>
#import <CoreAudio/CoreAudio.h>
#import <AudioToolbox/AudioToolbox.h>
#if __has_include(<CoreAudio/CATapDescription.h>)
#import <CoreAudio/CATapDescription.h>
#import <CoreAudio/AudioHardwareTapping.h>
#define HAVE_TAP 1
#endif
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "audio.h"
#include "remmaccd.h"

#define RING_FRAMES (RMCP_AUDIO_RATE * 2)      /* 2 s of stereo float */
#define SILENCE_FRAMES RMCP_AUDIO_RATE         /* after 1 s of digital silence, stop sending */
#define BITRATE 128000
#define NO_DATA 'nodt'                         /* the converter's input is empty for now */

struct audio {
    video_send_fn send;
    void *ctx;
    char peer[64];
    uint8_t mode;
    AudioObjectID tap, agg;
    AudioDeviceIOProcID proc;
    void *ioq;                         /* dispatch_queue_t, CFBridgingRetain */
    AudioConverterRef conv;
    double in_rate;
    int in_ch;
    bool in_interleaved;
    pthread_t th;
    bool th_running;
    atomic_bool stop;
    pthread_mutex_t mx;                /* guards the ring */
    float *ring;                       /* interleaved stereo */
    size_t r_head, r_count;            /* frames */
    long silent;                       /* frames of digital silence in a row */
    float *feed;                       /* the converter's current input */
    size_t feed_cap;
    uint32_t seq;
    long sent, dropped;
    double t_start, t_last_sound;
    bool warned_silence;
};

static double now_s(void) { return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e9; }

#ifdef HAVE_TAP

static void ring_push(audio *a, const float *l, const float *r, size_t stride, size_t frames)
{
    bool silent = true;
    for (size_t i = 0; i < frames && silent; i++) if (l[i * stride] != 0.0f || r[i * stride] != 0.0f) silent = false;
    pthread_mutex_lock(&a->mx);
    a->silent = silent ? a->silent + (long)frames : 0;
    if (!silent) a->t_last_sound = now_s();
    if (a->silent <= SILENCE_FRAMES) {
        for (size_t i = 0; i < frames; i++) {
            size_t pos;
            if (a->r_count == RING_FRAMES) {           /* the encoder fell behind: drop the oldest */
                a->r_head = (a->r_head + 1) % RING_FRAMES;
                a->r_count--;
                a->dropped++;
            }
            pos = (a->r_head + a->r_count) % RING_FRAMES;
            a->ring[2 * pos] = l[i * stride];
            a->ring[2 * pos + 1] = r[i * stride];
            a->r_count++;
        }
    }
    pthread_mutex_unlock(&a->mx);
}

/* The tap's buffers (the last ones in the list: a sub-device with inputs of its own comes first). */
static void on_input(audio *a, const AudioBufferList *in)
{
    if (!in || in->mNumberBuffers == 0) return;
    if (a->in_interleaved) {
        const AudioBuffer *b = &in->mBuffers[in->mNumberBuffers - 1];
        int ch = (int)b->mNumberChannels;
        const float *p = b->mData;
        size_t frames;
        if (!p || ch < 1) return;
        frames = b->mDataByteSize / (sizeof(float) * (size_t)ch);
        ring_push(a, p, ch > 1 ? p + 1 : p, (size_t)ch, frames);
    } else {
        UInt32 nb = in->mNumberBuffers;
        int ch = a->in_ch < 1 ? 1 : a->in_ch;
        const AudioBuffer *bl, *br;
        if (nb < (UInt32)(ch > 1 ? 2 : 1)) return;
        bl = &in->mBuffers[nb - (UInt32)(ch > 1 ? ch : 1)];
        br = ch > 1 ? bl + 1 : bl;
        if (!bl->mData || !br->mData) return;
        ring_push(a, bl->mData, br->mData, 1, bl->mDataByteSize / sizeof(float));
    }
}

static OSStatus conv_input(AudioConverterRef conv, UInt32 *packets, AudioBufferList *io, AudioStreamPacketDescription **desc, void *ud)
{
    audio *a = ud;
    size_t want = *packets, got;
    (void)conv;
    if (desc) *desc = NULL;
    if (want > a->feed_cap) want = a->feed_cap;
    pthread_mutex_lock(&a->mx);
    got = want < a->r_count ? want : a->r_count;
    for (size_t i = 0; i < got; i++) {
        size_t pos = (a->r_head + i) % RING_FRAMES;
        a->feed[2 * i] = a->ring[2 * pos];
        a->feed[2 * i + 1] = a->ring[2 * pos + 1];
    }
    a->r_head = (a->r_head + got) % RING_FRAMES;
    a->r_count -= got;
    pthread_mutex_unlock(&a->mx);
    if (got == 0) { *packets = 0; return NO_DATA; }
    io->mNumberBuffers = 1;
    io->mBuffers[0].mNumberChannels = 2;
    io->mBuffers[0].mData = a->feed;
    io->mBuffers[0].mDataByteSize = (UInt32)(got * 2 * sizeof(float));
    *packets = (UInt32)got;
    return noErr;
}

static void *encoder_thread(void *arg)
{
    audio *a = arg;
    uint8_t au[RMCP_AUDIO_MAX_AU], m[RMCP_AUDIO_MAX_AU + 8];
    size_t need = (size_t)(1024.0 * a->in_rate / RMCP_AUDIO_RATE) + 1;
    while (!atomic_load(&a->stop)) {
        size_t avail;
        usleep(10000);
        pthread_mutex_lock(&a->mx);
        avail = a->r_count;
        pthread_mutex_unlock(&a->mx);
        if (!a->warned_silence && now_s() - a->t_start > 15 && a->t_last_sound == 0) {
            a->warned_silence = true;
            rlog("%s: audio: only silence so far (nothing playing, or the System Audio Recording permission "
                 "for remmaccd is off: System Settings > Privacy & Security)", a->peer);
        }
        while (avail >= need && !atomic_load(&a->stop)) {
            AudioBufferList out = { 1, { { 2, sizeof au, au } } };
            AudioStreamPacketDescription pd = { 0, 0, 0 };
            UInt32 packets = 1;
            OSStatus st = AudioConverterFillComplexBuffer(a->conv, conv_input, a, &packets, &out, &pd);
            if (st != noErr && st != NO_DATA) {
                rlog("%s: audio: encoder error %d", a->peer, (int)st);
                atomic_store(&a->stop, true);
                break;
            }
            if (packets == 1 && pd.mDataByteSize > 0 && pd.mDataByteSize <= sizeof au) {
                size_t n = rmcp_put_audio(m, sizeof m, a->seq++, au + pd.mStartOffset, pd.mDataByteSize);
                if (n && !a->send(a->ctx, m, n)) { atomic_store(&a->stop, true); break; }
                a->sent++;
            }
            pthread_mutex_lock(&a->mx);
            avail = a->r_count;
            pthread_mutex_unlock(&a->mx);
            if (st == NO_DATA || packets == 0) break;
        }
    }
    return NULL;
}

static CFStringRef default_output_uid(void)
{
    AudioObjectPropertyAddress pa = { kAudioHardwarePropertyDefaultOutputDevice, kAudioObjectPropertyScopeGlobal,
                                      kAudioObjectPropertyElementMain };
    AudioObjectID dev = kAudioObjectUnknown;
    CFStringRef uid = NULL;
    UInt32 sz = sizeof dev;
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &pa, 0, NULL, &sz, &dev) != noErr || dev == kAudioObjectUnknown)
        return NULL;
    pa.mSelector = kAudioDevicePropertyDeviceUID;
    sz = sizeof uid;
    if (AudioObjectGetPropertyData(dev, &pa, 0, NULL, &sz, &uid) != noErr) return NULL;
    return uid;
}

static void teardown(audio *a)
{
    atomic_store(&a->stop, true);
    if (a->th_running) { pthread_join(a->th, NULL); a->th_running = false; }
    if (a->agg != kAudioObjectUnknown && a->proc) {
        AudioDeviceStop(a->agg, a->proc);
        AudioDeviceDestroyIOProcID(a->agg, a->proc);
        a->proc = NULL;
    }
    if (a->ioq) dispatch_sync((__bridge dispatch_queue_t)a->ioq, ^{});    /* the last IO block is done */
    if (a->agg != kAudioObjectUnknown) { AudioHardwareDestroyAggregateDevice(a->agg); a->agg = kAudioObjectUnknown; }
    if (@available(macOS 14.2, *)) {
        if (a->tap != kAudioObjectUnknown) { AudioHardwareDestroyProcessTap(a->tap); a->tap = kAudioObjectUnknown; }
    }
    if (a->conv) { AudioConverterDispose(a->conv); a->conv = NULL; }
    if (a->ioq) { CFBridgingRelease(a->ioq); a->ioq = NULL; }
}

static bool start_tap(audio *a, char *err, size_t errlen) API_AVAILABLE(macos(14.2));
static bool start_tap(audio *a, char *err, size_t errlen)
{
    @autoreleasepool {
        CATapDescription *d = [[CATapDescription alloc] initStereoGlobalTapButExcludeProcesses:@[]];
        CFStringRef out_uid = default_output_uid();
        AudioStreamBasicDescription fmt = { 0 }, in, aac;
        AudioObjectPropertyAddress pa = { kAudioTapPropertyFormat, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
        UInt32 sz = sizeof fmt, br = BITRATE;
        OSStatus st;
        NSString *agg_uid = [NSUUID UUID].UUIDString;
        NSDictionary *desc;
        dispatch_queue_t q;
        d.name = @"remmacc";
        d.muteBehavior = a->mode == RMCP_AUDIO_CLIENT ? CATapMutedWhenTapped : CATapUnmuted;
        if ((st = AudioHardwareCreateProcessTap(d, &a->tap)) != noErr) {
            snprintf(err, errlen, "AudioHardwareCreateProcessTap %d", (int)st);
            if (out_uid) CFRelease(out_uid);
            return false;
        }
        if (!out_uid) { snprintf(err, errlen, "no default output device"); return false; }
        if ((st = AudioObjectGetPropertyData(a->tap, &pa, 0, NULL, &sz, &fmt)) != noErr || fmt.mFormatID != kAudioFormatLinearPCM ||
            !(fmt.mFormatFlags & kAudioFormatFlagIsFloat) || fmt.mBitsPerChannel != 32 || fmt.mSampleRate < 8000) {
            snprintf(err, errlen, "tap format not usable (%d, %u bits, %.0f Hz)", (int)st, (unsigned)fmt.mBitsPerChannel, fmt.mSampleRate);
            CFRelease(out_uid);
            return false;
        }
        a->in_rate = fmt.mSampleRate;
        a->in_ch = (int)fmt.mChannelsPerFrame;
        a->in_interleaved = !(fmt.mFormatFlags & kAudioFormatFlagIsNonInterleaved);
        desc = @{
            @kAudioAggregateDeviceNameKey: @"remmacc",
            @kAudioAggregateDeviceUIDKey: agg_uid,
            @kAudioAggregateDeviceMainSubDeviceKey: (__bridge NSString *)out_uid,
            @kAudioAggregateDeviceIsPrivateKey: @YES,
            @kAudioAggregateDeviceIsStackedKey: @NO,
            @kAudioAggregateDeviceTapAutoStartKey: @YES,
            @kAudioAggregateDeviceSubDeviceListKey: @[ @{ @kAudioSubDeviceUIDKey: (__bridge NSString *)out_uid } ],
            @kAudioAggregateDeviceTapListKey: @[ @{ @kAudioSubTapDriftCompensationKey: @YES, @kAudioSubTapUIDKey: d.UUID.UUIDString } ],
        };
        st = AudioHardwareCreateAggregateDevice((__bridge CFDictionaryRef)desc, &a->agg);
        CFRelease(out_uid);
        if (st != noErr) { snprintf(err, errlen, "AudioHardwareCreateAggregateDevice %d", (int)st); a->agg = kAudioObjectUnknown; return false; }

        /* encoder: interleaved float stereo at the tap's rate -> AAC-LC 48 kHz stereo */
        memset(&in, 0, sizeof in);
        in.mSampleRate = a->in_rate;
        in.mFormatID = kAudioFormatLinearPCM;
        in.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
        in.mBytesPerPacket = in.mBytesPerFrame = 8;
        in.mFramesPerPacket = 1;
        in.mChannelsPerFrame = 2;
        in.mBitsPerChannel = 32;
        memset(&aac, 0, sizeof aac);
        aac.mSampleRate = RMCP_AUDIO_RATE;
        aac.mFormatID = kAudioFormatMPEG4AAC;
        aac.mFramesPerPacket = 1024;
        aac.mChannelsPerFrame = 2;
        if ((st = AudioConverterNew(&in, &aac, &a->conv)) != noErr) { snprintf(err, errlen, "AudioConverterNew %d", (int)st); a->conv = NULL; return false; }
        AudioConverterSetProperty(a->conv, kAudioConverterEncodeBitRate, sizeof br, &br);
        a->feed_cap = 8192;
        a->feed = calloc(a->feed_cap * 2, sizeof(float));
        a->ring = calloc((size_t)RING_FRAMES * 2, sizeof(float));
        if (!a->feed || !a->ring) { snprintf(err, errlen, "out of memory"); return false; }

        q = dispatch_queue_create("it.remmacc.audio", DISPATCH_QUEUE_SERIAL);
        a->ioq = (void *)CFBridgingRetain(q);
        st = AudioDeviceCreateIOProcIDWithBlock(&a->proc, a->agg, q,
            ^(const AudioTimeStamp *now, const AudioBufferList *input, const AudioTimeStamp *in_time,
              AudioBufferList *output, const AudioTimeStamp *out_time) {
                (void)now; (void)in_time; (void)output; (void)out_time;
                if (!atomic_load(&a->stop)) on_input(a, input);
            });
        if (st != noErr) { snprintf(err, errlen, "AudioDeviceCreateIOProcIDWithBlock %d", (int)st); a->proc = NULL; return false; }
        a->t_start = now_s();
        if (pthread_create(&a->th, NULL, encoder_thread, a) != 0) { snprintf(err, errlen, "thread"); return false; }
        a->th_running = true;
        if ((st = AudioDeviceStart(a->agg, a->proc)) != noErr) { snprintf(err, errlen, "AudioDeviceStart %d", (int)st); return false; }
        return true;
    }
}

#endif /* HAVE_TAP */

audio *audio_start(uint8_t mode, video_send_fn send, void *ctx, const char *peer, uint8_t *state)
{
    char err[160] = "";
    *state = RMCP_AUDIO_UNSUPPORTED;
#ifdef HAVE_TAP
    if (@available(macOS 14.2, *)) {
        audio *a = calloc(1, sizeof *a);
        if (!a) { *state = RMCP_AUDIO_FAILED; return NULL; }
        a->send = send;
        a->ctx = ctx;
        a->mode = mode;
        a->tap = a->agg = kAudioObjectUnknown;
        snprintf(a->peer, sizeof a->peer, "%s", peer);
        pthread_mutex_init(&a->mx, NULL);
        if (!start_tap(a, err, sizeof err)) {
            rlog("%s: audio: %s", peer, err);
            teardown(a);
            pthread_mutex_destroy(&a->mx);
            free(a->feed);
            free(a->ring);
            free(a);
            *state = RMCP_AUDIO_FAILED;
            return NULL;
        }
        rlog("%s: audio: system sound, AAC %d kbit/s, %s (tap %.0f Hz, %d channel(s))", peer, BITRATE / 1000,
             mode == RMCP_AUDIO_CLIENT ? "the Mac silent meanwhile" : "the Mac plays it too", a->in_rate, a->in_ch);
        *state = RMCP_AUDIO_RUNNING;
        return a;
    }
#endif
    (void)mode; (void)send; (void)ctx; (void)err;
    rlog("%s: audio: needs macOS 14.2 or later", peer);
    return NULL;
}

void audio_stop(audio *a)
{
    if (!a) return;
#ifdef HAVE_TAP
    teardown(a);
#endif
    rlog("%s: audio stopped: %ld packet(s) sent%s", a->peer, a->sent, a->dropped ? ", some samples dropped (encoder behind)" : "");
    pthread_mutex_destroy(&a->mx);
    free(a->feed);
    free(a->ring);
    free(a);
}
