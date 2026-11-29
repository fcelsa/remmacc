/*
 * The Mac's sound on the PC (step 3): AAC-LC 48 kHz stereo from the server, decoded with the
 * Windows AAC decoder (Media Foundation) and played on the default output device (WASAPI, shared
 * mode). A small jitter buffer (~60 ms) absorbs the network; it refills after a gap and drops the
 * excess after a burst, so the delay stays short.
 */
#ifndef REMMACC_AUDIO_H
#define REMMACC_AUDIO_H
#include "common.h"

/* Decoder alone (also used by tests/audio_test.c): one access unit -> interleaved float stereo. */
typedef struct adec adec;
adec *adec_create(char *err, size_t errlen);
/* Returns the frames written to out (at most max_frames), 0 while the decoder primes, -1 on error. */
int adec_decode(adec *d, const uint8_t *au, size_t len, bool discontinuity, float *out, int max_frames);
void adec_destroy(adec *d);

/* Playback: aout_push from the session thread; its own thread feeds the device. */
typedef struct aout aout;
aout *aout_create(void);
void aout_push(aout *a, uint32_t seq, const uint8_t *au, size_t len);
void aout_destroy(aout *a);

#endif
