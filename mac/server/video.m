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
 *   - flow control: at most MAX_IN_FLIGHT frames sent and not yet acknowledged. Meanwhile only the
 *     newest captured picture waits; when an acknowledgement arrives it is encoded;
 *   - bitrate (rewritten 2026-11-27): every acknowledgement is a sample of the link rate, the
 *     frame's bytes over its delay beyond the base round trip (the minimum delay over 10 s). The
 *     bottleneck rate is the best sample of the last 10 s; a quiet spell of small frames lets it
 *     fade by 30% per 5 s instead of replacing it. A frame's queueing delay is what is
 *     left after the base round trip and its own transmission time at that rate. Only a queue,
 *     more than CONGEST_MS on average over a second, cuts the target by a quarter. Otherwise
 *     the target heads for LINK_SHARE of the bottleneck, within the client's ceiling (easing
 *     down by 10% a second when the estimate falls).
 *     The first version compared the raw delay with the base. Big frames take long to transmit
 *     even on a free link (100 KB at 8 Mbit/s is 100 ms), so every scroll looked like congestion
 *     and the target sank to the 300 kbit/s floor (2026-11-26);
 *   - restarts (StartVideo after a resize or a display switch) keep the rate estimates of the
 *     session: they are not learned again from 4 Mbit/s;
 *   - refinement: after a large frame, once the screen is still for STILL_MS, the same picture is
 *     encoded again (the encoder sharpens it) up to REFINE_PASSES times, stopping as soon as a
 *     pass comes out small (step 0b: refinement only helps after big changes);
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
#include <pthread.h>
#include <sys/resource.h>
#include <time.h>
#include "remmaccd.h"
#include "video.h"
#include "input.h"

#define TILE 64
#define MAX_IN_FLIGHT 2
#define STILL_MS 250.0
#define REFINE_PASSES 3
#define REFINE_AFTER_BYTES 20000
#define REFINE_STOP_BYTES 3000
#define CONGEST_MS 80.0
#define MIN_KBPS 300
#define START_KBPS 4000
#define LINK_SHARE 0.7         /* of the bottleneck: room for bursts (keyframes) and the other traffic */
#define RATE_MIN_BYTES 12000   /* smaller frames say nothing about the rate */
#define RATE_WINDOW_MS 10000.0
#define SLOTS 64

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
    CVPixelBufferRef _last;             /* last picture encoded (for refinement) */
    double _last_change_ms;
    int _refine_pass;
    long _last_bytes;                   /* size of the last encoded frame */
    bool _want_key, _stopped;
    pthread_mutex_t _mx;
    int _in_flight;
    uint32_t _next_frame;
    uint32_t _first_frame;         /* frame numbers go on across StartVideo: late acks of the old stream are ignored */
    double _sent_ms[SLOTS];             /* by frame number: when it went out */
    long _bytes[SLOTS];
    uint8_t _flags[SLOTS];
    /* bitrate control (under _mx) */
    int _kbps;
    double _base_rtt, _win_min, _q_sum, _q_max, _rtt_window_t0, _calm_since, _base_reset_ms;
    double _btl_kbps, _btl_cur, _btl_prev, _btl_t0;     /* bottleneck: max of this and the previous half window */
    int _q_n;
    /* statistics for the log */
    long _st_frames, _st_bytes, _st_skipped, _st_refines;
    double _st_t0, _st_cpu0;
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
    VTSessionSetProperty(_vt, kVTCompressionPropertyKey_ExpectedFrameRate, (__bridge CFNumberRef)@(_req.fps));
    VTSessionSetProperty(_vt, kVTCompressionPropertyKey_MaxKeyFrameInterval, (__bridge CFNumberRef)@(_req.fps * 60));
    VTSessionSetProperty(_vt, kVTCompressionPropertyKey_ColorPrimaries, kCVImageBufferColorPrimaries_ITU_R_709_2);
    VTSessionSetProperty(_vt, kVTCompressionPropertyKey_TransferFunction, kCVImageBufferTransferFunction_ITU_R_709_2);
    VTSessionSetProperty(_vt, kVTCompressionPropertyKey_YCbCrMatrix, kCVImageBufferYCbCrMatrix_ITU_R_709_2);
    [self applyBitrate];
    VTCompressionSessionPrepareToEncodeFrames(_vt);
    return true;
}

- (void)applyBitrate
{
    VTSessionSetProperty(_vt, kVTCompressionPropertyKey_AverageBitRate, (__bridge CFNumberRef)@(_kbps * 1000));
}

/* Capture queue: encodes the pending picture if the client has room for it. */
- (void)pump
{
    CVPixelBufferRef pb;
    uint32_t frame;
    bool key;
    NSDictionary *opts = nil;
    pthread_mutex_lock(&_mx);
    if (_stopped || !_pending || _in_flight >= MAX_IN_FLIGHT) {
        pthread_mutex_unlock(&_mx);
        return;
    }
    pb = _pending;
    _pending = NULL;
    frame = _next_frame++;
    _in_flight++;
    _flags[frame % SLOTS] = 0;
    key = _want_key;
    _want_key = false;
    pthread_mutex_unlock(&_mx);
    if (key) opts = @{ (__bridge NSString *)kVTEncodeFrameOptionKey_ForceKeyFrame: @YES };
    if (_last) CVPixelBufferRelease(_last);
    _last = CVPixelBufferRetain(pb);
    _refine_pass = 0;
    VTCompressionSessionEncodeFrame(_vt, pb, CMTimeMakeWithSeconds(now_ms() / 1000.0, 1000000), kCMTimeInvalid,
                                    (__bridge CFDictionaryRef)opts, (void *)(uintptr_t)frame, NULL);
    CVPixelBufferRelease(pb);
}

- (void)refine:(double)t
{
    uint32_t frame;
    pthread_mutex_lock(&_mx);
    if (_stopped || _pending || !_last || _refine_pass >= REFINE_PASSES || t - _last_change_ms < STILL_MS ||
        _in_flight >= MAX_IN_FLIGHT ||
        (_refine_pass == 0 ? _last_bytes < REFINE_AFTER_BYTES : _last_bytes < REFINE_STOP_BYTES)) {
        pthread_mutex_unlock(&_mx);
        return;
    }
    frame = _next_frame++;
    _in_flight++;
    _flags[frame % SLOTS] = RMCP_VF_REFINE;
    _refine_pass++;
    pthread_mutex_unlock(&_mx);
    VTCompressionSessionEncodeFrame(_vt, _last, CMTimeMakeWithSeconds(now_ms() / 1000.0, 1000000), kCMTimeInvalid, NULL,
                                    (void *)(uintptr_t)frame, NULL);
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
    if (status == noErr && sb && !(flags & kVTEncodeInfo_FrameDropped)) {
        CFArrayRef att = CMSampleBufferGetSampleAttachmentsArray(sb, false);
        if (att && CFArrayGetCount(att) > 0)
            key = !CFDictionaryContainsKey((CFDictionaryRef)CFArrayGetValueAtIndex(att, 0), kCMSampleAttachmentKey_NotSync);
        n = annexb(sb, key, v->_req.codec == RMCP_CODEC_HEVC, &au);
    }
    pthread_mutex_lock(&v->_mx);
    fl = v->_flags[frame % SLOTS] | (key ? RMCP_VF_KEY : 0) | (v->_req.codec == RMCP_CODEC_HEVC ? RMCP_VF_HEVC : 0);
    if (!n) v->_in_flight--;            /* dropped: no acknowledgement will come */
    else {
        v->_last_bytes = (long)n;
        v->_sent_ms[frame % SLOTS] = now_ms();
        v->_bytes[frame % SLOTS] = (long)n;
        v->_st_frames++;
        v->_st_bytes += (long)n;
        if (fl & RMCP_VF_REFINE) v->_st_refines++;
    }
    pthread_mutex_unlock(&v->_mx);
    if (n) {
        rmcp_video h = { frame, fl, (uint16_t)v->_w, (uint16_t)v->_h, (uint32_t)n, 0 };
        for (size_t off = 0; off < n;) {
            size_t c = n - off > RMCP_MAX_CHUNK ? RMCP_MAX_CHUNK : n - off;
            size_t hl;
            h.offset = (uint32_t)off;
            hl = rmcp_put_video_hdr(v->_chunk, RMCP_VIDEO_HDR, &h);
            memcpy(v->_chunk + hl, au + off, c);
            if (!v->_send(v->_ctx, v->_chunk, hl + c)) break;    /* the session ends; the loop notices */
            off += c;
        }
    }
    free(au);
    if (!n) dispatch_async(v.queue, ^{ [v pump]; });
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
    if (_pending) CVPixelBufferRelease(_pending);     /* an older waiting picture is simply replaced */
    _pending = CVPixelBufferRetain(pb);
    _last_change_ms = now_ms();
    pthread_mutex_unlock(&_mx);
    [self pump];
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
    cn = cursor_poll(_cursor_msg, 9 + RMCP_MAX_CURSOR * RMCP_MAX_CURSOR * 4, _px_per_pt, _cursor_force);
    _cursor_force = false;
    if (cn) _send(_ctx, _cursor_msg, cn);
    pthread_mutex_lock(&_mx);
    if (t - _st_t0 >= 5000) {
        double s = (t - _st_t0) / 1000.0, cpu = cpu_ms();
        rlog("video: %.1f fps sent (%ld refinements, %ld unchanged skipped), %.2f Mbit/s, target %d kbit/s, "
             "link %.1f Mbit/s, base RTT %.0f ms, CPU %.1f%%",
             _st_frames / s, _st_refines, _st_skipped, _st_bytes * 8.0 / 1e6 / s, _kbps, _btl_kbps / 1000.0, _base_rtt,
             _st_cpu0 > 0 ? (cpu - _st_cpu0) / (t - _st_t0) * 100.0 : 0.0);
        _st_frames = _st_bytes = _st_skipped = _st_refines = 0;
        _st_t0 = t;
        _st_cpu0 = cpu;
    }
    pthread_mutex_unlock(&_mx);
}
@end

/* ---------- public ---------- */

/* One session at a time (the server answers Busy to a second): what a restart carries over. */
static uint32_t s_frame_base;
static struct { int kbps; double btl_kbps, base_rtt; } s_carry;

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
        /* start moderate, or where the previous stream of this session was */
        v->_kbps = (int)MIN(req->max_kbps, (uint32_t)(s_carry.kbps > 0 ? s_carry.kbps : START_KBPS));
        v->_kbps = MAX(v->_kbps, MIN_KBPS);
        v->_btl_prev = v->_btl_kbps = s_carry.btl_kbps;
        v->_base_rtt = s_carry.base_rtt;
        v->_want_key = true;
        v->_st_t0 = v->_rtt_window_t0 = v->_calm_since = v->_base_reset_ms = v->_btl_t0 = now_ms();
        v->_st_cpu0 = cpu_ms();
        pthread_mutex_init(&v->_mx, NULL);
        if (v->_hash && v->_chunk && v->_cursor_msg && ![v makeEncoder] && v->_req.codec == RMCP_CODEC_HEVC) {
            /* no HEVC encoder for this size: H.264 instead; the frames say which (RMCP_VF_HEVC) */
            rlog("video: HEVC encoder not available at %dx%d: H.264 instead", v->_w, v->_h);
            v->_req.codec = RMCP_CODEC_H264;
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
    rtt = t - v->_sent_ms[frame % SLOTS] - decode_us / 1000.0;
    if (rtt > 0 && rtt < 30000) {
        long bytes = v->_bytes[frame % SLOTS];
        double beyond, ser, q;
        /* the base round trip: the smallest delay, re-measured every 10 s (the path may change) */
        if (v->_base_rtt <= 0 || rtt < v->_base_rtt) v->_base_rtt = rtt;
        if (v->_win_min <= 0 || rtt < v->_win_min) v->_win_min = rtt;
        if (t - v->_base_reset_ms > RATE_WINDOW_MS) {
            v->_base_rtt = v->_win_min;
            v->_win_min = 0;
            v->_base_reset_ms = t;
        }
        beyond = MAX(0.0, rtt - v->_base_rtt);
        /* a rate sample: bits over milliseconds = kbit/s; a frame queued behind another reads low,
           so the best sample of the window counts */
        if (bytes >= RATE_MIN_BYTES && beyond >= 4.0) {
            double s = bytes * 8.0 / beyond;
            if (s > v->_btl_cur) v->_btl_cur = s;
        }
        if (t - v->_btl_t0 >= RATE_WINDOW_MS / 2) {
            /* A half window of small frames reads low (their delay is mostly jitter): the old estimate
               fades by 30% per half window instead of being replaced (2026-11-27: 8 -> 1.7 Mbit/s
               after a quiet spell). A real slowdown shows as a queue and cuts the target anyway. */
            v->_btl_prev = MAX(v->_btl_cur, v->_btl_prev * 0.7);
            v->_btl_cur = 0;
            v->_btl_t0 = t;
        }
        v->_btl_kbps = MAX(v->_btl_cur, v->_btl_prev);
        ser = v->_btl_kbps > 0 ? bytes * 8.0 / v->_btl_kbps : 0;
        q = MAX(0.0, beyond - ser);
        v->_q_sum += q;
        v->_q_max = MAX(v->_q_max, q);
        v->_q_n++;
    }
    if (t - v->_rtt_window_t0 >= 1000 && v->_q_n > 0) {
        double avg = v->_q_sum / v->_q_n;
        int old = v->_kbps, ceiling = (int)v->_req.max_kbps;
        if (avg > CONGEST_MS) {
            v->_kbps = MAX(MIN_KBPS, v->_kbps * 3 / 4);
            v->_calm_since = t;
        } else if (v->_btl_kbps > 0) {
            int goal = MAX(MIN_KBPS, MIN(ceiling, (int)(v->_btl_kbps * LINK_SHARE)));
            if (v->_kbps > goal) v->_kbps = MAX(goal, v->_kbps * 9 / 10);   /* the estimate fell: ease down */
            else if (t - v->_calm_since > 1000) v->_kbps = MIN(goal, v->_kbps + MAX(200, v->_kbps / 4));
        } else if (t - v->_calm_since > 3000 && v->_kbps < ceiling) {
            v->_kbps = MIN(ceiling, v->_kbps + MAX(100, v->_kbps / 10));   /* no estimate yet: probe up slowly */
        }
        change = v->_kbps != old;
        if (change)
            rlog("video: target %d -> %d kbit/s (queue %.0f ms avg / %.0f max, link %.1f Mbit/s, base %.0f ms)", old, v->_kbps,
                 avg, v->_q_max, v->_btl_kbps / 1000.0, v->_base_rtt);
        v->_q_sum = v->_q_max = 0;
        v->_q_n = 0;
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
    if (!v->_pending && v->_last) v->_pending = CVPixelBufferRetain(v->_last);   /* a keyframe even on a still screen */
    pthread_mutex_unlock(&v->_mx);
    dispatch_async(v.queue, ^{ [v pump]; });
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
    s_carry.btl_kbps = v->_btl_kbps;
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
