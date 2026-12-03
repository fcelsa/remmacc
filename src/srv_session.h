/*
 * The remmacc server's session on the client. Its own thread connects with the stored pairing,
 * asks for video (StartVideo), reassembles each frame from its chunks, decodes it on the GPU
 * (vdec), acknowledges it (flow control and bitrate are the server's) and tells the UI (1b).
 * Keyboard, pointer and wheel go to the server once it reports the Accessibility permission, and
 * the server's cursor comes back (1c); otherwise input stays on Screen Sharing.
 */
#ifndef REMMACC_SRV_SESSION_H
#define REMMACC_SRV_SESSION_H
#include "common.h"
#include "rmcp.h"
#include <d3d11.h>

typedef struct srv_session srv_session;
enum {                                    /* WPARAM of msg; LPARAM = id */
    SRVS_EV_READY = 1, SRVS_EV_FRAME = 2, SRVS_EV_CLOSED = 3,
    SRVS_EV_CURSOR = 4,                   /* srvs_take_cursor */
    SRVS_EV_INPUT = 5,                    /* srvs_input_state changed */
    SRVS_EV_INFO = 6,                     /* srvs_info changed: session state (lock screen) or displays */
    SRVS_EV_CLIP = 7,                     /* the Mac's pasteboard changed: srvs_clip_offer */
    SRVS_EV_AUDIO = 8,                    /* srvs_audio_state changed */
};

/* Image quality (the ⋯ menu): the bitrate ceiling asked of the server for the picture's size. The
   frame rate is the server's own (it paces by its budget and the link's delay). */
enum { SRVS_QUALITY_FAST, SRVS_QUALITY_BALANCED, SRVS_QUALITY_BEST, SRVS_QUALITIES };
int srvs_ceiling_kbps(int w, int h, int quality);

/*
 * Video transport (the ⋯ menu, docs/UDP_TRANSPORT.md). Automatic: with a server that knows UDP
 * (level RMCP_LEVEL_UDP) the video goes over UDP once a hello passes both ways, and back to TCP
 * if UDP stops; the session and everything else stay on TCP. TCP only: never UDP.
 */
enum { SRVS_TRANSPORT_AUTO, SRVS_TRANSPORT_TCP, SRVS_TRANSPORTS };

/* video: ask for video at once; false at the lock screen (srvs_resume later). HEVC when Windows can
   decode it, falling back to H.264 by itself (the frames say which codec they are). */
srv_session *srvs_start(const char *host, ID3D11Device *dev, uint32_t display, int w, int h, int quality,
                        int transport, bool video, HWND hwnd, UINT msg, uint32_t id);
/* TCP only takes effect at once (back to TCP from the next keyframe); Automatic at once if this
   session has not tried UDP yet, else at the next connection. */
void srvs_set_transport(srv_session *s, int transport);
void srvs_stop(srv_session *s);                                  /* joins the thread */
void srvs_resize(srv_session *s, uint32_t display, int w, int h); /* a new StartVideo */
void srvs_ping(srv_session *s);
double srvs_rtt_ms(srv_session *s);                             /* last ping round trip (0 = none yet) */
void srvs_keyframe(srv_session *s);                             /* "Aggiorna schermo" */
void srvs_set_quality(srv_session *s, int quality);             /* a new StartVideo at the new ceiling */
/* The latest picture (see vdec_acquire); call srvs_frame_done once it is drawn. */
bool srvs_acquire(srv_session *s, ID3D11Texture2D **tex, int *w, int *h, int *tex_w, int *tex_h, bool *full_range);
void srvs_frame_done(srv_session *s);
const char *srvs_error(srv_session *s);                          /* after SRVS_EV_CLOSED */

/*
 * Input through the server (step 1c), only once the server said RMCP_INPUT_OK.
 *   srvs_input_state: -1 not known yet, else enum rmcp_input.
 *   srvs_pointer: x, y as fractions of 65536 of the display, buttons RMCP_BTN_*. Moves without a
 *   button change go out at most every 16 ms: true means one is held back, call
 *   srvs_pointer_flush a little later.
 *   srvs_wheel: Windows wheel units (120 per notch), points_per_notch as for Screen Sharing.
 */
int  srvs_input_state(srv_session *s);
bool srvs_pointer(srv_session *s, uint32_t display, uint16_t x, uint16_t y, uint8_t buttons);
void srvs_pointer_flush(srv_session *s);
void srvs_wheel(srv_session *s, int dx, int dy, int points_per_notch);
void srvs_key(srv_session *s, uint16_t code, bool down);
/* The latest cursor from the server (rfb_cursor, BGRA with straight alpha), or NULL; the caller frees it. */
struct rfb_cursor *srvs_take_cursor(srv_session *s);
const char *srvs_codec(srv_session *s);          /* codec of the frames being decoded */
bool srvs_decoder_hw(srv_session *s);            /* decoded on the GPU (DXVA) */

/*
 * 1d. The server tells its session state and displays (srvs_info, SRVS_EV_INFO). At the lock
 * screen the UI suspends the video (StopVideo; the session and its pings stay) and shows Screen
 * Sharing, and resumes after the unlock. srvs_retryable says whether a closed session may come
 * back with a new attempt (network, busy, capture) or needs the user (permission, version).
 */
void srvs_suspend(srv_session *s);
void srvs_resume(srv_session *s);
bool srvs_suspended(srv_session *s);
bool srvs_info(srv_session *s, rmcp_info *out);
bool srvs_retryable(srv_session *s);

/*
 * Step 3, with a server whose level (ServerInfo.version) is at least RMCP_LEVEL_STEP3.
 * The wishes below can be set at any time: they are sent at once, or when the session connects.
 *   srvs_set_clip: the clipboard goes through the server (CLIP_ENABLE).
 *   srvs_clip_send: a Windows clipboard (payload of rmcp_clip_build, copied) to the Mac, sent on a
 *     thread of its own in paced chunks; a newer one replaces one still waiting.
 *   SRVS_EV_CLIP: the Mac's pasteboard changed; srvs_clip_offer tells its seq and kinds (1 << RMCP_CLIP_*),
 *     and its payload arrives right after: srvs_clip_wait (UI thread, while an application pastes)
 *     waits for it and hands it over (the caller frees it). False if superseded, lost or timed out.
 *   srvs_set_audio: enum rmcp_audio; the session plays what comes (audio.c). SRVS_EV_AUDIO when the
 *     server tells its state (srvs_audio_state, enum rmcp_audio_state, -1 unknown).
 */
int  srvs_level(srv_session *s);
void srvs_set_clip(srv_session *s, bool on);
bool srvs_clip_send(srv_session *s, const uint8_t *payload, size_t n, uint8_t kinds);
bool srvs_clip_offer(srv_session *s, uint32_t *seq, uint8_t *kinds);
bool srvs_clip_wait(srv_session *s, uint32_t seq, DWORD timeout_ms, uint8_t **data, size_t *len);
void srvs_set_audio(srv_session *s, int mode);
int  srvs_audio_state(srv_session *s);

#endif
