/*
 * remmaccd input and cursor, step 1c (docs/SERVER_STEP1.md).
 *
 * Input: CGEvent posted at the HID level, as a local mouse and keyboard would. macOS allows it
 * only with the Accessibility permission (System Settings > Privacy & Security > Accessibility).
 *   - Pointer: the client sends a position in the display as a fraction of 65536; it becomes
 *     global points through CGDisplayBounds. Buttons are compared with the last state: a change
 *     is a down / up (with the click count macOS needs for double clicks), otherwise a move, or
 *     a drag while a button is held.
 *   - Keys: macOS virtual key codes, the physical position: the Mac's own keyboard layout turns
 *     them into characters (dead keys, Option combinations). The modifier flags are tracked
 *     here and set on every event, keys and clicks alike (Command-click).
 *   - Everything still held is released at the end of a session.
 * Cursor: NSCursor.currentSystemCursor, drawn at the display's pixel scale, sent when it changes.
 * All input calls come from the session thread; the cursor from the video queue.
 */
#import <AppKit/AppKit.h>
#import <ApplicationServices/ApplicationServices.h>
#include <time.h>
#include "remmaccd.h"
#include "input.h"

#define CLICK_SLOP 4.0          /* points: further than this, a second click is a new click */

static struct {
    CGEventSourceRef src;
    uint8_t buttons;
    CGPoint pos;
    bool keys[128];
    double down_ms[3];
    CGPoint down_pos[3];
    int clicks[3];
    bool prompted, warned_cursor;
    uint64_t cursor_hash;
} s;

static double now_ms(void) { return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e6; }

bool input_allowed(bool prompt)
{
    bool ok = CGPreflightPostEventAccess();
    if (!ok && prompt && !s.prompted) {
        s.prompted = true;
        rlog("input: no Accessibility permission for remmaccd: asking macOS (System Settings > Privacy & Security > Accessibility)");
        CGRequestPostEventAccess();
    }
    return ok;
}

static CGEventSourceRef source(void)
{
    if (!s.src) s.src = CGEventSourceCreate(kCGEventSourceStateHIDSystemState);
    return s.src;
}

/* Modifier flags from the keys held now. */
static CGEventFlags flags(void)
{
    CGEventFlags f = 0;
    if (s.keys[0x38] || s.keys[0x3C]) f |= kCGEventFlagMaskShift;
    if (s.keys[0x3B] || s.keys[0x3E]) f |= kCGEventFlagMaskControl;
    if (s.keys[0x3A] || s.keys[0x3D]) f |= kCGEventFlagMaskAlternate;
    if (s.keys[0x37] || s.keys[0x36]) f |= kCGEventFlagMaskCommand;
    if (s.keys[0x3F]) f |= kCGEventFlagMaskSecondaryFn;
    return f;
}

static void post(CGEventRef ev, CGEventFlags extra)
{
    if (!ev) return;
    CGEventSetFlags(ev, flags() | extra);
    CGEventPost(kCGHIDEventTap, ev);
    CFRelease(ev);
}

static CGPoint to_global(uint32_t display, uint16_t x, uint16_t y)
{
    CGRect b = CGDisplayBounds(display ? display : CGMainDisplayID());
    if (CGRectIsEmpty(b)) b = CGDisplayBounds(CGMainDisplayID());     /* that display is gone */
    return CGPointMake(b.origin.x + (x + 0.5) * b.size.width / 65536.0, b.origin.y + (y + 0.5) * b.size.height / 65536.0);
}

static const struct { uint8_t bit; CGEventType down, up, drag; CGMouseButton button; } k_buttons[3] = {
    { RMCP_BTN_LEFT, kCGEventLeftMouseDown, kCGEventLeftMouseUp, kCGEventLeftMouseDragged, kCGMouseButtonLeft },
    { RMCP_BTN_RIGHT, kCGEventRightMouseDown, kCGEventRightMouseUp, kCGEventRightMouseDragged, kCGMouseButtonRight },
    { RMCP_BTN_MIDDLE, kCGEventOtherMouseDown, kCGEventOtherMouseUp, kCGEventOtherMouseDragged, kCGMouseButtonCenter },
};

static void button_event(int i, bool down)
{
    CGEventRef ev;
    if (down) {
        double t = now_ms(), dx = s.pos.x - s.down_pos[i].x, dy = s.pos.y - s.down_pos[i].y;
        bool again = t - s.down_ms[i] <= [NSEvent doubleClickInterval] * 1000.0 && dx * dx + dy * dy <= CLICK_SLOP * CLICK_SLOP;
        s.clicks[i] = again ? s.clicks[i] + 1 : 1;
        s.down_ms[i] = t;
        s.down_pos[i] = s.pos;
    }
    ev = CGEventCreateMouseEvent(source(), down ? k_buttons[i].down : k_buttons[i].up, s.pos, k_buttons[i].button);
    if (!ev) return;
    CGEventSetIntegerValueField(ev, kCGMouseEventClickState, s.clicks[i] > 0 ? s.clicks[i] : 1);
    post(ev, 0);
}

void input_pointer(const rmcp_pointer *p)
{
    uint8_t changed = (uint8_t)(p->buttons ^ s.buttons);
    s.pos = to_global(p->display, p->x, p->y);
    if (!changed) {
        CGEventType t = kCGEventMouseMoved;
        CGMouseButton b = kCGMouseButtonLeft;
        for (int i = 0; i < 3; i++)
            if (s.buttons & k_buttons[i].bit) { t = k_buttons[i].drag; b = k_buttons[i].button; break; }
        post(CGEventCreateMouseEvent(source(), t, s.pos, b), 0);
        return;
    }
    for (int i = 0; i < 3; i++)
        if (changed & k_buttons[i].bit) button_event(i, (p->buttons & k_buttons[i].bit) != 0);
    s.buttons = p->buttons;
}

void input_wheel(int dx, int dy)
{
    /* pixel units: smooth, like a trackpad. Wheel 1 is vertical (up positive), wheel 2 horizontal
       (left positive, as Screen Sharing counts it too), so a scroll to the right is negative. */
    post(CGEventCreateScrollWheelEvent(source(), kCGScrollEventUnitPixel, 2, dy, -dx), 0);
}

/* Flags a real keyboard sets on these keys (arrows, function and navigation keys, keypad). */
static CGEventFlags key_extra(uint16_t code)
{
    if (code >= 0x7B && code <= 0x7E) return kCGEventFlagMaskNumericPad | kCGEventFlagMaskSecondaryFn;
    switch (code) {
    case 0x7A: case 0x78: case 0x63: case 0x76: case 0x60: case 0x61: case 0x62: case 0x64:   /* F1-F8 */
    case 0x65: case 0x6D: case 0x67: case 0x6F:                                               /* F9-F12 */
    case 0x73: case 0x77: case 0x74: case 0x79: case 0x75: case 0x72:                         /* Home End PgUp PgDn Del Help */
        return kCGEventFlagMaskSecondaryFn;
    case 0x41: case 0x43: case 0x45: case 0x47: case 0x4B: case 0x4C: case 0x4E: case 0x51:
    case 0x52: case 0x53: case 0x54: case 0x55: case 0x56: case 0x57: case 0x58: case 0x59: case 0x5B: case 0x5C:
        return kCGEventFlagMaskNumericPad;
    default:
        return 0;
    }
}

void input_key(uint16_t code, bool down)
{
    if (code >= 128) return;
    s.keys[code] = down;        /* first: a modifier's own event carries the new flags */
    post(CGEventCreateKeyboardEvent(source(), (CGKeyCode)code, down), key_extra(code));
}

void input_release_all(void)
{
    int n = 0;
    for (int i = 0; i < 3; i++)
        if (s.buttons & k_buttons[i].bit) { button_event(i, false); n++; }
    s.buttons = 0;
    for (uint16_t k = 0; k < 128; k++)
        if (s.keys[k]) { input_key(k, false); n++; }
    if (n) rlog("input: %d key(s) or button(s) still held at the end of the session: released", n);
}

/* ---------- cursor ---------- */

size_t cursor_poll(uint8_t *out, size_t cap, double scale, bool force)
{
    @autoreleasepool {
        NSCursor *c = [NSCursor currentSystemCursor];
        NSImage *img = c.image;
        NSSize sz = img.size;
        NSPoint hs = c.hotSpot;
        CGImageRef cg;
        CGContextRef ctx;
        CGColorSpaceRef cs;
        NSRect r;
        uint8_t px[RMCP_MAX_CURSOR * RMCP_MAX_CURSOR * 4];
        uint64_t h = 1469598103934665603ULL;
        int w, hgt, hx, hy;
        if (!c || !img || sz.width < 1 || sz.height < 1) {
            if (!s.warned_cursor) rlog("cursor: the system cursor is not available");
            s.warned_cursor = true;
            return 0;
        }
        if (scale <= 0) scale = 1;
        if (sz.width * scale > RMCP_MAX_CURSOR || sz.height * scale > RMCP_MAX_CURSOR)
            scale = MIN(RMCP_MAX_CURSOR / sz.width, RMCP_MAX_CURSOR / sz.height);     /* a huge cursor (accessibility size) */
        w = MAX(1, MIN(RMCP_MAX_CURSOR, (int)ceil(sz.width * scale)));
        hgt = MAX(1, MIN(RMCP_MAX_CURSOR, (int)ceil(sz.height * scale)));
        r = NSMakeRect(0, 0, sz.width, sz.height);
        cg = [img CGImageForProposedRect:&r context:nil hints:nil];
        if (!cg) return 0;
        memset(px, 0, (size_t)w * hgt * 4);
        cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        /* BGRA in memory: 32-bit little endian, alpha first; CoreGraphics draws premultiplied */
        ctx = CGBitmapContextCreate(px, (size_t)w, (size_t)hgt, 8, (size_t)w * 4, cs,
                                    kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
        CGColorSpaceRelease(cs);
        if (!ctx) return 0;
        CGContextSetInterpolationQuality(ctx, kCGInterpolationHigh);
        CGContextDrawImage(ctx, CGRectMake(0, 0, w, hgt), cg);
        CGContextRelease(ctx);
        for (int i = 0; i < w * hgt; i++) {        /* straight alpha for the client */
            uint8_t *p = px + i * 4, a = p[3];
            if (a && a < 255)
                for (int k = 0; k < 3; k++) p[k] = (uint8_t)MIN(255, (p[k] * 255 + a / 2) / a);
        }
        hx = MAX(0, MIN(w - 1, (int)(hs.x * scale)));
        hy = MAX(0, MIN(hgt - 1, (int)(hs.y * scale)));
        for (int i = 0; i < w * hgt * 4; i++) h = (h ^ px[i]) * 1099511628211ULL;
        h ^= (uint64_t)w << 48 ^ (uint64_t)hgt << 32 ^ (uint64_t)hx << 16 ^ (uint64_t)hy;
        if (!force && h == s.cursor_hash) return 0;
        s.cursor_hash = h;
        return rmcp_put_cursor(out, cap, w, hgt, hx, hy, px);
    }
}
