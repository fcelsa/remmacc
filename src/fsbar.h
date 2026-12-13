/*
 * Full-screen toolbar: an auto-hide bar hanging from the top edge. It is rasterised on the CPU
 * (GDI grayscale text + analytic antialiased shapes) into a small premultiplied BGRA image,
 * only when something on it changes; the D3D presenter blends that image over the frame.
 * UI thread only.
 */
#ifndef REMMACC_FSBAR_H
#define REMMACC_FSBAR_H
#include "common.h"

/* LABEL: short text in the bar font. DISPLAY: a monitor icon with the glyph (a number) inside. */
enum { FSBAR_ICON, FSBAR_TEXT, FSBAR_SEP, FSBAR_LABEL, FSBAR_DISPLAY };

typedef struct fsbar_item {
    int id;                  /* WM_COMMAND id; 0 for a separator */
    int kind;                /* FSBAR_ICON (icon font), FSBAR_TEXT (symbol text), FSBAR_SEP */
    const wchar_t *glyph;
    const wchar_t *tip;      /* shown in the label while the item is hovered */
    bool danger;             /* red when hovered (disconnect) */
} fsbar_item;

#define FSBAR_MAX_ITEMS 24
#define FSBAR_OUTSIDE   (-1)
#define FSBAR_BACKGROUND 0

typedef struct fsbar fsbar;

fsbar *fsbar_create(const fsbar_item *items, int n);
void fsbar_destroy(fsbar *b);
void fsbar_set_dpi(fsbar *b, int dpi);
void fsbar_set_checked(fsbar *b, int id, bool on);
void fsbar_set_enabled(fsbar *b, int id, bool on);
void fsbar_set_glyph(fsbar *b, int id, const wchar_t *glyph, const wchar_t *tip);
void fsbar_set_visible(fsbar *b, int id, bool on);       /* hidden items take no room */
void fsbar_set_label(fsbar *b, const wchar_t *text);     /* shown when no item is hovered */
void fsbar_set_hover(fsbar *b, int id, bool pressed);    /* 0 = none */
void fsbar_size(fsbar *b, int *w, int *h);
int  fsbar_hit(fsbar *b, int x, int y);                  /* bar coordinates: id, BACKGROUND or OUTSIDE */
bool fsbar_enabled(const fsbar *b, int id);
bool fsbar_dirty(const fsbar *b);
const u32 *fsbar_render(fsbar *b, int *w, int *h);       /* premultiplied BGRA, top-down */
void fsbar_set_dock(fsbar *b, int width);                /* > 0: full-width docked bar (windowed mode) */
bool fsbar_item_rect(fsbar *b, int id, rect_t *r);       /* bar coordinates */
void fsbar_set_dot(fsbar *b, u32 argb);                  /* status dot before the label (0xAARRGGBB, 0 = none) */

#endif
