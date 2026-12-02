/*
 * remmaccd video (docs/SERVER_STEP1.md, steps 1b-1c), built on the step 0 measurements (SERVER.md):
 *
 *   - capture: ScreenCaptureKit, the requested display at the requested size (the client asks
 *     for its picture area with the display's aspect ratio), BGRA, no cursor (drawn by the client);
 *   - real changes only: a content hash per 64x64 tile, looked at where the dirty rectangles point
 *     (they are coarse: only 6-7% of the pixels they mark really change); unchanged frames are
 *     never encoded;
 *   - encoding: VideoToolbox in hardware, low-latency rate control, no frame reordering, BT.709;
 *     output converted to Annex B with the parameter sets in front of every keyframe;
 *
 * Pacing and size (rewritten 2026-12-02, docs/PERF_5K.md; the first version chased a link-rate
 * estimate and sent one huge frame after every pause, then big refinements):
 *   - a per-frame budget: the encoder sees a regular clock, NOMINAL_FPS frames a second, whatever
 *     the real gaps between changes. Its rate control then gives every frame about
 *     target / NOMINAL_FPS bytes (a 1440p frame ~15 KB at 3.7 Mbit/s) instead of saving up during
 *     a pause and spending it on one frame: a big change arrives at once, coarse, and sharpens;
 *   - frames only on change (unlike RustDesk, which re-encodes at a fixed rate), as soon as there
 *     is room in flight: always for one frame, for up to MAX_IN_FLIGHT while the bytes in flight
 *     stay under the bandwidth-delay product. Small frames (typing) flow at the capture rate,
 *     big ones go one at a time;
 *   - the target is set by the client's quality (its ceiling, from the picture size) and lowered
 *     only by delay: the queueing delay of each acknowledged frame (its round trip beyond the
 *     base round trip and its own transmission time) averaged over a second. Above QUEUE_HIGH_MS
 *     it is cut, below QUEUE_LOW_MS, while the screen moves, it climbs back towards the ceiling.
 *     A still screen changes nothing: no estimate fades while nothing is sent;
 *   - refinement: once the screen is still (STILL_MS) and the user idle (INPUT_QUIET_MS), the last
 *     picture is encoded again, one pass at a time, each with REFINE_TICKS budgets (the link is
 *     idle then), until a pass comes out small (it has converged) or REFINE_PASSES; any new change
 *     or input wins over it;
 *   - a hard size limit per frame is asked of the encoder (DataRateLimits, FRAME_CAP_BUDGETS);
 *     a frame it drops is sent again from the same picture (a keyframe again if it was one);
 *   - restarts (StartVideo after a resize or a display switch) keep the session's target and base
 *     round trip;
 *   - the log line every 5 s (only while frames are sent) splits each frame's time: how long the Mac
 *     takes to show a change after a key press or a click, ScreenCaptureKit's delivery delay, waiting
 *     for room, encoding, writing, and the acknowledgement's round trip (p50/p90), with the sizes;
 *   - cursor (1c): the system cursor is polled on the timer and sent when it changes (input.m).
 * Threads: ScreenCaptureKit and the timer run on one serial queue; VideoToolbox calls back on its
 * own thread; acknowledgements come from the session thread. Shared counters are under `mx`.
 */
#import <Foundation/Foundation.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>
#import <VideoToolbox/VideoToolbox.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <IOKit/pwr_mgt/IOPMLib.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <sys/resource.h>
#include <time.h>
#include "remmaccd.h"
#include "video.h"
#include "input.h"

#define TILE 64
#define NOMINAL_FPS 30         /* the encoder's clock: the per-frame budget is target / NOMINAL_FPS */
#define MAX_IN_FLIGHT 3        /* frames sent and not acknowledged, while their bytes fit the BDP */
#define BDP_MIN_RTT_MS 20.0    /* the bandwidth-delay product is never computed on less */
#define STILL_MS 150.0
#define INPUT_QUIET_MS 300.0
#define REFINE_PASSES 12
#define REFINE_TICKS 4         /* a refinement pass takes this many ticks of the encoder's clock:
                                  four budgets, since the link is idle then (user, 2026-12-02: good
                                  pictures came too late) */
#define FRAME_CAP_BUDGETS 4    /* hard limit asked of the encoder for one frame (DataRateLimits) */
#define EXPECT_MAX_MS 2000.0   /* an input that changes nothing within this is not measured */
#define REFINE_FIRST_SHARE 0.5 /* refine after a frame that used at least this share of its budget */
#define REFINE_STOP_BYTES 2000 /* a pass this small: converged */
#define QUEUE_HIGH_MS 120.0    /* average queueing delay over a second that cuts the target */
#define QUEUE_SEVERE_MS 300.0
#define QUEUE_LOW_MS 40.0      /* below it, the target may climb */
#define MIN_KBPS 400
#define START_SHARE 0.8        /* of the ceiling, for the first stream of a session */
#define BASE_WINDOW_MS 10000.0 /* the base round trip is the minimum over this window */
#define SLOTS 64
#define ST_MAX 512             /* timing samples kept per log window */

static double now_ms(void) { return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e6; }

/* CPU time of the whole server process (all threads), for the log. */
static double cpu_ms(void)
{
    struct rusage ru;
    if (getrusage(RUSAGE_SELF, &ru) != 0) return 0;
    return (ru.ru_utime.tv_sec + ru.ru_stime.tv_sec) * 1000.0 + (ru.ru_utime.tv_usec + ru.ru_stime.tv_usec) / 1000.0;
}

@interface RDVideo : NSObject <SCStreamOutput, SCStreamDelegate>
@property(nonatomic, strong) SCStream *stream;
@property(nonatomic, strong) dispatch_queue_t queue;
@property(nonatomic, strong) dispatch_source_t timer;
@end

struct video {
    void *objc;                         /* RDVideo, retained (bridge) */
};

@implementation RDVideo {
@public
    rmcp_start _req;
    video_send_fn _send;
    void *_ctx;
    VTCompressionSessionRef _vt;
    int _w, _h, _gw, _gh;
    uint64_t *_hash;
    CVPixelBufferRef _pending;          /* newest changed picture not encoded yet */
    double _pending_ms;                 /* when the oldest change in it was captured */
    CVPixelBufferRef _last;             /* last picture encoded (for refinement) */
    double _last_change_ms, _last_input_ms;
    double _expect_ms;                  /* a key press, click or wheel waiting for its first change (0: none) */
    int _refine_pass;
    long _last_bytes;                   /* size of the last encoded frame */
    bool _want_key, _stopped;
    uint32_t _key_frame;                /* the frame forced to be a keyframe: asked again if it is dropped */
    bool _key_pending, _limits_logged, _limits_off;
    int _drops_in_row;                  /* capture queue only */
    pthread_mutex_t _mx;
    int _in_flight;
    long _in_bytes;                     /* encoded, sent and not acknowledged */
    int64_t _pts_n;                     /* the encoder's clock, in 1/NOMINAL_FPS */
    uint32_t _next_frame;
    uint32_t _first_frame;         /* frame numbers go on across StartVideo: late acks of the old stream are ignored */
    double _sent_ms[SLOTS];             /* by frame number: when it went out */
    double _submit_ms[SLOTS];           /* when it went to the encoder */
    long _bytes[SLOTS];
    uint8_t _flags[SLOTS];
    /* bitrate control (under _mx) */
    int _kbps, _ceiling;
    double _base_rtt, _win_min, _q_sum, _q_max, _rtt_window_t0, _calm_since, _base_reset_ms;
    int _q_n, _moving;                  /* frames acknowledged in the window that were not refinements */
    /* statistics for the log (under _mx) */
    long _st_frames, _st_bytes, _st_skipped, _st_refines;
    double _st_t0, _st_cpu0;
    float _st_wait[ST_MAX], _st_enc[ST_MAX], _st_wr[ST_MAX], _st_rtt[ST_MAX], _st_kb[ST_MAX];
    float _st_react[ST_MAX], _st_cap[ST_MAX];   /* input -> first change; shown on the Mac -> captured */
    int _st_nw, _st_ne, _st_nwr, _st_nr, _st_nre, _st_nc;
    long _st_dropped;
    uint8_t *_chunk;
    /* cursor (step 1c): polled on the timer, sent when it changes */
    uint32_t _display;
    double _px_per_pt;
    uint8_t *_cursor_msg;
    bool _cursor_force;
}

/* ---------- encoder ---------- */

static void encoded(void *ref, void *frame_ref, OSStatus status, VTEncodeInfoFlags flags, CMSampleBufferRef sb);

- (bool)makeEncoder
{
    CMVideoCodecType codec = _req.codec == RMCP_CODEC_HEVC ? kCMVideoCodecType_HEVC : kCMVideoCodecType_H264;
    NSDictionary *spec = @{
        (__bridge NSString *)kVTVideoEncoderSpecification_EnableLowLatencyRateControl: @YES,
        (__bridge NSString *)kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder: @YES,
    };
    OSStatus st = VTCompressionSessionCreate(NULL, _w, _h, codec, (__bridge CFDictionaryRef)spec, NULL, NULL, encoded,
                                             (__bridge void *)self, &_vt);
    if (st != noErr) {
        rlog("video: VTCompressionSessionCreate failed (%d)", (int)st);
        return false;
    }
    VTSessionSetProperty(_vt, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue);
    VTSessionSetProperty(_vt, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse);
    VTSessionSetProperty(_vt, kVTCompressionPropertyKey_ProfileLevel, _req.codec == RMCP_CODEC_HEVC
                         ? kVTProfileLevel_HEVC_Main_AutoLevel : kVTProfileLevel_H264_ConstrainedHigh_AutoLevel);
    VTSessionSetProperty(_vt, kVTCompressionPropertyKey_ExpectedFrameRate, (__bridge CFNumberRef)@(NOMINAL_FPS));
    VTSessionSetProperty(_vt, kVTCompressionPropertyKey_MaxKeyFrameInterval, (__bridge CFNumberRef)@(NOMINAL_FPS * 600));
    VTSessionSetProperty(_vt, kVTCompressionPropertyKey_ColorPrimaries, kCVImageBufferColorPrimaries_ITU_R_709_2);
    VTSessionSetProperty(_vt, kVTCompressionPropertyKey_TransferFunction, kCVImageBufferTransferFunction_ITU_R_709_2);
    VTSessionSetProperty(_vt, kVTCompressionPropertyKey_YCbCrMatrix, kCVImageBufferYCbCrMatrix_ITU_R_709_2);
    [self applyBitrate];
    VTCompressionSessionPrepareToEncodeFrames(_vt);
    return true;
}

/* The target, and a hard limit for one frame: FRAME_CAP_BUDGETS budgets per tick of the encoder's
   clock, plus the target over half a second. Whether the low-latency encoder honours the limit is
   logged once per stream (the frame sizes in the log then tell). */
- (void)applyBitrate
{
    static const double half = 0.5;
    long budget = (long)(_kbps * 1000.0 / 8.0 / NOMINAL_FPS);
    NSArray *limits = @[ @(budget * FRAME_CAP_BUDGETS), @(1.0 / NOMINAL_FPS), @((long)(_kbps * 1000.0 / 8.0 * half)), @(half) ];
    OSStatus st;
    VTSessionSetProperty(_vt, kVTCompressionPropertyKey_AverageBitRate, (__bridge CFNumberRef)@(_kbps * 1000));
    if (_limits_off) return;
    st = VTSessionSetProperty(_vt, kVTCompressionPropertyKey_DataRateLimits, (__bridge CFArrayRef)limits);
    if (!_limits_logged) {
        _limits_logged = true;
        rlog("video: frame size limit %ld KB %s (OSStatus %d)", budget * FRAME_CAP_BUDGETS / 1024,
             st == noErr ? "accepted" : "not supported by this encoder", (int)st);
    }
}

/* Room for one more frame (under _mx): always one; more while the bytes in flight stay under the
   bandwidth-delay product at the current target. */
- (bool)room
{
    double bdp;
    if (_in_flight == 0) return true;
    if (_in_flight >= MAX_IN_FLIGHT) return false;
    bdp = _kbps * 1000.0 / 8.0 * MAX(_base_rtt, BDP_MIN_RTT_MS) / 1000.0;
    return _in_bytes < (long)bdp;
}

/* Budget of one frame at the current target, in bytes. */
- (long)budget { return (long)(_kbps * 1000.0 / 8.0 / NOMINAL_FPS); }

/* Under _mx: takes the next frame number and its slot. */
- (uint32_t)takeFrame:(uint8_t)flags
{
    uint32_t frame = _next_frame++;
    _in_flight++;
    _flags[frame % SLOTS] = flags;
    _submit_ms[frame % SLOTS] = now_ms();
    _sent_ms[frame % SLOTS] = 0;
    _bytes[frame % SLOTS] = 0;
    return frame;
}

/* The encoder's clock: `ticks` per frame, whatever the real gap (see the top of the file). */
- (CMTime)nextPts:(int)ticks
{
    CMTime t = CMTimeMake(_pts_n, NOMINAL_FPS);
    _pts_n += ticks;
    return t;
}

/* Capture queue: encodes the pending picture if the client has room for it. */
- (void)pump
{
    CVPixelBufferRef pb;
    uint32_t frame;
    bool key;
    NSDictionary *opts = nil;
    pthread_mutex_lock(&_mx);
    if (_stopped || !_pending || ![self room]) {
        pthread_mutex_unlock(&_mx);
        return;
    }
    pb = _pending;
    _pending = NULL;
    if (_st_nw < ST_MAX) _st_wait[_st_nw++] = (float)(now_ms() - _pending_ms);
    frame = [self takeFrame:0];
    key = _want_key;
    _want_key = false;
    if (key) { _key_frame = frame; _key_pending = true; }
    pthread_mutex_unlock(&_mx);
    if (key) opts = @{ (__bridge NSString *)kVTEncodeFrameOptionKey_ForceKeyFrame: @YES };
    if (_last) CVPixelBufferRelease(_last);
    _last = CVPixelBufferRetain(pb);
    _refine_pass = 0;
    VTCompressionSessionEncodeFrame(_vt, pb, [self nextPts:1], kCMTimeInvalid, (__bridge CFDictionaryRef)opts,
                                    (void *)(uintptr_t)frame, NULL);
    CVPixelBufferRelease(pb);
}

/* Capture queue: a frame the encoder dropped (over the size limit?) is not lost: the same picture
   goes again, a keyframe again if it was one. */
- (void)requeueDropped:(bool)was_key
{
    if (++_drops_in_row >= 2 && !_limits_off) {
        /* this encoder honours the limit by dropping frames, not by compressing harder: without the
           limit the same picture would be dropped again and again */
        _limits_off = true;
        VTSessionSetProperty(_vt, kVTCompressionPropertyKey_DataRateLimits,
                             (__bridge CFArrayRef)@[ @(64L << 20), @(1.0) ]);
        rlog("video: frames dropped at the size limit: limit removed");
    }
    pthread_mutex_lock(&_mx);
    if (!_stopped && !_pending && _last) {
        _pending = CVPixelBufferRetain(_last);
        _pending_ms = now_ms();
    }
    if (was_key) _want_key = true;
    pthread_mutex_unlock(&_mx);
    [self pump];
}

/* Capture queue (the timer): one more pass on the last picture, if the screen is still, the user
   idle and the last pass did not converge. A new change or an input always comes first. */
- (void)refine:(double)t
{
    uint32_t frame;
    pthread_mutex_lock(&_mx);
    if (_stopped || _pending || !_last || _refine_pass >= REFINE_PASSES || t - _last_change_ms < STILL_MS ||
        t - _last_input_ms < INPUT_QUIET_MS || ![self room] ||
        (_refine_pass == 0 ? _last_bytes < (long)([self budget] * REFINE_FIRST_SHARE) : _last_bytes < REFINE_STOP_BYTES)) {
        pthread_mutex_unlock(&_mx);
        return;
    }
    frame = [self takeFrame:RMCP_VF_REFINE];
    _refine_pass++;
    pthread_mutex_unlock(&_mx);
    /* four ticks of the clock: four budgets for a pass, the link being idle (REFINE_TICKS) */
    VTCompressionSessionEncodeFrame(_vt, _last, [self nextPts:REFINE_TICKS], kCMTimeInvalid, NULL, (void *)(uintptr_t)frame, NULL);
}

/* Annex B: 00 00 00 01 before every NAL unit; parameter sets in front of a keyframe. */
static size_t annexb(CMSampleBufferRef sb, bool key, bool hevc, uint8_t **out)
{
    CMBlockBufferRef bb = CMSampleBufferGetDataBuffer(sb);
    CMFormatDescriptionRef fmt = CMSampleBufferGetFormatDescription(sb);
    size_t len = CMBlockBufferGetDataLength(bb), cap = len + 4096, n = 0, total = 0;
    char *data = NULL;
    uint8_t *o;
    int hdr = 4;
    if (CMBlockBufferGetDataPointer(bb, 0, NULL, &total, &data) != noErr || total != len) return 0;
    o = malloc(cap);
    if (!o) return 0;
    if (key && fmt) {
        size_t count = 0;
        OSStatus st = hevc ? CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(fmt, 0, NULL, NULL, &count, &hdr)
                           : CMVideoFormatDescriptionGetH264ParameterSetAtIndex(fmt, 0, NULL, NULL, &count, &hdr);
        for (size_t i = 0; st == noErr && i < count; i++) {
            const uint8_t *ps = NULL;
            size_t psl = 0;
            st = hevc ? CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(fmt, i, &ps, &psl, NULL, NULL)
                      : CMVideoFormatDescriptionGetH264ParameterSetAtIndex(fmt, i, &ps, &psl, NULL, NULL);
            if (st != noErr || n + 4 + psl > cap) break;
            memcpy(o + n, "\0\0\0\1", 4);
            memcpy(o + n + 4, ps, psl);
            n += 4 + psl;
        }
    }
    for (size_t pos = 0; pos + (size_t)hdr <= len;) {
        size_t nal = 0;
        for (int i = 0; i < hdr; i++) nal = nal << 8 | (uint8_t)data[pos + i];
        pos += (size_t)hdr;
        if (nal > len - pos || n + 4 + nal > cap) { free(o); return 0; }
        memcpy(o + n, "\0\0\0\1", 4);
        memcpy(o + n + 4, data + pos, nal);
        n += 4 + nal;
        pos += nal;
    }
    *out = o;
    return n;
}

static void encoded(void *ref, void *frame_ref, OSStatus status, VTEncodeInfoFlags flags, CMSampleBufferRef sb)
{
    RDVideo *v = (__bridge RDVideo *)ref;
    uint32_t frame = (uint32_t)(uintptr_t)frame_ref;
    uint8_t *au = NULL;
    size_t n = 0;
    bool key = true;
    uint8_t fl;
    bool requeue = false, was_key = false;
    if (status == noErr && sb && !(flags & kVTEncodeInfo_FrameDropped)) {
        CFArrayRef att = CMSampleBufferGetSampleAttachmentsArray(sb, false);
        if (att && CFArrayGetCount(att) > 0)
            key = !CFDictionaryContainsKey((CFDictionaryRef)CFArrayGetValueAtIndex(att, 0), kCMSampleAttachmentKey_NotSync);
        n = annexb(sb, key, v->_req.codec == RMCP_CODEC_HEVC, &au);
    }
    pthread_mutex_lock(&v->_mx);
    fl = v->_flags[frame % SLOTS] | (key ? RMCP_VF_KEY : 0) | (v->_req.codec == RMCP_CODEC_HEVC ? RMCP_VF_HEVC : 0);
    was_key = v->_key_pending && v->_key_frame == frame;
    if (was_key) v->_key_pending = false;
    if (!n) {                           /* dropped: no acknowledgement will come */
        v->_in_flight--;
        v->_st_dropped++;
        requeue = !(v->_flags[frame % SLOTS] & RMCP_VF_REFINE);   /* a new picture must still arrive */
    } else {
        double t = now_ms();
        v->_last_bytes = (long)n;
        v->_sent_ms[frame % SLOTS] = t;
        v->_bytes[frame % SLOTS] = (long)n;
        v->_in_bytes += (long)n;
        v->_st_frames++;
        v->_st_bytes += (long)n;
        if (fl & RMCP_VF_REFINE) v->_st_refines++;
        if (v->_st_ne < ST_MAX) {
            v->_st_enc[v->_st_ne] = (float)(t - v->_submit_ms[frame % SLOTS]);
            v->_st_kb[v->_st_ne++] = (float)(n / 1024.0);
        }
    }
    pthread_mutex_unlock(&v->_mx);
    if (n) {
        rmcp_video h = { frame, fl, (uint16_t)v->_w, (uint16_t)v->_h, (uint32_t)n, 0 };
        double t0 = now_ms();
        for (size_t off = 0; off < n;) {
            size_t c = n - off > RMCP_MAX_CHUNK ? RMCP_MAX_CHUNK : n - off;
            size_t hl;
            h.offset = (uint32_t)off;
            hl = rmcp_put_video_hdr(v->_chunk, RMCP_VIDEO_HDR, &h);
            memcpy(v->_chunk + hl, au + off, c);
            if (!v->_send(v->_ctx, v->_chunk, hl + c)) break;    /* the session ends; the loop notices */
            off += c;
        }
        pthread_mutex_lock(&v->_mx);
        if (v->_st_nwr < ST_MAX) v->_st_wr[v->_st_nwr++] = (float)(now_ms() - t0);
        pthread_mutex_unlock(&v->_mx);
    }
    free(au);
    if (n && v->_drops_in_row) dispatch_async(v.queue, ^{ v->_drops_in_row = 0; });   /* a frame got through */
    if (requeue) dispatch_async(v.queue, ^{ [v requeueDropped:was_key]; });
    else if (!n) dispatch_async(v.queue, ^{ [v pump]; });
}

/* ---------- capture ---------- */

static uint64_t tile_hash(const uint8_t *base, size_t stride, int x0, int y0, int w, int h)
{
    uint64_t hs = 1469598103934665603ULL;
    for (int y = 0; y < h; y++) {
        const uint8_t *s = base + (size_t)(y0 + y) * stride + (size_t)x0 * 4;
        int n = w * 4, i = 0;
        for (; i + 8 <= n; i += 8) {
            uint64_t q;
            memcpy(&q, s + i, 8);
            hs = (hs ^ q) * 1099511628211ULL;
            hs ^= hs >> 29;
        }
        for (; i < n; i++) hs = (hs ^ s[i]) * 1099511628211ULL;
    }
    return hs;
}

/* Did anything really change where the dirty rectangles point? Updates the tile hashes. */
- (bool)changed:(NSArray *)rects info:(NSDictionary *)info pixels:(CVPixelBufferRef)pb
{
    CGRect content = CGRectMake(0, 0, _w, _h);
    double sx, sy;
    const uint8_t *base;
    size_t stride;
    bool any = false;
    id cr = info[SCStreamFrameInfoContentRect];
    if ([cr isKindOfClass:[NSDictionary class]]) CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)cr, &content);
    sx = content.size.width > 0 ? _w / content.size.width : 1;
    sy = content.size.height > 0 ? _h / content.size.height : 1;
    CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
    base = CVPixelBufferGetBaseAddress(pb);
    stride = CVPixelBufferGetBytesPerRow(pb);
    for (id obj in rects) {
        CGRect r = CGRectZero;
        if ([obj isKindOfClass:[NSDictionary class]]) CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)obj, &r);
        else if ([obj isKindOfClass:[NSValue class]]) r = [obj rectValue];
        else continue;
        int x0 = MAX(0, (int)(r.origin.x * sx)), y0 = MAX(0, (int)(r.origin.y * sy));
        int x1 = MIN(_w, (int)ceil((r.origin.x + r.size.width) * sx)), y1 = MIN(_h, (int)ceil((r.origin.y + r.size.height) * sy));
        if (x1 <= x0 || y1 <= y0) continue;
        for (int ty = y0 / TILE; ty <= (y1 - 1) / TILE; ty++)
            for (int tx = x0 / TILE; tx <= (x1 - 1) / TILE; tx++) {
                int i = ty * _gw + tx;
                uint64_t hs = tile_hash(base, stride, tx * TILE, ty * TILE, MIN(TILE, _w - tx * TILE), MIN(TILE, _h - ty * TILE));
                if (hs != _hash[i]) {
                    _hash[i] = hs;
                    any = true;
                }
            }
    }
    CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
    return any;
}

- (void)stream:(SCStream *)stream didOutputSampleBuffer:(CMSampleBufferRef)sb ofType:(SCStreamOutputType)type
{
    CFArrayRef att;
    NSDictionary *info;
    CVPixelBufferRef pb;
    bool first;
    if (type != SCStreamOutputTypeScreen || !CMSampleBufferIsValid(sb)) return;
    att = CMSampleBufferGetSampleAttachmentsArray(sb, false);
    if (!att || CFArrayGetCount(att) == 0) return;
    info = (__bridge NSDictionary *)CFArrayGetValueAtIndex(att, 0);
    if ([info[SCStreamFrameInfoStatus] integerValue] != SCFrameStatusComplete) return;
    pb = CMSampleBufferGetImageBuffer(sb);
    if (!pb) return;
    first = !_last && !_pending;
    if (![self changed:info[SCStreamFrameInfoDirtyRects] info:info pixels:pb] && !first) {
        pthread_mutex_lock(&_mx);
        _st_skipped++;
        pthread_mutex_unlock(&_mx);
        return;
    }
    pthread_mutex_lock(&_mx);
    {
        double t = now_ms();
        NSNumber *shown = info[SCStreamFrameInfoDisplayTime];     /* mach time the Mac showed it */
        if (_pending) CVPixelBufferRelease(_pending);     /* an older waiting picture is simply replaced */
        else _pending_ms = t;                             /* the wait counts from the oldest change in it */
        _pending = CVPixelBufferRetain(pb);
        _last_change_ms = t;
        if (_expect_ms > 0) {                             /* the first change after a key press or a click */
            if (t - _expect_ms <= EXPECT_MAX_MS && _st_nre < ST_MAX) _st_react[_st_nre++] = (float)(t - _expect_ms);
            _expect_ms = 0;
        }
        if ([shown isKindOfClass:[NSNumber class]] && _st_nc < ST_MAX) {
            static mach_timebase_info_data_t tb;
            uint64_t now = mach_absolute_time(), at = shown.unsignedLongLongValue;
            if (!tb.denom) mach_timebase_info(&tb);
            if (at > 0 && at <= now) _st_cap[_st_nc++] = (float)((double)(now - at) * tb.numer / tb.denom / 1e6);
        }
    }
    pthread_mutex_unlock(&_mx);
    [self pump];
}

static int cmp_float(const void *a, const void *b)
{
    float x = *(const float *)a, y = *(const float *)b;
    return (x > y) - (x < y);
}

/* p50 and p90 of n samples (sorted in place); 0 when there are none. */
static void pct(float *v, int n, float *p50, float *p90)
{
    *p50 = *p90 = 0;
    if (n <= 0) return;
    qsort(v, (size_t)n, sizeof *v, cmp_float);
    *p50 = v[n / 2];
    *p90 = v[MIN(n - 1, n * 9 / 10)];
}

- (void)stream:(SCStream *)stream didStopWithError:(NSError *)error
{
    rlog("video: capture stopped: %s", error.localizedDescription.UTF8String);
}

/* Timer on the capture queue: refinement, then the once-a-second log line. */
- (void)tick
{
    double t = now_ms();
    size_t cn;
    [self refine:t];
    pthread_mutex_lock(&_mx);
    if (_expect_ms > 0 && t - _expect_ms > EXPECT_MAX_MS) _expect_ms = 0;   /* that input changed nothing */
    pthread_mutex_unlock(&_mx);
    cn = cursor_poll(_cursor_msg, 9 + RMCP_MAX_CURSOR * RMCP_MAX_CURSOR * 4, _px_per_pt, _cursor_force);
    _cursor_force = false;
    if (cn) _send(_ctx, _cursor_msg, cn);
    pthread_mutex_lock(&_mx);
    if (t - _st_t0 >= 5000) {
        double s = (t - _st_t0) / 1000.0, cpu = cpu_ms();
        float kb50, kb90, w50, w90, e50, e90, wr50, wr90, r50, r90, re50, re90, c50, c90;
        pct(_st_kb, _st_ne, &kb50, &kb90);
        pct(_st_wait, _st_nw, &w50, &w90);
        pct(_st_enc, _st_ne, &e50, &e90);
        pct(_st_wr, _st_nwr, &wr50, &wr90);
        pct(_st_rtt, _st_nr, &r50, &r90);
        pct(_st_react, _st_nre, &re50, &re90);
        pct(_st_cap, _st_nc, &c50, &c90);
        if (_st_frames || _st_dropped)      /* a still screen writes nothing */
            rlog("video: %.1f fps (%ld refinements, %ld unchanged, %ld dropped), %.2f Mbit/s, target %d of %d kbit/s; "
                 "frame KB %.1f/%.1f; ms p50/p90: input->change %.0f/%.0f (%d), capture %.0f/%.0f, wait %.0f/%.0f, "
                 "encode %.0f/%.0f, write %.0f/%.0f, ack %.0f/%.0f (base %.0f); CPU %.1f%%",
                 _st_frames / s, _st_refines, _st_skipped, _st_dropped, _st_bytes * 8.0 / 1e6 / s, _kbps, _ceiling, kb50, kb90,
                 re50, re90, _st_nre, c50, c90, w50, w90, e50, e90, wr50, wr90, r50, r90, _base_rtt,
                 _st_cpu0 > 0 ? (cpu - _st_cpu0) / (t - _st_t0) * 100.0 : 0.0);
        _st_frames = _st_bytes = _st_skipped = _st_refines = _st_dropped = 0;
        _st_nw = _st_ne = _st_nwr = _st_nr = _st_nre = _st_nc = 0;
        _st_t0 = t;
        _st_cpu0 = cpu;
    }
    pthread_mutex_unlock(&_mx);
}
@end

/* ---------- public ---------- */

/* One session at a time (the server answers Busy to a second): what a restart carries over. */
static uint32_t s_frame_base;
static struct { int kbps, ceiling; double base_rtt; } s_carry;

void video_session_begin(void)
{
    memset(&s_carry, 0, sizeof s_carry);     /* a new client may sit on another path */
}

video *video_start(const rmcp_start *req, video_send_fn send, void *ctx, uint8_t *bye_reason, char *err, size_t errlen)
{
    @autoreleasepool {
        __block SCShareableContent *content = nil;
        __block NSError *e = nil;
        dispatch_semaphore_t got = dispatch_semaphore_create(0);
        SCDisplay *d = nil;
        SCContentFilter *filter;
        SCStreamConfiguration *cfg;
        RDVideo *v;
        video *out;
        NSError *aerr = nil;
        *bye_reason = RMCP_BYE_CAPTURE;
        {
            /* Sleeping displays are not in the shareable content: a client asking for video counts as
               user activity, which wakes them (1d; at 23:16 on 2026-11-25 the server saw 0 displays). */
            IOPMAssertionID aid = 0;
            if (IOPMAssertionDeclareUserActivity(CFSTR("remmacc remote session"), kIOPMUserActiveLocal, &aid) == kIOReturnSuccess)
                IOPMAssertionRelease(aid);
        }
        [SCShareableContent getShareableContentWithCompletionHandler:^(SCShareableContent *c, NSError *er) {
            content = c;
            e = er;
            dispatch_semaphore_signal(got);
        }];
        dispatch_semaphore_wait(got, DISPATCH_TIME_FOREVER);
        if (e || !content) {
            *bye_reason = RMCP_BYE_PERMISSION;
            snprintf(err, errlen, "no screen access (Screen Recording permission for remmaccd?): %s",
                     e ? e.localizedDescription.UTF8String : "no content");
            return NULL;
        }
        for (SCDisplay *x in content.displays)
            if (req->display ? x.displayID == req->display : x.displayID == CGMainDisplayID()) d = x;
        if (!d) {
            snprintf(err, errlen, "display %u not found (%lu displays shareable: screen locked?)", req->display,
                     (unsigned long)content.displays.count);
            return NULL;
        }
        v = [RDVideo new];
        v->_next_frame = v->_first_frame = s_frame_base;
        v->_req = *req;
        v->_send = send;
        v->_ctx = ctx;
        v->_w = req->w & ~1;
        v->_h = req->h & ~1;
        {
            /* Never more than the display's points (user, 2026-12-02): a Retina display's second pixel
               per point is smoothness a remote picture does not need. A 5K display is captured at
               most at 2560x1440; the PC enlarges if its picture area is bigger. */
            CGRect pts = CGDisplayBounds(d.displayID);
            if (pts.size.width >= 64 && pts.size.height >= 64 && (v->_w > pts.size.width || v->_h > pts.size.height)) {
                double k = MIN(pts.size.width / v->_w, pts.size.height / v->_h);
                v->_w = (int)(v->_w * k) & ~1;
                v->_h = (int)(v->_h * k) & ~1;
            }
        }
        v->_gw = (v->_w + TILE - 1) / TILE;
        v->_gh = (v->_h + TILE - 1) / TILE;
        v->_hash = calloc((size_t)v->_gw * v->_gh, sizeof(uint64_t));
        v->_chunk = malloc(RMCP_VIDEO_HDR + RMCP_MAX_CHUNK);
        v->_cursor_msg = malloc(9 + RMCP_MAX_CURSOR * RMCP_MAX_CURSOR * 4);
        v->_cursor_force = true;
        v->_display = d.displayID;
        {
            CGDisplayModeRef mode = CGDisplayCopyDisplayMode(d.displayID);
            CGRect b = CGDisplayBounds(d.displayID);
            v->_px_per_pt = mode && b.size.width > 0 ? CGDisplayModeGetPixelWidth(mode) / b.size.width : 1.0;
            if (mode) CGDisplayModeRelease(mode);
        }
        /* The client's ceiling (its image quality for its picture size); the first stream of a session
           starts a little below it, a restart where the previous stream was. */
        v->_ceiling = (int)MAX((uint32_t)MIN_KBPS, req->max_kbps);
        if (req->w > 0 && req->h > 0 && v->_w * v->_h < req->w * req->h)      /* captured smaller than asked: fewer bits */
            v->_ceiling = MAX(MIN_KBPS, (int)((double)v->_ceiling * v->_w * v->_h / ((double)req->w * req->h)));
        /* a new ceiling (the user changed the quality, or the picture size) starts afresh */
        v->_kbps = s_carry.kbps > 0 && s_carry.ceiling == (int)req->max_kbps ? MIN(s_carry.kbps, v->_ceiling)
                                                                         : (int)(v->_ceiling * START_SHARE);
        v->_kbps = MAX(v->_kbps, MIN_KBPS);
        v->_base_rtt = s_carry.base_rtt;
        v->_last_input_ms = -1e9;
        v->_want_key = true;
        v->_st_t0 = v->_rtt_window_t0 = v->_calm_since = v->_base_reset_ms = now_ms();
        v->_st_cpu0 = cpu_ms();
        pthread_mutex_init(&v->_mx, NULL);
        if (v->_hash && v->_chunk && v->_cursor_msg && ![v makeEncoder] && v->_req.codec == RMCP_CODEC_HEVC) {
            /* no HEVC encoder for this size: H.264 instead; the frames say which (RMCP_VF_HEVC). H.264
               needs about 30% more for the same picture. */
            rlog("video: HEVC encoder not available at %dx%d: H.264 instead", v->_w, v->_h);
            v->_req.codec = RMCP_CODEC_H264;
            v->_ceiling = v->_ceiling * 13 / 10;
            v->_kbps = v->_kbps * 13 / 10;
            if (![v makeEncoder]) v->_vt = NULL;
        }
        if (!v->_hash || !v->_chunk || !v->_cursor_msg || !v->_vt) {
            snprintf(err, errlen, "encoder could not start");
            return NULL;
        }
        filter = [[SCContentFilter alloc] initWithDisplay:d excludingWindows:@[]];
        cfg = [SCStreamConfiguration new];
        cfg.width = (size_t)v->_w;
        cfg.height = (size_t)v->_h;
        cfg.minimumFrameInterval = CMTimeMake(1, req->fps);
        cfg.pixelFormat = kCVPixelFormatType_32BGRA;
        cfg.colorSpaceName = kCGColorSpaceSRGB;
        cfg.showsCursor = NO;
        cfg.queueDepth = 6;
        v.queue = dispatch_queue_create("remmaccd.video", DISPATCH_QUEUE_SERIAL);
        v.stream = [[SCStream alloc] initWithFilter:filter configuration:cfg delegate:v];
        if (![v.stream addStreamOutput:v type:SCStreamOutputTypeScreen sampleHandlerQueue:v.queue error:&aerr]) {
            snprintf(err, errlen, "addStreamOutput: %s", aerr.localizedDescription.UTF8String);
            VTCompressionSessionInvalidate(v->_vt);
            CFRelease(v->_vt);
            return NULL;
        }
        {
            dispatch_semaphore_t done = dispatch_semaphore_create(0);
            __block NSError *se = nil;
            [v.stream startCaptureWithCompletionHandler:^(NSError *x) {
                se = x;
                dispatch_semaphore_signal(done);
            }];
            dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
            if (se) {
                *bye_reason = RMCP_BYE_PERMISSION;
                snprintf(err, errlen, "startCapture: %s", se.localizedDescription.UTF8String);
                VTCompressionSessionInvalidate(v->_vt);
                CFRelease(v->_vt);
                return NULL;
            }
        }
        v.timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, v.queue);
        dispatch_source_set_timer(v.timer, dispatch_time(DISPATCH_TIME_NOW, 0), 50 * NSEC_PER_MSEC, 10 * NSEC_PER_MSEC);
        {
            __weak RDVideo *weak = v;
            dispatch_source_set_event_handler(v.timer, ^{ [weak tick]; });
        }
        dispatch_resume(v.timer);
        rlog("video: display %u at %dx%d, %s, %u fps max, %d kbit/s to start (ceiling %u%s)", d.displayID, v->_w, v->_h,
             v->_req.codec == RMCP_CODEC_HEVC ? "HEVC" : "H.264", req->fps, v->_kbps, req->max_kbps,
             s_carry.kbps > 0 ? ", carried over from the previous stream" : "");
        out = calloc(1, sizeof *out);
        if (!out) return NULL;
        out->objc = (__bridge_retained void *)v;
        return out;
    }
}

void video_ack(video *vv, uint32_t frame, uint32_t decode_us)
{
    RDVideo *v = (__bridge RDVideo *)vv->objc;
    double t = now_ms(), rtt;
    bool change = false;
    pthread_mutex_lock(&v->_mx);
    if (frame - v->_first_frame >= v->_next_frame - v->_first_frame) {   /* not of this stream */
        pthread_mutex_unlock(&v->_mx);
        return;
    }
    if (v->_in_flight > 0) v->_in_flight--;
    v->_in_bytes = MAX(0, v->_in_bytes - v->_bytes[frame % SLOTS]);
    rtt = t - v->_sent_ms[frame % SLOTS] - decode_us / 1000.0;
    if (v->_sent_ms[frame % SLOTS] > 0 && rtt > 0 && rtt < 30000) {
        long bytes = v->_bytes[frame % SLOTS];
        double ser, q;
        if (v->_st_nr < ST_MAX) v->_st_rtt[v->_st_nr++] = (float)rtt;
        /* the base round trip: the smallest delay, re-measured every 10 s (the path may change) */
        if (v->_base_rtt <= 0 || rtt < v->_base_rtt) v->_base_rtt = rtt;
        if (v->_win_min <= 0 || rtt < v->_win_min) v->_win_min = rtt;
        if (t - v->_base_reset_ms > BASE_WINDOW_MS) {
            v->_base_rtt = v->_win_min;
            v->_win_min = 0;
            v->_base_reset_ms = t;
        }
        /* queueing: what is left after the base round trip and the frame's own transmission at the
           target (kbit/s are bits per millisecond). A still screen sends nothing and changes nothing. */
        ser = bytes * 8.0 / MAX(1, v->_kbps);
        q = MAX(0.0, rtt - v->_base_rtt - ser);
        v->_q_sum += q;
        v->_q_max = MAX(v->_q_max, q);
        v->_q_n++;
        if (!(v->_flags[frame % SLOTS] & RMCP_VF_REFINE)) v->_moving++;
    }
    if (t - v->_rtt_window_t0 >= 1000 && v->_q_n > 0) {
        double avg = v->_q_sum / v->_q_n;
        int old = v->_kbps;
        if (avg > QUEUE_SEVERE_MS) {                       /* the uplink is far behind */
            v->_kbps = MAX(MIN_KBPS, v->_kbps * 6 / 10);
            v->_calm_since = t;
        } else if (avg > QUEUE_HIGH_MS) {
            v->_kbps = MAX(MIN_KBPS, v->_kbps * 8 / 10);
            v->_calm_since = t;
        } else if (avg < QUEUE_LOW_MS && v->_moving >= 6 && t - v->_calm_since > 2000 && v->_kbps < v->_ceiling) {
            /* only while the screen moves: a still screen proves nothing about the link */
            v->_kbps = MIN(v->_ceiling, v->_kbps + MAX(100, v->_kbps / 10));
        }
        change = v->_kbps != old;
        if (change)
            rlog("video: target %d -> %d kbit/s (queue %.0f ms avg / %.0f max, base %.0f ms, %d moving frames)", old, v->_kbps,
                 avg, v->_q_max, v->_base_rtt, v->_moving);
        v->_q_sum = v->_q_max = 0;
        v->_q_n = v->_moving = 0;
        v->_rtt_window_t0 = t;
    }
    pthread_mutex_unlock(&v->_mx);
    if (change) [v applyBitrate];
    dispatch_async(v.queue, ^{ [v pump]; });
}

void video_keyframe(video *vv)
{
    RDVideo *v = (__bridge RDVideo *)vv->objc;
    pthread_mutex_lock(&v->_mx);
    v->_want_key = true;
    if (!v->_pending && v->_last) {                  /* a keyframe even on a still screen */
        v->_pending = CVPixelBufferRetain(v->_last);
        v->_pending_ms = now_ms();
    }
    pthread_mutex_unlock(&v->_mx);
    dispatch_async(v.queue, ^{ [v pump]; });
}

void video_input(video *vv, bool expect)
{
    RDVideo *v;
    if (!vv) return;
    v = (__bridge RDVideo *)vv->objc;
    pthread_mutex_lock(&v->_mx);
    v->_last_input_ms = now_ms();          /* refinements wait: the user's next picture comes first */
    if (expect && v->_expect_ms <= 0) v->_expect_ms = v->_last_input_ms;   /* measured at the first change */
    pthread_mutex_unlock(&v->_mx);
}

void video_stop(video *vv)
{
    RDVideo *v;
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    if (!vv) return;
    v = (__bridge_transfer RDVideo *)vv->objc;
    free(vv);
    pthread_mutex_lock(&v->_mx);
    v->_stopped = true;
    s_frame_base = v->_next_frame + 16;
    s_carry.kbps = v->_kbps;
    s_carry.ceiling = (int)v->_req.max_kbps;
    s_carry.base_rtt = v->_base_rtt;
    pthread_mutex_unlock(&v->_mx);
    if (v.timer) dispatch_source_cancel(v.timer);
    [v.stream stopCaptureWithCompletionHandler:^(NSError *x) { dispatch_semaphore_signal(done); }];
    dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC));
    dispatch_sync(v.queue, ^{
        if (v->_vt) {
            VTCompressionSessionCompleteFrames(v->_vt, kCMTimeInvalid);
            VTCompressionSessionInvalidate(v->_vt);
            CFRelease(v->_vt);
            v->_vt = NULL;
        }
        if (v->_pending) CVPixelBufferRelease(v->_pending);
        if (v->_last) CVPixelBufferRelease(v->_last);
        v->_pending = v->_last = NULL;
    });
    free(v->_hash);
    free(v->_chunk);
    free(v->_cursor_msg);
    rlog("video: stopped");
}
