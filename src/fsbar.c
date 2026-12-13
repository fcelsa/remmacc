/* Full-screen toolbar (see fsbar.h), drawn with the shared canvas. */
#include "fsbar.h"
#include "canvas.h"
#include <wchar.h>

/* Layout in DIPs (96 dpi units). */
#define BAR_H        40
#define ITEM_H       32
#define ITEM_W       36
#define SEP_W        13
#define LABEL_W      340
#define PAD_L        14
#define PAD_R        6
#define GAP          8
#define BAR_RADIUS   10
#define ITEM_RADIUS  6

struct fsbar {
    fsbar_item items[FSBAR_MAX_ITEMS];
    wchar_t glyph[FSBAR_MAX_ITEMS][32];
    const wchar_t *tip[FSBAR_MAX_ITEMS];
    bool checked[FSBAR_MAX_ITEMS], disabled[FSBAR_MAX_ITEMS], hidden[FSBAR_MAX_ITEMS];
    rect_t rc[FSBAR_MAX_ITEMS];
    rect_t label_rc;
    int n, dpi, w, h;
    int dock_w;                  /* > 0: docked full width (windowed mode), items on the right */
    u32 dot;                     /* connection quality dot before the label (0 = none) */
    int hover, press;
    wchar_t label[200];
    bool dirty, laid_out;
    canvas cv;
};

fsbar *fsbar_create(const fsbar_item *items, int n)
{
    fsbar *b = calloc(1, sizeof *b);
    if (!b) return NULL;
    b->n = MIN(n, FSBAR_MAX_ITEMS);
    for (int i = 0; i < b->n; i++) {
        b->items[i] = items[i];
        if (items[i].glyph) wcsncpy(b->glyph[i], items[i].glyph, ARRAY_LEN(b->glyph[i]) - 1);
        b->tip[i] = items[i].tip;
    }
    b->dpi = 96;
    b->dirty = true;
    return b;
}

void fsbar_destroy(fsbar *b)
{
    if (!b) return;
    cv_free(&b->cv);
    free(b);
}

void fsbar_set_dpi(fsbar *b, int dpi)
{
    if (dpi < 48) dpi = 96;
    if (dpi == b->dpi && b->laid_out) return;
    b->dpi = dpi;
    b->laid_out = false;
    b->dirty = true;
}

static int find(const fsbar *b, int id)
{
    for (int i = 0; i < b->n; i++)
        if (b->items[i].id == id && b->items[i].kind != FSBAR_SEP) return i;
    return -1;
}

void fsbar_set_checked(fsbar *b, int id, bool on)
{
    int i = find(b, id);
    if (i >= 0 && b->checked[i] != on) { b->checked[i] = on; b->dirty = true; }
}

void fsbar_set_enabled(fsbar *b, int id, bool on)
{
    int i = find(b, id);
    if (i >= 0 && b->disabled[i] == on) { b->disabled[i] = !on; b->dirty = true; }
}

bool fsbar_enabled(const fsbar *b, int id)
{
    int i = find(b, id);
    return i >= 0 && !b->disabled[i];
}

void fsbar_set_glyph(fsbar *b, int id, const wchar_t *glyph, const wchar_t *tip)
{
    int i = find(b, id);
    if (i < 0) return;
    if (wcsncmp(b->glyph[i], glyph, ARRAY_LEN(b->glyph[i]) - 1) != 0) {
        wcsncpy(b->glyph[i], glyph, ARRAY_LEN(b->glyph[i]) - 1);
        b->laid_out = false;      /* text items size to their glyph */
        b->dirty = true;
    }
    if (b->tip[i] != tip) { b->tip[i] = tip; if (b->hover == id) b->dirty = true; }
}

void fsbar_set_visible(fsbar *b, int id, bool on)
{
    int i = find(b, id);
    if (i >= 0 && b->hidden[i] == on) {
        b->hidden[i] = !on;
        if (!on && b->hover == id) b->hover = b->press = 0;
        b->laid_out = false;
        b->dirty = true;
    }
}

void fsbar_set_label(fsbar *b, const wchar_t *text)
{
    if (!text) text = L"";
    if (wcsncmp(b->label, text, ARRAY_LEN(b->label) - 1) == 0) return;
    wcsncpy(b->label, text, ARRAY_LEN(b->label) - 1);
    b->label[ARRAY_LEN(b->label) - 1] = 0;
    b->dirty = true;
}

void fsbar_set_hover(fsbar *b, int id, bool pressed)
{
    int press = pressed ? id : 0;
    if (id == b->hover && press == b->press) return;
    b->hover = id;
    b->press = press;
    b->dirty = true;
}

static bool layout(fsbar *b)
{
    canvas *c = &b->cv;
    int x;
    if (b->laid_out) return b->w > 0;
    b->laid_out = true;
    b->w = b->h = 0;
    if (!cv_set_dpi(c, b->dpi)) return false;
    int widths[FSBAR_MAX_ITEMS], total = 0;
    b->h = cv_s(c, BAR_H);
    for (int i = 0; i < b->n; i++) {
        int w = cv_s(c, ITEM_W);
        if (b->hidden[i]) w = 0;
        else if (b->items[i].kind == FSBAR_SEP) w = cv_s(c, SEP_W);
        else if (b->items[i].kind == FSBAR_TEXT)
            w = MAX(w, cv_text_w(c, CV_FONT_SYMBOL, b->glyph[i], (int)wcslen(b->glyph[i])) + cv_s(c, 16));
        else if (b->items[i].kind == FSBAR_LABEL)
            w = MAX(w, cv_text_w(c, CV_FONT_BAR, b->glyph[i], (int)wcslen(b->glyph[i])) + cv_s(c, 24));
        widths[i] = w;
        total += w;
    }
    if (b->dock_w > 0) {      /* label takes what the items leave */
        b->w = b->dock_w;
        x = b->w - cv_s(c, PAD_R) - total;
        b->label_rc = (rect_t){ cv_s(c, PAD_L), 0, MAX(0, x - cv_s(c, GAP) - cv_s(c, PAD_L)), b->h };
    } else {
        b->label_rc = (rect_t){ cv_s(c, PAD_L), 0, cv_s(c, LABEL_W), b->h };
        x = b->label_rc.x + b->label_rc.w + cv_s(c, GAP);
        b->w = x + total + cv_s(c, PAD_R);
    }
    for (int i = 0; i < b->n; i++) {
        b->rc[i] = (rect_t){ x, (b->h - cv_s(c, ITEM_H)) / 2, widths[i], cv_s(c, ITEM_H) };
        x += widths[i];
    }
    b->dirty = true;
    return true;
}

void fsbar_size(fsbar *b, int *w, int *h)
{
    layout(b);
    *w = b->w;
    *h = b->h;
}

int fsbar_hit(fsbar *b, int x, int y)
{
    if (!layout(b) || x < 0 || y < 0 || x >= b->w || y >= b->h) return FSBAR_OUTSIDE;
    for (int i = 0; i < b->n; i++) {
        const rect_t *r = &b->rc[i];
        if (b->items[i].kind != FSBAR_SEP && !b->hidden[i] && x >= r->x && x < r->x + r->w && y >= r->y && y < r->y + r->h)
            return b->items[i].id;
    }
    return FSBAR_BACKGROUND;
}

bool fsbar_dirty(const fsbar *b) { return b->dirty || !b->laid_out; }

const u32 *fsbar_render(fsbar *b, int *w, int *h)
{
    canvas *c = &b->cv;
    const wchar_t *label = b->label;
    int rad;
    *w = *h = 0;
    if (!layout(b)) { b->dirty = false; return NULL; }
    *w = b->w;
    *h = b->h;
    if (!b->dirty && c->px && c->w == b->w && c->h == b->h) return c->px;
    if (!cv_begin(c, b->w, b->h)) { b->dirty = false; *w = *h = 0; return NULL; }

    /* The bar hangs from the screen edge: square top corners (rect starts above the image). */
    rad = cv_s(c, BAR_RADIUS);
    if (b->dock_w > 0) {
        cv_fill(c, (rect_t){ 0, 0, b->w, b->h }, 0, 0xFF202022u);
        cv_fill(c, (rect_t){ 0, b->h - 1, b->w, 1 }, 0, CV_HAIRLINE);
    } else {
        cv_fill(c, (rect_t){ 0, -rad, b->w, b->h + rad }, rad, CV_PANEL);
        cv_outline(c, (rect_t){ 0, -rad, b->w, b->h + rad }, rad, CV_HAIRLINE);
    }

    for (int i = 0; i < b->n; i++) {
        const fsbar_item *it = &b->items[i];
        rect_t r = b->rc[i];
        bool hov = b->hover == it->id && !b->disabled[i], prs = hov && b->press == it->id;
        int ir = cv_s(c, ITEM_RADIUS);
        u32 fg = b->disabled[i] ? 0x59F0F0F0u : CV_TEXT;
        if (b->hidden[i]) continue;
        if (it->kind == FSBAR_SEP) {
            cv_fill(c, (rect_t){ r.x + r.w / 2, r.y + cv_s(c, 6), 1, r.h - cv_s(c, 12) }, 0, 0x24FFFFFFu);
            continue;
        }
        if (hov && it->danger) {
            cv_fill(c, r, ir, prs ? 0xBFC42B1Cu : CV_DANGER);
        } else if (b->checked[i]) {
            cv_fill(c, r, ir, prs ? 0xBF60CDFFu : hov ? 0xE660CDFFu : CV_ACCENT);
            fg = CV_ON_ACCENT;
        } else if (hov) {
            cv_fill(c, r, ir, prs ? CV_PRESSED : CV_HOVER);
        }
        if (it->kind == FSBAR_DISPLAY) {
            /* A small monitor (screen and stand) with the display's number inside the screen. */
            int sw = cv_s(c, 22), sh = cv_s(c, 15), gap = cv_s(c, 2), base = MAX(1, cv_s(c, 1));
            int sx = r.x + (r.w - sw) / 2, sy = r.y + (r.h - (sh + gap + base)) / 2;
            rect_t scr = { sx, sy, sw, sh };
            cv_outline(c, scr, cv_s(c, 3), fg);
            cv_fill(c, (rect_t){ sx + sw / 2 - MAX(1, cv_s(c, 1)) / 2, sy + sh, MAX(1, cv_s(c, 1)), gap }, 0, fg);
            cv_fill(c, (rect_t){ sx + sw / 2 - cv_s(c, 5), sy + sh + gap, cv_s(c, 10), base }, 0, fg);
            cv_text(c, scr, CV_FONT_SMALL, b->glyph[i], -1, DT_CENTER | DT_VCENTER | DT_SINGLELINE, fg);
        } else {
            cv_text(c, r, it->kind == FSBAR_ICON ? CV_FONT_ICON : it->kind == FSBAR_LABEL ? CV_FONT_BAR : CV_FONT_SYMBOL,
                    b->glyph[i], -1, DT_CENTER | DT_VCENTER | DT_SINGLELINE, fg);
        }
        if (hov && b->tip[i]) label = b->tip[i];
    }
    {
        rect_t lr = b->label_rc;
        if (b->dot) {
            int d = cv_s(c, 8);
            cv_fill(c, (rect_t){ lr.x, (b->h - d) / 2, d, d }, d / 2, b->dot);
            lr.x += d + cv_s(c, 8);
            lr.w -= d + cv_s(c, 8);
        }
        cv_text(c, lr, CV_FONT_BAR, label, -1, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS, 0xFFD6D6D6u);
    }
    b->dirty = false;
    return c->px;
}

void fsbar_set_dock(fsbar *b, int width)
{
    if (width == b->dock_w) return;
    b->dock_w = width;
    b->laid_out = false;
    b->dirty = true;
}

bool fsbar_item_rect(fsbar *b, int id, rect_t *r)
{
    int i = find(b, id);
    if (i < 0 || !layout(b)) return false;
    *r = b->rc[i];
    return true;
}

void fsbar_set_dot(fsbar *b, u32 argb)
{
    if (b->dot != argb) { b->dot = argb; b->dirty = true; }
}
