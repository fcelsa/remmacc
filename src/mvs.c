/*
 * Apple adaptive codec (RFB encoding 1011 / "MVS") decoder.
 *
 * C port of src/Vesper.Core/Rfb/Decoders/MvsDecoder.cs from the Vesper project
 * (https://github.com/Totaie/Vesper, MIT License), which states it is ported from
 * ard-rs (crates/ard-core/src/mvs.rs, MIT OR Apache-2.0). See THIRD-PARTY-NOTICES.md.
 *
 * Differences from the original: ops are applied immediately in order instead of being
 * batched (same visible result: copies see earlier tiles, quantisation tables only change
 * between rects), and every bit-reader underflow is reported instead of thrown.
 * Signed arithmetic relies on -fwrapv (32-bit wrapping, as the C# 'unchecked' code).
 */
#include "mvs.h"

#define CACHE_LAST   64999
#define CACHE_BYTES  192          /* 64 luma + 64 Cb + 64 Cr, signed bytes */
#define RICE_LEN     66           /* 64 luma + Cb DC + Cr DC */

#define WHITE 0xFFFFFFFFu
#define BLACK 0xFF000000u

static const u8 k_zigzag[64] = {
    0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5, 12, 19, 26, 33, 40, 48, 41, 34, 27, 20,
    13, 6, 7, 14, 21, 28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51, 58, 59,
    52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63,
};

static const u16 k_def_luma[64] = {
    0x10, 0x0b, 0x0b, 0x0e, 0x18, 0x16, 0x18, 0x21, 0x0b, 0x0c, 0x0b, 0x0b, 0x1a, 0x12, 0x13, 0x17,
    0x0d, 0x0d, 0x0e, 0x18, 0x14, 0x15, 0x16, 0x1c, 0x0d, 0x11, 0x0e, 0x15, 0x17, 0x19, 0x22, 0x22,
    0x11, 0x16, 0x12, 0x19, 0x1f, 0x20, 0x22, 0x2c, 0x18, 0x14, 0x11, 0x1b, 0x23, 0x28, 0x2c, 0x36,
    0x1e, 0x23, 0x1c, 0x1e, 0x22, 0x2c, 0x36, 0x40, 0x23, 0x1e, 0x21, 0x26, 0x2d, 0x37, 0x41, 0x4b,
};

static const u16 k_def_chroma[64] = {
    0x13, 0x13, 0x18, 0x2f, 0x4c, 0x63, 0x63, 0x63, 0x13, 0x15, 0x1a, 0x42, 0x63, 0x63, 0x63, 0x63,
    0x18, 0x1a, 0x38, 0x63, 0x63, 0x63, 0x63, 0x63, 0x2f, 0x42, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63,
    0x4c, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63,
    0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63,
};

/* JPEG Annex K luminance AC Huffman table (counts per length 1..16, then values). */
static const u8 k_ac_bits[17] = { 0x00, 0x00, 0x02, 0x01, 0x03, 0x03, 0x02, 0x04, 0x03,
                                  0x05, 0x05, 0x04, 0x04, 0x00, 0x00, 0x01, 0x7d };
static const u8 k_ac_vals[162] = {
    0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07,
    0x22, 0x71, 0x14, 0x32, 0x81, 0x91, 0xa1, 0x08, 0x23, 0x42, 0xb1, 0xc1, 0x15, 0x52, 0xd1, 0xf0,
    0x24, 0x33, 0x62, 0x72, 0x82, 0x09, 0x0a, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x25, 0x26, 0x27, 0x28,
    0x29, 0x2a, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49,
    0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69,
    0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89,
    0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7,
    0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4, 0xc5,
    0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe1, 0xe2,
    0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8,
    0xf9, 0xfa,
};

struct mvs_state {
    u16 qluma[64], qchroma[64];
    int width, height, tiles_wide, tile_count;
    int *generation, *copy_source;
    u8 *baseline_count;
    int16_t *baseline;               /* RICE_LEN per tile */
    int generation_counter;
    int8_t *cache;                   /* (CACHE_LAST + 1) * CACHE_BYTES, grown lazily */
    size_t cache_entries;
    int cache_write, cache_insertions, last_ref;
};

/* ---------- colour ---------- */

static int g_red_cr[256], g_blue_cb[256], g_green_cb[256], g_green_cr[256];
static INIT_ONCE g_tables_once = INIT_ONCE_STATIC_INIT;

static BOOL CALLBACK build_tables(PINIT_ONCE o, PVOID p, PVOID *c)
{
    (void)o; (void)p; (void)c;
    for (int i = 0; i < 256; i++) {
        int v = i - 128;
        g_red_cr[i] = (91881 * v + 32768) >> 16;
        g_blue_cb[i] = (116130 * v + 32768) >> 16;
        g_green_cb[i] = -22554 * v;
        g_green_cr[i] = -46802 * v;
    }
    return TRUE;
}

static inline int clamp255(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }

u32 mvs_ycbcr(int y, int cb, int cr)
{
    int r = clamp255(y + g_red_cr[cr & 0xff]);
    int g = clamp255(y + ((32768 + g_green_cb[cb & 0xff] + g_green_cr[cr & 0xff]) >> 16));
    int b = clamp255(y + g_blue_cb[cb & 0xff]);
    return (u32)b | (u32)g << 8 | (u32)r << 16 | 0xFF000000u;
}

static inline u32 bgrx(u8 r, u8 g, u8 b) { return (u32)b | (u32)g << 8 | (u32)r << 16 | 0xFF000000u; }

static inline int dc_sample(int16_t c, u16 q) { return clamp255(((c * q + 4) >> 3) + 128); }

/* ---------- libjpeg jpeg_idct_islow (CONST_BITS 13, PASS1_BITS 2) ---------- */

#define F0_298631336 2446
#define F0_390180644 3196
#define F0_541196100 4433
#define F0_765366865 6270
#define F0_899976223 7373
#define F1_175875602 9633
#define F1_501321110 12299
#define F1_847759065 15137
#define F1_961570560 16069
#define F2_053119869 16819
#define F2_562915447 20995
#define F3_072711026 25172

static inline void idct_pass(int i0, int i1, int i2, int i3, int i4, int i5, int i6, int i7, int o[8])
{
    int z1 = (i2 + i6) * F0_541196100;
    int tmp2 = z1 + i6 * -F1_847759065;
    int tmp3 = z1 + i2 * F0_765366865;
    int tmp0 = (i0 + i4) * 8192;
    int tmp1 = (i0 - i4) * 8192;
    int tmp10 = tmp0 + tmp3, tmp13 = tmp0 - tmp3, tmp11 = tmp1 + tmp2, tmp12 = tmp1 - tmp2;
    int a1 = i7 + i1, a2 = i5 + i3, a3 = i7 + i3, a4 = i5 + i1;
    int z5 = (a3 + a4) * F1_175875602;
    int odd0 = i7 * F0_298631336, odd1 = i5 * F2_053119869, odd2 = i3 * F3_072711026, odd3 = i1 * F1_501321110;
    a1 *= -F0_899976223;
    a2 *= -F2_562915447;
    a3 = a3 * -F1_961570560 + z5;
    a4 = a4 * -F0_390180644 + z5;
    odd0 += a1 + a3;
    odd1 += a2 + a4;
    odd2 += a2 + a3;
    odd3 += a1 + a4;
    o[0] = tmp10 + odd3; o[1] = tmp11 + odd2; o[2] = tmp12 + odd1; o[3] = tmp13 + odd0;
    o[4] = tmp13 - odd0; o[5] = tmp12 - odd1; o[6] = tmp11 - odd2; o[7] = tmp10 - odd3;
}

void mvs_idct(const int16_t *c, const u16 *q, int *out)
{
    int ws[64], o[8];
    bool dc_only = true;
    for (int i = 1; i < 64 && dc_only; i++) dc_only = c[i] == 0;
    if (dc_only) {
        int v = clamp255(((((c[0] * q[0]) * 4) + 16) >> 5) + 128);
        for (int i = 0; i < 64; i++) out[i] = v;
        return;
    }
    for (int x = 0; x < 8; x++) {
        int d[8];
        for (int k = 0; k < 8; k++) d[k] = c[k * 8 + x] * q[k * 8 + x];
        if ((d[1] | d[2] | d[3] | d[4] | d[5] | d[6] | d[7]) == 0) {
            for (int k = 0; k < 8; k++) ws[k * 8 + x] = d[0] * 4;
            continue;
        }
        idct_pass(d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7], o);
        for (int k = 0; k < 8; k++) ws[k * 8 + x] = (o[k] + 1024) >> 11;
    }
    for (int y = 0; y < 8; y++) {
        const int *r = ws + y * 8;
        int *d = out + y * 8;
        if ((r[1] | r[2] | r[3] | r[4] | r[5] | r[6] | r[7]) == 0) {
            int v = clamp255(((r[0] + 16) >> 5) + 128);
            for (int k = 0; k < 8; k++) d[k] = v;
            continue;
        }
        idct_pass(r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7], o);
        for (int k = 0; k < 8; k++) d[k] = clamp255(((o[k] + 131072) >> 18) + 128);
    }
}

/* ---------- MSB-first bit reader ---------- */

typedef struct bits_t {
    const u8 *d;
    size_t n, next;
    u64 buf;
    int cnt;
    bool err;
} bits_t;

static void b_init(bits_t *b, const u8 *d, size_t n)
{
    memset(b, 0, sizeof *b);
    b->d = d;
    b->n = n;
}

static inline void b_refill(bits_t *b)
{
    while (b->cnt <= 56 && b->next < b->n) {
        b->buf |= (u64)b->d[b->next++] << (56 - b->cnt);
        b->cnt += 8;
    }
}

static inline u32 b_read(bits_t *b, int n)
{
    u32 v;
    if (n == 0) return 0;
    if (b->cnt < n) {
        b_refill(b);
        if (b->cnt < n) { b->err = true; b->buf = 0; b->cnt = 0; return 0; }
    }
    v = (u32)(b->buf >> (64 - n));
    b->buf <<= n;
    b->cnt -= n;
    return v;
}

static int b_ones(bits_t *b, int max)
{
    int total = 0;
    for (;;) {
        u64 inv;
        int lz, ones;
        if (b->cnt == 0) {
            b_refill(b);
            if (b->cnt == 0) { b->err = true; return 0; }
        }
        inv = ~b->buf;
        lz = inv ? __builtin_clzll(inv) : 64;
        ones = MIN(lz, b->cnt);
        total += ones;
        if (total > max) { b->err = true; return 0; }
        if (ones < b->cnt) {
            int used = ones + 1;
            b->buf = used == 64 ? 0 : b->buf << used;
            b->cnt -= used;
            return total;
        }
        b->buf = 0;
        b->cnt = 0;
    }
}

static u32 b_repeat(bits_t *b)
{
    u32 s, value = 0;
    if (b_read(b, 1) == 0) return 0;
    s = b_read(b, 4);
    if (s != 15) return s + 1;
    for (int shift = 0; shift <= 14; shift += 7) {
        u32 group = b_read(b, 8);
        value |= (group & 0x7f) << shift;
        if (!(group & 0x80)) break;
    }
    return value + 16;
}

/* ---------- coefficient coding ---------- */

static int16_t dc_rice(bits_t *b)
{
    int prefix = b_ones(b, 39);
    u32 mag, sign, s;
    switch (prefix) {
    case 0:
        if (b_read(b, 1) == 0) return 0;
        mag = 1;
        sign = b_read(b, 1);
        break;
    case 1: s = b_read(b, 2); mag = 2 + (s >> 1); sign = s & 1; break;
    case 2: s = b_read(b, 3); mag = 4 + (s >> 1); sign = s & 1; break;
    default: s = b_read(b, 4); mag = (u32)(prefix * 8 - 16) + (s >> 1); sign = s & 1; break;
    }
    return sign == 0 ? (int16_t)mag : (int16_t)-(int16_t)mag;
}

static inline int coef_shift(int scan, int limit)
{
    return limit > 14 ? (scan < limit ? 1 : 3) : (scan < limit ? 3 : 4);
}

static bool ac_rice(bits_t *b, int16_t *luma, int limit)
{
    int scan = 1;
    while (scan < 64 && !b->err) {
        if (b_read(b, 1) != 0) {
            bool compact = scan < 6;
            int prefix = b_ones(b, compact ? 33 : 19);
            u32 mag, sign, s;
            int16_t v;
            if (compact) {
                if (prefix < 4) { s = b_read(b, 3); mag = (u32)(prefix * 4 + 2) + (s >> 1); }
                else { s = b_read(b, 4); mag = (u32)(prefix * 8 - 14) + (s >> 1); }
            } else if (prefix == 0) { s = b_read(b, 2); mag = 2 + (s >> 1); }
            else if (prefix == 1) { s = b_read(b, 3); mag = 4 + (s >> 1); }
            else { s = b_read(b, 4); mag = (u32)(prefix * 8 - 8) + (s >> 1); }
            sign = s & 1;
            v = (int16_t)(mag << coef_shift(scan, limit));
            luma[k_zigzag[scan]] = sign == 0 ? v : (int16_t)-v;
            scan++;
            continue;
        }
        switch (b_read(b, 2)) {
        case 0: scan++; break;
        case 2: luma[k_zigzag[scan]] = (int16_t)(1 << coef_shift(scan, limit)); scan++; break;
        case 3: luma[k_zigzag[scan]] = (int16_t)-(1 << coef_shift(scan, limit)); scan++; break;
        default: {
            u32 first, skip;
            if (b_read(b, 1) == 0) return true;      /* end of block */
            first = b_read(b, 2);
            skip = first + 3;
            if (first == 3) {
                u32 ext;
                do { ext = b_read(b, 3); skip += ext; } while (ext == 7 && !b->err && skip < 64);
            }
            if (scan + (int)skip > 64) return false;
            scan += (int)skip;
            break;
        }
        }
    }
    return !b->err;
}

static inline int16_t predict_chroma_dc(int16_t pred, int16_t delta)
{
    return (int16_t)((pred / 2 - delta) * 2);
}

/* Returns the AC limit used, or -1 on error. */
static int rice_block(bits_t *b, int16_t *cur, const int16_t *prev, int luma_limit, int chroma_limit)
{
    u32 mode;
    int16_t pl = prev ? prev[0] : 0, pcb = prev ? prev[64] : 0, pcr = prev ? prev[65] : 0;
    int limit;
    memset(cur, 0, 64 * sizeof *cur);
    mode = b_read(b, 2);
    if (mode & 2) {
        cur[64] = pcb;
        cur[65] = pcr;
    } else {
        int16_t d1 = dc_rice(b), d2;
        cur[64] = predict_chroma_dc(pcb, d1);
        d2 = dc_rice(b);
        cur[65] = predict_chroma_dc(pcr, d2);
    }
    cur[0] = (int16_t)(pl - dc_rice(b));
    limit = (mode & 1) ? chroma_limit : luma_limit;
    if (!ac_rice(b, cur, limit)) return -1;
    return limit;
}

static int ac_symbol(bits_t *b)
{
    int code = 0, first = 0, index = 0;
    for (int len = 1; len <= 16; len++) {
        int count = k_ac_bits[len];
        code = (code << 1) | (int)b_read(b, 1);
        if (b->err) return -1;
        if (code - first < count) return k_ac_vals[index + code - first];
        index += count;
        first = (first + count) << 1;
    }
    return -1;
}

static bool huffman_ac(bits_t *b, int16_t *comp, int limit)
{
    int scan = 1;
    while (scan <= limit) {
        int sym = ac_symbol(b), run, size, enc, val;
        if (sym < 0) return false;
        run = sym >> 4;
        size = sym & 15;
        if (size == 0) {
            if (run != 15) break;
            scan += 16;
            continue;
        }
        scan += run;
        if (scan >= 80) return false;
        enc = (int)b_read(b, size);
        val = enc < (1 << (size - 1)) ? enc + 1 - (1 << size) : enc;
        comp[scan < 64 ? k_zigzag[scan] : 63] = (int16_t)val;
        scan++;
    }
    return !b->err;
}

static inline int8_t signed_delta(int8_t old, u32 mag)
{
    return old < 0 ? (int8_t)(old - (int8_t)mag) : (int8_t)(old + (int8_t)mag);
}

static int16_t one_step_dc(bits_t *b, int8_t old)
{
    bool changes = b_read(b, 1) != 0;
    if (old == 0) {
        if (!changes) return 0;
        return b_read(b, 1) == 0 ? 1 : -1;
    }
    if (!changes) return old;
    return old < 0 ? (int8_t)(old - 1) : (int8_t)(old + 1);
}

static bool differential(mvs_state *m, bits_t *b, int tile, int luma_limit, int chroma_limit, int16_t *coef)
{
    const int16_t *base = m->baseline + (size_t)tile * RICE_LEN;
    int old_count = m->baseline_count[tile], new_count, shared;
    int8_t old[64], val[64];
    if (old_count > 64) return false;
    new_count = (int)b_read(b, 6) + 1;
    for (int s = 0; s < 64; s++) old[s] = (int8_t)base[k_zigzag[s]];
    memset(val, 0, sizeof val);
    val[0] = old[0];
    shared = MIN(old_count, new_count);
    if (old_count < 15) {
        for (int s = 1; s < shared; s++)
            val[s] = old[s] == 0 ? (int8_t)dc_rice(b) : signed_delta(old[s], b_read(b, 3));
        for (int s = old_count; s < new_count; s++)
            val[s] = old[s] == 0 ? (int8_t)dc_rice(b) : signed_delta(old[s], b_read(b, 4));
    } else {
        for (int s = 1; s < shared; s++)
            val[s] = old[s] == 0 ? (b_read(b, 1) == 0 ? 0 : b_read(b, 1) == 0 ? 1 : -1)
                                 : signed_delta(old[s], b_read(b, 1));
        for (int s = old_count; s < new_count; s++)
            val[s] = old[s] == 0 ? (int8_t)dc_rice(b) : signed_delta(old[s], b_read(b, 3));
    }
    memset(coef, 0, CACHE_BYTES * sizeof *coef);
    for (int s = 0; s < new_count; s++) coef[k_zigzag[s]] = val[s];
    /* Chroma: Cr first, and Cr's AC runs to the luma limit. */
    coef[128] = one_step_dc(b, (int8_t)base[65]);
    if (!huffman_ac(b, coef + 128, luma_limit)) return false;
    coef[64] = one_step_dc(b, (int8_t)base[64]);
    if (!huffman_ac(b, coef + 64, chroma_limit)) return false;
    return !b->err;
}

/* ---------- cache ---------- */

static inline int next_cache_index(int i) { return i == CACHE_LAST ? 1 : i + 1; }

static bool cache_insert(mvs_state *m, const int16_t *coef)
{
    int idx = next_cache_index(m->cache_write);
    int8_t *slot;
    if ((size_t)idx + 1 > m->cache_entries) {
        size_t ne = MIN((size_t)CACHE_LAST + 1, MAX((size_t)idx + 1, m->cache_entries * 2 + 1024));
        int8_t *nc = realloc(m->cache, ne * CACHE_BYTES);
        if (!nc) return false;
        memset(nc + m->cache_entries * CACHE_BYTES, 0, (ne - m->cache_entries) * CACHE_BYTES);
        m->cache = nc;
        m->cache_entries = ne;
    }
    m->cache_write = idx;
    m->cache_insertions++;
    slot = m->cache + (size_t)idx * CACHE_BYTES;
    for (int i = 0; i < 64; i++) slot[i] = (int8_t)coef[i];
    memset(slot + 64, 0, 128);
    for (int s = 0; s < 20; s++) slot[64 + k_zigzag[s]] = (int8_t)coef[64 + k_zigzag[s]];
    for (int s = 0; s < 15; s++) slot[128 + k_zigzag[s]] = (int8_t)coef[128 + k_zigzag[s]];
    return true;
}

static const int8_t *cache_get(mvs_state *m, int idx)
{
    if (idx <= 0 || idx > CACHE_LAST || idx > m->cache_insertions || (size_t)idx + 1 > m->cache_entries) return NULL;
    m->last_ref = idx;
    return m->cache + (size_t)idx * CACHE_BYTES;
}

/* ---------- tile output ---------- */

typedef struct out_t { u32 *fb; int stride, fb_w, fb_h; } out_t;

static void put_fill(const out_t *o, int x, int y, int w, int h, u32 c)
{
    for (int r = 0; r < h; r++) {
        u32 *d = o->fb + (size_t)(y + r) * o->stride + x;
        for (int i = 0; i < w; i++) d[i] = c;
    }
}

static void put_pixels(const out_t *o, int x, int y, int w, int h, const u32 *px)
{
    for (int r = 0; r < h; r++) memcpy(o->fb + (size_t)(y + r) * o->stride + x, px + r * 8, (size_t)w * 4);
}

static void put_copy(const mvs_state *m, const out_t *o, int src, int x, int y, int w, int h)
{
    int sx = src % m->tiles_wide * 8, sy = src / m->tiles_wide * 8;
    int cw = MIN(w, o->fb_w - sx), ch = MIN(h, o->fb_h - sy);
    for (int r = 0; r < ch; r++)
        memmove(o->fb + (size_t)(y + r) * o->stride + x, o->fb + (size_t)(sy + r) * o->stride + sx, (size_t)MAX(cw, 0) * 4);
}

static void render_rice(const mvs_state *m, const out_t *o, const int16_t *c, int x, int y, int w, int h)
{
    int luma[64];
    u32 px[64];
    int cb = dc_sample(c[64], m->qchroma[0]), cr = dc_sample(c[65], m->qchroma[0]);
    mvs_idct(c, m->qluma, luma);
    for (int i = 0; i < 64; i++) px[i] = mvs_ycbcr(luma[i], cb, cr);
    put_pixels(o, x, y, w, h, px);
}

static void render_dct(const mvs_state *m, const out_t *o, const int16_t *c, int x, int y, int w, int h)
{
    int luma[64], cbs[64], crs[64];
    u32 px[64];
    mvs_idct(c, m->qluma, luma);
    mvs_idct(c + 64, m->qchroma, cbs);
    mvs_idct(c + 128, m->qchroma, crs);
    for (int i = 0; i < 64; i++) px[i] = mvs_ycbcr(luma[i], cbs[i], crs[i]);
    put_pixels(o, x, y, w, h, px);
}

static void render_cached(const mvs_state *m, const out_t *o, const int8_t *slot, int x, int y, int w, int h)
{
    int16_t c[CACHE_BYTES];
    for (int i = 0; i < CACHE_BYTES; i++) c[i] = slot[i];
    render_dct(m, o, c, x, y, w, h);
}

static void bilevel(bits_t *b, const out_t *o, int x, int y, int w, int h, u32 uniform, u32 zero, u32 one)
{
    u32 rows = b_read(b, 8);
    u32 px[64];
    for (int r = 0; r < 8; r++) {
        bool uni = (rows & (0x80u >> r)) != 0;
        u32 mask = uni ? 0 : b_read(b, 8);
        for (int cidx = 0; cidx < 8; cidx++)
            px[r * 8 + cidx] = uni ? uniform : ((mask & (0x80u >> cidx)) ? one : zero);
    }
    put_pixels(o, x, y, w, h, px);
}

static u32 read_colour(bits_t *b)
{
    int y = (int)b_read(b, 8);
    int cb = (int)b_read(b, 6) * 4;
    int cr = (int)b_read(b, 6) * 4;
    return mvs_ycbcr(y, cb, cr);
}

/* ---------- passes ---------- */

static bool ensure_tiles(mvs_state *m, int fb_w, int fb_h)
{
    size_t n;
    if (fb_w == m->width && fb_h == m->height && m->generation) return true;
    free(m->generation); free(m->copy_source); free(m->baseline_count); free(m->baseline);
    m->generation = NULL; m->copy_source = NULL; m->baseline_count = NULL; m->baseline = NULL;
    m->width = fb_w;
    m->height = fb_h;
    m->tiles_wide = (fb_w + 7) / 8;
    m->tile_count = m->tiles_wide * ((fb_h + 7) / 8);
    n = (size_t)m->tile_count;
    m->generation = calloc(n, sizeof(int));
    m->copy_source = malloc(n * sizeof(int));
    m->baseline_count = calloc(n, 1);
    m->baseline = calloc(n * RICE_LEN, sizeof(int16_t));
    if (!m->generation || !m->copy_source || !m->baseline_count || !m->baseline) { m->width = m->height = 0; return false; }
    for (size_t i = 0; i < n; i++) m->copy_source[i] = -1;
    m->generation_counter = 0;
    return true;
}

static const char *base_pass(mvs_state *m, const out_t *o, const u8 *body, size_t len, int rx, int ry, int rw, int rh)
{
    bits_t cmd, ops;
    size_t sec;
    int tiles_wide, total, luma_limit, chroma_limit, generation, prev_block = -1, prev_limit = 0;
    int tile = 0, lx = 0, ly = 0;
    u32 first_colour = WHITE, second_colour = bgrx(0xB5, 0xD5, 0xFE), solid_colour = BLACK;
    int16_t blocks[2 * RICE_LEN];

    if (len < 6) return "base pass troncato";
    sec = ((size_t)body[3] << 16) | ((size_t)body[4] << 8) | body[5];
    if (sec < 6 || sec > len) return "offset operandi fuori dal blocco";
    b_init(&cmd, body + 6, sec - 6);
    b_init(&ops, body + sec, len - sec);
    b_read(&cmd, 1);                       /* initial state bit, skipped by Apple's decoder */

    tiles_wide = (rw + 7) / 8;
    total = tiles_wide * ((rh + 7) / 8);
    luma_limit = body[1];
    chroma_limit = body[2];
    generation = ++m->generation_counter;

    while (tile < total) {
        int command = (int)b_read(&cmd, 3);
        long run = (long)b_repeat(&cmd) + 1;
        if (cmd.err || ops.err) return "dati del codec adattivo finiti in anticipo";
        if (tile + run > total) return "sequenza oltre il rettangolo";
        for (long i = 0; i < run; i++, tile++, lx += 8) {
            int w, h, x, y, global, copy_src = -1;
            if (lx >= rw) { lx = 0; ly += 8; }
            w = MIN(8, rw - lx);
            h = MIN(8, rh - ly);
            x = rx + lx;
            y = ry + ly;
            global = y / 8 * m->tiles_wide + x / 8;
            if ((unsigned)global >= (unsigned)m->tile_count) return "tile fuori schermo";
            switch (command) {
            case 0:
                put_fill(o, x, y, w, h, WHITE);
                break;
            case 1:
                copy_src = global - 1;
                if (copy_src >= 0) put_copy(m, o, copy_src, x, y, w, h);
                break;
            case 2:
                copy_src = global - m->tiles_wide;
                if (copy_src >= 0) put_copy(m, o, copy_src, x, y, w, h);
                else copy_src = -1;
                break;
            case 3:
                bilevel(&ops, o, x, y, w, h, WHITE, BLACK, WHITE);
                break;
            case 4:
                if (b_read(&ops, 1) != 0) {
                    if (b_read(&ops, 1) == 0) {
                        first_colour = read_colour(&ops);
                        second_colour = read_colour(&ops);
                    }
                    bilevel(&ops, o, x, y, w, h, first_colour, second_colour, first_colour);
                } else {
                    if (b_read(&ops, 1) == 0) solid_colour = read_colour(&ops);
                    put_fill(o, x, y, w, h, solid_colour);
                }
                break;
            case 5: {
                int block, limit;
                const int16_t *c;
                if (b_read(&ops, 1) != 0) {
                    if (prev_block < 0) return "blocco riusato inesistente";
                    block = prev_block;
                    limit = prev_limit;
                } else {
                    block = prev_block == 0 ? 1 : 0;
                    limit = rice_block(&ops, blocks + block * RICE_LEN,
                                       prev_block < 0 ? NULL : blocks + prev_block * RICE_LEN, luma_limit, chroma_limit);
                    if (limit < 0) return "blocco DCT non valido";
                }
                prev_block = block;
                prev_limit = limit;
                c = blocks + block * RICE_LEN;
                render_rice(m, o, c, x, y, w, h);
                memcpy(m->baseline + (size_t)global * RICE_LEN, c, RICE_LEN * sizeof(int16_t));
                m->baseline_count[global] = (u8)MIN(limit, 255);
                break;
            }
            case 6:
            case 7: {
                int idx = command == 6 ? (int)(b_read(&ops, 8) << 8 | b_read(&ops, 8)) : next_cache_index(m->last_ref);
                const int8_t *slot = cache_get(m, idx);
                if (slot) render_cached(m, o, slot, x, y, w, h);
                break;
            }
            default:
                break;
            }
            if (ops.err) return "operandi del codec adattivo finiti in anticipo";
            m->generation[global] = generation;
            m->copy_source[global] = copy_src;
        }
    }
    if (b_read(&cmd, 8) != 0x6d || b_read(&ops, 8) != 0x6d) return "marcatore di fine base pass assente";
    return NULL;
}

static const char *refinement(mvs_state *m, const out_t *o, const u8 *body, size_t len, int rx, int ry, int rw, int rh)
{
    bits_t b;
    int luma_limit, chroma_limit, tiles_wide, total;
    int16_t coef[CACHE_BYTES];
    if (len < 3) return "refinement troncato";
    b_init(&b, body + 3, len - 3);
    luma_limit = MIN(body[1], 64);
    chroma_limit = MIN(body[2], 64);
    tiles_wide = (rw + 7) / 8;
    total = tiles_wide * ((rh + 7) / 8);
    for (int tile = 0; tile < total; tile++) {
        int lx = tile % tiles_wide * 8, ly = tile / tiles_wide * 8;
        int w = MIN(8, rw - lx), h = MIN(8, rh - ly), x = rx + lx, y = ry + ly;
        int global = y / 8 * m->tiles_wide + x / 8;
        if ((unsigned)global >= (unsigned)m->tile_count) return "tile fuori schermo";
        switch (b_read(&b, 2)) {
        case 0:
            break;
        case 1:
            if (!differential(m, &b, global, luma_limit, chroma_limit, coef)) return "refinement non valido";
            render_dct(m, o, coef, x, y, w, h);
            if (!cache_insert(m, coef)) return "memoria insufficiente per la cache";
            break;
        case 2: {
            int src = m->copy_source[global];
            if (src >= 0 && m->generation[src] == m->generation[global]) put_copy(m, o, src, x, y, w, h);
            break;
        }
        case 3: {
            int idx = b_read(&b, 1) != 0 ? next_cache_index(m->last_ref) : (int)(b_read(&b, 8) << 8 | b_read(&b, 8));
            const int8_t *slot = cache_get(m, idx);
            if (slot) render_cached(m, o, slot, x, y, w, h);
            break;
        }
        }
        if (b.err) return "dati del refinement finiti in anticipo";
    }
    if (b_read(&b, 8) != 0x6d || b_read(&b, 8) != 0x76 || b_read(&b, 8) != 0x73) return "marcatore \"mvs\" assente";
    return NULL;
}

/* ---------- public ---------- */

mvs_state *mvs_create(void)
{
    mvs_state *m = calloc(1, sizeof *m);
    InitOnceExecuteOnce(&g_tables_once, build_tables, NULL, NULL);
    if (!m) return NULL;
    memcpy(m->qluma, k_def_luma, sizeof m->qluma);
    memcpy(m->qchroma, k_def_chroma, sizeof m->qchroma);
    return m;
}

void mvs_destroy(mvs_state *m)
{
    if (!m) return;
    free(m->generation); free(m->copy_source); free(m->baseline_count); free(m->baseline);
    free(m->cache);
    free(m);
}

const char *mvs_decode(mvs_state *m, const u8 *body, size_t len, u32 *fb, int fb_w, int fb_h,
                       int x, int y, int w, int h)
{
    out_t o = { fb, fb_w, fb_w, fb_h };
    if (len == 0) return "rettangolo vuoto";
    switch (body[0]) {
    case 2:
        if (len != 129) return "tabelle di quantizzazione di dimensione errata";
        for (int i = 0; i < 64; i++) {
            m->qluma[i] = body[1 + i];
            m->qchroma[i] = body[65 + i];
        }
        return NULL;
    case 0:
    case 1:
        if (w <= 0 || h <= 0) return "immagine in un rettangolo vuoto";
        if (!ensure_tiles(m, fb_w, fb_h)) return "memoria insufficiente";
        return body[0] == 0 ? base_pass(m, &o, body, len, x, y, w, h) : refinement(m, &o, body, len, x, y, w, h);
    default:
        return "tipo di aggiornamento sconosciuto";
    }
}
