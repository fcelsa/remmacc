#include "inflate.h"

#define WINDOW 32768u

static const u16 lbase[29] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
                               35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258 };
static const u8 lext[29] = { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
                             2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0 };
static const u16 dbase[30] = { 1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129,
                               193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097,
                               6145, 8193, 12289, 16385, 24577 };
static const u8 dext[30] = { 0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6,
                             6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13 };
static const u8 clorder[19] = { 16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15 };

/* Fixed Huffman tables, built once per inflater (cheap, avoids global init races). */
typedef struct fixed_tables { inf_huff lit, dist; bool built; } fixed_tables;
static fixed_tables g_fixed;
static INIT_ONCE g_fixed_once = INIT_ONCE_STATIC_INIT;

typedef struct br {
    const u8 *in;
    size_t len, ip;
    u64 bb;
    unsigned bc;
} br;

static inline void br_refill(br *b)
{
    while (b->bc <= 56 && b->ip < b->len) {
        b->bb |= (u64)b->in[b->ip++] << b->bc;
        b->bc += 8;
    }
}

static inline bool br_bits(br *b, unsigned n, u32 *v)
{
    if (b->bc < n) {
        br_refill(b);
        if (b->bc < n) return false;
    }
    *v = (u32)(b->bb & ((1ull << n) - 1));
    b->bb >>= n;
    b->bc -= n;
    return true;
}

static bool huff_build(inf_huff *h, const u8 *lens, int n)
{
    u16 offs[16];
    int left = 1, len, sym, k = 0;
    u32 code = 0;

    memset(h->count, 0, sizeof h->count);
    memset(h->fast, 0, sizeof h->fast);
    for (sym = 0; sym < n; sym++) h->count[lens[sym]]++;
    if (h->count[0] == n) return true; /* empty code: any use fails at decode time */
    for (len = 1; len < 16; len++) {
        left <<= 1;
        left -= h->count[len];
        if (left < 0) return false; /* over-subscribed */
    }
    offs[1] = 0;
    for (len = 1; len < 15; len++) offs[len + 1] = (u16)(offs[len] + h->count[len]);
    for (sym = 0; sym < n; sym++)
        if (lens[sym]) h->symbol[offs[lens[sym]]++] = (u16)sym;

    for (len = 1; len <= INF_FAST_BITS; len++) {
        for (int j = 0; j < h->count[len]; j++, k++) {
            u32 rev = 0, c = code;
            for (int i = 0; i < len; i++) { rev = (rev << 1) | (c & 1); c >>= 1; }
            for (u32 f = rev; f < (1u << INF_FAST_BITS); f += (1u << len))
                h->fast[f] = (u16)(h->symbol[k] | (len << 9));
            code++;
        }
        code <<= 1;
    }
    return true;
}

static inline int huff_decode(br *b, const inf_huff *h)
{
    u16 e;
    int code = 0, first = 0, index = 0;

    if (b->bc < 15) br_refill(b);
    e = h->fast[b->bb & ((1u << INF_FAST_BITS) - 1)];
    if (e) {
        unsigned l = e >> 9;
        if (l > b->bc) return -1;
        b->bb >>= l;
        b->bc -= l;
        return e & 511;
    }
    for (int len = 1; len < 16; len++) {
        int count;
        if (b->bc == 0) return -1;
        code |= (int)(b->bb & 1);
        b->bb >>= 1;
        b->bc--;
        count = h->count[len];
        if (code - count < first) return h->symbol[index + (code - first)];
        index += count;
        first += count;
        first <<= 1;
        code <<= 1;
    }
    return -1;
}

static BOOL CALLBACK build_fixed(PINIT_ONCE once, PVOID p, PVOID *ctx)
{
    u8 lens[288];
    int i;
    (void)once; (void)p; (void)ctx;
    for (i = 0; i < 144; i++) lens[i] = 8;
    for (; i < 256; i++) lens[i] = 9;
    for (; i < 280; i++) lens[i] = 7;
    for (; i < 288; i++) lens[i] = 8;
    huff_build(&g_fixed.lit, lens, 288);
    for (i = 0; i < 30; i++) lens[i] = 5;
    huff_build(&g_fixed.dist, lens, 30);
    g_fixed.built = true;
    return TRUE;
}

void inflater_init(inflater *z)
{
    memset(z, 0, sizeof *z);
    InitOnceExecuteOnce(&g_fixed_once, build_fixed, NULL, NULL);
}

void inflater_reset(inflater *z)
{
    z->pos = z->hist = 0;
    z->header_done = z->stream_end = false;
    z->bitbuf = 0;
    z->bitcnt = 0;
}

void inflater_free(inflater *z)
{
    free(z->buf);
    memset(z, 0, sizeof *z);
}

static bool reserve(inflater *z, size_t need, size_t limit)
{
    size_t want, nc;
    u8 *nb;
    if (z->pos + need <= z->cap) return true;
    want = z->pos + need;
    if (want > limit) return false;
    nc = z->cap ? z->cap : (256u << 10);
    while (nc < want) nc *= 2;
    if (nc > limit) nc = limit;
    nb = realloc(z->buf, nc);
    if (!nb) return false;
    z->buf = nb;
    z->cap = nc;
    return true;
}

static bool codes(inflater *z, br *b, const inf_huff *lit, const inf_huff *dist, size_t limit,
                  const char **err)
{
    for (;;) {
        int sym = huff_decode(b, lit);
        if (sym < 0) { *err = "codice huffman non valido o dati troncati"; return false; }
        if (sym < 256) {
            if (z->pos >= z->cap && !reserve(z, 1, limit)) { *err = "output oltre il limite"; return false; }
            z->buf[z->pos++] = (u8)sym;
        } else if (sym == 256) {
            return true;
        } else {
            u32 e, len, d;
            int ds;
            sym -= 257;
            if (sym >= 29) { *err = "simbolo di lunghezza non valido"; return false; }
            if (!br_bits(b, lext[sym], &e)) { *err = "dati troncati"; return false; }
            len = lbase[sym] + e;
            ds = huff_decode(b, dist);
            if (ds < 0 || ds >= 30) { *err = "simbolo di distanza non valido"; return false; }
            if (!br_bits(b, dext[ds], &e)) { *err = "dati troncati"; return false; }
            d = dbase[ds] + e;
            if (d > z->pos) { *err = "distanza oltre la finestra"; return false; }
            if (!reserve(z, len, limit)) { *err = "output oltre il limite"; return false; }
            {
                u8 *dst = z->buf + z->pos;
                const u8 *src = dst - d;
                if (d >= len) memcpy(dst, src, len);
                else for (u32 i = 0; i < len; i++) dst[i] = src[i];
                z->pos += len;
            }
        }
    }
}

static bool stored(inflater *z, br *b, size_t limit, const char **err)
{
    u32 len, nlen;
    b->bb >>= (b->bc & 7);
    b->bc &= ~7u;
    if (!br_bits(b, 16, &len) || !br_bits(b, 16, &nlen)) { *err = "dati troncati"; return false; }
    if ((len ^ 0xFFFFu) != nlen) { *err = "blocco stored corrotto"; return false; }
    if (!reserve(z, len, limit)) { *err = "output oltre il limite"; return false; }
    while (len && b->bc >= 8) {
        z->buf[z->pos++] = (u8)b->bb;
        b->bb >>= 8;
        b->bc -= 8;
        len--;
    }
    if (len) {
        if (b->len - b->ip < len) { *err = "dati troncati"; return false; }
        memcpy(z->buf + z->pos, b->in + b->ip, len);
        b->ip += len;
        z->pos += len;
    }
    return true;
}

static bool dynamic(inflater *z, br *b, size_t limit, const char **err)
{
    u8 lens[320], cl[19];
    u32 hlit, hdist, hclen, v;
    int i, total;

    if (!br_bits(b, 5, &hlit) || !br_bits(b, 5, &hdist) || !br_bits(b, 4, &hclen)) goto trunc;
    hlit += 257; hdist += 1; hclen += 4;
    if (hlit > 286 || hdist > 30) { *err = "header dinamico non valido"; return false; }
    memset(cl, 0, sizeof cl);
    for (i = 0; i < (int)hclen; i++) {
        if (!br_bits(b, 3, &v)) goto trunc;
        cl[clorder[i]] = (u8)v;
    }
    if (!huff_build(&z->lit, cl, 19)) { *err = "tabella code-length non valida"; return false; }
    total = (int)(hlit + hdist);
    for (i = 0; i < total;) {
        int sym = huff_decode(b, &z->lit), rep;
        u8 val = 0;
        if (sym < 0) goto trunc;
        if (sym < 16) { lens[i++] = (u8)sym; continue; }
        if (sym == 16) {
            if (i == 0) { *err = "ripetizione senza precedente"; return false; }
            val = lens[i - 1];
            if (!br_bits(b, 2, &v)) goto trunc;
            rep = 3 + (int)v;
        } else if (sym == 17) {
            if (!br_bits(b, 3, &v)) goto trunc;
            rep = 3 + (int)v;
        } else {
            if (!br_bits(b, 7, &v)) goto trunc;
            rep = 11 + (int)v;
        }
        if (i + rep > total) { *err = "troppe lunghezze"; return false; }
        while (rep--) lens[i++] = val;
    }
    if (lens[256] == 0) { *err = "manca il codice di fine blocco"; return false; }
    if (!huff_build(&z->lit, lens, (int)hlit) || !huff_build(&z->dist, lens + hlit, (int)hdist)) {
        *err = "tabelle huffman non valide";
        return false;
    }
    return codes(z, b, &z->lit, &z->dist, limit, err);
trunc:
    *err = "dati troncati nell'header dinamico";
    return false;
}

bool inflater_run(inflater *z, const u8 *in, size_t inlen, size_t max_out, const u8 **out,
                  size_t *outlen, const char **err)
{
    br b;
    size_t limit;
    const char *dummy;

    if (!err) err = &dummy;
    *err = NULL;
    /* Keep only the 32K window as history for back-references. */
    if (z->pos > WINDOW) {
        memmove(z->buf, z->buf + z->pos - WINDOW, WINDOW);
        z->pos = WINDOW;
    }
    z->hist = z->pos;
    limit = z->hist + max_out;

    b.in = in; b.len = inlen; b.ip = 0;
    b.bb = z->bitbuf; b.bc = z->bitcnt;

    if (z->stream_end) {
        if (inlen == 0) goto done;
        *err = "dati dopo la fine dello stream";
        return false;
    }
    if (!z->header_done) {
        u32 cmf, flg;
        if (!br_bits(&b, 8, &cmf) || !br_bits(&b, 8, &flg)) { *err = "header zlib troncato"; return false; }
        if ((cmf & 15) != 8 || ((cmf << 8) | flg) % 31 != 0 || (flg & 0x20)) {
            *err = "header zlib non valido";
            return false;
        }
        z->header_done = true;
    }
    for (;;) {
        u32 bfinal, btype;
        bool ok;
        /* A complete block needs at least 10 bits: what is left is carried to the next call. */
        if (b.ip == b.len && b.bc < 10) break;
        if (!br_bits(&b, 1, &bfinal) || !br_bits(&b, 2, &btype)) { *err = "dati troncati"; return false; }
        switch (btype) {
        case 0: ok = stored(z, &b, limit, err); break;
        case 1: ok = codes(z, &b, &g_fixed.lit, &g_fixed.dist, limit, err); break;
        case 2: ok = dynamic(z, &b, limit, err); break;
        default: *err = "tipo di blocco non valido"; ok = false; break;
        }
        if (!ok) return false;
        if (bfinal) { z->stream_end = true; b.bc = 0; b.bb = 0; break; }
    }
done:
    z->bitbuf = b.bb;
    z->bitcnt = b.bc;
    *out = z->buf ? z->buf + z->hist : (const u8 *)"";
    *outlen = z->pos - z->hist;
    return true;
}
