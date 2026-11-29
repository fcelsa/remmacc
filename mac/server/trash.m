/*
 * remmaccd: moving an item to the Trash for files.c (step 4b, F_TRASH). NSFileManager puts it in
 * the Trash of its own volume (~/.Trash, or the volume's .Trashes), where the Finder can put it
 * back. Nothing is ever deleted for good: a volume without a Trash (most network shares) fails
 * with ENOTSUP and the client says so.
 */
#import <Foundation/Foundation.h>
#include <errno.h>
#include "files.h"

bool files_trash_item(const char *path, bool dir)
{
    @autoreleasepool {
        NSURL *u = [NSURL fileURLWithFileSystemRepresentation:path isDirectory:dir relativeToURL:nil];
        NSError *e = nil;
        NSError *under;
        if (!u) { errno = EINVAL; return false; }
        if ([[NSFileManager defaultManager] trashItemAtURL:u resultingItemURL:nil error:&e]) return true;
        under = e.userInfo[NSUnderlyingErrorKey];
        if ([under.domain isEqualToString:NSPOSIXErrorDomain] && under.code > 0) {
            errno = (int)under.code;
        } else if ([e.domain isEqualToString:NSCocoaErrorDomain]) {
            switch (e.code) {
            case NSFileNoSuchFileError: case NSFileReadNoSuchFileError: errno = ENOENT; break;
            case NSFileWriteNoPermissionError: case NSFileReadNoPermissionError: errno = EACCES; break;
            case NSFeatureUnsupportedError: errno = ENOTSUP; break;
            case NSFileWriteVolumeReadOnlyError: errno = EROFS; break;
            default: errno = EIO; break;
            }
        } else {
            errno = EIO;
        }
        if (errno == EOPNOTSUPP) errno = ENOTSUP;
        return false;
    }
}
