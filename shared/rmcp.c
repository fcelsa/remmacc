/* rmcp message codec, pairing string, long-term PSK: see rmcp.h. */
#include "rmcp.h"
#include "noise.h"
#include <string.h>

/* ---------- byte helpers (big-endian) ---------- */

typedef struct wr { uint8_t *p; size_t n, cap; bool ok; } wr;
typedef struct rd { const uint8_t *p; size_t n, pos; bool ok; } rd;

static void w8(wr *w, uint8_t v) { if (w->n + 1 > w->cap) { w->ok = false; return; } w->p[w->n++] = v; }
static void w16(wr *w, uint16_t v) { w8(w, (uint8_t)(v >> 8)); w8(w, (uint8_t)v); }
static void w32(wr *w, uint32_t v) { w16(w, (uint16_t)(v >> 16)); w16(w, (uint16_t)v); }
static void w64(wr *w, uint64_t v) { w32(w, (uint32_t)(v >> 32)); w32(w, (uint32_t)v); }
static void wstr(wr *w, const char *s)
{
    size_t len = s ? strlen(s) : 0;
    if (len > RMCP_MAX_NAME) len = RMCP_MAX_NAME;
    w8(w, (uint8_t)len);
    for (size_t i = 0; i < len; i++) w8(w, (uint8_t)s[i]);
}

static uint8_t r8(rd *r) { if (r->pos + 1 > r->n) { r->ok = false; return 0; } return r->p[r->pos++]; }
static uint16_t r16(rd *r) { uint16_t a = r8(r); return (uint16_t)(a << 8 | r8(r)); }
static uint32_t r32(rd *r) { uint32_t a = r16(r); return a << 16 | r16(r); }
static uint64_t r64(rd *r) { uint64_t a = r32(r); return a << 32 | r32(r); }
/* A string of at most RMCP_MAX_NAME bytes; NUL bytes are refused (they would truncate it silently). */
static void rstr(rd *r, char out[RMCP_MAX_NAME + 1])
{
    uint8_t len = r8(r);
    if (len > RMCP_MAX_NAME) r->ok = false;
    for (uint8_t i = 0; r->ok && i < len; i++) {
        out[i] = (char)r8(r);
        if (!out[i]) r->ok = false;
    }
    out[r->ok ? len : 0] = 0;
}

/* ---------- messages ---------- */

size_t rmcp_put_hello(uint8_t *out, size_t cap, const char *name)
{
    wr w = { out, 0, cap, true };
    w8(&w, RMCP_HELLO);
    w16(&w, RMCP_VERSION);
    wstr(&w, name);
    return w.ok ? w.n : 0;
}

bool rmcp_get_hello(const uint8_t *m, size_t n, uint16_t *version, char name[RMCP_MAX_NAME + 1])
{
    rd r = { m, n, 0, true };
    if (r8(&r) != RMCP_HELLO) return false;
    *version = r16(&r);
    rstr(&r, name);
    return r.ok && r.pos == n;
}

size_t rmcp_put_info(uint8_t *out, size_t cap, const rmcp_info *info)
{
    wr w = { out, 0, cap, true };
    int nd = info->ndisplays < 0 ? 0 : info->ndisplays > RMCP_MAX_DISPLAYS ? RMCP_MAX_DISPLAYS : info->ndisplays;
    w8(&w, RMCP_SERVER_INFO);
    w16(&w, info->version);
    w8(&w, info->session);
    wstr(&w, info->name);
    wstr(&w, info->model);
    w8(&w, (uint8_t)nd);
    for (int i = 0; i < nd; i++) {
        w32(&w, info->displays[i].id);
        w16(&w, info->displays[i].w);
        w16(&w, info->displays[i].h);
        w8(&w, info->displays[i].main ? 1 : 0);
    }
    return w.ok ? w.n : 0;
}

bool rmcp_get_info(const uint8_t *m, size_t n, rmcp_info *info)
{
    rd r = { m, n, 0, true };
    memset(info, 0, sizeof *info);
    if (r8(&r) != RMCP_SERVER_INFO) return false;
    info->version = r16(&r);
    info->session = r8(&r);
    rstr(&r, info->name);
    rstr(&r, info->model);
    info->ndisplays = r8(&r);
    if (info->ndisplays > RMCP_MAX_DISPLAYS || info->session > RMCP_SESSION_NO_USER) return false;
    for (int i = 0; r.ok && i < info->ndisplays; i++) {
        uint8_t f;
        info->displays[i].id = r32(&r);
        info->displays[i].w = r16(&r);
        info->displays[i].h = r16(&r);
        f = r8(&r);
        if (f > 1) r.ok = false;
        info->displays[i].main = f == 1;
    }
    return r.ok && r.pos == n;
}

size_t rmcp_put_u64(uint8_t *out, size_t cap, uint8_t type, uint64_t v)
{
    wr w = { out, 0, cap, true };
    w8(&w, type);
    w64(&w, v);
    return w.ok ? w.n : 0;
}

bool rmcp_get_u64(const uint8_t *m, size_t n, uint8_t type, uint64_t *v)
{
    rd r = { m, n, 0, true };
    if (r8(&r) != type) return false;
    *v = r64(&r);
    return r.ok && r.pos == n;
}

size_t rmcp_put_bye(uint8_t *out, size_t cap, uint8_t reason)
{
    wr w = { out, 0, cap, true };
    w8(&w, RMCP_BYE);
    w8(&w, reason);
    return w.ok ? w.n : 0;
}

size_t rmcp_put_start(uint8_t *out, size_t cap, const rmcp_start *s)
{
    wr w = { out, 0, cap, true };
    w8(&w, RMCP_START_VIDEO);
    w32(&w, s->display);
    w16(&w, s->w);
    w16(&w, s->h);
    w8(&w, s->fps);
    w8(&w, s->codec);
    w32(&w, s->max_kbps);
    return w.ok ? w.n : 0;
}

bool rmcp_get_start(const uint8_t *m, size_t n, rmcp_start *s)
{
    rd r = { m, n, 0, true };
    if (r8(&r) != RMCP_START_VIDEO) return false;
    s->display = r32(&r);
    s->w = r16(&r);
    s->h = r16(&r);
    s->fps = r8(&r);
    s->codec = r8(&r);
    s->max_kbps = r32(&r);
    return r.ok && r.pos == n && s->w >= 64 && s->h >= 64 && s->w <= 8192 && s->h <= 8192 && s->fps >= 1 && s->fps <= 120 &&
           (s->codec == RMCP_CODEC_H264 || s->codec == RMCP_CODEC_HEVC) && s->max_kbps >= 100;
}

size_t rmcp_put_video_hdr(uint8_t *out, size_t cap, const rmcp_video *v)
{
    wr w = { out, 0, cap, true };
    w8(&w, RMCP_VIDEO_DATA);
    w32(&w, v->frame);
    w8(&w, v->flags);
    w16(&w, v->w);
    w16(&w, v->h);
    w32(&w, v->total);
    w32(&w, v->offset);
    return w.ok && w.n == RMCP_VIDEO_HDR ? w.n : 0;
}

bool rmcp_get_video(const uint8_t *m, size_t n, rmcp_video *v, const uint8_t **chunk, size_t *chunk_len)
{
    rd r = { m, n, 0, true };
    if (r8(&r) != RMCP_VIDEO_DATA) return false;
    v->frame = r32(&r);
    v->flags = r8(&r);
    v->w = r16(&r);
    v->h = r16(&r);
    v->total = r32(&r);
    v->offset = r32(&r);
    if (!r.ok || r.pos != RMCP_VIDEO_HDR || n == RMCP_VIDEO_HDR) return false;
    *chunk = m + RMCP_VIDEO_HDR;
    *chunk_len = n - RMCP_VIDEO_HDR;
    return v->total > 0 && v->total <= RMCP_MAX_FRAME && v->offset < v->total && *chunk_len <= v->total - v->offset &&
           v->w >= 16 && v->h >= 16 && v->flags <= (RMCP_VF_KEY | RMCP_VF_REFINE | RMCP_VF_HEVC);
}

size_t rmcp_put_ack(uint8_t *out, size_t cap, uint32_t frame, uint32_t decode_us)
{
    wr w = { out, 0, cap, true };
    w8(&w, RMCP_FRAME_ACK);
    w32(&w, frame);
    w32(&w, decode_us);
    return w.ok ? w.n : 0;
}

bool rmcp_get_ack(const uint8_t *m, size_t n, uint32_t *frame, uint32_t *decode_us)
{
    rd r = { m, n, 0, true };
    if (r8(&r) != RMCP_FRAME_ACK) return false;
    *frame = r32(&r);
    *decode_us = r32(&r);
    return r.ok && r.pos == n;
}

size_t rmcp_put_pointer(uint8_t *out, size_t cap, const rmcp_pointer *p)
{
    wr w = { out, 0, cap, true };
    w8(&w, RMCP_POINTER);
    w32(&w, p->display);
    w16(&w, p->x);
    w16(&w, p->y);
    w8(&w, p->buttons);
    return w.ok ? w.n : 0;
}

bool rmcp_get_pointer(const uint8_t *m, size_t n, rmcp_pointer *p)
{
    rd r = { m, n, 0, true };
    if (r8(&r) != RMCP_POINTER) return false;
    p->display = r32(&r);
    p->x = r16(&r);
    p->y = r16(&r);
    p->buttons = r8(&r);
    return r.ok && r.pos == n && !(p->buttons & ~(RMCP_BTN_LEFT | RMCP_BTN_RIGHT | RMCP_BTN_MIDDLE));
}

size_t rmcp_put_wheel(uint8_t *out, size_t cap, int16_t dx, int16_t dy)
{
    wr w = { out, 0, cap, true };
    w8(&w, RMCP_WHEEL);
    w16(&w, (uint16_t)dx);
    w16(&w, (uint16_t)dy);
    return w.ok ? w.n : 0;
}

bool rmcp_get_wheel(const uint8_t *m, size_t n, int16_t *dx, int16_t *dy)
{
    rd r = { m, n, 0, true };
    if (r8(&r) != RMCP_WHEEL) return false;
    *dx = (int16_t)r16(&r);
    *dy = (int16_t)r16(&r);
    return r.ok && r.pos == n;
}

size_t rmcp_put_key(uint8_t *out, size_t cap, uint16_t code, bool down)
{
    wr w = { out, 0, cap, true };
    w8(&w, RMCP_KEY);
    w16(&w, code);
    w8(&w, down ? 1 : 0);
    return w.ok ? w.n : 0;
}

bool rmcp_get_key(const uint8_t *m, size_t n, uint16_t *code, bool *down)
{
    rd r = { m, n, 0, true };
    uint8_t d;
    if (r8(&r) != RMCP_KEY) return false;
    *code = r16(&r);
    d = r8(&r);
    *down = d != 0;
    return r.ok && r.pos == n && d <= 1 && *code < 0x80;      /* macOS virtual key codes are 7-bit */
}

size_t rmcp_put_u8(uint8_t *out, size_t cap, uint8_t type, uint8_t v)
{
    wr w = { out, 0, cap, true };
    w8(&w, type);
    w8(&w, v);
    return w.ok ? w.n : 0;
}

bool rmcp_get_u8(const uint8_t *m, size_t n, uint8_t type, uint8_t *v)
{
    rd r = { m, n, 0, true };
    if (r8(&r) != type) return false;
    *v = r8(&r);
    return r.ok && r.pos == n;
}

size_t rmcp_put_cursor(uint8_t *out, size_t cap, int w_, int h_, int hot_x, int hot_y, const uint8_t *bgra)
{
    wr w = { out, 0, cap, true };
    size_t bytes;
    if (w_ < 0 || h_ < 0 || w_ > RMCP_MAX_CURSOR || h_ > RMCP_MAX_CURSOR || (w_ == 0) != (h_ == 0)) return 0;
    if (w_ && (hot_x < 0 || hot_y < 0 || hot_x >= w_ || hot_y >= h_)) return 0;
    if (!w_) hot_x = hot_y = 0;
    bytes = (size_t)w_ * (size_t)h_ * 4;
    w8(&w, RMCP_CURSOR);
    w16(&w, (uint16_t)w_);
    w16(&w, (uint16_t)h_);
    w16(&w, (uint16_t)hot_x);
    w16(&w, (uint16_t)hot_y);
    if (!w.ok || w.n + bytes > w.cap) return 0;
    if (bytes) memcpy(w.p + w.n, bgra, bytes);
    return w.n + bytes;
}

bool rmcp_get_cursor(const uint8_t *m, size_t n, int *w, int *h, int *hot_x, int *hot_y, const uint8_t **bgra)
{
    rd r = { m, n, 0, true };
    if (r8(&r) != RMCP_CURSOR) return false;
    *w = r16(&r);
    *h = r16(&r);
    *hot_x = r16(&r);
    *hot_y = r16(&r);
    if (!r.ok || *w > RMCP_MAX_CURSOR || *h > RMCP_MAX_CURSOR || (*w == 0) != (*h == 0)) return false;
    if (*w && (*hot_x >= *w || *hot_y >= *h)) return false;
    if (n - r.pos != (size_t)*w * (size_t)*h * 4) return false;
    *bgra = m + r.pos;
    return true;
}

/* ---------- step 3: clipboard, audio, file transfer ---------- */

/* u16 length | bytes, at most max bytes, no NUL */
static void wstr16(wr *w, const char *s, size_t max)
{
    size_t len = s ? strlen(s) : 0;
    if (len > max) { w->ok = false; return; }
    w16(w, (uint16_t)len);
    if (!w->ok || w->n + len > w->cap) { w->ok = false; return; }
    memcpy(w->p + w->n, s, len);
    w->n += len;
}

static void rstr16(rd *r, char *out, size_t max)
{
    size_t len = r16(r);
    if (!r->ok || len > max || r->pos + len > r->n) { r->ok = false; out[0] = 0; return; }
    if (memchr(r->p + r->pos, 0, len)) { r->ok = false; out[0] = 0; return; }
    memcpy(out, r->p + r->pos, len);
    out[len] = 0;
    r->pos += len;
}

static uint32_t clip_limit(uint8_t kind)
{
    switch (kind) {
    case RMCP_CLIP_TEXT: return RMCP_CLIP_TEXT_MAX;
    case RMCP_CLIP_RTF: case RMCP_CLIP_HTML: return RMCP_CLIP_RICH_MAX;
    case RMCP_CLIP_PNG: return RMCP_CLIP_IMAGE_MAX;
    default: return 0;
    }
}

size_t rmcp_clip_size(const rmcp_clip_item *items, int n)
{
    size_t t = 0;
    for (int i = 0; i < n; i++) t += 5 + items[i].len;
    return t;
}

size_t rmcp_clip_build(uint8_t *out, size_t cap, const rmcp_clip_item *items, int n)
{
    wr w = { out, 0, cap, true };
    unsigned seen = 0;
    if (n < 1 || n > RMCP_CLIP_MAX_ITEMS) return 0;
    for (int i = 0; i < n && w.ok; i++) {
        uint32_t lim = clip_limit(items[i].kind);
        if (!lim || items[i].len > lim || (seen & (1u << items[i].kind))) return 0;
        seen |= 1u << items[i].kind;
        w8(&w, items[i].kind);
        w32(&w, items[i].len);
        if (!w.ok || w.n + items[i].len > w.cap) return 0;
        if (items[i].len) memcpy(w.p + w.n, items[i].data, items[i].len);
        w.n += items[i].len;
    }
    return w.ok ? w.n : 0;
}

int rmcp_clip_parse(const uint8_t *p, size_t n, rmcp_clip_item out[RMCP_CLIP_MAX_ITEMS])
{
    rd r = { p, n, 0, true };
    unsigned seen = 0;
    int k = 0;
    while (r.ok && r.pos < n) {
        uint8_t kind = r8(&r);
        uint32_t len = r32(&r), lim = clip_limit(kind);
        if (!r.ok || !lim || len > lim || (seen & (1u << kind)) || k >= RMCP_CLIP_MAX_ITEMS || len > n - r.pos) return -1;
        seen |= 1u << kind;
        out[k].kind = kind;
        out[k].data = p + r.pos;
        out[k].len = len;
        r.pos += len;
        k++;
    }
    return r.ok && k > 0 ? k : -1;
}

size_t rmcp_put_clip_offer(uint8_t *out, size_t cap, uint32_t seq, uint8_t kinds, uint32_t total)
{
    wr w = { out, 0, cap, true };
    if (!kinds || total == 0 || total > RMCP_CLIP_MAX_TOTAL) return 0;
    w8(&w, RMCP_CLIP_OFFER);
    w32(&w, seq);
    w8(&w, kinds);
    w32(&w, total);
    return w.ok ? w.n : 0;
}

bool rmcp_get_clip_offer(const uint8_t *m, size_t n, uint32_t *seq, uint8_t *kinds, uint32_t *total)
{
    rd r = { m, n, 0, true };
    if (r8(&r) != RMCP_CLIP_OFFER) return false;
    *seq = r32(&r);
    *kinds = r8(&r);
    *total = r32(&r);
    return r.ok && r.pos == n && *kinds && !(*kinds & ~0x1e) && *total > 0 && *total <= RMCP_CLIP_MAX_TOTAL;
}

size_t rmcp_put_clip_data_hdr(uint8_t *out, size_t cap, uint32_t seq, uint32_t offset)
{
    wr w = { out, 0, cap, true };
    w8(&w, RMCP_CLIP_DATA);
    w32(&w, seq);
    w32(&w, offset);
    return w.ok ? w.n : 0;
}

bool rmcp_get_clip_data(const uint8_t *m, size_t n, uint32_t *seq, uint32_t *offset, const uint8_t **chunk, size_t *len)
{
    rd r = { m, n, 0, true };
    if (r8(&r) != RMCP_CLIP_DATA) return false;
    *seq = r32(&r);
    *offset = r32(&r);
    if (!r.ok || r.pos >= n) return false;      /* an empty chunk is refused */
    *chunk = m + r.pos;
    *len = n - r.pos;
    return true;
}

size_t rmcp_put_audio(uint8_t *out, size_t cap, uint32_t seq, const uint8_t *au, size_t len)
{
    wr w = { out, 0, cap, true };
    if (len == 0 || len > RMCP_AUDIO_MAX_AU) return 0;
    w8(&w, RMCP_AUDIO_DATA);
    w32(&w, seq);
    if (!w.ok || w.n + len > w.cap) return 0;
    memcpy(w.p + w.n, au, len);
    return w.n + len;
}

bool rmcp_get_audio(const uint8_t *m, size_t n, uint32_t *seq, const uint8_t **au, size_t *len)
{
    rd r = { m, n, 0, true };
    if (r8(&r) != RMCP_AUDIO_DATA) return false;
    *seq = r32(&r);
    if (!r.ok || r.pos >= n || n - r.pos > RMCP_AUDIO_MAX_AU) return false;
    *au = m + r.pos;
    *len = n - r.pos;
    return true;
}

bool rmcp_name_ok(const char *name)
{
    size_t len = strlen(name);
    if (len == 0 || len > RMCP_MAX_FNAME || strchr(name, '/')) return false;
    return strcmp(name, ".") != 0 && strcmp(name, "..") != 0;
}

bool rmcp_path_ok(const char *path)
{
    size_t len = strlen(path);
    const char *p = path;
    if (len == 0 || len > RMCP_MAX_PATH || path[0] != '/') return false;
    if (len == 1) return true;                 /* "/" */
    while (*p == '/') {
        const char *e = strchr(p + 1, '/');
        size_t cl = e ? (size_t)(e - p - 1) : strlen(p + 1);
        if (cl == 0 || cl > RMCP_MAX_FNAME) return false;       /* "//", trailing '/', or a too long name */
        if ((cl == 1 && p[1] == '.') || (cl == 2 && p[1] == '.' && p[2] == '.')) return false;
        if (!e) break;
        p = e;
    }
    return true;
}

bool rmcp_path_under(const char *path, const char *root)
{
    size_t rl = strlen(root);
    if (rl == 1 && root[0] == '/') return path[0] == '/';
    return strncmp(path, root, rl) == 0 && (path[rl] == 0 || path[rl] == '/');
}

size_t rmcp_put_id(uint8_t *out, size_t cap, uint8_t type, uint32_t id)
{
    wr w = { out, 0, cap, true };
    w8(&w, type);
    w32(&w, id);
    return w.ok ? w.n : 0;
}

bool rmcp_get_id(const uint8_t *m, size_t n, uint8_t type, uint32_t *id)
{
    rd r = { m, n, 0, true };
    if (r8(&r) != type) return false;
    *id = r32(&r);
    return r.ok && r.pos == n;
}

size_t rmcp_put_fpath(uint8_t *out, size_t cap, uint8_t type, uint32_t id, const char *path)
{
    wr w = { out, 0, cap, true };
    w8(&w, type);
    w32(&w, id);
    wstr16(&w, path, RMCP_MAX_PATH);
    return w.ok ? w.n : 0;
}

bool rmcp_get_fpath(const uint8_t *m, size_t n, uint8_t type, uint32_t *id, char path[RMCP_MAX_PATH + 1])
{
    rd r = { m, n, 0, true };
    if (r8(&r) != type) return false;
    *id = r32(&r);
    rstr16(&r, path, RMCP_MAX_PATH);
    return r.ok && r.pos == n;
}

size_t rmcp_put_froots(uint8_t *out, size_t cap, uint32_t id, const rmcp_froot *rt, int n)
{
    wr w = { out, 0, cap, true };
    if (n < 0 || n > RMCP_F_MAX_ROOTS) return 0;
    w8(&w, RMCP_F_ROOTS_R);
    w32(&w, id);
    w8(&w, (uint8_t)n);
    for (int i = 0; i < n; i++) {
        w8(&w, rt[i].kind);
        wstr16(&w, rt[i].name, sizeof rt[i].name - 1);
        wstr16(&w, rt[i].path, sizeof rt[i].path - 1);
    }
    return w.ok ? w.n : 0;
}

bool rmcp_get_froots(const uint8_t *m, size_t n, uint32_t *id, rmcp_froot *rt, int *count)
{
    rd r = { m, n, 0, true };
    int c;
    if (r8(&r) != RMCP_F_ROOTS_R) return false;
    *id = r32(&r);
    c = r8(&r);
    if (c > RMCP_F_MAX_ROOTS) return false;
    for (int i = 0; r.ok && i < c; i++) {
        rt[i].kind = r8(&r);
        if (rt[i].kind > RMCP_F_VOLUME) r.ok = false;
        rstr16(&r, rt[i].name, sizeof rt[i].name - 1);
        rstr16(&r, rt[i].path, sizeof rt[i].path - 1);
        if (r.ok && !rmcp_path_ok(rt[i].path)) r.ok = false;
    }
    *count = r.ok ? c : 0;
    return r.ok && r.pos == n;
}

static void wentry(wr *w, const rmcp_fentry *e)
{
    w8(w, e->type);
    w64(w, e->size);
    w64(w, (uint64_t)e->mtime);
    wstr16(w, e->name, RMCP_MAX_FNAME);
}

static void rentry(rd *r, rmcp_fentry *e)
{
    e->type = r8(r);
    if (e->type > RMCP_F_DIR) r->ok = false;
    e->size = r64(r);
    e->mtime = (int64_t)r64(r);
    rstr16(r, e->name, RMCP_MAX_FNAME);
}

void rmcp_list_init(rmcp_lw *b, uint8_t *out, size_t cap, uint32_t id, uint8_t status)
{
    wr w = { out, 0, cap, true };
    w8(&w, RMCP_F_LIST_R);
    w32(&w, id);
    w8(&w, status);
    w8(&w, 0);                  /* more */
    w16(&w, 0);                 /* count */
    b->out = out;
    b->cap = cap;
    b->n = w.ok ? w.n : 0;
    b->count = 0;
}

bool rmcp_list_add(rmcp_lw *b, const rmcp_fentry *e)
{
    wr w = { b->out, b->n, b->cap, true };
    if (!b->n || b->count == 0xffff || !rmcp_name_ok(e->name)) return false;
    wentry(&w, e);
    if (!w.ok) return false;
    b->n = w.n;
    b->count++;
    return true;
}

size_t rmcp_list_finish(rmcp_lw *b, bool more)
{
    if (!b->n) return 0;
    b->out[6] = more ? 1 : 0;
    b->out[7] = (uint8_t)(b->count >> 8);
    b->out[8] = (uint8_t)b->count;
    return b->n;
}

bool rmcp_get_list(const uint8_t *m, size_t n, uint32_t *id, uint8_t *status, bool *more, int *count, size_t *pos)
{
    rd r = { m, n, 0, true };
    uint8_t mo;
    int c;
    rmcp_fentry e;
    if (r8(&r) != RMCP_F_LIST_R) return false;
    *id = r32(&r);
    *status = r8(&r);
    mo = r8(&r);
    c = r16(&r);
    if (!r.ok || mo > 1) return false;
    *more = mo == 1;
    *count = c;
    *pos = r.pos;
    for (int i = 0; r.ok && i < c; i++) {
        rentry(&r, &e);
        if (r.ok && !rmcp_name_ok(e.name)) r.ok = false;
    }
    return r.ok && r.pos == n;
}

bool rmcp_list_next(const uint8_t *m, size_t n, size_t *pos, rmcp_fentry *e)
{
    rd r = { m, n, *pos, true };
    if (*pos >= n) return false;
    rentry(&r, e);
    if (!r.ok || !rmcp_name_ok(e->name)) return false;
    *pos = r.pos;
    return true;
}

size_t rmcp_put_fstat_r(uint8_t *out, size_t cap, uint32_t id, uint8_t status, const rmcp_fentry *e)
{
    wr w = { out, 0, cap, true };
    rmcp_fentry none = { 0, 0, 0, "-" };
    w8(&w, RMCP_F_STAT_R);
    w32(&w, id);
    w8(&w, status);
    wentry(&w, status == RMCP_F_OK && e ? e : &none);
    return w.ok ? w.n : 0;
}

bool rmcp_get_fstat_r(const uint8_t *m, size_t n, uint32_t *id, uint8_t *status, rmcp_fentry *e)
{
    rd r = { m, n, 0, true };
    if (r8(&r) != RMCP_F_STAT_R) return false;
    *id = r32(&r);
    *status = r8(&r);
    rentry(&r, e);
    return r.ok && r.pos == n;
}

size_t rmcp_put_fstatus(uint8_t *out, size_t cap, uint32_t id, uint8_t status)
{
    wr w = { out, 0, cap, true };
    w8(&w, RMCP_F_STATUS);
    w32(&w, id);
    w8(&w, status);
    return w.ok ? w.n : 0;
}

bool rmcp_get_fstatus(const uint8_t *m, size_t n, uint32_t *id, uint8_t *status)
{
    rd r = { m, n, 0, true };
    if (r8(&r) != RMCP_F_STATUS) return false;
    *id = r32(&r);
    *status = r8(&r);
    return r.ok && r.pos == n;
}

size_t rmcp_put_fopen(uint8_t *out, size_t cap, uint32_t id, const rmcp_fopen *o, const char *path)
{
    wr w = { out, 0, cap, true };
    w8(&w, RMCP_F_OPEN);
    w32(&w, id);
    w8(&w, o->mode);
    w64(&w, o->size);
    w64(&w, (uint64_t)o->mtime);
    wstr16(&w, path, RMCP_MAX_PATH);
    return w.ok ? w.n : 0;
}

bool rmcp_get_fopen(const uint8_t *m, size_t n, uint32_t *id, rmcp_fopen *o, char path[RMCP_MAX_PATH + 1])
{
    rd r = { m, n, 0, true };
    if (r8(&r) != RMCP_F_OPEN) return false;
    *id = r32(&r);
    o->mode = r8(&r);
    o->size = r64(&r);
    o->mtime = (int64_t)r64(&r);
    rstr16(&r, path, RMCP_MAX_PATH);
    return r.ok && r.pos == n && o->mode <= RMCP_F_WRITE_REPLACE;
}

size_t rmcp_put_fopen_r(uint8_t *out, size_t cap, uint32_t id, uint8_t status, uint32_t handle, uint64_t size, int64_t mtime)
{
    wr w = { out, 0, cap, true };
    w8(&w, RMCP_F_OPEN_R);
    w32(&w, id);
    w8(&w, status);
    w32(&w, handle);
    w64(&w, size);
    w64(&w, (uint64_t)mtime);
    return w.ok ? w.n : 0;
}

bool rmcp_get_fopen_r(const uint8_t *m, size_t n, uint32_t *id, uint8_t *status, uint32_t *handle, uint64_t *size, int64_t *mtime)
{
    rd r = { m, n, 0, true };
    if (r8(&r) != RMCP_F_OPEN_R) return false;
    *id = r32(&r);
    *status = r8(&r);
    *handle = r32(&r);
    *size = r64(&r);
    *mtime = (int64_t)r64(&r);
    return r.ok && r.pos == n;
}

size_t rmcp_put_fread(uint8_t *out, size_t cap, uint32_t id, uint32_t handle, uint64_t offset, uint32_t len)
{
    wr w = { out, 0, cap, true };
    if (len == 0 || len > RMCP_F_CHUNK) return 0;
    w8(&w, RMCP_F_READ);
    w32(&w, id);
    w32(&w, handle);
    w64(&w, offset);
    w32(&w, len);
    return w.ok ? w.n : 0;
}

bool rmcp_get_fread(const uint8_t *m, size_t n, uint32_t *id, uint32_t *handle, uint64_t *offset, uint32_t *len)
{
    rd r = { m, n, 0, true };
    if (r8(&r) != RMCP_F_READ) return false;
    *id = r32(&r);
    *handle = r32(&r);
    *offset = r64(&r);
    *len = r32(&r);
    return r.ok && r.pos == n && *len > 0 && *len <= RMCP_F_CHUNK;
}

size_t rmcp_put_fdata_hdr(uint8_t *out, size_t cap, uint32_t id, uint8_t status, uint64_t offset)
{
    wr w = { out, 0, cap, true };
    w8(&w, RMCP_F_DATA);
    w32(&w, id);
    w8(&w, status);
    w64(&w, offset);
    return w.ok ? w.n : 0;
}

bool rmcp_get_fdata(const uint8_t *m, size_t n, uint32_t *id, uint8_t *status, uint64_t *offset, const uint8_t **data, size_t *len)
{
    rd r = { m, n, 0, true };
    if (r8(&r) != RMCP_F_DATA) return false;
    *id = r32(&r);
    *status = r8(&r);
    *offset = r64(&r);
    if (!r.ok || n - r.pos > RMCP_F_CHUNK) return false;
    *data = m + r.pos;
    *len = n - r.pos;
    return true;
}

size_t rmcp_put_fwrite_hdr(uint8_t *out, size_t cap, uint32_t id, uint32_t handle, uint64_t offset)
{
    wr w = { out, 0, cap, true };
    w8(&w, RMCP_F_WRITE);
    w32(&w, id);
    w32(&w, handle);
    w64(&w, offset);
    return w.ok ? w.n : 0;
}

bool rmcp_get_fwrite(const uint8_t *m, size_t n, uint32_t *id, uint32_t *handle, uint64_t *offset, const uint8_t **data, size_t *len)
{
    rd r = { m, n, 0, true };
    if (r8(&r) != RMCP_F_WRITE) return false;
    *id = r32(&r);
    *handle = r32(&r);
    *offset = r64(&r);
    if (!r.ok || r.pos >= n || n - r.pos > RMCP_F_CHUNK) return false;
    *data = m + r.pos;
    *len = n - r.pos;
    return true;
}

size_t rmcp_put_fclose(uint8_t *out, size_t cap, uint32_t id, uint32_t handle, bool commit)
{
    wr w = { out, 0, cap, true };
    w8(&w, RMCP_F_CLOSE);
    w32(&w, id);
    w32(&w, handle);
    w8(&w, commit ? 1 : 0);
    return w.ok ? w.n : 0;
}

bool rmcp_get_fclose(const uint8_t *m, size_t n, uint32_t *id, uint32_t *handle, bool *commit)
{
    rd r = { m, n, 0, true };
    uint8_t c;
    if (r8(&r) != RMCP_F_CLOSE) return false;
    *id = r32(&r);
    *handle = r32(&r);
    c = r8(&r);
    *commit = c == 1;
    return r.ok && r.pos == n && c <= 1;
}

size_t rmcp_put_files_hello(uint8_t *out, size_t cap, const char *name)
{
    size_t n = rmcp_put_hello(out, cap, name);
    if (n) out[0] = RMCP_FILES_HELLO;
    return n;
}

bool rmcp_get_files_hello(const uint8_t *m, size_t n, uint16_t *version, char name[RMCP_MAX_NAME + 1])
{
    rd r = { m, n, 0, true };
    if (r8(&r) != RMCP_FILES_HELLO) return false;
    *version = r16(&r);
    rstr(&r, name);
    return r.ok && r.pos == n;
}

/* ---------- pairing ---------- */

static const char k_hex[] = "0123456789abcdef";

static void put_hex(char *o, const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        o[2 * i] = k_hex[p[i] >> 4];
        o[2 * i + 1] = k_hex[p[i] & 15];
    }
}

static bool get_hex(const char *s, uint8_t *p, size_t n)
{
    for (size_t i = 0; i < 2 * n; i++) {
        char c = s[i];
        int v = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (v < 0) return false;
        if (i & 1) p[i / 2] = (uint8_t)(p[i / 2] | v);
        else p[i / 2] = (uint8_t)(v << 4);
    }
    return true;
}

void rmcp_pairing_format(const uint8_t pub[32], const uint8_t secret[32], char out[RMCP_PAIRING_LEN + 1])
{
    memcpy(out, RMCP_PAIRING_PREFIX, 5);
    put_hex(out + 5, pub, 32);
    out[69] = ':';
    put_hex(out + 70, secret, 32);
    out[RMCP_PAIRING_LEN] = 0;
}

/* Leading and trailing white space is tolerated: the string usually arrives through a clipboard. */
bool rmcp_pairing_parse(const char *s, uint8_t pub[32], uint8_t secret[32])
{
    size_t len;
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
    len = strlen(s);
    while (len && (s[len - 1] == ' ' || s[len - 1] == '\t' || s[len - 1] == '\r' || s[len - 1] == '\n')) len--;
    if (len != RMCP_PAIRING_LEN || memcmp(s, RMCP_PAIRING_PREFIX, 5) || s[69] != ':') return false;
    return get_hex(s + 5, pub, 32) && get_hex(s + 70, secret, 32);
}

void rmcp_long_term_psk(const uint8_t handshake_hash[32], uint8_t psk[32])
{
    static const char info[] = "remmacc rmcp/1 long-term psk";
    uint8_t unused[32];
    noise_hkdf(handshake_hash, (const uint8_t *)info, sizeof info - 1, 2, psk, unused, NULL);
    nc_wipe(unused, sizeof unused);
}

/* ---------- UDP media channel (docs/UDP_TRANSPORT.md) ---------- */

void rmcp_udp_keys_derive(const uint8_t handshake_hash[32], rmcp_udp_keys *k)
{
    static const char info[] = "remmacc rmcp/1 udp";
    uint8_t third[32];
    noise_hkdf(handshake_hash, (const uint8_t *)info, sizeof info - 1, 3, k->c2s, k->s2c, third);
    k->id = 0;
    for (int i = 0; i < 8; i++) k->id = k->id << 8 | third[i];
    nc_wipe(third, sizeof third);
}

static void udp_hdr(uint8_t out[RMCP_UDP_HDR], uint8_t type, uint64_t id, uint64_t counter)
{
    out[0] = type;
    for (int i = 0; i < 8; i++) {
        out[1 + i] = (uint8_t)(id >> (56 - 8 * i));
        out[9 + i] = (uint8_t)(counter >> (56 - 8 * i));
    }
}

static void udp_nonce(uint64_t counter, uint8_t nonce[12])
{
    memset(nonce, 0, 4);
    for (int i = 0; i < 8; i++) nonce[4 + i] = (uint8_t)(counter >> (56 - 8 * i));
}

size_t rmcp_udp_seal(const uint8_t key[32], uint8_t type, uint64_t id, uint64_t counter, const uint8_t *pt, size_t len,
                     uint8_t *out)
{
    uint8_t nonce[12];
    if (len > RMCP_UDP_MAX_PT || counter == UINT64_MAX) return 0;
    udp_hdr(out, type, id, counter);
    udp_nonce(counter, nonce);
    if (!nc_aesgcm_seal(key, nonce, out, RMCP_UDP_HDR, pt, len, out + RMCP_UDP_HDR)) return 0;
    return RMCP_UDP_HDR + len + NOISE_TAG;
}

bool rmcp_udp_peek(const uint8_t *d, size_t n, uint8_t *type, uint64_t *id, uint64_t *counter)
{
    if (n < RMCP_UDP_HDR + NOISE_TAG || n > RMCP_UDP_MAX) return false;
    *type = d[0];
    *id = *counter = 0;
    for (int i = 0; i < 8; i++) {
        *id = *id << 8 | d[1 + i];
        *counter = *counter << 8 | d[9 + i];
    }
    return *type >= RMCP_U_HELLO && *type <= RMCP_U_PING && *counter != UINT64_MAX;
}

bool rmcp_udp_open(const uint8_t key[32], const uint8_t *d, size_t n, uint8_t *pt, size_t *len)
{
    uint8_t nonce[12], type;
    uint64_t id, counter;
    if (!rmcp_udp_peek(d, n, &type, &id, &counter)) return false;
    udp_nonce(counter, nonce);
    if (!nc_aesgcm_open(key, nonce, d, RMCP_UDP_HDR, d + RMCP_UDP_HDR, n - RMCP_UDP_HDR, pt)) return false;
    *len = n - RMCP_UDP_HDR - NOISE_TAG;
    return true;
}

bool rmcp_replay_check(const rmcp_replay *w, uint64_t counter)
{
    uint64_t off;
    if (counter == UINT64_MAX) return false;
    if (!w->any || counter > w->top) return true;
    off = w->top - counter;
    if (off >= RMCP_REPLAY_WINDOW) return false;                 /* too old to tell: refused */
    return !(w->bits[off / 64] >> (off % 64) & 1);
}

void rmcp_replay_accept(rmcp_replay *w, uint64_t counter)
{
    enum { WORDS = RMCP_REPLAY_WINDOW / 64 };
    if (!w->any || counter > w->top) {
        uint64_t d = w->any ? counter - w->top : RMCP_REPLAY_WINDOW;
        if (d >= RMCP_REPLAY_WINDOW) {
            memset(w->bits, 0, sizeof w->bits);
        } else {                       /* every offset grows by d: bits move up */
            int ws = (int)(d / 64), bs = (int)(d % 64);
            for (int i = WORDS - 1; i >= 0; i--) {
                int src = i - ws;
                uint64_t v = 0;
                if (src >= 0) {
                    v = w->bits[src] << bs;
                    if (bs && src > 0) v |= w->bits[src - 1] >> (64 - bs);
                }
                w->bits[i] = v;
            }
        }
        w->any = true;
        w->top = counter;
        w->bits[0] |= 1;
    } else {
        uint64_t off = w->top - counter;
        if (off < RMCP_REPLAY_WINDOW) w->bits[off / 64] |= 1ULL << (off % 64);
    }
}

size_t rmcp_put_uvideo_hdr(uint8_t *out, size_t cap, const rmcp_uvideo *v)
{
    wr w = { out, 0, cap, true };
    w32(&w, v->frame);
    w32(&w, v->prev);
    w8(&w, v->flags);
    w16(&w, v->w);
    w16(&w, v->h);
    w32(&w, v->total);
    w16(&w, v->index);
    w16(&w, v->count);
    return w.ok ? w.n : 0;
}

bool rmcp_get_uvideo(const uint8_t *m, size_t n, rmcp_uvideo *v, const uint8_t **frag, size_t *frag_len)
{
    rd r = { m, n, 0, true };
    size_t want;
    v->frame = r32(&r);
    v->prev = r32(&r);
    v->flags = r8(&r);
    v->w = r16(&r);
    v->h = r16(&r);
    v->total = r32(&r);
    v->index = r16(&r);
    v->count = r16(&r);
    if (!r.ok || r.pos != RMCP_U_VIDEO_HDR) return false;
    if (v->total == 0 || v->total > RMCP_MAX_FRAME || v->w < 16 || v->h < 16 ||
        v->flags > (RMCP_VF_KEY | RMCP_VF_REFINE | RMCP_VF_HEVC) || v->count != rmcp_uvideo_count(v->total) ||
        v->index >= v->count)
        return false;
    want = v->index + 1u < v->count ? RMCP_U_FRAG : v->total - (size_t)RMCP_U_FRAG * (v->count - 1u);
    if (n - RMCP_U_VIDEO_HDR != want) return false;
    *frag = m + RMCP_U_VIDEO_HDR;
    *frag_len = want;
    return true;
}

size_t rmcp_put_ufeedback(uint8_t *out, size_t cap, const rmcp_ufeedback *f)
{
    wr w = { out, 0, cap, true };
    if (f->n < 0 || f->n > RMCP_FB_MAX_RANGES) return 0;
    w8(&w, f->flags);
    w32(&w, f->done);
    w32(&w, f->decode_us);
    w8(&w, (uint8_t)f->n);
    for (int i = 0; i < f->n; i++) {
        w32(&w, f->r[i].frame);
        w16(&w, f->r[i].first);
        w16(&w, f->r[i].count);
    }
    return w.ok ? w.n : 0;
}

bool rmcp_get_ufeedback(const uint8_t *m, size_t n, rmcp_ufeedback *f)
{
    rd r = { m, n, 0, true };
    f->flags = r8(&r);
    f->done = r32(&r);
    f->decode_us = r32(&r);
    f->n = r8(&r);
    if (!r.ok || f->n > RMCP_FB_MAX_RANGES || (f->flags & ~(RMCP_FB_DONE | RMCP_FB_DECODED))) return false;
    for (int i = 0; i < f->n; i++) {
        f->r[i].frame = r32(&r);
        f->r[i].first = r16(&r);
        f->r[i].count = r16(&r);
        if (f->r[i].count == 0) r.ok = false;
    }
    return r.ok && r.pos == n;
}

size_t rmcp_put_udp_offer(uint8_t *out, size_t cap, uint16_t port)
{
    wr w = { out, 0, cap, true };
    w8(&w, RMCP_UDP_OFFER);
    w16(&w, port);
    return w.ok ? w.n : 0;
}

bool rmcp_get_udp_offer(const uint8_t *m, size_t n, uint16_t *port)
{
    rd r = { m, n, 0, true };
    if (r8(&r) != RMCP_UDP_OFFER) return false;
    *port = r16(&r);
    return r.ok && r.pos == n && *port != 0;
}

size_t rmcp_put_udp_state(uint8_t *out, size_t cap, bool on, uint32_t frame)
{
    wr w = { out, 0, cap, true };
    w8(&w, RMCP_UDP_STATE);
    w8(&w, on ? 1 : 0);
    w32(&w, frame);
    return w.ok ? w.n : 0;
}

bool rmcp_get_udp_state(const uint8_t *m, size_t n, bool *on, uint32_t *frame)
{
    rd r = { m, n, 0, true };
    uint8_t o;
    if (r8(&r) != RMCP_UDP_STATE) return false;
    o = r8(&r);
    *frame = r32(&r);
    *on = o == 1;
    return r.ok && r.pos == n && o <= 1;
}

/* ---------- self-test: round trips and truncations ---------- */

int rmcp_selftest(void (*report)(const char *msg))
{
    int bad = 0;
    uint8_t buf[512], pub[32], sec[32], p2[32], s2[32];
    char name[RMCP_MAX_NAME + 1], str[RMCP_PAIRING_LEN + 8];
    uint16_t ver;
    uint64_t v;
    rmcp_info a, b;
    size_t n;
#define T(c, msg) do { if (!(c)) { bad++; if (report) report(msg); } } while (0)
    n = rmcp_put_hello(buf, sizeof buf, "PC-Test");
    T(n && rmcp_get_hello(buf, n, &ver, name) && ver == RMCP_VERSION && !strcmp(name, "PC-Test"), "rmcp hello round trip");
    for (size_t k = 0; k < n; k++) T(!rmcp_get_hello(buf, k, &ver, name), "rmcp hello truncated");
    memset(&a, 0, sizeof a);
    a.version = RMCP_VERSION;
    a.session = RMCP_SESSION_LOCKED;
    strcpy(a.name, "mac-m4");
    strcpy(a.model, "Mac16,10");
    a.ndisplays = 2;
    a.displays[0] = (rmcp_display){ 2, 2560, 1440, true };
    a.displays[1] = (rmcp_display){ 1, 1920, 1200, false };
    n = rmcp_put_info(buf, sizeof buf, &a);
    T(n && rmcp_get_info(buf, n, &b) && b.version == a.version && b.session == a.session && !strcmp(b.name, a.name) &&
      !strcmp(b.model, a.model) && b.ndisplays == 2 && b.displays[0].id == 2 && b.displays[0].w == 2560 &&
      b.displays[0].h == 1440 && b.displays[0].main && b.displays[1].id == 1 && b.displays[1].w == 1920 &&
      b.displays[1].h == 1200 && !b.displays[1].main, "rmcp server info round trip");
    for (size_t k = 0; k < n; k++) T(!rmcp_get_info(buf, k, &b), "rmcp server info truncated");
    buf[1 + 2 + 1] = 70;     /* name length above the limit */
    T(!rmcp_get_info(buf, n, &b), "rmcp server info: oversized name refused");
    n = rmcp_put_u64(buf, sizeof buf, RMCP_PING, 0x0102030405060708ULL);
    T(n == 9 && rmcp_get_u64(buf, n, RMCP_PING, &v) && v == 0x0102030405060708ULL, "rmcp ping round trip");
    T(!rmcp_get_u64(buf, n, RMCP_PONG, &v), "rmcp ping is not a pong");
    for (int i = 0; i < 32; i++) { pub[i] = (uint8_t)i; sec[i] = (uint8_t)(255 - i); }
    rmcp_pairing_format(pub, sec, str);
    T(strlen(str) == RMCP_PAIRING_LEN && rmcp_pairing_parse(str, p2, s2) && !memcmp(pub, p2, 32) && !memcmp(sec, s2, 32),
      "rmcp pairing string round trip");
    str[RMCP_PAIRING_LEN] = '\n';
    str[RMCP_PAIRING_LEN + 1] = 0;
    T(rmcp_pairing_parse(str, p2, s2), "rmcp pairing string with a trailing newline");
    str[10] = 'x';
    T(!rmcp_pairing_parse(str, p2, s2), "rmcp pairing string: bad hex refused");
    {
        rmcp_start st = { 0, 1920, 1080, 30, RMCP_CODEC_H264, 4000 }, st2;
        rmcp_video vh = { 7, RMCP_VF_KEY, 1920, 1080, 100000, 65000 }, vh2;
        const uint8_t *ch;
        size_t cl;
        uint32_t f, d;
        n = rmcp_put_start(buf, sizeof buf, &st);
        T(n && rmcp_get_start(buf, n, &st2) && st2.w == 1920 && st2.h == 1080 && st2.fps == 30 && st2.max_kbps == 4000,
          "rmcp start video round trip");
        for (size_t k = 0; k < n; k++) T(!rmcp_get_start(buf, k, &st2), "rmcp start video truncated");
        buf[n - 5] = 9;      /* unknown codec */
        T(!rmcp_get_start(buf, n, &st2), "rmcp start video: unknown codec refused");
        n = rmcp_put_video_hdr(buf, sizeof buf, &vh);
        memset(buf + n, 0xab, 100);
        T(n == RMCP_VIDEO_HDR && rmcp_get_video(buf, n + 100, &vh2, &ch, &cl) && cl == 100 && vh2.frame == 7 &&
          vh2.offset == 65000 && vh2.total == 100000 && ch == buf + RMCP_VIDEO_HDR, "rmcp video chunk round trip");
        T(!rmcp_get_video(buf, n, &vh2, &ch, &cl), "rmcp video: an empty chunk is refused");
        vh.offset = 99950;
        n = rmcp_put_video_hdr(buf, sizeof buf, &vh);
        T(!rmcp_get_video(buf, n + 100, &vh2, &ch, &cl), "rmcp video: a chunk past the frame end is refused");
        vh.offset = 0;
        vh.total = RMCP_MAX_FRAME + 1;
        n = rmcp_put_video_hdr(buf, sizeof buf, &vh);
        T(!rmcp_get_video(buf, n + 100, &vh2, &ch, &cl), "rmcp video: an oversized frame is refused");
        n = rmcp_put_ack(buf, sizeof buf, 42, 1234);
        T(n == 9 && rmcp_get_ack(buf, n, &f, &d) && f == 42 && d == 1234, "rmcp frame ack round trip");
    }
    {   /* step 1c: input and cursor */
        rmcp_pointer p = { 2, 65535, 123, RMCP_BTN_LEFT | RMCP_BTN_MIDDLE }, q;
        int16_t dx, dy;
        uint16_t code;
        bool down;
        uint8_t st, px[4 * 3 * 2];
        const uint8_t *pp;
        int w, h, hx, hy;
        n = rmcp_put_pointer(buf, sizeof buf, &p);
        T(n == 10 && rmcp_get_pointer(buf, n, &q) && q.display == 2 && q.x == 65535 && q.y == 123 && q.buttons == 5,
          "rmcp pointer round trip");
        for (size_t k = 0; k < n; k++) T(!rmcp_get_pointer(buf, k, &q), "rmcp pointer truncated");
        buf[n - 1] = 8;
        T(!rmcp_get_pointer(buf, n, &q), "rmcp pointer: unknown button refused");
        n = rmcp_put_wheel(buf, sizeof buf, -120, 32767);
        T(n == 5 && rmcp_get_wheel(buf, n, &dx, &dy) && dx == -120 && dy == 32767, "rmcp wheel round trip");
        n = rmcp_put_key(buf, sizeof buf, 0x37, true);
        T(n == 4 && rmcp_get_key(buf, n, &code, &down) && code == 0x37 && down, "rmcp key round trip");
        buf[3] = 2;
        T(!rmcp_get_key(buf, n, &code, &down), "rmcp key: bad down flag refused");
        n = rmcp_put_key(buf, sizeof buf, 0x80, false);
        T(n && !rmcp_get_key(buf, n, &code, &down), "rmcp key: code above 0x7f refused");
        n = rmcp_put_u8(buf, sizeof buf, RMCP_INPUT_STATE, RMCP_INPUT_NO_PERMISSION);
        T(n == 2 && rmcp_get_u8(buf, n, RMCP_INPUT_STATE, &st) && st == RMCP_INPUT_NO_PERMISSION, "rmcp input state");
        for (int i = 0; i < (int)sizeof px; i++) px[i] = (uint8_t)i;
        n = rmcp_put_cursor(buf, sizeof buf, 3, 2, 2, 1, px);
        T(n == 9 + sizeof px && rmcp_get_cursor(buf, n, &w, &h, &hx, &hy, &pp) && w == 3 && h == 2 && hx == 2 && hy == 1 &&
          !memcmp(pp, px, sizeof px), "rmcp cursor round trip");
        T(!rmcp_get_cursor(buf, n - 1, &w, &h, &hx, &hy, &pp), "rmcp cursor truncated");
        T(!rmcp_put_cursor(buf, sizeof buf, 3, 2, 3, 0, px), "rmcp cursor: hot spot outside refused");
        T(!rmcp_put_cursor(buf, sizeof buf, RMCP_MAX_CURSOR + 1, 1, 0, 0, px), "rmcp cursor: too big refused");
        n = rmcp_put_cursor(buf, sizeof buf, 0, 0, 0, 0, NULL);
        T(n == 9 && rmcp_get_cursor(buf, n, &w, &h, &hx, &hy, &pp) && w == 0 && h == 0, "rmcp cursor: none");
        buf[4] = 1;      /* h = 1 with w = 0 */
        T(!rmcp_get_cursor(buf, n, &w, &h, &hx, &hy, &pp), "rmcp cursor: w 0, h 1 refused");
    }
    {   /* step 3: clipboard */
        static uint8_t big[2048];
        rmcp_clip_item it[2] = { { RMCP_CLIP_TEXT, (const uint8_t *)"ciao\n", 5 }, { RMCP_CLIP_PNG, buf, 3 } }, got[RMCP_CLIP_MAX_ITEMS];
        uint32_t seq, tot, off;
        uint8_t kinds;
        const uint8_t *ch;
        size_t cl;
        buf[0] = 0x89; buf[1] = 'P'; buf[2] = 'N';
        n = rmcp_clip_build(big, sizeof big, it, 2);
        T(n == rmcp_clip_size(it, 2) && n == 18, "rmcp clip payload size");
        T(rmcp_clip_parse(big, n, got) == 2 && got[0].kind == RMCP_CLIP_TEXT && got[0].len == 5 && !memcmp(got[0].data, "ciao\n", 5) &&
          got[1].kind == RMCP_CLIP_PNG && got[1].len == 3 && got[1].data[0] == 0x89, "rmcp clip payload round trip");
        for (size_t k = 1; k < n; k++) T(rmcp_clip_parse(big, k, got) < 0 || k == 10, "rmcp clip payload truncated");
        it[1].kind = RMCP_CLIP_TEXT;
        T(!rmcp_clip_build(big, sizeof big, it, 2), "rmcp clip: the same kind twice refused");
        it[1].kind = 9;
        T(!rmcp_clip_build(big, sizeof big, it, 2), "rmcp clip: unknown kind refused");
        it[1].kind = RMCP_CLIP_PNG;
        it[1].len = RMCP_CLIP_IMAGE_MAX + 1;
        T(!rmcp_clip_build(big, sizeof big, it, 2), "rmcp clip: image over 1 MB refused");
        big[0] = RMCP_CLIP_PNG; big[1] = 0; big[2] = 0x10; big[3] = 0; big[4] = 1;       /* declares 1 MB + 1 */
        T(rmcp_clip_parse(big, 5, got) < 0, "rmcp clip: oversized item refused on parse");
        n = rmcp_put_clip_offer(buf, sizeof buf, 7, 1 << RMCP_CLIP_TEXT | 1 << RMCP_CLIP_HTML, 1234);
        T(n == 10 && rmcp_get_clip_offer(buf, n, &seq, &kinds, &tot) && seq == 7 && kinds == 0x0a && tot == 1234, "rmcp clip offer round trip");
        buf[5] = 0x01;
        T(!rmcp_get_clip_offer(buf, n, &seq, &kinds, &tot), "rmcp clip offer: unknown kind bit refused");
        T(!rmcp_put_clip_offer(buf, sizeof buf, 1, 2, RMCP_CLIP_MAX_TOTAL + 1), "rmcp clip offer: too big refused");
        n = rmcp_put_clip_data_hdr(buf, sizeof buf, 9, 16000);
        memcpy(buf + n, "xyz", 3);
        T(n == 9 && rmcp_get_clip_data(buf, n + 3, &seq, &off, &ch, &cl) && seq == 9 && off == 16000 && cl == 3 && ch[0] == 'x',
          "rmcp clip data round trip");
        T(!rmcp_get_clip_data(buf, n, &seq, &off, &ch, &cl), "rmcp clip data: empty chunk refused");
    }
    {   /* step 3: audio */
        uint8_t au[RMCP_AUDIO_MAX_AU + 1];
        static uint8_t big[RMCP_AUDIO_MAX_AU + 16];
        uint32_t seq;
        const uint8_t *aup;
        size_t al;
        memset(au, 0x5a, sizeof au);
        n = rmcp_put_audio(big, sizeof big, 77, au, 300);
        T(n == 305 && rmcp_get_audio(big, n, &seq, &aup, &al) && seq == 77 && al == 300 && aup[0] == 0x5a, "rmcp audio round trip");
        T(!rmcp_put_audio(big, sizeof big, 1, au, sizeof au), "rmcp audio: oversized access unit refused");
        T(!rmcp_get_audio(big, 5, &seq, &aup, &al), "rmcp audio: empty refused");
    }
    {   /* step 3: file transfer */
        static uint8_t big[70000];
        static char path[RMCP_MAX_PATH + 1];
        static rmcp_froot roots[RMCP_F_MAX_ROOTS], roots2[RMCP_F_MAX_ROOTS];
        rmcp_fentry e = { RMCP_F_DIR, 0, 1700000000, "Scrivania" }, e2;
        rmcp_fopen o = { RMCP_F_WRITE_NEW, 123456789012ULL, -5 }, o2;
        rmcp_lw lw;
        uint32_t id, hd, len;
        uint8_t st;
        bool more, commit;
        int count;
        size_t pos;
        uint64_t off, sz;
        int64_t mt;
        const uint8_t *d;
        size_t dl;
        T(rmcp_path_ok("/") && rmcp_path_ok("/Users/user") && rmcp_path_ok("/Volumes/USB disk/a.txt") && rmcp_path_ok("/a/.hidden"),
          "rmcp path: valid paths");
        T(!rmcp_path_ok("") && !rmcp_path_ok("Users") && !rmcp_path_ok("/Users/") && !rmcp_path_ok("//x") &&
          !rmcp_path_ok("/a/../b") && !rmcp_path_ok("/a/./b") && !rmcp_path_ok("/..") && !rmcp_path_ok("/a/.."),
          "rmcp path: relative, empty, . and .. components refused");
        T(rmcp_path_under("/Users/user", "/Users/user") && rmcp_path_under("/Users/user/a", "/Users/user") &&
          !rmcp_path_under("/Users/userx", "/Users/user") && !rmcp_path_under("/Users", "/Users/user"), "rmcp path under root");
        T(rmcp_name_ok("a.txt") && rmcp_name_ok("..a") && !rmcp_name_ok("..") && !rmcp_name_ok(".") && !rmcp_name_ok("a/b") &&
          !rmcp_name_ok(""), "rmcp name check");
        n = rmcp_put_fpath(buf, sizeof buf, RMCP_F_LIST, 5, "/Users/user/Documenti");
        T(n && rmcp_get_fpath(buf, n, RMCP_F_LIST, &id, path) && id == 5 && !strcmp(path, "/Users/user/Documenti"), "rmcp file path round trip");
        for (size_t k = 0; k < n; k++) T(!rmcp_get_fpath(buf, k, RMCP_F_LIST, &id, path), "rmcp file path truncated");
        buf[n - 3] = 0;
        T(!rmcp_get_fpath(buf, n, RMCP_F_LIST, &id, path), "rmcp file path: NUL refused");
        memset(roots, 0, sizeof roots);
        roots[0].kind = RMCP_F_HOME; strcpy(roots[0].name, "Inizio"); strcpy(roots[0].path, "/Users/user");
        roots[1].kind = RMCP_F_VOLUME; strcpy(roots[1].name, "USB"); strcpy(roots[1].path, "/Volumes/USB");
        n = rmcp_put_froots(big, sizeof big, 3, roots, 2);
        T(n && rmcp_get_froots(big, n, &id, roots2, &count) && id == 3 && count == 2 && roots2[1].kind == RMCP_F_VOLUME &&
          !strcmp(roots2[1].path, "/Volumes/USB") && !strcmp(roots2[0].name, "Inizio"), "rmcp roots round trip");
        strcpy(roots[1].path, "Volumes/USB");
        n = rmcp_put_froots(big, sizeof big, 3, roots, 2);
        T(n && !rmcp_get_froots(big, n, &id, roots2, &count), "rmcp roots: relative path refused");
        rmcp_list_init(&lw, big, sizeof big, 11, RMCP_F_OK);
        T(rmcp_list_add(&lw, &e), "rmcp list add");
        e.type = RMCP_F_FILE; e.size = 1ULL << 40; strcpy(e.name, "a b.txt");
        T(rmcp_list_add(&lw, &e), "rmcp list add 2");
        strcpy(e2.name, "..");
        T(!rmcp_list_add(&lw, &e2), "rmcp list: '..' refused");
        n = rmcp_list_finish(&lw, true);
        T(n && rmcp_get_list(big, n, &id, &st, &more, &count, &pos) && id == 11 && st == RMCP_F_OK && more && count == 2,
          "rmcp list round trip");
        T(rmcp_list_next(big, n, &pos, &e2) && e2.type == RMCP_F_DIR && !strcmp(e2.name, "Scrivania") && e2.mtime == 1700000000 &&
          rmcp_list_next(big, n, &pos, &e2) && e2.size == 1ULL << 40 && !strcmp(e2.name, "a b.txt") && !rmcp_list_next(big, n, &pos, &e2),
          "rmcp list entries");
        for (size_t k = 0; k < n; k++) T(!rmcp_get_list(big, k, &id, &st, &more, &count, &pos), "rmcp list truncated");
        {   /* fill until full */
            int added = 0;
            rmcp_list_init(&lw, big, 2000, 1, RMCP_F_OK);
            while (rmcp_list_add(&lw, &e)) added++;
            n = rmcp_list_finish(&lw, false);
            T(added > 50 && n <= 2000 && rmcp_get_list(big, n, &id, &st, &more, &count, &pos) && count == added && !more,
              "rmcp list fills a record and stops");
        }
        n = rmcp_put_fstat_r(buf, sizeof buf, 4, RMCP_F_OK, &e);
        T(n && rmcp_get_fstat_r(buf, n, &id, &st, &e2) && id == 4 && !strcmp(e2.name, "a b.txt"), "rmcp stat round trip");
        n = rmcp_put_fstat_r(buf, sizeof buf, 4, RMCP_F_NOT_FOUND, NULL);
        T(n && rmcp_get_fstat_r(buf, n, &id, &st, &e2) && st == RMCP_F_NOT_FOUND, "rmcp stat: not found");
        n = rmcp_put_fopen(buf, sizeof buf, 8, &o, "/Users/user/x.bin");
        T(n && rmcp_get_fopen(buf, n, &id, &o2, path) && o2.mode == RMCP_F_WRITE_NEW && o2.size == 123456789012ULL && o2.mtime == -5 &&
          !strcmp(path, "/Users/user/x.bin"), "rmcp open round trip");
        buf[5] = 3;
        T(!rmcp_get_fopen(buf, n, &id, &o2, path), "rmcp open: unknown mode refused");
        n = rmcp_put_fopen_r(buf, sizeof buf, 8, RMCP_F_OK, 2, 99, 1234);
        T(n && rmcp_get_fopen_r(buf, n, &id, &st, &hd, &sz, &mt) && hd == 2 && sz == 99 && mt == 1234, "rmcp open reply round trip");
        n = rmcp_put_fread(buf, sizeof buf, 9, 2, 1ULL << 33, RMCP_F_CHUNK);
        T(n && rmcp_get_fread(buf, n, &id, &hd, &off, &len) && off == 1ULL << 33 && len == RMCP_F_CHUNK, "rmcp read round trip");
        T(!rmcp_put_fread(buf, sizeof buf, 9, 2, 0, RMCP_F_CHUNK + 1), "rmcp read: oversized refused");
        n = rmcp_put_fdata_hdr(big, sizeof big, 9, RMCP_F_OK, 5);
        memset(big + n, 7, RMCP_F_CHUNK);
        T(rmcp_get_fdata(big, n + RMCP_F_CHUNK, &id, &st, &off, &d, &dl) && dl == RMCP_F_CHUNK && off == 5, "rmcp data round trip");
        T(!rmcp_get_fdata(big, n + RMCP_F_CHUNK + 1, &id, &st, &off, &d, &dl), "rmcp data: oversized refused");
        T(rmcp_get_fdata(big, n, &id, &st, &off, &d, &dl) && dl == 0, "rmcp data: empty = end of file");
        n = rmcp_put_fwrite_hdr(big, sizeof big, 10, 3, 60000);
        T(rmcp_get_fwrite(big, n + 10, &id, &hd, &off, &d, &dl) && hd == 3 && off == 60000 && dl == 10, "rmcp write round trip");
        T(!rmcp_get_fwrite(big, n, &id, &hd, &off, &d, &dl), "rmcp write: empty refused");
        n = rmcp_put_fclose(buf, sizeof buf, 12, 3, true);
        T(n && rmcp_get_fclose(buf, n, &id, &hd, &commit) && commit && hd == 3, "rmcp close round trip");
        n = rmcp_put_fstatus(buf, sizeof buf, 13, RMCP_F_EXISTS);
        T(n && rmcp_get_fstatus(buf, n, &id, &st) && id == 13 && st == RMCP_F_EXISTS, "rmcp status round trip");
        n = rmcp_put_files_hello(buf, sizeof buf, "PC");
        T(n && rmcp_get_files_hello(buf, n, &ver, name) && ver == RMCP_VERSION && !rmcp_get_hello(buf, n, &ver, name),
          "rmcp files hello is not a session hello");
    }
    {   /* UDP media channel */
        uint8_t hash[32], dg[RMCP_UDP_MAX], pt[RMCP_UDP_MAX], frag[RMCP_U_FRAG];
        rmcp_udp_keys k, k2;
        rmcp_replay w;
        rmcp_uvideo uv, uv2;
        rmcp_ufeedback fb, fb2;
        const uint8_t *fp;
        size_t fl, pl;
        uint8_t ty;
        uint64_t id, ctr;
        uint16_t port;
        bool on;
        uint32_t fr;
        for (int i = 0; i < 32; i++) hash[i] = (uint8_t)(i * 7 + 1);
        rmcp_udp_keys_derive(hash, &k);
        rmcp_udp_keys_derive(hash, &k2);
        T(!memcmp(&k, &k2, sizeof k) && memcmp(k.c2s, k.s2c, 32) && k.id != 0, "rmcp udp keys: deterministic, one per direction");
        rmcp_long_term_psk(hash, p2);
        T(memcmp(p2, k.c2s, 32) && memcmp(p2, k.s2c, 32), "rmcp udp keys differ from the long-term psk");
        memset(pt, 0x33, 100);
        n = rmcp_udp_seal(k.s2c, RMCP_U_VIDEO, k.id, 5, pt, 100, dg);
        T(n == RMCP_UDP_HDR + 100 + NOISE_TAG && rmcp_udp_peek(dg, n, &ty, &id, &ctr) && ty == RMCP_U_VIDEO && id == k.id && ctr == 5,
          "rmcp udp seal and peek");
        memset(pt, 0, sizeof pt);
        T(rmcp_udp_open(k.s2c, dg, n, pt, &pl) && pl == 100 && pt[0] == 0x33 && pt[99] == 0x33, "rmcp udp open");
        T(!rmcp_udp_open(k.c2s, dg, n, pt, &pl), "rmcp udp: the other direction's key fails");
        dg[10] ^= 1;                   /* the counter is authenticated */
        T(!rmcp_udp_open(k.s2c, dg, n, pt, &pl), "rmcp udp: a changed header fails");
        dg[10] ^= 1;
        dg[n - 1] ^= 1;
        T(!rmcp_udp_open(k.s2c, dg, n, pt, &pl), "rmcp udp: a changed tag fails");
        T(!rmcp_udp_seal(k.s2c, RMCP_U_VIDEO, k.id, 1, pt, RMCP_UDP_MAX_PT + 1, dg), "rmcp udp: oversized plaintext refused");
        T(rmcp_udp_seal(k.s2c, RMCP_U_VIDEO, k.id, 1, pt, RMCP_UDP_MAX_PT, dg) == RMCP_UDP_MAX, "rmcp udp: the largest datagram");
        T(!rmcp_udp_peek(dg, RMCP_UDP_HDR + NOISE_TAG - 1, &ty, &id, &ctr), "rmcp udp: short datagram refused");
        dg[0] = 9;
        T(!rmcp_udp_peek(dg, RMCP_UDP_MAX, &ty, &id, &ctr), "rmcp udp: unknown type refused");
        memset(&w, 0, sizeof w);
        T(rmcp_replay_check(&w, 0), "rmcp replay: first counter");
        rmcp_replay_accept(&w, 0);
        T(!rmcp_replay_check(&w, 0) && rmcp_replay_check(&w, 1), "rmcp replay: repeat refused, next accepted");
        rmcp_replay_accept(&w, 100);
        T(rmcp_replay_check(&w, 50) && !rmcp_replay_check(&w, 100) && !rmcp_replay_check(&w, 0), "rmcp replay: a gap stays open");
        rmcp_replay_accept(&w, 50);
        T(!rmcp_replay_check(&w, 50) && rmcp_replay_check(&w, 51), "rmcp replay: late packet once");
        rmcp_replay_accept(&w, 100 + 130);
        T(!rmcp_replay_check(&w, 50) && !rmcp_replay_check(&w, 100) && rmcp_replay_check(&w, 99) && rmcp_replay_check(&w, 229),
          "rmcp replay: bits move across words");
        rmcp_replay_accept(&w, 230 + RMCP_REPLAY_WINDOW);
        T(!rmcp_replay_check(&w, 230) && rmcp_replay_check(&w, 231 + RMCP_REPLAY_WINDOW) &&
          rmcp_replay_check(&w, 231 + RMCP_REPLAY_WINDOW - 2) && !rmcp_replay_check(&w, UINT64_MAX),
          "rmcp replay: too old refused after a big jump");
        uv = (rmcp_uvideo){ 9, 8, RMCP_VF_HEVC, 2560, 1440, RMCP_U_FRAG * 2 + 10, 2, 3 };
        n = rmcp_put_uvideo_hdr(pt, sizeof pt, &uv);
        memset(frag, 1, sizeof frag);
        memcpy(pt + n, frag, 10);
        T(n == RMCP_U_VIDEO_HDR && rmcp_get_uvideo(pt, n + 10, &uv2, &fp, &fl) && fl == 10 && uv2.frame == 9 && uv2.prev == 8 &&
          uv2.index == 2 && uv2.count == 3 && uv2.total == uv.total && uv2.w == 2560, "rmcp uvideo: last fragment");
        T(!rmcp_get_uvideo(pt, n + 11, &uv2, &fp, &fl), "rmcp uvideo: wrong last fragment length refused");
        uv.index = 0;
        n = rmcp_put_uvideo_hdr(pt, sizeof pt, &uv);
        memcpy(pt + n, frag, RMCP_U_FRAG);
        T(rmcp_get_uvideo(pt, n + RMCP_U_FRAG, &uv2, &fp, &fl) && fl == RMCP_U_FRAG && n + RMCP_U_FRAG == RMCP_UDP_MAX_PT,
          "rmcp uvideo: full fragment fits one datagram");
        uv.count = 4;
        n = rmcp_put_uvideo_hdr(pt, sizeof pt, &uv);
        T(!rmcp_get_uvideo(pt, n + RMCP_U_FRAG, &uv2, &fp, &fl), "rmcp uvideo: inconsistent count refused");
        uv.count = 3; uv.index = 3;
        n = rmcp_put_uvideo_hdr(pt, sizeof pt, &uv);
        T(!rmcp_get_uvideo(pt, n + 10, &uv2, &fp, &fl), "rmcp uvideo: index past the count refused");
        uv.index = 0; uv.total = RMCP_MAX_FRAME + 1; uv.count = rmcp_uvideo_count(uv.total);
        n = rmcp_put_uvideo_hdr(pt, sizeof pt, &uv);
        T(!rmcp_get_uvideo(pt, n + RMCP_U_FRAG, &uv2, &fp, &fl), "rmcp uvideo: oversized frame refused");
        memset(&fb, 0, sizeof fb);
        fb.flags = RMCP_FB_DONE | RMCP_FB_DECODED;
        fb.done = 1000;
        fb.decode_us = 700;
        fb.n = 2;
        fb.r[0].frame = 1001; fb.r[0].first = 3; fb.r[0].count = 2;
        fb.r[1].frame = 1002; fb.r[1].first = 0; fb.r[1].count = RMCP_FB_ALL;
        n = rmcp_put_ufeedback(pt, sizeof pt, &fb);
        T(n == 10 + 2 * 8 && rmcp_get_ufeedback(pt, n, &fb2) && fb2.done == 1000 && fb2.decode_us == 700 && fb2.n == 2 &&
          fb2.r[1].count == RMCP_FB_ALL && fb2.r[0].first == 3, "rmcp feedback round trip");
        for (size_t kk = 0; kk < n; kk++) T(!rmcp_get_ufeedback(pt, kk, &fb2), "rmcp feedback truncated");
        pt[0] = 4;
        T(!rmcp_get_ufeedback(pt, n, &fb2), "rmcp feedback: unknown flag refused");
        fb.n = RMCP_FB_MAX_RANGES;
        n = rmcp_put_ufeedback(pt, sizeof pt, &fb);
        T(n && n <= RMCP_UDP_MAX_PT, "rmcp feedback: the most ranges fit one datagram");
        n = rmcp_put_udp_offer(buf, sizeof buf, RMCP_PORT);
        T(n == 3 && rmcp_get_udp_offer(buf, n, &port) && port == RMCP_PORT, "rmcp udp offer round trip");
        n = rmcp_put_udp_state(buf, sizeof buf, true, 77);
        T(n == 6 && rmcp_get_udp_state(buf, n, &on, &fr) && on && fr == 77, "rmcp udp state round trip");
        buf[1] = 2;
        T(!rmcp_get_udp_state(buf, n, &on, &fr), "rmcp udp state: bad flag refused");
    }
#undef T
    return bad;
}
