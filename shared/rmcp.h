/*
 * remmacc server protocol ("rmcp"), version 1: the parts both sides share, in portable C99.
 * docs/SERVER_STEP1.md has the design.
 *
 * Wire, on one TCP connection (port RMCP_PORT):
 *   - three Noise_XXpsk3 handshake messages, each framed as  u16be length | message;
 *     prologue RMCP_PROLOGUE; handshake payloads are empty;
 *   - then records:  u16be length | Noise transport ciphertext;  the plaintext of a record is
 *     one message:  u8 type | body.
 *
 * Pairing string, printed by `remmaccd pair`:  "rmc1:" hex(server static public key, 32 bytes)
 * ":" hex(one-time secret, 32 bytes). The secret is the PSK of the first handshake; afterwards
 * both sides derive and keep a long-term PSK, rmcp_long_term_psk().
 */
#ifndef REMMACC_RMCP_H
#define REMMACC_RMCP_H
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include "noise.h"

#define RMCP_PORT 5960
#define RMCP_VERSION 1
#define RMCP_PROLOGUE "remmacc rmcp/1"
#define RMCP_PAIRING_PREFIX "rmc1:"
#define RMCP_PAIRING_LEN (5 + 64 + 1 + 64)
#define RMCP_MAX_DISPLAYS 16
#define RMCP_MAX_NAME 63

enum rmcp_type {
    RMCP_HELLO = 1,          /* C->S: u16 version, u8 name length, name */
    RMCP_SERVER_INFO = 2,    /* S->C: see rmcp_info. Again during the session whenever the session state or
                                the displays change (1d: lock screen, user switch, a display added) */
    RMCP_PING = 3,           /* both: u64 sender time (us) */
    RMCP_PONG = 4,           /* both: the ping's u64, echoed */
    RMCP_BYE = 5,            /* both: u8 reason */
    RMCP_START_VIDEO = 6,    /* C->S: see rmcp_start */
    RMCP_VIDEO_DATA = 7,     /* S->C: rmcp_video header + a chunk of one encoded frame */
    RMCP_FRAME_ACK = 8,      /* C->S: u32 frame, u32 decode time (us) */
    RMCP_KEYFRAME_REQ = 9,   /* C->S: no body */
    /* step 1c: input and cursor. The client sends input only after INPUT_STATE OK, so a server
       without them (which closes on an unknown type) never sees one. */
    RMCP_POINTER = 10,       /* C->S: see rmcp_pointer */
    RMCP_WHEEL = 11,         /* C->S: i16 dx, i16 dy in points; dy > 0 scrolls up, dx > 0 right */
    RMCP_KEY = 12,           /* C->S: u16 macOS virtual key code (physical position), u8 down (0/1) */
    RMCP_CURSOR = 13,        /* S->C: u16 w, h, hot x, hot y, then w*h pixels B,G,R,A (straight alpha);
                                w = h = 0: no cursor image */
    RMCP_INPUT_STATE = 14,   /* S->C: u8 enum rmcp_input, sent with each StartVideo */
    RMCP_STOP_VIDEO = 15,    /* C->S: no body. The capture stops, the session stays (1d: the client shows
                                Screen Sharing at the lock screen and sends StartVideo again after it) */
    /*
     * Step 3, only with a server whose ServerInfo.version >= RMCP_LEVEL_STEP3: the client sends
     * these only to such a server, and the server sends its own only after the client asked
     * (CLIP_ENABLE, AUDIO_SET), so older clients and servers never see them.
     */
    RMCP_CLIP_ENABLE = 16,   /* C->S: u8 on. On: the server reports the Mac's pasteboard changes */
    RMCP_CLIP_OFFER = 17,    /* both: u32 seq, u8 kinds (1 << RMCP_CLIP_*), u32 total: a new clipboard,
                                whose payload (rmcp_clip_build) follows in CLIP_DATA chunks */
    RMCP_CLIP_DATA = 18,     /* both: u32 seq, u32 offset, chunk */
    RMCP_AUDIO_SET = 19,     /* C->S: u8 enum rmcp_audio */
    RMCP_AUDIO_STATE = 20,   /* S->C: u8 enum rmcp_audio_state */
    RMCP_AUDIO_DATA = 21,    /* S->C: u32 seq, one raw AAC-LC access unit (48 kHz stereo, no ADTS header) */
    RMCP_FILES_HELLO = 22,   /* C->S: first message of a file-transfer connection (else like HELLO) */
    /*
     * The video over UDP (docs/UDP_TRANSPORT.md), only with a server whose ServerInfo.version >=
     * RMCP_LEVEL_UDP, and only after the client asked (UDP_WANT 1).
     */
    RMCP_UDP_WANT = 23,      /* C->S: u8 on. 1: video over UDP wanted; 0: give it up (the client sees no
                                UDP packets any more): the server goes back to TCP */
    RMCP_UDP_OFFER = 24,     /* S->C: u16 port: send U_HELLO there (keys and id: rmcp_udp_keys_derive) */
    RMCP_UDP_READY = 25,     /* C->S: no body: a U_HELLO_ACK came back, both directions work */
    RMCP_UDP_STATE = 26,     /* S->C: u8 on, u32 frame: from this frame on the video comes over UDP (on),
                                or over TCP again (off: the frame is a keyframe) */
    /* file-transfer connection, after FILES_HELLO / SERVER_INFO; every request starts with u32 id and
       is answered in order with the same id */
    RMCP_F_ROOTS = 30,       /* C->S: id                      -> F_ROOTS_R: id, u8 n, n x (u8 kind, str name, str path) */
    RMCP_F_ROOTS_R = 31,
    RMCP_F_LIST = 32,        /* C->S: id, path                -> F_LIST_R (several, the last with more = 0) */
    RMCP_F_LIST_R = 33,      /*       id, u8 status, u8 more, u16 n, n x entry */
    RMCP_F_STAT = 34,        /* C->S: id, path                -> F_STAT_R: id, u8 status, entry */
    RMCP_F_STAT_R = 35,
    RMCP_F_MKDIR = 36,       /* C->S: id, path                -> F_STATUS */
    RMCP_F_STATUS = 37,      /*       id, u8 status */
    RMCP_F_OPEN = 38,        /* C->S: id, u8 mode, u64 size, i64 mtime, path -> F_OPEN_R: id, u8 status, u32 handle, u64 size, i64 mtime */
    RMCP_F_OPEN_R = 39,
    RMCP_F_READ = 40,        /* C->S: id, u32 handle, u64 offset, u32 len -> F_DATA: id, u8 status, u64 offset, bytes (none: end) */
    RMCP_F_DATA = 41,
    RMCP_F_WRITE = 42,       /* C->S: id, u32 handle, u64 offset, bytes -> F_STATUS */
    RMCP_F_CLOSE = 43,       /* C->S: id, u32 handle, u8 commit -> F_STATUS (a written file gets its name only on commit) */
    RMCP_F_LIST_ALL = 44,    /* C->S: as F_LIST, with hidden names too (folder copies; the Mac's own clutter stays out) */
    RMCP_F_TRASH = 45,       /* C->S: id, path -> F_STATUS: moved to the Trash, never deleted for good
                                (RMCP_LEVEL_TRASH; the client asks the user first) */
};

/* ServerInfo.version: what the server understands besides the step-1 messages. */
#define RMCP_LEVEL_STEP3 2
#define RMCP_LEVEL_TRASH 3   /* step 4b (2026-11-29): F_TRASH */
#define RMCP_LEVEL_UDP 4     /* 2026-12-03: UDP_* and the UDP media channel */

/*
 * ---- UDP media channel (docs/UDP_TRANSPORT.md) ----
 * Datagram:  u8 type | u64 session id | u64 counter | AES-256-GCM(plaintext) | 16-byte tag.
 * The 17-byte header is the associated data; the counter is the nonce (4 zero bytes, then the
 * counter big-endian, as Noise's AESGCM), strictly increasing per direction, never reused, also
 * for a retransmission. Keys: one per direction, and the session id, from the TCP handshake's hash.
 * At most RMCP_UDP_MAX bytes: fits Tailscale's MTU of 1280 with IPv6 and UDP headers.
 */
#define RMCP_UDP_MAX 1200
#define RMCP_UDP_HDR 17
#define RMCP_UDP_MAX_PT (RMCP_UDP_MAX - RMCP_UDP_HDR - NOISE_TAG)
#define RMCP_REPLAY_WINDOW 2048
enum rmcp_udp_type {
    RMCP_U_HELLO = 1,        /* C->S: u32 seq. Repeated until answered */
    RMCP_U_HELLO_ACK = 2,    /* S->C: the U_HELLO's u32 seq */
    RMCP_U_VIDEO = 3,        /* S->C: rmcp_uvideo header + one fragment of an encoded frame */
    RMCP_U_FEEDBACK = 4,     /* C->S: rmcp_ufeedback */
    RMCP_U_PING = 5,         /* S->C: no body; keeps the path known alive on a still screen */
};
typedef struct rmcp_udp_keys {
    uint8_t c2s[32], s2c[32];
    uint64_t id;
} rmcp_udp_keys;
void rmcp_udp_keys_derive(const uint8_t handshake_hash[32], rmcp_udp_keys *k);
/* Sealed datagram into out (RMCP_UDP_MAX bytes); its length, 0 if pt is too long. */
size_t rmcp_udp_seal(const uint8_t key[32], uint8_t type, uint64_t id, uint64_t counter, const uint8_t *pt, size_t len,
                     uint8_t *out);
/* The header, before any decryption; false if the datagram cannot be one of ours. */
bool rmcp_udp_peek(const uint8_t *d, size_t n, uint8_t *type, uint64_t *id, uint64_t *counter);
/* pt gets n - RMCP_UDP_HDR - NOISE_TAG bytes; false if the tag does not verify. */
bool rmcp_udp_open(const uint8_t key[32], const uint8_t *d, size_t n, uint8_t *pt, size_t *len);
/* Replay window (RFC 6479 style): check before decrypting, accept only after the tag verified. */
typedef struct rmcp_replay {
    bool any;
    uint64_t top;                               /* highest counter accepted */
    uint64_t bits[RMCP_REPLAY_WINDOW / 64];     /* bit i: counter top - i seen */
} rmcp_replay;
bool rmcp_replay_check(const rmcp_replay *w, uint64_t counter);
void rmcp_replay_accept(rmcp_replay *w, uint64_t counter);

/* U_VIDEO: frame u32, prev u32, flags u8, w u16, h u16, total u32, index u16, count u16, fragment. */
#define RMCP_U_VIDEO_HDR 21
#define RMCP_U_FRAG (RMCP_UDP_MAX_PT - RMCP_U_VIDEO_HDR)    /* bytes of a frame per datagram */
#define RMCP_U_NO_PREV 0xFFFFFFFFu                       /* the first frame of a stream (a keyframe) */
typedef struct rmcp_uvideo {
    uint32_t frame;
    uint32_t prev;           /* the frame sent before this one (either transport), or RMCP_U_NO_PREV */
    uint8_t flags;           /* RMCP_VF_* */
    uint16_t w, h;
    uint32_t total;          /* frame size; count = ceil(total / RMCP_U_FRAG) */
    uint16_t index, count;
} rmcp_uvideo;
size_t rmcp_put_uvideo_hdr(uint8_t *out, size_t cap, const rmcp_uvideo *v);   /* the caller appends the fragment */
/* Validates the header against the fragment: index < count, count and the fragment's length as total implies. */
bool rmcp_get_uvideo(const uint8_t *m, size_t n, rmcp_uvideo *v, const uint8_t **frag, size_t *frag_len);
static inline uint16_t rmcp_uvideo_count(uint32_t total) { return (uint16_t)((total + RMCP_U_FRAG - 1) / RMCP_U_FRAG); }

/* U_FEEDBACK: u8 flags, u32 done, u32 decode_us, u8 n, n x (u32 frame, u16 first, u16 count). */
#define RMCP_FB_DONE 1        /* done is meaningful: every frame up to it is handled (shown or skipped) */
#define RMCP_FB_DECODED 2     /* done was decoded now (decode_us applies): its round trip may be measured */
#define RMCP_FB_MAX_RANGES 32
#define RMCP_FB_ALL 0xFFFFu   /* count: the whole frame (none of it arrived: its size is not known) */
typedef struct rmcp_ufeedback {
    uint8_t flags;
    uint32_t done, decode_us;
    int n;
    struct { uint32_t frame; uint16_t first, count; } r[RMCP_FB_MAX_RANGES];   /* missing fragments */
} rmcp_ufeedback;
size_t rmcp_put_ufeedback(uint8_t *out, size_t cap, const rmcp_ufeedback *f);
bool rmcp_get_ufeedback(const uint8_t *m, size_t n, rmcp_ufeedback *f);
/* TCP messages of the channel */
size_t rmcp_put_udp_offer(uint8_t *out, size_t cap, uint16_t port);
bool rmcp_get_udp_offer(const uint8_t *m, size_t n, uint16_t *port);
size_t rmcp_put_udp_state(uint8_t *out, size_t cap, bool on, uint32_t frame);
bool rmcp_get_udp_state(const uint8_t *m, size_t n, bool *on, uint32_t *frame);

/* ---- clipboard (step 3) ---- */
enum rmcp_clip_kind { RMCP_CLIP_TEXT = 1, RMCP_CLIP_RTF = 2, RMCP_CLIP_HTML = 3, RMCP_CLIP_PNG = 4 };
#define RMCP_CLIP_TEXT_MAX  (1u << 20)      /* UTF-8, \n line ends */
#define RMCP_CLIP_RICH_MAX  (2u << 20)      /* RTF, HTML (UTF-8) */
#define RMCP_CLIP_IMAGE_MAX (1u << 20)      /* PNG: bigger images go by file transfer (user, 2026-11-28) */
#define RMCP_CLIP_MAX_ITEMS 4
#define RMCP_CLIP_MAX_TOTAL (RMCP_CLIP_TEXT_MAX + 2 * RMCP_CLIP_RICH_MAX + RMCP_CLIP_IMAGE_MAX + 64)
#define RMCP_CLIP_CHUNK 16000u              /* small records: input and video interleave with them */
typedef struct rmcp_clip_item {
    uint8_t kind;                           /* enum rmcp_clip_kind */
    const uint8_t *data;
    uint32_t len;
} rmcp_clip_item;
/* Payload: n x (u8 kind, u32 len, bytes), each kind at most once and within its limit. */
size_t rmcp_clip_size(const rmcp_clip_item *items, int n);
size_t rmcp_clip_build(uint8_t *out, size_t cap, const rmcp_clip_item *items, int n);
int rmcp_clip_parse(const uint8_t *p, size_t n, rmcp_clip_item out[RMCP_CLIP_MAX_ITEMS]);   /* count, -1 malformed */
size_t rmcp_put_clip_offer(uint8_t *out, size_t cap, uint32_t seq, uint8_t kinds, uint32_t total);
bool rmcp_get_clip_offer(const uint8_t *m, size_t n, uint32_t *seq, uint8_t *kinds, uint32_t *total);
size_t rmcp_put_clip_data_hdr(uint8_t *out, size_t cap, uint32_t seq, uint32_t offset);   /* the caller appends the chunk */
bool rmcp_get_clip_data(const uint8_t *m, size_t n, uint32_t *seq, uint32_t *offset, const uint8_t **chunk, size_t *len);

/* ---- audio (step 3) ---- */
enum rmcp_audio {
    RMCP_AUDIO_OFF = 0,      /* nothing captured, the Mac plays as usual */
    RMCP_AUDIO_CLIENT = 1,   /* sound on the PC only: the Mac is silent while the client listens */
    RMCP_AUDIO_BOTH = 2,     /* on the PC and on the Mac */
};
enum rmcp_audio_state {
    RMCP_AUDIO_RUNNING = 0, RMCP_AUDIO_STOPPED = 1,
    RMCP_AUDIO_UNSUPPORTED = 2,    /* macOS before 14.2: no system audio tap */
    RMCP_AUDIO_FAILED = 3,         /* the tap or the encoder did not start (permission?) */
};
#define RMCP_AUDIO_RATE 48000
#define RMCP_AUDIO_MAX_AU 2048       /* AAC-LC stereo: at most 2 x 768 bytes per access unit */
size_t rmcp_put_audio(uint8_t *out, size_t cap, uint32_t seq, const uint8_t *au, size_t len);
bool rmcp_get_audio(const uint8_t *m, size_t n, uint32_t *seq, const uint8_t **au, size_t *len);

/* ---- file transfer (step 3), on a connection of its own ---- */
#define RMCP_MAX_PATH 4096          /* bytes of UTF-8, absolute, '/' separated */
#define RMCP_MAX_FNAME 1023         /* one name */
#define RMCP_F_CHUNK 60000u         /* READ / WRITE payload */
#define RMCP_F_MAX_ROOTS 16
enum rmcp_fstatus {
    RMCP_F_OK = 0, RMCP_F_NOT_FOUND = 1, RMCP_F_EXISTS = 2,
    RMCP_F_OUTSIDE = 3,      /* outside the user's space (home, mounted volumes) */
    RMCP_F_DENIED = 4,       /* the system refused (permissions, macOS privacy) */
    RMCP_F_IO = 5, RMCP_F_INVALID = 6, RMCP_F_NOT_DIR = 7, RMCP_F_IS_DIR = 8, RMCP_F_NO_SPACE = 9,
    RMCP_F_BUSY = 10,        /* too many open files in this connection */
    RMCP_F_NO_TRASH = 11,    /* F_TRASH: the volume has no Trash (a network share...): nothing was deleted */
};
enum rmcp_fmode { RMCP_F_READ_MODE = 0, RMCP_F_WRITE_NEW = 1, RMCP_F_WRITE_REPLACE = 2 };
enum rmcp_ftype { RMCP_F_FILE = 0, RMCP_F_DIR = 1 };
enum rmcp_froot_kind { RMCP_F_HOME = 0, RMCP_F_VOLUME = 1 };
typedef struct rmcp_fentry {
    uint8_t type;            /* enum rmcp_ftype */
    uint64_t size;
    int64_t mtime;           /* seconds since 1970 (UTC) */
    char name[RMCP_MAX_FNAME + 1];
} rmcp_fentry;
typedef struct rmcp_froot {
    uint8_t kind;            /* enum rmcp_froot_kind */
    char name[256];
    char path[1024];
} rmcp_froot;
/* Path syntax: absolute, '/' separated, no empty, "." or ".." component, no NUL, no trailing '/'
   (except "/" itself), at most RMCP_MAX_PATH bytes. */
bool rmcp_path_ok(const char *path);
/* path (already resolved) is root or inside it. */
bool rmcp_path_under(const char *path, const char *root);
/* A single name: not empty, not "." or "..", no '/', no NUL, at most RMCP_MAX_FNAME bytes. */
bool rmcp_name_ok(const char *name);

size_t rmcp_put_id(uint8_t *out, size_t cap, uint8_t type, uint32_t id);                       /* F_ROOTS */
bool rmcp_get_id(const uint8_t *m, size_t n, uint8_t type, uint32_t *id);
size_t rmcp_put_fpath(uint8_t *out, size_t cap, uint8_t type, uint32_t id, const char *path);  /* LIST, STAT, MKDIR */
bool rmcp_get_fpath(const uint8_t *m, size_t n, uint8_t type, uint32_t *id, char path[RMCP_MAX_PATH + 1]);
size_t rmcp_put_froots(uint8_t *out, size_t cap, uint32_t id, const rmcp_froot *r, int n);
bool rmcp_get_froots(const uint8_t *m, size_t n, uint32_t *id, rmcp_froot *r, int *count);   /* r: RMCP_F_MAX_ROOTS */
/* F_LIST_R: rmcp_list_init, then rmcp_list_add until it returns false (full: send with more = 1), then finish. */
typedef struct rmcp_lw { uint8_t *out; size_t cap, n; uint16_t count; } rmcp_lw;
void rmcp_list_init(rmcp_lw *b, uint8_t *out, size_t cap, uint32_t id, uint8_t status);
bool rmcp_list_add(rmcp_lw *b, const rmcp_fentry *e);
size_t rmcp_list_finish(rmcp_lw *b, bool more);
/* Validates the whole message; then rmcp_list_next walks the entries from *pos. */
bool rmcp_get_list(const uint8_t *m, size_t n, uint32_t *id, uint8_t *status, bool *more, int *count, size_t *pos);
bool rmcp_list_next(const uint8_t *m, size_t n, size_t *pos, rmcp_fentry *e);
size_t rmcp_put_fstat_r(uint8_t *out, size_t cap, uint32_t id, uint8_t status, const rmcp_fentry *e);
bool rmcp_get_fstat_r(const uint8_t *m, size_t n, uint32_t *id, uint8_t *status, rmcp_fentry *e);
size_t rmcp_put_fstatus(uint8_t *out, size_t cap, uint32_t id, uint8_t status);
bool rmcp_get_fstatus(const uint8_t *m, size_t n, uint32_t *id, uint8_t *status);
typedef struct rmcp_fopen { uint8_t mode; uint64_t size; int64_t mtime; } rmcp_fopen;
size_t rmcp_put_fopen(uint8_t *out, size_t cap, uint32_t id, const rmcp_fopen *o, const char *path);
bool rmcp_get_fopen(const uint8_t *m, size_t n, uint32_t *id, rmcp_fopen *o, char path[RMCP_MAX_PATH + 1]);
size_t rmcp_put_fopen_r(uint8_t *out, size_t cap, uint32_t id, uint8_t status, uint32_t handle, uint64_t size, int64_t mtime);
bool rmcp_get_fopen_r(const uint8_t *m, size_t n, uint32_t *id, uint8_t *status, uint32_t *handle, uint64_t *size, int64_t *mtime);
size_t rmcp_put_fread(uint8_t *out, size_t cap, uint32_t id, uint32_t handle, uint64_t offset, uint32_t len);
bool rmcp_get_fread(const uint8_t *m, size_t n, uint32_t *id, uint32_t *handle, uint64_t *offset, uint32_t *len);
/* F_DATA and F_WRITE: header, then the caller appends the bytes (at most RMCP_F_CHUNK). */
size_t rmcp_put_fdata_hdr(uint8_t *out, size_t cap, uint32_t id, uint8_t status, uint64_t offset);
bool rmcp_get_fdata(const uint8_t *m, size_t n, uint32_t *id, uint8_t *status, uint64_t *offset, const uint8_t **data, size_t *len);
size_t rmcp_put_fwrite_hdr(uint8_t *out, size_t cap, uint32_t id, uint32_t handle, uint64_t offset);
bool rmcp_get_fwrite(const uint8_t *m, size_t n, uint32_t *id, uint32_t *handle, uint64_t *offset, const uint8_t **data, size_t *len);
size_t rmcp_put_fclose(uint8_t *out, size_t cap, uint32_t id, uint32_t handle, bool commit);
bool rmcp_get_fclose(const uint8_t *m, size_t n, uint32_t *id, uint32_t *handle, bool *commit);
size_t rmcp_put_files_hello(uint8_t *out, size_t cap, const char *name);
bool rmcp_get_files_hello(const uint8_t *m, size_t n, uint16_t *version, char name[RMCP_MAX_NAME + 1]);

enum rmcp_input { RMCP_INPUT_OK = 0, RMCP_INPUT_NO_PERMISSION = 1 };   /* no Accessibility permission */
#define RMCP_BTN_LEFT   1
#define RMCP_BTN_RIGHT  2
#define RMCP_BTN_MIDDLE 4
#define RMCP_MAX_CURSOR 96    /* 96 x 96 x 4 bytes fits one record */

/* Pointer: x, y are a position in the display as a fraction of 65536 (independent of the
   capture size and of the display's points / pixels). */
typedef struct rmcp_pointer {
    uint32_t display;        /* 0 = the main display */
    uint16_t x, y;
    uint8_t buttons;         /* RMCP_BTN_* held */
} rmcp_pointer;

enum rmcp_codec { RMCP_CODEC_H264 = 1, RMCP_CODEC_HEVC = 2 };
#define RMCP_VF_KEY    1      /* keyframe: Annex B with parameter sets */
#define RMCP_VF_REFINE 2      /* re-encoding of a still frame (sharper, no new content) */
#define RMCP_VF_HEVC   4      /* the frame is HEVC, else H.264: the server falls back to H.264 when it
                                 cannot encode HEVC, and the client follows the frames */
#define RMCP_MAX_FRAME (8u << 20)
#define RMCP_VIDEO_HDR 18     /* type + rmcp_video fields */
#define RMCP_MAX_CHUNK (NOISE_MAX_MSG - NOISE_TAG - RMCP_VIDEO_HDR)

typedef struct rmcp_start {
    uint32_t display;        /* display id, 0 = the main display */
    uint16_t w, h;           /* capture size: the client's picture area, at most the display's pixels */
    uint8_t fps;             /* maximum frames per second */
    uint8_t codec;           /* enum rmcp_codec */
    uint32_t max_kbps;       /* bitrate ceiling */
} rmcp_start;

/* One encoded frame is sent in order as chunks; a chunk's offset continues the previous one. */
typedef struct rmcp_video {
    uint32_t frame;
    uint8_t flags;           /* RMCP_VF_* */
    uint16_t w, h;
    uint32_t total;          /* frame size in bytes, at most RMCP_MAX_FRAME */
    uint32_t offset;         /* of this chunk */
} rmcp_video;

enum rmcp_session { RMCP_SESSION_ACTIVE = 0, RMCP_SESSION_LOCKED = 1, RMCP_SESSION_NO_USER = 2 };
enum rmcp_bye {
    RMCP_BYE_NORMAL = 0, RMCP_BYE_BUSY = 1, RMCP_BYE_PROTOCOL = 2, RMCP_BYE_VERSION = 3,
    RMCP_BYE_PERMISSION = 4,    /* the server lacks the Screen Recording permission */
    RMCP_BYE_CAPTURE = 5,       /* capture or encoder could not start */
};

typedef struct rmcp_display {
    uint32_t id;
    uint16_t w, h;           /* pixels */
    bool main;
} rmcp_display;

typedef struct rmcp_info {
    uint16_t version;
    uint8_t session;         /* enum rmcp_session */
    char name[RMCP_MAX_NAME + 1];    /* UTF-8, NUL-terminated */
    char model[RMCP_MAX_NAME + 1];
    int ndisplays;
    rmcp_display displays[RMCP_MAX_DISPLAYS];
} rmcp_info;

/* Encoders return the message length (0 if it does not fit). Decoders validate every length. */
size_t rmcp_put_hello(uint8_t *out, size_t cap, const char *name);
bool rmcp_get_hello(const uint8_t *m, size_t n, uint16_t *version, char name[RMCP_MAX_NAME + 1]);
size_t rmcp_put_info(uint8_t *out, size_t cap, const rmcp_info *info);
bool rmcp_get_info(const uint8_t *m, size_t n, rmcp_info *info);
size_t rmcp_put_u64(uint8_t *out, size_t cap, uint8_t type, uint64_t v);   /* PING, PONG */
bool rmcp_get_u64(const uint8_t *m, size_t n, uint8_t type, uint64_t *v);
size_t rmcp_put_bye(uint8_t *out, size_t cap, uint8_t reason);
size_t rmcp_put_start(uint8_t *out, size_t cap, const rmcp_start *s);
bool rmcp_get_start(const uint8_t *m, size_t n, rmcp_start *s);
/* Writes the header; the caller appends the chunk (at most RMCP_MAX_CHUNK bytes). */
size_t rmcp_put_video_hdr(uint8_t *out, size_t cap, const rmcp_video *v);
/* Validates the header against the chunk: offset + chunk <= total <= RMCP_MAX_FRAME, sizes non-zero. */
bool rmcp_get_video(const uint8_t *m, size_t n, rmcp_video *v, const uint8_t **chunk, size_t *chunk_len);
size_t rmcp_put_ack(uint8_t *out, size_t cap, uint32_t frame, uint32_t decode_us);
bool rmcp_get_ack(const uint8_t *m, size_t n, uint32_t *frame, uint32_t *decode_us);
size_t rmcp_put_pointer(uint8_t *out, size_t cap, const rmcp_pointer *p);
bool rmcp_get_pointer(const uint8_t *m, size_t n, rmcp_pointer *p);
size_t rmcp_put_wheel(uint8_t *out, size_t cap, int16_t dx, int16_t dy);
bool rmcp_get_wheel(const uint8_t *m, size_t n, int16_t *dx, int16_t *dy);
size_t rmcp_put_key(uint8_t *out, size_t cap, uint16_t code, bool down);
bool rmcp_get_key(const uint8_t *m, size_t n, uint16_t *code, bool *down);
size_t rmcp_put_u8(uint8_t *out, size_t cap, uint8_t type, uint8_t v);    /* INPUT_STATE */
bool rmcp_get_u8(const uint8_t *m, size_t n, uint8_t type, uint8_t *v);
/* Cursor: w, h at most RMCP_MAX_CURSOR, hot spot inside; pixels = w * h * 4 bytes. */
size_t rmcp_put_cursor(uint8_t *out, size_t cap, int w, int h, int hot_x, int hot_y, const uint8_t *bgra);
bool rmcp_get_cursor(const uint8_t *m, size_t n, int *w, int *h, int *hot_x, int *hot_y, const uint8_t **bgra);

/* Pairing string: builds / parses "rmc1:<pub hex>:<secret hex>". */
void rmcp_pairing_format(const uint8_t pub[32], const uint8_t secret[32], char out[RMCP_PAIRING_LEN + 1]);
bool rmcp_pairing_parse(const char *s, uint8_t pub[32], uint8_t secret[32]);

/* Long-term PSK both sides keep after pairing: HKDF of the pairing handshake hash. */
void rmcp_long_term_psk(const uint8_t handshake_hash[32], uint8_t psk[32]);

int rmcp_selftest(void (*report)(const char *msg));

#endif
