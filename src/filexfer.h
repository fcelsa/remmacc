/*
 * The file-transfer panel (step 3; drawn over the view since 2026-11-29): this PC on the left, the
 * Mac on the right, as in a two-panel file manager with a terminal look. It is drawn with the
 * canvas like the bars, so it works in full screen too, without leaving the remote screen.
 *
 *   - Copy either way (F5), new folder (F7), preview (F3: details, the text of a text file, the
 *     picture of an image of this PC). Nothing is renamed (user, 2026-11-28). Files dragged from
 *     Explorer onto the Mac panel are copied there.
 *   - F8 (step 4b, user 2026-11-29): to the Recycle Bin of this PC or the Mac's Trash, on both
 *     sides wherever the panel may go, always after a question on screen whose default is
 *     "Annulla". Never deleted for good: Windows asks itself about an item its Recycle Bin cannot
 *     take, and a Mac volume without a Trash is left alone.
 *   - This PC: only the user's standard folders (Desktop, Documents, Downloads, Pictures, Music,
 *     Videos), never above them, and no links or junctions (user, 2026-11-29); plus "Catture"
 *     (step 4b): Pictures\remmacc and Videos\remmacc together, newest first, Enter opens a
 *     capture in its Windows app.
 *   - The Mac: the server's roots (home and the volumes), through its files.c on a connection of
 *     its own, run by a worker thread (fxeng.c).
 *   - Closing the panel (Esc) only hides it: a copy goes on, and comes back to ask about a file
 *     that already exists. fx_close stops everything (disconnect, quit).
 *
 * UI thread only. The worker posts FX_MSG_* to the notify window, which hands them to fx_wndmsg.
 */
#ifndef REMMACC_FILEXFER_H
#define REMMACC_FILEXFER_H
#include "common.h"
#include <shellapi.h>

#define FX_MSG_FIRST (WM_APP + 40)
#define FX_MSG_LAST  (WM_APP + 42)

/* What the caller does after an input or a message. */
enum { FX_NONE, FX_REDRAW, FX_HIDE, FX_SHOW, FX_NOTE };
enum { FX_CURSOR_ARROW, FX_CURSOR_HAND, FX_CURSOR_IBEAM };

/* Shows the panel (a new Mac: starts over). level: the server's ServerInfo.version (F8 on the Mac
   needs RMCP_LEVEL_TRASH). */
void fx_open(HWND notify, const char *host, int level, int dpi);
void fx_hide(void);                                     /* hidden; the connection and a copy go on */
void fx_close(void);                                    /* stops everything and frees it */
bool fx_visible(void);
bool fx_copying(void);

void fx_set_dpi(int dpi);
void fx_set_size(int w, int h);                         /* pixels, chosen by the caller */
bool fx_dirty(void);
const u32 *fx_render(int *w, int *h);

/* Input in panel coordinates; each returns FX_NONE, FX_REDRAW or FX_HIDE. */
int fx_mouse(UINT msg, int x, int y, WPARAM wp);
int fx_wheel(int x, int y, int delta);
int fx_key(UINT vk, bool ctrl, bool shift, bool alt);
int fx_char(wchar_t ch);
int fx_blink(void);                                     /* caret tick (name field) */
int fx_cursor(int x, int y);
int fx_drop(HDROP d, int x, int y);                     /* files from Explorer; frees d */

/* FX_MSG_* from the worker: FX_REDRAW, FX_SHOW (a question while hidden) or FX_NOTE (a copy
   ended while hidden: fx_note() has the text). *res is the message's result. */
int fx_wndmsg(UINT msg, WPARAM wp, LPARAM lp, LRESULT *res);
const wchar_t *fx_note(void);

#endif
