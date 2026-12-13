/* Private state shared by rfb.c, rfb_apple.c, rfb_auth.c and rfb_decode.c. */
#ifndef REMMACC_RFB_INTERNAL_H
#define REMMACC_RFB_INTERNAL_H
#include "rfb.h"
#include "net.h"
#include "inflate.h"

#define DIRTY_MAX 64

typedef struct dirty_set {
    rect_t r[DIRTY_MAX];
    int n;
} dirty_set;

typedef struct rfb_display {
    u32 id;
    u32 flags;                 /* bit 0 main, bit 1 mirror */
    double density, scale;
    int px_left, px_top, px_right, px_bottom;   /* global pixel rect */
} rfb_display;

#define RFB_DISPLAY_MAIN   1u
#define RFB_DISPLAY_MIRROR 2u
#define RFB_DISPLAY_ALL    0xFFFFFFFFu

#define RFB_RECONNECT_TRIES 5             /* consecutive real failures (connect, closed socket) */
#define RFB_RECONNECT_BUDGET_MS 180000.0  /* give up this long after the session was lost */
#define RFB_GREETING_WAIT_MS 20000        /* one connection waits this long for "RFB 003.889" */
#define RFB_GREETING_TRIES 2              /* first connection: more connections after a missing greeting */
#define RFB_CONNECT_TRIES 2               /* first connection: retries after a failed TCP connect (sleeping Mac) */

#define FLOW_GRID_W 16
#define FLOW_GRID_H 9
#define FLOW_CELL_SAMPLES 8   /* 8 x 8 sampled pixels per cell */

/* Attention (rfb_attn.c): change map, input latency. */
#define ATTN_TILE  32
#define ATTN_HIST  256
enum { ATTN_KEY, ATTN_CLICK, ATTN_WHEEL, ATTN_KINDS };

typedef struct attn_hist { float v[ATTN_HIST]; int n, next; } attn_hist;

typedef struct attn_kind_stats {
    int n, busy, none;                 /* measured inputs; on a busy screen; no answer */
    attn_hist first, settle, ahead;    /* ms, ms, KB */
} attn_kind_stats;

typedef struct attn_meas {             /* the first unanswered input */
    int state;                         /* 0 none, 1 waiting for new pixels, 2 settling */
    int kind;
    double t0, first_ms, last_change;
    u64 bytes0;                        /* conn.consumed at the input */
    double ahead, after;               /* bytes before the answer, bytes of the answer and after */
    int updates_ahead;
    int x, y, w, h;                    /* where the answer appeared */
    bool busy;
} attn_meas;

typedef struct rfb_attn {
    /* protocol thread */
    u32 *samples;
    int gw, gh, fbw, fbh;
    int up_content, up_refine;         /* tiles changed by the update being decoded */
    int ux0, uy0, ux1, uy1;            /* their bounding box (tiles) */
    /* under cs */
    CRITICAL_SECTION cs;
    attn_meas m;
    attn_kind_stats stats[ATTN_KINDS];
    int reported[ATTN_KINDS];
    double last_input[ATTN_KINDS];
    double bg_change_ms;               /* last change nobody asked for */
    double report_ms;
} rfb_attn;

/*
 * Flow control (rfb_flow.c). The pacer thread owns the request/push schedule; the protocol
 * thread feeds measurements under `cs`; UI threads only set the options and input times.
 * `gate` serialises "is the session up?" with every write made outside the protocol thread,
 * so nothing reaches the socket during a handshake or after the session ended.
 */
typedef struct rfb_flow {
    HANDLE thread, wake, timer;
    volatile LONG quit;
    SRWLOCK gate;
    bool active;                       /* encrypted session up (write: exclusive gate) */

    volatile LONG max_fps, focus_enabled;   /* options (UI) */
    volatile LONG64 last_scroll_tick;              /* GetTickCount64 of the last wheel / drag */
    volatile LONG ptr_known;                       /* a pointer event was sent */
    int press_x, press_y;                          /* UI thread: where the buttons went down */
    bool pressed;

    CRITICAL_SECTION cs;               /* protects the block below */
    double bw;                         /* link estimate, bytes per ms (0 = unknown) */
    double avg_bytes, avg_cpu;         /* per update: bytes, decode ms */
    double last_update_ms;
    bool want_req;                     /* an update arrived since the last paced request */
    bool layout_reset;                 /* new display layout: re-arm pushes, full repaint */
    bool layout_rearm;                 /* the same layout again (Monterey): re-arm pushes, changes only */
    double transition_ms;              /* last session change hint (MiscStatus 0x0b/0x0c, layout) */
    LONG scale_req_milli;              /* SetServerScaling awaiting confirmation (0 = none) */
    double scale_req_ms;
    int scale_tries;

    /* pacer thread only */
    double last_req_ms;                /* any update request (written by every sender) */
    double interval_ms;
    double win_t0, bg_t0, recenter_ms, retune_ms;
    int hot, cold;
    bool focus, pushes_armed;
    bool reqmode;                      /* slow link: one request in flight instead of Apple pushes */
    double slow_since, good_since;     /* link slow / good since (0 = not) */
    double req_iv;                     /* request mode: pacing without the link term */
    double probe_ms;                  /* liveness probe sent at (0 = none pending) */
    int probe_stage;                   /* 0 = probe sent, 1 = unanswered: pushes re-armed, last chance */
    volatile LONG paused;              /* rfb_set_paused: another source shows the picture */
    bool paused_on;                    /* the pacer has applied the pause */
    rect_t focus_rect, push_rect;
    u32 push_us;
    u32 *samples;                      /* 16x9 cells x 8x8 pixels sampled at the last evaluation */
    rect_t sample_view;
    bool samples_valid;
} rfb_flow;

struct rfb_client {
    rfb_config cfg;
    HWND notify_hwnd;
    UINT notify_msg;
    u32 session;

    HANDLE thread;
    volatile LONG stop;
    net_conn conn;
    char err[512];

    int minor;                 /* negotiated protocol minor (3, 7, 8, 889) */
    int server_minor;          /* as announced (889 on macOS) */
    bool apple;                /* the handshake reached the encrypted Apple session (false before and between attempts) */
    u8 wrap_key[16];           /* type 30: MD5(DH secret); unwraps the session key */
    bool have_wrap_key;
    u8 srv_msgs[16];           /* client messages the Mac accepts (extended ServerInit bitmap) */

    /* input state (any thread, best effort) */
    volatile LONG last_ptr_x, last_ptr_y;   /* last pointer position as sent (Mac pixels) */
    volatile LONG last_buttons;
    CRITICAL_SECTION ptr_cs;   /* pointer sends; taken after the flow gate (UI thread and pacer) */
    bool ptr_pending;          /* a move held back by coalescing, sent by the pacer when due */
    double ptr_sent_ms;
    volatile LONG64 ptr_sent, ptr_merged;
    CRITICAL_SECTION scroll_cs;
    int scroll_rem_x, scroll_rem_y;         /* fractional scroll, in points*120 */

    /* framebuffer: written by the protocol thread, read by the UI */
    SRWLOCK fb_lock;
    u32 *fb;
    int fb_w, fb_h;
    rect_t crop;               /* visible area inside fb (protected by fb_lock) */

    CRITICAL_SECTION dirty_cs;
    dirty_set pending;         /* protected by dirty_cs, fb coordinates */
    bool pending_full;
    double pending_t0;         /* when the oldest pending change was committed (dirty_cs) */
    volatile LONG frame_posted;
    dirty_set cur;             /* protocol thread only */

    /* Apple display layout (protocol thread) */
    rfb_display displays[RFB_MAX_DISPLAYS];
    u8 layout_sig[14 + RFB_MAX_DISPLAYS * 32];   /* the fields of the layout in use (see parse_layout) */
    size_t layout_sig_len;
    u32 layout_same;           /* identical layouts ignored this connection */
    u32 layout_idle_same;      /* of those, unprompted: >= 1 s after the last layout and any SetServerScaling */
    double layout_ms, scale_sent_ms;   /* scale_sent_ms also from the UI thread: a hint, no lock */
    int ndisplays;
    u32 current_display;       /* as reported by the Mac */
    u32 requested_display;     /* last SetDisplay sent, 0 = none */
    volatile LONG want_display;     /* display the user chose (0 = main); set by the UI */
    rfb_display_info disp_snap[RFB_MAX_DISPLAYS];   /* copy for the UI (fb_lock) */
    int ndisp_snap;
    u32 disp_shown;            /* display being shown (fb_lock) */
    double cursor_hidden_ms;   /* last MiscStatus 0x0b (protocol thread) */

    /* clipboard: the last pasteboard archive received, handed to the UI by rfb_clip_fetch */
    CRITICAL_SECTION clip_cs;
    HANDLE clip_event;
    u8 *clip_data;             /* decompressed archive, or NULL */
    size_t clip_len;
    bool clip_too_big;
    LONG clip_seq;             /* archives received so far */
    volatile LONG clip_req_id; /* ids for our 0x0b / 0x1f messages */
    volatile LONG clip_mac_id; /* the id of the Mac's last 0x1f: our 0x1f echoes it, as noVNC-ARD does */
    volatile LONG bulk_rx;     /* a big message (pasteboard) is being read: the Mac is alive */
    bool clip_abort;           /* an oversized pasteboard was cut off by dropping the connection */
    volatile LONG ptr_scale_milli;  /* pointer divisor * 1000 (server scaling) */
    volatile LONG crop_x, crop_y;   /* crop origin for pointer translation */

    rfb_flow flow;             /* request pacing, Apple pushes, focus mode */
    rfb_attn attn;             /* change map, input latency */
    u64 kind_bytes[3];         /* 1011 bytes by kind: base pass, refinement, tables (protocol thread) */
    u64 sum_kind0[3];
    u64 sum_out0, sum_writes0, sum_ptr0, sum_merged0;

    /* decoder state (protocol thread only) */
    inflater zrle, zlib, rgb555;
    struct mvs_state *mvs;     /* Apple adaptive codec state (per session) */
    u8 *scratch;
    size_t scratch_cap;

    /* stats */
    volatile LONG64 updates, rects;
    volatile LONG last_encoding;
    u32 bad_rects;             /* 1011 rects outside the framebuffer, skipped (Mac-side bug) */
    u32 empty_raw;             /* Monterey's 0x0 Raw rects with a length-prefixed body, skipped */
    u32 dark_rects;            /* big rects that decoded (almost) all black, logged */
    /* Mac-side scaling misbehaves (Monterey: the same layout every ~1.6 s, a black frame after each,
       empty Raw rects): 1.0 is sent instead, the PC scales. Kept across reconnects of this client. */
    volatile LONG no_server_scale;
    /* The last update and rect headers across updates (protocol thread), logged when the stream goes
       out of step: on Monterey the bad header is the first of its update (2026-12-11). */
    struct { u32 upd, nrects, at, len; u8 hdr[12]; } seen[16];
    u32 nseen, nupd;
    double cpu_ms;             /* decode CPU time of the current update (protocol thread) */
    double sum_t0, sum_cpu_ms, sum_net_ms;   /* periodic summary window */
    u64 sum_bytes0, sum_updates0, sum_px;

    /* connection lifecycle / retry */
    bool authenticated;        /* SecurityResult was OK on this attempt */
    bool established;          /* the Mac sent its layout / first pixels */
    bool io_error;             /* the attempt ended because the socket closed */
    bool greeted;              /* the server sent its ProtocolVersion on this attempt */
    bool ever_established;     /* some attempt of this client reached a working session */
    bool server_closed;        /* the Mac ended the session itself (MiscStatus 1): no reconnect */
    volatile LONG stalled;     /* liveness probe unanswered: 1 = stuck, 2 = stuck right after a session change */
    u8 pass_prot[128];         /* password kept encrypted (CryptProtectMemory) for reconnects */
    bool pass_saved;
};

/* rfb_decode.c helpers */
void rfb_cpu_begin(rfb_client *c, double *t0);
void rfb_cpu_end(rfb_client *c, double t0);

/* rfb.c */
bool rfb_fail(rfb_client *c, const char *fmt, ...) __attribute__((format(gnu_printf, 2, 3)));
bool rfb_read(rfb_client *c, void *dst, size_t n);
bool rfb_skip(rfb_client *c, size_t n);
bool rfb_write(rfb_client *c, const void *src, size_t n);
u8  *rfb_scratch(rfb_client *c, size_t n);
void rfb_post(rfb_client *c, rfb_event *ev);
void rfb_post_text(rfb_client *c, int type, const char *text);
void rfb_mark_dirty(rfb_client *c, int x, int y, int w, int h);
bool rfb_resize_fb(rfb_client *c, int w, int h);
void rfb_set_crop(rfb_client *c, rect_t crop);
bool rfb_send_update_request(rfb_client *c, bool incremental);   /* protocol thread: whole view */
bool rfb_send_fbur(rfb_client *c, bool incremental, rect_t r);  /* raw; callers outside the protocol thread hold the gate */
bool rfb_get_view(rfb_client *c, rect_t *view);                 /* visible area in fb coordinates (any thread) */
bool rfb_send_gated(rfb_client *c, const void *m, size_t n);    /* writes only while the session is up */
double rfb_ptr_flush_due(rfb_client *c, double now);              /* pacer, gate held: ms until a held move is due */
double rfb_now_ms(void);

/* rfb_flow.c */
void flow_init(rfb_client *c);
bool flow_start(rfb_client *c);
void flow_stop(rfb_client *c);
void flow_free(rfb_client *c);
void flow_set_active(rfb_client *c, bool active);               /* protocol thread */
void flow_on_update(rfb_client *c, u64 bytes, double net_ms, double cpu_ms);
void flow_on_layout(rfb_client *c);
void flow_on_same_layout(rfb_client *c);
void flow_note_transition(rfb_client *c);                       /* MiscStatus 0x0b / 0x0c */
void flow_note_alive(rfb_client *c);                            /* data other than screen updates arrived */
void flow_note_scale(rfb_client *c, double factor);             /* a SetServerScaling was sent */
void flow_note_pointer(rfb_client *c, int x, int y, u8 buttons);
void flow_note_scroll(rfb_client *c);

/* rfb_attn.c */
void attn_init(rfb_client *c);
void attn_free(rfb_client *c);
void attn_scan(rfb_client *c, int x, int y, int w, int h);       /* protocol thread, after a rect is decoded */
void attn_end_update(rfb_client *c, u64 bytes_before, u64 bytes_after);   /* protocol thread */
void attn_note_input(rfb_client *c, int kind);   /* UI thread */
void attn_poll(rfb_client *c, double now);                        /* pacer */
void attn_session_end(rfb_client *c);                             /* protocol thread, pacer idle */

/* rfb_apple.c: RFB 3.889 dialect */
bool apple_start_encryption(rfb_client *c);          /* prelude + rekey + record layer */
bool apple_send_encodings_and_init(rfb_client *c);   /* SetEncodings, scaling, first requests */
/* Handles an Apple pseudo-encoding rect; returns 0 = not Apple, 1 = handled, -1 = error. */
int  apple_handle_rect(rfb_client *c, int x, int y, int w, int h, i32 enc, bool *layout_changed);
bool apple_handle_message(rfb_client *c, u8 type, bool *handled);
bool apple_arm_pushes(rfb_client *c, u32 interval_us, rect_t r);   /* AutoFBU 0x09 */
bool apple_send_set_display(rfb_client *c, u32 id);
bool apple_send_scaling(rfb_client *c, double factor);
void apple_scaling_broken(rfb_client *c, const char *why);
bool apple_send_encodings(rfb_client *c);

/* rfb_auth.c */
bool rfb_auth_ard(rfb_client *c);    /* type 30: Apple Diffie-Hellman */

/* rfb_decode.c: x,y,w,h already validated against the framebuffer */
bool rfb_dec_raw(rfb_client *c, int x, int y, int w, int h);
bool rfb_dec_zlib(rfb_client *c, int x, int y, int w, int h);
bool rfb_dec_zrle(rfb_client *c, int x, int y, int w, int h);
bool rfb_dec_cursor(rfb_client *c, int x, int y, int w, int h);
bool rfb_dec_apple_adaptive(rfb_client *c, int x, int y, int w, int h);   /* 1011 */
bool rfb_dec_apple_rgb555(rfb_client *c, int x, int y, int w, int h);     /* 1002 */

#endif
