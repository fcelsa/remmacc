/*
 * Windows clipboard <-> Mac pasteboard: formatted text and small images. UI thread only.
 *
 * Two ways, the same rules (user, 2026-11-28: text, formatted when possible; images only up to
 * 1 MB in both directions, bigger ones go by file transfer):
 *   - through the remmacc server when its session carries the clipboard (step 3): plain text,
 *     RTF, HTML and PNG, at the link's speed;
 *   - otherwise through Screen Sharing (the lock screen, no server): plain text, RTF and PNG, at
 *     the ~90 KB/s the Mac allows there.
 * - Mac -> Windows is lazy: when the Mac's pasteboard changes we take the Windows clipboard with
 *   delayed formats, and render them when an application pastes (through the server the data is
 *   already on its way, so the paste waits at most for the rest of it).
 * - Windows -> Mac: when the remmacc window is in front (clipboard change or activation), never
 *   while you work elsewhere; images too when their PNG is at most 1 MB. The conversion (PNG
 *   encoding) and Screen Sharing's slow send run on a worker thread. Never content marked private
 *   by its owner (password managers set ExcludeClipboardContentFromMonitorProcessing).
 * - The Mac's data is kept out of the Windows clipboard history and cloud sync.
 */
#ifndef REMMACC_CLIPSYNC_H
#define REMMACC_CLIPSYNC_H
#include "common.h"
#include "rfb.h"
#include "srv_session.h"

#define CLIPSYNC_TEXT_MAX  (1u << 20)      /* 1 MB of UTF-8 text, both ways */
#define CLIPSYNC_RICH_MAX  (2u << 20)      /* RTF / HTML */
#define CLIPSYNC_IMAGE_MAX (1u << 20)      /* PNG, both ways */
#define WM_APP_CLIPSENT    (WM_APP + 3)    /* worker done: clipsync_sent(wParam, lParam) */
#define WM_APP_CLIPBIG     (WM_APP + 4)    /* an image was over 1 MB: wParam 1 = from Windows, 0 = from the Mac */

void clipsync_init(HWND owner);
void clipsync_shutdown(void);
void clipsync_set_client(rfb_client *c);   /* NULL when disconnected (after rfb_stop: joins the worker) */
/* The server's session, when it carries the clipboard (level >= RMCP_LEVEL_STEP3); NULL before
   srvs_stop. While set, Screen Sharing's clipboard messages are ignored. */
void clipsync_set_server(srv_session *s);
void clipsync_enable(bool on);
bool clipsync_push(bool force);            /* Windows clipboard to the Mac if it changed; false = retry */
bool clipsync_sent(WPARAM wp, LPARAM lp);  /* on WM_APP_CLIPSENT; false: not sent, try again in a second */
void clipsync_mac_changed(void);           /* RFB_EV_CLIP_CHANGED (Screen Sharing) */
void clipsync_srv_changed(void);           /* SRVS_EV_CLIP (server) */
void clipsync_render(UINT format);         /* WM_RENDERFORMAT */
void clipsync_render_all(void);            /* WM_RENDERALLFORMATS */
void clipsync_destroyed(void);             /* WM_DESTROYCLIPBOARD */

#endif
