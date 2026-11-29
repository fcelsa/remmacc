/*
 * The file-transfer window (step 3): this PC on the left, the Mac on the right, as in a
 * two-panel file manager. Copy either way (F5 or the buttons, or drag files from Explorer onto the
 * Mac panel), new folder (F7), preview (F3: details, and the text of a text file). Nothing is
 * deleted or renamed (user, 2026-11-28).
 *
 * The Mac side is the remmacc server's files.c on a connection of its own, run by a worker
 * thread (fxeng.c); the PC side shows the local drives (no network drives). UI thread only.
 */
#ifndef REMMACC_FILEXFER_H
#define REMMACC_FILEXFER_H
#include "common.h"

void fx_open(HWND owner, const char *host);   /* opens it, or brings it to the front */
void fx_close(void);                          /* stops a copy in progress and closes it */
bool fx_dialog_message(MSG *m);               /* from the message loop: keyboard navigation */

#endif
