/*
 * Draws the app icon of remmacc Server into an .iconset folder; mkicon.sh turns it into
 * AppIcon.icns with iconutil. Run once, by hand, and commit AppIcon.icns: build.sh only copies it
 * (user, 2026-11-29: the icon is made once, and on the Mac).
 *
 * The same design as the Windows client's icon (tools/mkicon.c): a dark rounded tile, a monitor in
 * the accent colour, a white ⌘ on its screen. Drawn with AppKit on the macOS icon grid (an 824-unit
 * tile on a 1024 canvas, with a soft shadow).
 *
 *   mkicon <dir.iconset>
 */
#import <Cocoa/Cocoa.h>

static NSColor *rgb(unsigned v, double a)
{
    return [NSColor colorWithSRGBRed:((v >> 16) & 255) / 255.0 green:((v >> 8) & 255) / 255.0 blue:(v & 255) / 255.0 alpha:a];
}

static void draw(int px)
{
    double k = px / 1024.0;
    NSRect tile = NSMakeRect(100 * k, 100 * k, 824 * k, 824 * k);
    NSBezierPath *t = [NSBezierPath bezierPathWithRoundedRect:tile xRadius:185 * k yRadius:185 * k];
    NSShadow *sh = [[NSShadow alloc] init];
    NSGradient *g = [[NSGradient alloc] initWithStartingColor:rgb(0x2E2E35, 1) endingColor:rgb(0x1E1E23, 1)];
    NSRect screen = NSMakeRect(232 * k, 404 * k, 560 * k, 356 * k);
    NSBezierPath *s = [NSBezierPath bezierPathWithRoundedRect:screen xRadius:48 * k yRadius:48 * k];

    [NSGraphicsContext saveGraphicsState];                      /* the tile, with its shadow */
    sh.shadowOffset = NSMakeSize(0, -10 * k);
    sh.shadowBlurRadius = 24 * k;
    sh.shadowColor = rgb(0, 0.35);
    [sh set];
    [rgb(0x26262B, 1) set];
    [t fill];
    [NSGraphicsContext restoreGraphicsState];
    [g drawInBezierPath:t angle:-90];
    [rgb(0xFFFFFF, 0.14) set];
    t.lineWidth = MAX(1, 4 * k);
    [t stroke];

    [rgb(0x60CDFF, 1) set];                                     /* the monitor */
    s.lineWidth = 44 * k;
    [s stroke];
    NSRectFill(NSMakeRect(482 * k, 300 * k, 60 * k, 82 * k));   /* neck */
    [[NSBezierPath bezierPathWithRoundedRect:NSMakeRect(362 * k, 258 * k, 300 * k, 48 * k) xRadius:24 * k yRadius:24 * k] fill];

    if (px >= 32) {                                             /* ⌘, skipped where it would be a smudge */
        NSDictionary *a = @{
            NSFontAttributeName: [NSFont systemFontOfSize:220 * k weight:NSFontWeightBold],
            NSForegroundColorAttributeName: rgb(0xFFFFFF, 1),
        };
        NSString *cmd = @"⌘";
        NSSize ts = [cmd sizeWithAttributes:a];
        [cmd drawAtPoint:NSMakePoint(NSMidX(screen) - ts.width / 2, NSMidY(screen) - ts.height / 2) withAttributes:a];
    }
}

static bool write_png(NSString *dir, NSString *name, int px)
{
    NSBitmapImageRep *rep = [[NSBitmapImageRep alloc] initWithBitmapDataPlanes:NULL pixelsWide:px pixelsHigh:px
        bitsPerSample:8 samplesPerPixel:4 hasAlpha:YES isPlanar:NO colorSpaceName:NSCalibratedRGBColorSpace
        bytesPerRow:0 bitsPerPixel:0];
    NSGraphicsContext *ctx = [NSGraphicsContext graphicsContextWithBitmapImageRep:rep];
    NSData *png;
    [NSGraphicsContext saveGraphicsState];
    [NSGraphicsContext setCurrentContext:ctx];
    [[NSColor clearColor] set];
    NSRectFill(NSMakeRect(0, 0, px, px));
    draw(px);
    [ctx flushGraphics];
    [NSGraphicsContext restoreGraphicsState];
    png = [rep representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
    return [png writeToFile:[dir stringByAppendingPathComponent:name] atomically:YES];
}

int main(int argc, const char **argv)
{
    @autoreleasepool {
        static const int sizes[] = { 16, 32, 128, 256, 512 };
        NSString *dir;
        if (argc < 2) { fprintf(stderr, "usage: mkicon dir.iconset\n"); return 2; }
        dir = [NSString stringWithUTF8String:argv[1]];
        [[NSFileManager defaultManager] createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:nil];
        for (size_t i = 0; i < sizeof sizes / sizeof sizes[0]; i++) {
            int s = sizes[i];
            if (!write_png(dir, [NSString stringWithFormat:@"icon_%dx%d.png", s, s], s) ||
                !write_png(dir, [NSString stringWithFormat:@"icon_%dx%d@2x.png", s, s], 2 * s)) {
                fprintf(stderr, "mkicon: cannot write %d px\n", s);
                return 1;
            }
        }
        return 0;
    }
}
