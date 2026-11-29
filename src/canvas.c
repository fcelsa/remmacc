/* CPU canvas: antialiased shapes + GDI text masks into a premultiplied BGRA image (see canvas.h). */
#include "canvas.h"
#include <limits.h>
#include <math.h>
#include <wchar.h>

int cv_s(const canvas *c, int dip) { return MulDiv(dip, c->dpi > 0 ? c->dpi : 96, 96); }

static int CALLBACK font_found(const LOGFONTW *lf, const TEXTMETRICW *tm, DWORD type, LPARAM lp)
{
    (void)lf; (void)tm; (void)type;
    *(bool *)lp = true;
    return 0;
}

static bool font_exists(const wchar_t *face)
{
    LOGFONTW lf;
    bool found = false;
    HDC dc = GetDC(NULL);
    memset(&lf, 0, sizeof lf);
    lf.lfCharSet = DEFAULT_CHARSET;
    wcsncpy(lf.lfFaceName, face, LF_FACESIZE - 1);
    EnumFontFamiliesExW(dc, &lf, font_found, (LPARAM)&found, 0);
    ReleaseDC(NULL, dc);
    return found;
}

static HFONT make_font(const wchar_t *face, int px, int weight)
{
    return CreateFontW(-px, 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                       CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, face);
}

static void free_fonts(canvas *c)
{
    for (int i = 0; i < CV_FONTS; i++)
        if (c->font[i]) { DeleteObject(c->font[i]); c->font[i] = NULL; }
    c->font_dpi = 0;
}

bool cv_set_dpi(canvas *c, int dpi)
{
    static int have_fluent = -1, have_cascadia = -1;
    const wchar_t *mono;
    if (dpi < 48) dpi = 96;
    c->dpi = dpi;
    if (!c->dc && !(c->dc = CreateCompatibleDC(NULL))) return false;
    if (c->font_dpi == dpi) return true;
    free_fonts(c);
    if (have_fluent < 0) have_fluent = font_exists(L"Segoe Fluent Icons");
    if (have_cascadia < 0) have_cascadia = font_exists(L"Cascadia Mono");
    mono = have_cascadia ? L"Cascadia Mono" : L"Consolas";
    c->font[CV_FONT_MONO] = make_font(mono, cv_s(c, 13), FW_NORMAL);
    c->font[CV_FONT_MONO_BOLD] = make_font(mono, cv_s(c, 13), FW_SEMIBOLD);
    c->font[CV_FONT_MONO_SMALL] = make_font(mono, cv_s(c, 12), FW_NORMAL);
    c->font[CV_FONT_TEXT] = make_font(L"Segoe UI", cv_s(c, 14), FW_NORMAL);
    c->font[CV_FONT_SMALL] = make_font(L"Segoe UI", cv_s(c, 12), FW_NORMAL);
    c->font[CV_FONT_BAR] = make_font(L"Segoe UI", cv_s(c, 13), FW_NORMAL);
    c->font[CV_FONT_BOLD] = make_font(L"Segoe UI", cv_s(c, 14), FW_SEMIBOLD);
    c->font[CV_FONT_TITLE] = make_font(L"Segoe UI", cv_s(c, 24), FW_SEMIBOLD);
    c->font[CV_FONT_ICON] = make_font(have_fluent ? L"Segoe Fluent Icons" : L"Segoe MDL2 Assets", cv_s(c, 16), FW_NORMAL);
    c->font[CV_FONT_SYMBOL] = make_font(L"Segoe UI Symbol", cv_s(c, 17), FW_NORMAL);
    for (int i = 0; i < CV_FONTS; i++)
        if (!c->font[i]) { free_fonts(c); return false; }
    c->font_dpi = dpi;
    return true;
}

static void free_surface(canvas *c)
{
    if (c->dc && c->old_bmp) { SelectObject(c->dc, c->old_bmp); c->old_bmp = NULL; }
    if (c->bmp) { DeleteObject(c->bmp); c->bmp = NULL; }
    free(c->px);
    c->px = NULL;
    c->mask = NULL;
    c->w = c->h = 0;
}

void cv_free(canvas *c)
{
    free_surface(c);
    free_fonts(c);
    if (c->dc) { DeleteDC(c->dc); c->dc = NULL; }
}

bool cv_begin(canvas *c, int w, int h)
{
    if (w <= 0 || h <= 0 || w > 8192 || h > 8192 || (!c->dc && !cv_set_dpi(c, c->dpi))) return false;
    if (w != c->w || h != c->h || !c->px) {
        BITMAPINFO bi;
        void *bits = NULL;
        free_surface(c);
        memset(&bi, 0, sizeof bi);
        bi.bmiHeader.biSize = sizeof bi.bmiHeader;
        bi.bmiHeader.biWidth = w;
        bi.bmiHeader.biHeight = -h;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        c->bmp = CreateDIBSection(c->dc, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
        c->px = malloc((size_t)w * h * 4);
        if (!c->bmp || !bits || !c->px) { free_surface(c); return false; }
        c->mask = bits;
        c->old_bmp = SelectObject(c->dc, c->bmp);
        c->w = w;
        c->h = h;
    }
    memset(c->px, 0, (size_t)w * h * 4);
    return true;
}

/* Source-over of a non-premultiplied colour with coverage cov onto a premultiplied pixel. */
static inline void blend(u32 *d, u32 argb, float cov)
{
    u32 a = (u32)((float)(argb >> 24) * cov + 0.5f), ia, s, out = 0;
    if (a == 0) return;
    if (a > 255) a = 255;
    ia = 255 - a;
    for (int sh = 0; sh < 24; sh += 8) {
        s = (((argb >> sh) & 255) * a + 127) / 255;
        out |= MIN(255u, s + ((((*d >> sh) & 255) * ia + 127) / 255)) << sh;
    }
    out |= MIN(255u, a + ((((*d >> 24) & 255) * ia + 127) / 255)) << 24;
    *d = out;
}

/* Coverage of a rounded rectangle at a pixel centre (signed distance, 1 px antialiasing). */
static float rrect_cov(float px, float py, float x0, float y0, float x1, float y1, float rad)
{
    float cx = (x0 + x1) * 0.5f, cy = (y0 + y1) * 0.5f;
    float qx = fabsf(px - cx) - ((x1 - x0) * 0.5f - rad);
    float qy = fabsf(py - cy) - ((y1 - y0) * 0.5f - rad);
    float ox = qx > 0 ? qx : 0, oy = qy > 0 ? qy : 0;
    float d = sqrtf(ox * ox + oy * oy) + fminf(fmaxf(qx, qy), 0.0f) - rad;
    float cov = 0.5f - d;
    return cov < 0 ? 0 : cov > 1 ? 1 : cov;
}

void cv_fill(canvas *c, rect_t r, int radius, u32 argb)
{
    float x0 = (float)r.x, y0 = (float)r.y, x1 = (float)(r.x + r.w), y1 = (float)(r.y + r.h);
    float rad = (float)MIN(radius, MIN(r.w, r.h) / 2);
    if (!c->px) return;
    for (int y = MAX(0, r.y); y < MIN(c->h, r.y + r.h); y++) {
        u32 *row = c->px + (size_t)y * c->w;
        for (int x = MAX(0, r.x); x < MIN(c->w, r.x + r.w); x++) {
            float cov = rad > 0 ? rrect_cov(x + 0.5f, y + 0.5f, x0, y0, x1, y1, rad) : 1.0f;
            if (cov > 0) blend(&row[x], argb, cov);
        }
    }
}

void cv_outline(canvas *c, rect_t r, int radius, u32 argb)
{
    float x0 = (float)r.x, y0 = (float)r.y, x1 = (float)(r.x + r.w), y1 = (float)(r.y + r.h);
    float rad = (float)MIN(radius, MIN(r.w, r.h) / 2);
    if (!c->px) return;
    for (int y = MAX(0, r.y); y < MIN(c->h, r.y + r.h); y++) {
        u32 *row = c->px + (size_t)y * c->w;
        for (int x = MAX(0, r.x); x < MIN(c->w, r.x + r.w); x++) {
            float px = x + 0.5f, py = y + 0.5f;
            float o = rrect_cov(px, py, x0, y0, x1, y1, rad);
            float in = rrect_cov(px, py, x0 + 1, y0 + 1, x1 - 1, y1 - 1, rad > 1 ? rad - 1 : 0);
            if (o - in > 0) blend(&row[x], argb, o - in);
        }
    }
}

void cv_text(canvas *c, rect_t r, int font, const wchar_t *s, int n, UINT fmt, u32 argb)
{
    RECT rc;
    int x0 = MAX(0, r.x), y0 = MAX(0, r.y), x1 = MIN(c->w, r.x + r.w), y1 = MIN(c->h, r.y + r.h);
    if (!c->px || !s || n == 0 || x1 <= x0 || y1 <= y0 || font < 0 || font >= CV_FONTS) return;
    for (int y = y0; y < y1; y++) memset(c->mask + (size_t)y * c->w + x0, 0, (size_t)(x1 - x0) * 4);
    rc.left = r.x; rc.top = r.y; rc.right = r.x + r.w; rc.bottom = r.y + r.h;
    SelectObject(c->dc, c->font[font]);
    SetTextColor(c->dc, RGB(255, 255, 255));
    SetBkMode(c->dc, TRANSPARENT);
    IntersectClipRect(c->dc, x0, y0, x1, y1);
    DrawTextW(c->dc, s, n, &rc, fmt | DT_NOPREFIX);
    SelectClipRgn(c->dc, NULL);
    GdiFlush();
    for (int y = y0; y < y1; y++) {
        const u32 *m = c->mask + (size_t)y * c->w;
        u32 *row = c->px + (size_t)y * c->w;
        for (int x = x0; x < x1; x++) {
            u32 g = (m[x] >> 8) & 255;
            if (g) blend(&row[x], argb, (float)g / 255.0f);
        }
    }
}

int cv_text_w(canvas *c, int font, const wchar_t *s, int n)
{
    SIZE sz;
    if (!c->dc || !s || n <= 0 || font < 0 || font >= CV_FONTS || !c->font[font]) return 0;
    SelectObject(c->dc, c->font[font]);
    return GetTextExtentPoint32W(c->dc, s, n, &sz) ? (int)sz.cx : 0;
}

int cv_char_at(canvas *c, int font, const wchar_t *s, int n, int x)
{
    int ext[512], fit = 0, prev = 0;
    SIZE sz;
    if (!c->dc || !s || n <= 0 || x <= 0) return 0;
    n = MIN(n, (int)ARRAY_LEN(ext));
    SelectObject(c->dc, c->font[font]);
    if (!GetTextExtentExPointW(c->dc, s, n, INT_MAX, &fit, ext, &sz)) return 0;
    for (int i = 0; i < n; i++) {
        if (x < (prev + ext[i]) / 2) return i;
        prev = ext[i];
    }
    return n;
}

void cv_blit(canvas *c, int x, int y, const u32 *px, int w, int h)
{
    int x0 = MAX(0, x), x1 = MIN(c->w, x + w), y0 = MAX(0, y), y1 = MIN(c->h, y + h);
    if (!c->px || !px || x0 >= x1) return;
    for (int yy = y0; yy < y1; yy++) {
        const u32 *s = px + (size_t)(yy - y) * w + (x0 - x);
        u32 *d = c->px + (size_t)yy * c->w + x0;
        for (int xx = x0; xx < x1; xx++) *d++ = *s++ | 0xFF000000u;
    }
}
