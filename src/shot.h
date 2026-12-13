/*
 * Screenshots (step 4a, docs/STEP4.md): the picture as it is shown (render_snapshot), without the
 * bar or the panels, at the picture's own size.
 *   - Copied to the Windows clipboard at once (CF_DIB). The main window owns that clipboard, so
 *     clipsync takes it for the Mac's own data and does not send it back to the Mac.
 *   - Saved as a PNG in Pictures\remmacc, named remmacc-<Mac>-YYYY-MM-DD-HHMMSS.png, on a thread
 *     of its own (a 5K picture takes a few tenths of a second to encode). Nothing is overwritten.
 * UI thread, except the saving thread inside shot.c.
 */
#ifndef REMMACC_SHOT_H
#define REMMACC_SHOT_H
#include "common.h"

#define WM_APP_SHOT (WM_APP + 7)    /* posted to the owner window when a save ends: shot_finished(lParam) */

/* Takes px (BGRA, freed here in every case). False with *msg = the reason when nothing started. */
bool shot_take(HWND owner, u32 *px, int w, int h, const wchar_t *mac, wchar_t *msg, size_t n);
/* On WM_APP_SHOT: the text for the bar. */
void shot_finished(LPARAM lp, wchar_t *msg, size_t n);
/* The folder screenshots go to (Pictures\remmacc), or an empty string. */
const wchar_t *shot_folder(void);
/* "remmacc-<Mac>-YYYY-MM-DD-HHMMSS" (no extension), also for recordings. */
void shot_base_name(const wchar_t *mac, wchar_t *out, size_t n);
void shot_shutdown(void);            /* waits for saves still running (at quit) */

#endif
