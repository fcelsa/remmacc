/* remmaccd video: ScreenCaptureKit -> VideoToolbox -> rmcp VIDEO_DATA, plus the cursor (see video.m). */
#ifndef REMMACCD_VIDEO_H
#define REMMACCD_VIDEO_H
#include <stdbool.h>
#include <stdint.h>
#include "rmcp.h"

typedef struct video video;
/* Sends one rmcp message to the client; thread-safe (called from the encoder's thread). */
typedef bool (*video_send_fn)(void *ctx, const uint8_t *msg, size_t n);

/* Starts capturing and encoding; frames go out through send. NULL + err on failure. */
video *video_start(const rmcp_start *req, video_send_fn send, void *ctx, uint8_t *bye_reason, char *err, size_t errlen);
void video_ack(video *v, uint32_t frame, uint32_t decode_us);
void video_keyframe(video *v);
/* The client sent input: refinements wait (INPUT_QUIET_MS). expect: a key press, a click or the
   wheel, after which the log measures how long the Mac takes to show a change. */
void video_input(video *v, bool expect);
void video_stop(video *v);
/* UDP (udp.c): on, the next frame goes over UDP (UDP_STATE on, over TCP, first); off, back to TCP
   from the next keyframe. */
void video_transport(video *v, bool udp);
/* A U_FEEDBACK plaintext from the client (udp.c's receive thread): acknowledgements, losses. */
void video_udp_feedback(video *v, const uint8_t *m, size_t n);
/* A new client session: the target and base round trip of the previous one do not apply. */
void video_session_begin(void);

#endif
