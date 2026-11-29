/* What the server tells a client after the handshake: name, model, displays, GUI session state. */
#import <Foundation/Foundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <SystemConfiguration/SystemConfiguration.h>
#include <sys/sysctl.h>
#include "remmaccd.h"

static void copy_utf8(char *dst, size_t cap, NSString *s)
{
    /* Truncate on a character boundary: never cut a UTF-8 sequence in half. */
    NSString *t = s ?: @"";
    while (t.length && strlen(t.UTF8String) > cap - 1) t = [t substringToIndex:t.length - 1];
    snprintf(dst, cap, "%s", t.UTF8String);
}

void sysinfo_fill(rmcp_info *info)
{
    @autoreleasepool {
        CGDirectDisplayID ids[RMCP_MAX_DISPLAYS];
        uint32_t n = 0;
        char model[RMCP_MAX_NAME + 1] = "";
        size_t mlen = sizeof model - 1;
        CFStringRef name = SCDynamicStoreCopyComputerName(NULL, NULL);
        CFDictionaryRef session = CGSessionCopyCurrentDictionary();

        memset(info, 0, sizeof *info);
        info->version = RMCP_LEVEL_TRASH;     /* what this server understands (rmcp.h) */
        copy_utf8(info->name, sizeof info->name, (__bridge NSString *)name);
        if (name) CFRelease(name);
        if (sysctlbyname("hw.model", model, &mlen, NULL, 0) == 0) model[mlen < sizeof model ? mlen : sizeof model - 1] = 0;
        snprintf(info->model, sizeof info->model, "%s", model);

        if (CGGetActiveDisplayList(RMCP_MAX_DISPLAYS, ids, &n) != kCGErrorSuccess) n = 0;
        for (uint32_t i = 0; i < n; i++) {
            CGDisplayModeRef mode = CGDisplayCopyDisplayMode(ids[i]);
            rmcp_display *d = &info->displays[info->ndisplays++];
            d->id = ids[i];
            d->w = (uint16_t)(mode ? CGDisplayModeGetPixelWidth(mode) : CGDisplayPixelsWide(ids[i]));
            d->h = (uint16_t)(mode ? CGDisplayModeGetPixelHeight(mode) : CGDisplayPixelsHigh(ids[i]));
            d->main = CGDisplayIsMain(ids[i]) != 0;
            if (mode) CGDisplayModeRelease(mode);
        }

        /* "CGSSessionScreenIsLocked" is not in the headers but is what the system sets when locked. */
        if (!session) info->session = RMCP_SESSION_NO_USER;
        else {
            CFBooleanRef locked = CFDictionaryGetValue(session, CFSTR("CGSSessionScreenIsLocked"));
            CFBooleanRef console = CFDictionaryGetValue(session, kCGSessionOnConsoleKey);
            info->session = console == kCFBooleanFalse ? RMCP_SESSION_NO_USER
                          : locked == kCFBooleanTrue ? RMCP_SESSION_LOCKED : RMCP_SESSION_ACTIVE;
            CFRelease(session);
        }
    }
}
