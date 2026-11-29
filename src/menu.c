/* Drawn popup menu (see menu.h). */
#include "menu.h"
#include "canvas.h"
#include <wchar.h>

#define MENU_W       356
#define PAD          6
#define ROW_H        34
#define CAPTION_H    24
#define CHIP_H       30
#define CHIP_GAP     6
#define SEP_H        9
#define RADIUS       8
#define MAX_ITEMS    40
#define MAX_CHIPS    8

enum { K_ACTION, K_TOGGLE, K_CHIPS, K_SEP };

typedef struct item {
    int kind;
    int id;                          /* action / toggle */
    bool on, enabled;
    wchar_t text[96], hint[32];
    int nchips, sel;
    int chip_id[MAX_CHIPS];
    wchar_t chip[MAX_CHIPS][24];
    rect_t rc, chip_rc[MAX_CHIPS];
} item;

struct menu {
    canvas cv;
    item it[MAX_ITEMS];
    int n, dpi, w, h, hover, press;
    int max_h, ncols;               /* height limit (0 = none): extra items go to more columns */
    bool laid_out, dirty;
};

static void copy(wchar_t *d, size_t cap, const wchar_t *s)
{
    wcsncpy(d, s ? s : L"", cap - 1);
    d[cap - 1] = 0;
}

menu *menu_create(void)
{
    menu *m = calloc(1, sizeof *m);
    if (m) { m->dpi = 96; m->dirty = true; }
    return m;
}

void menu_destroy(menu *m)
{
    if (!m) return;
    cv_free(&m->cv);
    free(m);
}

void menu_set_dpi(menu *m, int dpi)
{
    if (dpi < 48) dpi = 96;
    if (dpi != m->dpi) { m->dpi = dpi; m->laid_out = false; m->dirty = true; }
}

void menu_clear(menu *m)
{
    m->n = 0;
    m->laid_out = false;
    m->dirty = true;
}

static item *add(menu *m, int kind)
{
    item *i;
    if (m->n >= MAX_ITEMS) return NULL;
    i = &m->it[m->n++];
    memset(i, 0, sizeof *i);
    i->kind = kind;
    i->enabled = true;
    m->laid_out = false;
    m->dirty = true;
    return i;
}

void menu_action(menu *m, int id, const wchar_t *text, const wchar_t *hint, bool enabled)
{
    item *i = add(m, K_ACTION);
    if (!i) return;
    i->id = id;
    i->enabled = enabled;
    copy(i->text, ARRAY_LEN(i->text), text);
    copy(i->hint, ARRAY_LEN(i->hint), hint);
}

void menu_toggle(menu *m, int id, const wchar_t *text, const wchar_t *hint, bool on, bool enabled)
{
    item *i = add(m, K_TOGGLE);
    if (!i) return;
    i->id = id;
    i->on = on;
    i->enabled = enabled;
    copy(i->text, ARRAY_LEN(i->text), text);
    copy(i->hint, ARRAY_LEN(i->hint), hint);
}

void menu_chips(menu *m, const wchar_t *caption, const int *ids, const wchar_t *const *labels, int n, int sel,
                bool enabled)
{
    item *i = add(m, K_CHIPS);
    if (!i) return;
    copy(i->text, ARRAY_LEN(i->text), caption);
    i->nchips = MIN(n, MAX_CHIPS);
    i->sel = sel;
    i->enabled = enabled;
    for (int k = 0; k < i->nchips; k++) {
        i->chip_id[k] = ids[k];
        copy(i->chip[k], ARRAY_LEN(i->chip[k]), labels[k]);
    }
}

void menu_sep(menu *m) { add(m, K_SEP); }

void menu_set_max_height(menu *m, int h)
{
    if (h != m->max_h) { m->max_h = h; m->laid_out = false; m->dirty = true; }
}


/* Places one item at (x0, y) in a column of the given inner width; returns its height. */
static int place(menu *m, item *i, int x0, int y, int inner)
{
    canvas *c = &m->cv;
    switch (i->kind) {
    case K_SEP:
        i->rc = (rect_t){ x0, y, inner, cv_s(c, SEP_H) };
        break;
    case K_CHIPS: {
        int cx = x0 + cv_s(c, 10), cy = y + cv_s(c, CAPTION_H), right = x0 + inner - cv_s(c, 10);
        for (int j = 0; j < i->nchips; j++) {
            int w = cv_text_w(c, CV_FONT_SMALL, i->chip[j], (int)wcslen(i->chip[j])) + cv_s(c, 22);
            w = MAX(w, cv_s(c, 44));
            if (cx + w > right && cx > x0 + cv_s(c, 10)) { cx = x0 + cv_s(c, 10); cy += cv_s(c, CHIP_H + CHIP_GAP); }
            i->chip_rc[j] = (rect_t){ cx, cy, w, cv_s(c, CHIP_H) };
            cx += w + cv_s(c, CHIP_GAP);
        }
        i->rc = (rect_t){ x0, y, inner, cy + cv_s(c, CHIP_H + 8) - y };
        break;
    }
    default:
        i->rc = (rect_t){ x0, y, inner, cv_s(c, ROW_H) };
        break;
    }
    return i->rc.h;
}

/* One column, or more when the items do not fit in max_h (a short window). */
static bool layout(menu *m)
{
    canvas *c = &m->cv;
    int y, col = 0, colw, inner, top, bottom = 0;
    if (m->laid_out) return m->w > 0;
    m->laid_out = true;
    m->w = m->h = 0;
    if (!cv_set_dpi(c, m->dpi)) return false;
    colw = cv_s(c, MENU_W);
    inner = colw - 2 * cv_s(c, PAD);
    top = y = cv_s(c, PAD);
    for (int k = 0; k < m->n; k++) {
        item *i = &m->it[k];
        int h = place(m, i, col * colw + cv_s(c, PAD), y, inner);
        if (m->max_h > 0 && y > top && y + h + cv_s(c, PAD) > m->max_h) {
            col++;
            y = top;
            if (i->kind == K_SEP) { i->rc = (rect_t){ 0, 0, 0, 0 }; continue; }   /* no separator at a column top */
            h = place(m, i, col * colw + cv_s(c, PAD), y, inner);
        }
        y += h;
        bottom = MAX(bottom, y);
    }
    m->w = (col + 1) * colw;
    m->h = bottom + cv_s(c, PAD);
    m->ncols = col + 1;
    m->dirty = true;
    return true;
}

void menu_size(menu *m, int *w, int *h)
{
    layout(m);
    *w = m->w;
    *h = m->h;
}

static bool in(rect_t r, int x, int y) { return x >= r.x && y >= r.y && x < r.x + r.w && y < r.y + r.h; }

int menu_hit(menu *m, int x, int y)
{
    if (!layout(m) || x < 0 || y < 0 || x >= m->w || y >= m->h) return MENU_OUTSIDE;
    for (int k = 0; k < m->n; k++) {
        const item *i = &m->it[k];
        if (i->kind == K_CHIPS) {
            for (int j = 0; j < i->nchips; j++)
                if (in(i->chip_rc[j], x, y)) return i->chip_id[j];
        } else if (i->kind != K_SEP && in(i->rc, x, y)) {
            return i->id;
        }
    }
    return MENU_NOTHING;
}

static const item *find(const menu *m, int id, int *chip)
{
    for (int k = 0; k < m->n; k++) {
        const item *i = &m->it[k];
        if (i->kind == K_CHIPS) {
            for (int j = 0; j < i->nchips; j++)
                if (i->chip_id[j] == id) { if (chip) *chip = j; return i; }
        } else if (i->kind != K_SEP && i->id == id) {
            if (chip) *chip = -1;
            return i;
        }
    }
    return NULL;
}

bool menu_closes_on(menu *m, int id)
{
    const item *i = find(m, id, NULL);
    return !i || i->kind == K_ACTION || (i->kind == K_CHIPS && i->sel < 0);
}

bool menu_enabled(menu *m, int id)
{
    const item *i = find(m, id, NULL);
    return i && i->enabled;
}


void menu_set_hover(menu *m, int id, bool pressed)
{
    int press = pressed ? id : 0;
    if (id == m->hover && press == m->press) return;
    m->hover = id;
    m->press = press;
    m->dirty = true;
}

bool menu_dirty(const menu *m) { return m->dirty || !m->laid_out; }

const u32 *menu_render(menu *m, int *w, int *h)
{
    canvas *c = &m->cv;
    int r;
    *w = *h = 0;
    if (!layout(m)) { m->dirty = false; return NULL; }
    *w = m->w;
    *h = m->h;
    if (!m->dirty && c->px && c->w == m->w && c->h == m->h) return c->px;
    if (!cv_begin(c, m->w, m->h)) { m->dirty = false; *w = *h = 0; return NULL; }
    r = cv_s(c, RADIUS);
    cv_fill(c, (rect_t){ 0, 0, m->w, m->h }, r, 0xF8202022u);
    cv_outline(c, (rect_t){ 0, 0, m->w, m->h }, r, 0x2BFFFFFFu);

    for (int k = 0; k < m->n; k++) {
        const item *i = &m->it[k];
        rect_t rc = i->rc;
        u32 fg = i->enabled ? CV_TEXT : 0x59F0F0F0u;
        switch (i->kind) {
        case K_SEP:
            cv_fill(c, (rect_t){ rc.x + cv_s(c, 4), rc.y + rc.h / 2, rc.w - cv_s(c, 8), 1 }, 0, 0x24FFFFFFu);
            break;
        case K_CHIPS:
            cv_text(c, (rect_t){ rc.x + cv_s(c, 10), rc.y, rc.w - cv_s(c, 20), cv_s(c, CAPTION_H) }, CV_FONT_SMALL, i->text, -1,
                    DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS, CV_TEXT_DIM);
            for (int j = 0; j < i->nchips; j++) {
                rect_t cr = i->chip_rc[j];
                bool sel = j == i->sel, hov = i->enabled && m->hover == i->chip_id[j], prs = hov && m->press == m->hover;
                u32 bg = sel ? (prs ? 0xBF60CDFFu : hov ? 0xE660CDFFu : CV_ACCENT)
                             : (prs ? 0xFF2A2A2Du : hov ? 0xFF3A3A3Eu : CV_FIELD);
                cv_fill(c, cr, cv_s(c, 6), bg);
                if (!sel) cv_outline(c, cr, cv_s(c, 6), CV_HAIRLINE);
                cv_text(c, cr, CV_FONT_SMALL, i->chip[j], -1, DT_CENTER | DT_VCENTER | DT_SINGLELINE,
                        sel ? CV_ON_ACCENT : fg);
            }
            break;
        default: {
            bool hov = i->enabled && m->hover == i->id, prs = hov && m->press == i->id;
            if (hov) cv_fill(c, rc, cv_s(c, 5), prs ? CV_PRESSED : CV_HOVER);
            if (i->kind == K_TOGGLE && i->on)
                cv_text(c, (rect_t){ rc.x, rc.y, cv_s(c, 32), rc.h }, CV_FONT_ICON, L"", -1,
                        DT_CENTER | DT_VCENTER | DT_SINGLELINE, i->enabled ? CV_ACCENT : fg);
            cv_text(c, (rect_t){ rc.x + cv_s(c, 34), rc.y, rc.w - cv_s(c, 44), rc.h }, CV_FONT_BAR, i->text, -1,
                    DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS, fg);
            if (i->hint[0])
                cv_text(c, (rect_t){ rc.x, rc.y, rc.w - cv_s(c, 12), rc.h }, CV_FONT_SMALL, i->hint, -1,
                        DT_RIGHT | DT_VCENTER | DT_SINGLELINE, CV_TEXT_DIM);
            break;
        }
        }
    }
    m->dirty = false;
    return c->px;
}
