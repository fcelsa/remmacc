/* remmaccd audio (step 3): the Mac's system audio -> AAC -> the client, see audio.m. */
#ifndef REMMACCD_AUDIO_H
#define REMMACCD_AUDIO_H
#include <stdbool.h>
#include <stdint.h>
#include "video.h"

typedef struct audio audio;
/* mode: RMCP_AUDIO_CLIENT (the Mac is silent meanwhile) or RMCP_AUDIO_BOTH. NULL on failure, with
   *state RMCP_AUDIO_UNSUPPORTED or RMCP_AUDIO_FAILED. */
audio *audio_start(uint8_t mode, video_send_fn send, void *ctx, const char *peer, uint8_t *state);
void audio_stop(audio *a);       /* the Mac's own output is back as it was */

#endif
