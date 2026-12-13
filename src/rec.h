/*
 * Screen recording (step 4c, docs/STEP4.md): the Mac's picture as shown, with the pointer, into
 * an MP4 file in Videos\remmacc (remmacc-<Mac>-YYYY-MM-DD-HHMMSS.mp4).
 *   - Video: H.264 (High profile) at a constant 30 frames per second, at the picture's size when
 *     the recording starts (even, 3840x2160 at most); later changes of size are letterboxed into it.
 *     Windows' encoder: the GPU's when there is one, else Microsoft's software one.
 *   - Sound: AAC 48 kHz stereo, 192 kbit/s, from the PC: what it plays (WASAPI loopback, so the
 *     Mac's sound too when the remmacc server sends it) and, optionally, the microphone. Screen
 *     Sharing itself carries no sound (user, 2026-12-13: the PC's sound).
 *   - Plain MP4 (not fragmented), for the widest compatibility: the file is complete only once
 *     the recording is stopped (stop, disconnect, quit).
 * The UI thread feeds frames (rec_frame_due / rec_frame_buffer / rec_frame_commit); a writer
 * thread owns the encoder and the file, an audio thread the capture. One recording at a time.
 */
#ifndef REMMACC_REC_H
#define REMMACC_REC_H
#include "common.h"

#define WM_APP_REC (WM_APP + 8)     /* posted to the owner when a recording has ended, or could not start: rec_finished() */

/* Starts recording at w x h (rounded down to even, capped) without waiting for the encoder: frames are due
   once it runs; if it cannot start, WM_APP_REC follows. False with *msg = the reason when it fails at once. */
bool rec_start(HWND owner, int w, int h, bool mic, const wchar_t *mac, wchar_t *msg, size_t n);
bool rec_active(void);              /* started and not yet asked to stop */
double rec_seconds(void);           /* elapsed, 0 when not recording */
void rec_stop(void);                /* asks to stop; WM_APP_REC follows once the file is closed */
/* On WM_APP_REC: the text for the bar. */
void rec_finished(wchar_t *msg, size_t n);
void rec_shutdown(void);            /* at quit: stops and waits for the file to be closed */

/* UI thread, while recording: is a new frame wanted now? Then fill the buffer and commit it. */
bool rec_frame_due(void);
u32 *rec_frame_buffer(int *w, int *h);
void rec_frame_commit(void);

/* Tests only (tests/rec_test.c): record into dir instead of Videos\remmacc; the last file's path. */
void rec_test_folder(const wchar_t *dir);
const wchar_t *rec_path(void);

#endif
