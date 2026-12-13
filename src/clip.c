/* Apple pasteboard archive and text conversion (see clip.h). */
#include "clip.h"
#include <ctype.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <wchar.h>

static bool take32(const u8 **p, const u8 *end, u32 *v)
{
    if ((size_t)(end - *p) < 4) return false;
    *v = rd32(*p);
    *p += 4;
    return true;
}

static bool skip(const u8 **p, const u8 *end, u32 n)
{
    if ((size_t)(end - *p) < n) return false;
    *p += n;
    return true;
}

int clip_parse(const u8 *buf, size_t len, clip_flavor *out, int max)
{
    const u8 *p = buf, *end = buf + len;
    u32 count, n = 0;
    if (len == 0) return 0;                           /* empty pasteboard */
    if (!take32(&p, end, &count) || count > 1024) return -1;
    for (u32 i = 0; i < count; i++) {
        u32 ulen, reserved, aliases, dlen;
        const u8 *uti, *ap, *ae;
        if (!take32(&p, end, &ulen) || ulen > 1024) return -1;
        uti = p;
        if (!skip(&p, end, ulen) || !take32(&p, end, &reserved) || !take32(&p, end, &aliases) || aliases > 256)
            return -1;
        ap = p;
        for (u32 a = 0; a < aliases; a++) {
            u32 k, v;
            if (!take32(&p, end, &k) || !skip(&p, end, k) || !take32(&p, end, &v) || !skip(&p, end, v)) return -1;
        }
        ae = p;
        if (!take32(&p, end, &dlen) || (size_t)(end - p) < dlen) return -1;
        if ((int)n < max && ulen < sizeof out[0].uti) {
            memcpy(out[n].uti, uti, ulen);
            out[n].uti[ulen] = 0;
            out[n].data = p;
            out[n].len = dlen;
            out[n].reserved = reserved;
            out[n].aliases = aliases;
            out[n].alias_p = ap;
            out[n].alias_len = (u32)(ae - ap);
            n++;
        }
        p += dlen;
    }
    return (int)n;
}

const clip_flavor *clip_find(const clip_flavor *f, int n, const char *uti)
{
    for (int i = 0; i < n; i++)
        if (!strcmp(f[i].uti, uti)) return &f[i];
    return NULL;
}

/*
 * The aliases the Mac itself puts on each flavour, in its order. macOS 26 accepts flavours without
 * them, Monterey ignored every such archive (2026-12-08). Values: the lengths seen in the Mac's own
 * archives on macOS 12 and 26 (2026-12-10) and Apple's type declarations.
 */
typedef struct { const char *uti; const char *kv[8]; } uti_aliases;
static const uti_aliases ALIASES[] = {
    { CLIP_UTI_TEXT, { "com.apple.ostype", "utf8", "com.apple.nspboard-type", "NSStringPboardType",
                       "public.mime-type", "text/plain;charset=utf-8" } },
    { CLIP_UTI_RTF,  { "com.apple.ostype", "RTF ", "public.mime-type", "text/rtf",
                       "com.apple.nspboard-type", "NeXT Rich Text Format v1.0 pasteboard type",
                       "public.filename-extension", "rtf" } },
    { CLIP_UTI_PNG,  { "com.apple.ostype", "PNGf", "public.mime-type", "image/png",
                       "com.apple.nspboard-type", "Apple PNG pasteboard type",
                       "public.filename-extension", "png" } },
    { CLIP_UTI_HTML, { "com.apple.ostype", "HTML", "public.mime-type", "text/html",
                       "com.apple.nspboard-type", "Apple HTML pasteboard type",
                       "public.filename-extension", "html" } },
};

static const uti_aliases *aliases_of(const char *uti)
{
    for (size_t i = 0; i < ARRAY_LEN(ALIASES); i++)
        if (!strcmp(ALIASES[i].uti, uti)) return &ALIASES[i];
    return NULL;
}

static size_t alias_bytes(const uti_aliases *a, u32 *count)
{
    size_t n = 0;
    *count = 0;
    for (int k = 0; a && k < 8 && a->kv[k]; k += 2) {
        n += 4 + strlen(a->kv[k]) + 4 + strlen(a->kv[k + 1]);
        (*count)++;
    }
    return n;
}

u8 *clip_build(const clip_flavor *f, int n, size_t *outlen)
{
    size_t total = 4, o = 0;
    u32 na;
    u8 *out;
    for (int i = 0; i < n; i++)
        total += 4 + strlen(f[i].uti) + 4 + 4 + alias_bytes(aliases_of(f[i].uti), &na) + 4 + f[i].len;
    if (!(out = malloc(total))) return NULL;
    wr32(out, (u32)n);
    o = 4;
    for (int i = 0; i < n; i++) {
        u32 ul = (u32)strlen(f[i].uti);
        const uti_aliases *a = aliases_of(f[i].uti);
        wr32(out + o, ul); o += 4;
        memcpy(out + o, f[i].uti, ul); o += ul;
        wr32(out + o, 0); o += 4;               /* reserved: 0 in every archive the Mac sent */
        alias_bytes(a, &na);
        wr32(out + o, na); o += 4;
        for (int k = 0; a && k < 8 && a->kv[k]; k++) {
            u32 l = (u32)strlen(a->kv[k]);
            wr32(out + o, l); o += 4;
            memcpy(out + o, a->kv[k], l); o += l;
        }
        wr32(out + o, f[i].len); o += 4;
        if (f[i].len) memcpy(out + o, f[i].data, f[i].len);
        o += f[i].len;
    }
    *outlen = o;
    return out;
}

char *clip_rtf_from_text(const wchar_t *w, size_t max_bytes, size_t *outlen)
{
    static const char head[] = "{\\rtf1\\ansi\\ansicpg1252\\deff0{\\fonttbl{\\f0\\fswiss Segoe UI;}}\\f0\\fs20 ";
    size_t cap = sizeof head + wcslen(w) * 10 + 8, o = 0;    /* worst case "\u-32768?" = 9 per char */
    char *out;
    if (cap > max_bytes + sizeof head || !(out = malloc(cap))) return NULL;
    memcpy(out, head, sizeof head - 1);
    o = sizeof head - 1;
    for (const wchar_t *p = w; *p; p++) {
        wchar_t ch = *p;
        if (ch == L'\r') continue;
        if (ch == L'\n') o += (size_t)sprintf(out + o, "\\par\r\n");
        else if (ch == L'\t') o += (size_t)sprintf(out + o, "\\tab ");
        else if (ch == L'\\' || ch == L'{' || ch == L'}') { out[o++] = '\\'; out[o++] = (char)ch; }
        else if (ch < 0x80) out[o++] = (char)ch;
        else o += (size_t)sprintf(out + o, "\\u%d?", (int)(short)ch);   /* signed 16-bit, as RTF wants */
    }
    out[o++] = '}';
    out[o] = 0;
    *outlen = o;
    return out;
}

/*
 * Framed like Apple's viewer (zDesk's notes, 2026-12-11: "level 9, one sync flush"): the level-9
 * header, then stored blocks that are never final, then the sync flush's empty stored block, and no
 * Adler-32. Until 2026-12-11 the stream was finished (last block final, Adler-32): macOS 26 took it,
 * Monterey ignored it.
 */
u8 *clip_zlib_stored(const u8 *src, size_t n, size_t *outlen)
{
    size_t blocks = n / 65535 + 1, cap = 2 + blocks * 5 + n + 5, o = 0;
    u8 *out = malloc(cap);
    if (!out) return NULL;
    out[o++] = 0x78;
    out[o++] = 0xDA;                                    /* deflate, 32K window, level 9 */
    while (n) {
        size_t k = MIN(n, (size_t)65535);
        out[o++] = 0;                                   /* BFINAL 0, BTYPE 00 (stored) */
        out[o++] = (u8)k; out[o++] = (u8)(k >> 8);
        out[o++] = (u8)~k; out[o++] = (u8)(~k >> 8);
        memcpy(out + o, src, k);
        o += k;
        src += k;
        n -= k;
    }
    memcpy(out + o, "\x00\x00\x00\xff\xff", 5);        /* sync flush: empty stored block */
    *outlen = o + 5;
    return out;
}

wchar_t *clip_text_from_mac(const u8 *utf8, size_t len, size_t max_bytes)
{
    int wn;
    wchar_t *w, *out;
    size_t o = 0;
    if (len > max_bytes || len > INT_MAX / 2) return NULL;
    while (len && utf8[len - 1] == 0) len--;          /* some apps add a terminator */
    wn = len ? MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)utf8, (int)len, NULL, 0) : 0;
    if (len && wn <= 0) return NULL;                  /* not valid UTF-8 */
    if (!(w = malloc(((size_t)wn + 1) * sizeof *w))) return NULL;
    if (wn) MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)utf8, (int)len, w, wn);
    if (!(out = malloc(((size_t)wn * 2 + 1) * sizeof *out))) { free(w); return NULL; }
    for (int i = 0; i < wn; i++) {                    /* \n and lone \r become \r\n; NULs are dropped */
        if (w[i] == L'\r') { out[o++] = L'\r'; out[o++] = L'\n'; if (i + 1 < wn && w[i + 1] == L'\n') i++; }
        else if (w[i] == L'\n') { out[o++] = L'\r'; out[o++] = L'\n'; }
        else if (w[i]) out[o++] = w[i];
    }
    out[o] = 0;
    free(w);
    return out;
}

u8 *clip_text_to_mac(const wchar_t *w, size_t max_bytes, size_t *outlen)
{
    size_t n = wcslen(w), o = 0;
    wchar_t *t;
    int bn;
    u8 *out;
    if (!(t = malloc((n + 1) * sizeof *t))) return NULL;
    for (size_t i = 0; i < n; i++) {                  /* \r\n and lone \r become \n */
        if (w[i] == L'\r') { t[o++] = L'\n'; if (i + 1 < n && w[i + 1] == L'\n') i++; }
        else t[o++] = w[i];
    }
    if (o > INT_MAX / 4) { free(t); return NULL; }
    bn = o ? WideCharToMultiByte(CP_UTF8, 0, t, (int)o, NULL, 0, NULL, NULL) : 0;
    if ((o && bn <= 0) || (size_t)bn > max_bytes || !(out = malloc((size_t)bn + 1))) { free(t); return NULL; }
    if (bn) WideCharToMultiByte(CP_UTF8, 0, t, (int)o, (char *)out, bn, NULL, NULL);
    free(t);
    *outlen = (size_t)bn;
    return out;
}

/* ---- HTML: the Mac's public.html (UTF-8)  <->  Windows "HTML Format" (CF_HTML) ---- */

/* Case-insensitive search for an ASCII tag start; last = the last occurrence. SIZE_MAX if none. */
static size_t ci_find(const u8 *h, size_t n, const char *needle, bool last)
{
    size_t k = strlen(needle), found = SIZE_MAX;
    if (k == 0 || n < k) return SIZE_MAX;
    for (size_t i = 0; i + k <= n; i++) {
        size_t j = 0;
        while (j < k && tolower(h[i + j]) == needle[j]) j++;
        if (j == k) { found = i; if (!last) break; }
    }
    return found;
}

#define CF_HDR "Version:0.9\r\nStartHTML:%010u\r\nEndHTML:%010u\r\nStartFragment:%010u\r\nEndFragment:%010u\r\n"
#define CF_START "<!--StartFragment-->"
#define CF_END "<!--EndFragment-->"

char *clip_html_to_cf(const u8 *html, size_t len, size_t *outlen)
{
    static const char wrap_a[] = "<html><body>\r\n", wrap_b[] = "\r\n</body></html>";
    size_t hl = (size_t)snprintf(NULL, 0, CF_HDR, 0u, 0u, 0u, 0u), b_open, b_close, frag_a, frag_b, total, o;
    const char *pre = "", *post = "";
    char *out;
    while (len && html[len - 1] == 0) len--;
    if (len > (256u << 20)) return NULL;
    b_open = ci_find(html, len, "<body", false);
    b_close = ci_find(html, len, "</body", true);
    if (b_open != SIZE_MAX) {
        const u8 *gt = memchr(html + b_open, '>', len - b_open);
        b_open = gt ? (size_t)(gt - html) + 1 : SIZE_MAX;
    }
    if (b_open == SIZE_MAX || b_close == SIZE_MAX || b_close < b_open) {     /* a bare fragment: wrapped */
        pre = wrap_a;
        post = wrap_b;
        b_open = 0;
        b_close = len;
    }
    total = hl + strlen(pre) + len + strlen(CF_START) + strlen(CF_END) + strlen(post);
    if (!(out = malloc(total + 1))) return NULL;
    o = hl;
    memcpy(out + o, pre, strlen(pre)); o += strlen(pre);
    memcpy(out + o, html, b_open); o += b_open;
    memcpy(out + o, CF_START, strlen(CF_START)); o += strlen(CF_START);
    frag_a = o;
    memcpy(out + o, html + b_open, b_close - b_open); o += b_close - b_open;
    frag_b = o;
    memcpy(out + o, CF_END, strlen(CF_END)); o += strlen(CF_END);
    memcpy(out + o, html + b_close, len - b_close); o += len - b_close;
    memcpy(out + o, post, strlen(post)); o += strlen(post);
    {
        char hdr[160];
        snprintf(hdr, sizeof hdr, CF_HDR, (unsigned)hl, (unsigned)o, (unsigned)frag_a, (unsigned)frag_b);
        memcpy(out, hdr, hl);
    }
    out[o] = 0;
    *outlen = o;
    return out;
}

/* The value of "key:" in the CF_HTML header, or -1. */
static long cf_value(const u8 *cf, size_t n, const char *key)
{
    size_t lim = MIN(n, (size_t)1024), k = strlen(key);
    for (size_t i = 0; i + k < lim; i++) {
        if ((i == 0 || cf[i - 1] == '\n') && !memcmp(cf + i, key, k)) {
            long v = 0;
            size_t j = i + k;
            bool neg = j < lim && cf[j] == '-';
            if (neg) j++;
            if (j >= lim || cf[j] < '0' || cf[j] > '9') return -1;
            while (j < lim && cf[j] >= '0' && cf[j] <= '9' && v < 1000000000L) v = v * 10 + (cf[j++] - '0');
            return neg ? -1 : v;
        }
    }
    return -1;
}

u8 *clip_html_from_cf(const u8 *cf, size_t len, size_t *outlen)
{
    long a = cf_value(cf, len, "StartHTML:"), b = cf_value(cf, len, "EndHTML:");
    u8 *out;
    while (len && cf[len - 1] == 0) len--;
    if (a < 0 || b <= a || (size_t)b > len) {
        a = cf_value(cf, len, "StartFragment:");
        b = cf_value(cf, len, "EndFragment:");
    }
    if (a < 0 || b <= a || (size_t)b > len) return NULL;
    if (!(out = malloc((size_t)(b - a) + 1))) return NULL;
    memcpy(out, cf + a, (size_t)(b - a));
    out[b - a] = 0;
    *outlen = (size_t)(b - a);
    return out;
}
