/*
 * Generates res/remmacc.ico with the UI's own canvas: a dark rounded tile with a monitor and ⌘.
 * Run by `.\build.ps1 -Icon`; the .ico is committed, so normal builds do not need this.
 * Sizes 16..64 as 32-bit BMP entries (no 256 entry: it would add 256 KB to the executable).
 */
#include "canvas.h"
#include <stdio.h>

static const int k_sizes[] = { 16, 20, 24, 32, 40, 48, 64 };

/* Draws one size; returns straight-alpha BGRA (the ICO format), caller frees. */
static u32 *render(int s)
{
    canvas c;
    u32 *out;
    int r = s * 22 / 100;
    memset(&c, 0, sizeof c);
    cv_set_dpi(&c, 96);
    if (!cv_begin(&c, s, s)) return NULL;
    cv_fill(&c, (rect_t){ 0, 0, s, s }, r, 0xFF26262Bu);
    cv_outline(&c, (rect_t){ 0, 0, s, s }, r, 0x33FFFFFFu);
    /* monitor glyph in the accent colour, ~78% of the tile */
    cv_set_dpi(&c, s * 78 * 96 / (100 * 16));
    cv_text(&c, (rect_t){ 0, -s / 20, s, s }, CV_FONT_ICON, L"", -1, DT_CENTER | DT_VCENTER | DT_SINGLELINE,
            0xFF60CDFFu);
    /* ⌘ inside the screen (skipped where it would be a smudge) */
    if (s >= 24) {
        cv_set_dpi(&c, s * 30 * 96 / (100 * 17));
        cv_text(&c, (rect_t){ 0, -s / 9, s, s }, CV_FONT_SYMBOL, L"⌘", -1, DT_CENTER | DT_VCENTER | DT_SINGLELINE,
                0xFFFFFFFFu);
    }
    out = malloc((size_t)s * s * 4);
    for (int i = 0; out && i < s * s; i++) {
        u32 p = c.px[i], a = p >> 24, q = a << 24;
        for (int sh = 0; sh < 24 && a; sh += 8) q |= MIN(255u, (((p >> sh) & 255) * 255 + a / 2) / a) << sh;
        out[i] = q;
    }
    cv_free(&c);
    return out;
}

static void put16(FILE *f, unsigned v) { fputc((int)(v & 255), f); fputc((int)(v >> 8 & 255), f); }
static void put32(FILE *f, unsigned v) { put16(f, v & 0xFFFF); put16(f, v >> 16); }

int wmain(int argc, wchar_t **argv)
{
    const int n = (int)ARRAY_LEN(k_sizes);
    u32 *img[ARRAY_LEN(k_sizes)];
    unsigned off = 6 + 16 * (unsigned)n;
    FILE *f;
    if (argc < 2) { fprintf(stderr, "usage: mkicon out.ico\n"); return 2; }
    for (int i = 0; i < n; i++)
        if (!(img[i] = render(k_sizes[i]))) { fprintf(stderr, "render failed\n"); return 1; }
    f = _wfopen(argv[1], L"wb");
    if (!f) return 1;
    put16(f, 0); put16(f, 1); put16(f, (unsigned)n);
    for (int i = 0; i < n; i++) {
        int s = k_sizes[i];
        unsigned mask = (unsigned)(((s + 31) / 32) * 4 * s);
        unsigned size = 40 + (unsigned)(s * s * 4) + mask;
        fputc(s, f); fputc(s, f); fputc(0, f); fputc(0, f);
        put16(f, 1); put16(f, 32); put32(f, size); put32(f, off);
        off += size;
    }
    for (int i = 0; i < n; i++) {
        int s = k_sizes[i], stride = ((s + 31) / 32) * 4;
        put32(f, 40); put32(f, (unsigned)s); put32(f, (unsigned)(2 * s)); put16(f, 1); put16(f, 32);
        put32(f, 0); put32(f, 0); put32(f, 0); put32(f, 0); put32(f, 0); put32(f, 0);
        for (int y = s - 1; y >= 0; y--)                       /* bottom-up XOR image */
            for (int x = 0; x < s; x++) put32(f, img[i][y * s + x]);
        for (int y = s - 1; y >= 0; y--)                       /* AND mask: transparent where alpha is 0 */
            for (int b = 0; b < stride; b++) {
                unsigned v = 0;
                for (int k = 0; k < 8; k++) {
                    int x = b * 8 + k;
                    if (x < s && (img[i][y * s + x] >> 24) == 0) v |= 0x80u >> k;
                }
                fputc((int)v, f);
            }
        free(img[i]);
    }
    fclose(f);
    return 0;
}
