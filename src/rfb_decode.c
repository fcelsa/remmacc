/*
 * Rectangle decoders. Pixel format is always our own: 32bpp little-endian BGRX
 * (red shift 16, green 8, blue 0), so pixels map 1:1 onto DXGI B8G8R8A8.
 * Every length coming from the network is validated before use.
 */
#include "rfb_internal.h"
#include "mvs.h"

/* The write lock brackets exactly the CPU-only part of every decoder: time it there. */
static double g_lock_t0;   /* protocol thread only */
#define FB_WLOCK(c)   (AcquireSRWLockExclusive(&(c)->fb_lock), g_lock_t0 = rfb_now_ms())
#define FB_WUNLOCK(c) ((c)->cpu_ms += rfb_now_ms() - g_lock_t0, ReleaseSRWLockExclusive(&(c)->fb_lock))

/* Decode CPU time, measured apart from the time spent waiting for the network. */
void rfb_cpu_begin(rfb_client *c, double *t0) { (void)c; *t0 = rfb_now_ms(); }
void rfb_cpu_end(rfb_client *c, double t0) { c->cpu_ms += rfb_now_ms() - t0; }

static inline u32 px32(const u8 *p) { u32 v; memcpy(&v, p, 4); return v; }
static inline u32 cpx24(const u8 *p) { return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16); }

static void fill_rect(u32 *fb, int stride, int x, int y, int w, int h, u32 pix)
{
    u32 *row = fb + (size_t)y * (size_t)stride + x;
    for (int j = 0; j < h; j++, row += stride)
        for (int i = 0; i < w; i++) row[i] = pix;
}

bool rfb_dec_raw(rfb_client *c, int x, int y, int w, int h)
{
    size_t rowb = (size_t)w * 4;
    int batch;
    if (w == 0 || h == 0) return true;
    batch = (int)MAX((size_t)1, (size_t)(1u << 20) / rowb);
    for (int row = 0; row < h;) {
        int n = MIN(batch, h - row);
        u8 *buf = rfb_scratch(c, rowb * (size_t)n);
        if (!buf || !rfb_read(c, buf, rowb * (size_t)n)) return false;
        FB_WLOCK(c);
        for (int j = 0; j < n; j++)
            memcpy(c->fb + (size_t)(y + row + j) * (size_t)c->fb_w + x, buf + rowb * (size_t)j, rowb);
        FB_WUNLOCK(c);
        row += n;
    }
    return true;
}

static bool read_inflate(rfb_client *c, inflater *z, size_t max_out, const u8 **out, size_t *outlen)
{
    u8 lb[4];
    u32 len;
    u8 *buf;
    const char *err = NULL;
    if (!rfb_read(c, lb, 4)) return false;
    len = rd32(lb);
    if (len > RFB_MAX_CHUNK) return rfb_fail(c, "Blocco compresso troppo grande (%u byte)", len);
    buf = rfb_scratch(c, len ? len : 1);
    if (!buf || !rfb_read(c, buf, len)) return false;
    {
        double t0;
        bool ok;
        rfb_cpu_begin(c, &t0);
        ok = inflater_run(z, buf, len, max_out, out, outlen, &err);
        rfb_cpu_end(c, t0);
        if (!ok) return rfb_fail(c, "Decompressione zlib fallita: %s", err ? err : "?");
    }
    return true;
}

bool rfb_dec_zlib(rfb_client *c, int x, int y, int w, int h)
{
    const u8 *out;
    size_t outlen, need = (size_t)w * h * 4;
    if (!read_inflate(c, &c->zlib, need, &out, &outlen)) return false;
    if (outlen != need) return rfb_fail(c, "Zlib: dimensione dati errata (%zu invece di %zu)", outlen, need);
    FB_WLOCK(c);
    for (int j = 0; j < h; j++)
        memcpy(c->fb + (size_t)(y + j) * c->fb_w + x, out + (size_t)j * w * 4, (size_t)w * 4);
    FB_WUNLOCK(c);
    return true;
}

/* ZRLE: 64x64 tiles, 3-byte CPIXELs (our pixel format fits in the low 24 bits). */
static bool zrle_tiles(rfb_client *c, const u8 *p, const u8 *end, int x, int y, int w, int h)
{
    u32 pal[128];
    const int stride = c->fb_w;

#define NEED(n) do { if ((size_t)(end - p) < (size_t)(n)) return false; } while (0)
    for (int ty = 0; ty < h; ty += 64) {
        int th = MIN(64, h - ty);
        for (int tx = 0; tx < w; tx += 64) {
            int tw = MIN(64, w - tx), total = tw * th;
            u32 *org = c->fb + (size_t)(y + ty) * stride + x + tx;
            u8 sub;
            NEED(1);
            sub = *p++;
            if (sub == 0) {                      /* raw CPIXELs */
                NEED((size_t)total * 3);
                for (int j = 0; j < th; j++) {
                    u32 *d = org + (size_t)j * stride;
                    for (int i = 0; i < tw; i++, p += 3) d[i] = cpx24(p);
                }
            } else if (sub == 1) {               /* solid */
                NEED(3);
                fill_rect(org, stride, 0, 0, tw, th, cpx24(p));
                p += 3;
            } else if (sub <= 16) {              /* packed palette */
                int bits = sub == 2 ? 1 : sub <= 4 ? 2 : 4;
                int rowb = (tw * bits + 7) / 8;
                u32 mask = (1u << bits) - 1;
                NEED((size_t)sub * 3);
                for (int i = 0; i < sub; i++, p += 3) pal[i] = cpx24(p);
                NEED((size_t)rowb * th);
                for (int j = 0; j < th; j++) {
                    u32 *d = org + (size_t)j * stride;
                    const u8 *r = p + (size_t)j * rowb;
                    for (int i = 0; i < tw; i++) {
                        int bitpos = i * bits;
                        u32 idx = (u32)(r[bitpos >> 3] >> (8 - bits - (bitpos & 7))) & mask;
                        if (idx >= sub) return false;
                        d[i] = pal[idx];
                    }
                }
                p += (size_t)rowb * th;
            } else if (sub == 128 || sub >= 130) { /* plain RLE / palette RLE */
                int palsize = sub == 128 ? 0 : sub - 128;
                int i = 0;
                NEED((size_t)palsize * 3);
                for (int k = 0; k < palsize; k++, p += 3) pal[k] = cpx24(p);
                while (i < total) {
                    u32 pix;
                    int run = 1;
                    bool isrun = true;
                    if (palsize) {
                        u8 b;
                        NEED(1);
                        b = *p++;
                        if ((b & 127) >= palsize) return false;
                        pix = pal[b & 127];
                        isrun = (b & 128) != 0;
                    } else {
                        NEED(3);
                        pix = cpx24(p);
                        p += 3;
                    }
                    if (isrun) {
                        u8 b;
                        do {
                            NEED(1);
                            b = *p++;
                            run += b;
                        } while (b == 255 && run <= total);
                    }
                    if (run > total - i) return false;
                    while (run) {
                        int row = i / tw, col = i % tw, n = MIN(run, tw - col);
                        u32 *d = org + (size_t)row * stride + col;
                        for (int k = 0; k < n; k++) d[k] = pix;
                        run -= n;
                        i += n;
                    }
                }
            } else {
                return false;                    /* 17..127, 129: invalid */
            }
        }
    }
#undef NEED
    return p == end;
}

bool rfb_dec_zrle(rfb_client *c, int x, int y, int w, int h)
{
    const u8 *out;
    size_t outlen;
    size_t tiles = (size_t)((w + 63) / 64) * (size_t)((h + 63) / 64);
    size_t max_out = (size_t)w * h * 4 + tiles * 400 + 1024;
    bool ok;
    if (!read_inflate(c, &c->zrle, max_out, &out, &outlen)) return false;
    FB_WLOCK(c);
    ok = zrle_tiles(c, out, out + outlen, x, y, w, h);
    FB_WUNLOCK(c);
    if (!ok) return rfb_fail(c, "ZRLE: dati del tile non validi");
    return true;
}

/* Apple adaptive codec (1011): u32 length + body; quantisation updates come as 0x0 rects. */
bool rfb_dec_apple_adaptive(rfb_client *c, int x, int y, int w, int h)
{
    u8 lb[4];
    u32 len;
    u64 limit = MIN((u64)100000000, (u64)w * (u64)h * 16 + 65536);
    u8 *buf;
    const char *err;
    if (!rfb_read(c, lb, 4)) return false;
    len = rd32(lb);
    if (len == 0 || len > limit) return rfb_fail(c, "Codec adattivo: lunghezza non plausibile (%u)", len);
    if (!c->mvs && !(c->mvs = mvs_create())) return rfb_fail(c, "Memoria insufficiente");
    buf = rfb_scratch(c, len);
    if (!buf || !rfb_read(c, buf, len)) return false;
    c->kind_bytes[MIN(buf[0], 2)] += (u64)len + 16;   /* + length and rect header */
    FB_WLOCK(c);
    err = mvs_decode(c->mvs, buf, len, c->fb, c->fb_w, c->fb_h, x, y, w, h);
    FB_WUNLOCK(c);
    if (err) {
        log_hex("adaptive rect head", buf, len);
        return rfb_fail(c, "Codec adattivo Apple: %s (rect %dx%d at %d,%d, tipo %u)", err, w, h, x, y, buf[0]);
    }
    return true;
}

/* Apple "thousands of colours" (1002): zlib stream of big-endian RGB 5-5-5, rows unpadded. */
bool rfb_dec_apple_rgb555(rfb_client *c, int x, int y, int w, int h)
{
    const u8 *out;
    size_t outlen, need = (size_t)w * h * 2;
    if (!read_inflate(c, &c->rgb555, need, &out, &outlen)) return false;
    if (outlen != need) return rfb_fail(c, "RGB 5-5-5: dimensione dati errata (%zu invece di %zu)", outlen, need);
    FB_WLOCK(c);
    for (int j = 0; j < h; j++) {
        u32 *d = c->fb + (size_t)(y + j) * c->fb_w + x;
        const u8 *s = out + (size_t)j * w * 2;
        for (int i = 0; i < w; i++, s += 2) {
            u32 v = ((u32)s[0] << 8) | s[1];
            u32 r = (v >> 10) & 31, g = (v >> 5) & 31, b = v & 31;
            r = r << 3 | r >> 2; g = g << 3 | g >> 2; b = b << 3 | b >> 2;
            d[i] = b | g << 8 | r << 16;
        }
    }
    FB_WUNLOCK(c);
    return true;
}

/* Cursor pseudo-encoding: x,y = hotspot; pixels then 1-bit mask (MSB first). */
bool rfb_dec_cursor(rfb_client *c, int x, int y, int w, int h)
{
    size_t npx = (size_t)w * h, maskrow = (size_t)(w + 7) / 8, need = npx * 4 + maskrow * h;
    rfb_event *ev;
    u8 *buf;

    if (w > RFB_MAX_CURSOR_DIM || h > RFB_MAX_CURSOR_DIM) return rfb_fail(c, "Cursore troppo grande");
    buf = rfb_scratch(c, need ? need : 1);
    if (!buf || !rfb_read(c, buf, need)) return false;
    ev = calloc(1, sizeof *ev);
    if (!ev) return true;
    ev->type = RFB_EV_CURSOR;
    ev->cursor = calloc(1, sizeof *ev->cursor);
    if (!ev->cursor) { free(ev); return true; }
    ev->cursor->w = w; ev->cursor->h = h;
    ev->cursor->hot_x = MIN(x, MAX(w - 1, 0));
    ev->cursor->hot_y = MIN(y, MAX(h - 1, 0));
    if (npx) {
        const u8 *mask = buf + npx * 4;
        ev->cursor->bgra = malloc(npx * 4);
        if (!ev->cursor->bgra) { rfb_event_free(ev); return true; }
        for (int j = 0; j < h; j++)
            for (int i = 0; i < w; i++) {
                bool on = (mask[(size_t)j * maskrow + (size_t)(i >> 3)] >> (7 - (i & 7))) & 1;
                u32 pix = px32(buf + ((size_t)j * w + i) * 4) & 0x00FFFFFFu;
                ev->cursor->bgra[(size_t)j * w + i] = on ? (pix | 0xFF000000u) : 0;
            }
    }
    rfb_post(c, ev);
    return true;
}
