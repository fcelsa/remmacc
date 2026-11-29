/* remmaccd clipboard (step 3): the Mac's pasteboard <-> the client, see clip.m. */
#ifndef REMMACCD_CLIP_H
#define REMMACCD_CLIP_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "video.h"

typedef struct clip clip;
/* Starts watching the pasteboard; changes go to the client through send (thread-safe). */
clip *clip_start(video_send_fn send, void *ctx, const char *peer);
/* CLIP_OFFER / CLIP_DATA from the client (session thread). False: invalid, close the session. */
bool clip_receive(clip *c, const uint8_t *m, size_t n);
void clip_stop(clip *c);

#endif
