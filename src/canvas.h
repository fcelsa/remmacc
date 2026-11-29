/*
 * CPU canvas for the UI drawn over the remote screen (full-screen bar, connection screen, menus).
 * Shapes are antialiased analytically, text comes from GDI (grayscale) as a coverage mask; the
 * result is a premultiplied BGRA image the D3D presenter blends at 1:1. Redrawn only on change.
 * UI thread only.
 */
#ifndef REMMACC_CANVAS_H
#define REMMACC_CANVAS_H
#include "common.h"

enum { CV_FONT_TEXT, CV_FONT_SMALL, CV_FONT_BAR, CV_FONT_BOLD, CV_FONT_TITLE, CV_FONT_ICON, CV_FONT_SYMBOL,
       CV_FONT_MONO, CV_FONT_MONO_BOLD, CV_FONT_MONO_SMALL,      /* Cascadia Mono, or Consolas (file panel) */
       CV_FONTS };

/* Shared dark palette (0xAARRGGBB, not premultiplied). */
#define CV_PANEL      0xF0202022u   /* bars, cards */
#define CV_HAIRLINE   0x1FFFFFFFu
#define CV_HOVER      0x17FFFFFFu
#define CV_PRESSED    0x0DFFFFFFu
#define CV_FIELD      0xFF2D2D30u
#define CV_TEXT       0xFFF0F0F0u
#define CV_TEXT_DIM   0xFFA8A8AAu
#define CV_ACCENT     0xFF60CDFFu   /* Windows 11 dark accent */
#define CV_ON_ACCENT  0xFF101010u
#define CV_DANGER     0xF2C42B1Cu
#define CV_ERROR_TEXT 0xFFFF99A4u
#define CV_BACKDROP   0x202022u     /* view background when not connected (RGB) */

typedef struct canvas {
    int w, h, dpi;
    u32 *px;              /* premultiplied BGRA, w x h */
    HDC dc;
    HBITMAP bmp;
    HGDIOBJ old_bmp;
    u32 *mask;            /* GDI text target, same size as px */
    HFONT font[CV_FONTS];
    int font_dpi;
} canvas;

bool cv_set_dpi(canvas *c, int dpi);          /* fonts + DC; cheap when unchanged */
bool cv_begin(canvas *c, int w, int h);       /* size the surface and clear it to transparent */
void cv_free(canvas *c);
int  cv_s(const canvas *c, int dip);          /* DIPs -> pixels */

/* Rounded rectangle; the rect may extend outside the canvas (e.g. square top corners). */
void cv_fill(canvas *c, rect_t r, int radius, u32 argb);
void cv_outline(canvas *c, rect_t r, int radius, u32 argb);   /* 1 px hairline inside r */
/* An opaque picture (BGRA, alpha ignored) copied at 1:1 with its top-left at x, y, clipped. */
void cv_blit(canvas *c, int x, int y, const u32 *px, int w, int h);
void cv_text(canvas *c, rect_t r, int font, const wchar_t *s, int n, UINT fmt, u32 argb);
int  cv_text_w(canvas *c, int font, const wchar_t *s, int n);
int  cv_char_at(canvas *c, int font, const wchar_t *s, int n, int x);   /* caret index nearest to x */

#endif
