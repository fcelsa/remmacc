/* Notice card (see notice.h). */
#include "notice.h"
#include "canvas.h"
#include <wchar.h>

#define CARD_W   440
#define PAD      24
#define ICON_W   40
#define BTN_W    120
#define BTN_H    34

struct notice {
    canvas cv;
    int dpi, w, h;
    bool laid_out, dirty, hover, pressed;
    wchar_t title[128], text[256], detail[128], button[32];
    rect_t text_rc, detail_rc, button_rc;
};

static void copy(wchar_t *d, size_t cap, const wchar_t *s)
{
    wcsncpy(d, s ? s : L"", cap - 1);
    d[cap - 1] = 0;
}

notice *notice_create(void)
{
    notice *n = calloc(1, sizeof *n);
    if (n) { n->dpi = 96; n->dirty = true; }
    return n;
}

void notice_destroy(notice *n)
{
    if (!n) return;
    cv_free(&n->cv);
    free(n);
}

void notice_set_dpi(notice *n, int dpi)
{
    if (dpi < 48) dpi = 96;
    if (dpi != n->dpi) { n->dpi = dpi; n->laid_out = false; n->dirty = true; }
}

void notice_set(notice *n, const wchar_t *title, const wchar_t *text, const wchar_t *detail, const wchar_t *button)
{
    wchar_t t[128], x[256], d[128], b[32];
    copy(t, ARRAY_LEN(t), title);
    copy(x, ARRAY_LEN(x), text);
    copy(d, ARRAY_LEN(d), detail);
    copy(b, ARRAY_LEN(b), button);
    if (!wcscmp(t, n->title) && !wcscmp(x, n->text) && !wcscmp(d, n->detail) && !wcscmp(b, n->button)) return;
    memcpy(n->title, t, sizeof t);
    memcpy(n->text, x, sizeof x);
    memcpy(n->detail, d, sizeof d);
    memcpy(n->button, b, sizeof b);
    n->laid_out = false;      /* the message may need another line */
    n->dirty = true;
}

static bool layout(notice *n)
{
    canvas *c = &n->cv;
    int x0, inner, y, th;
    RECT rc;
    if (n->laid_out) return n->w > 0;
    n->laid_out = true;
    n->w = n->h = 0;
    if (!cv_set_dpi(c, n->dpi)) return false;
    n->w = cv_s(c, CARD_W);
    x0 = cv_s(c, PAD + ICON_W);
    inner = n->w - x0 - cv_s(c, PAD);
    y = cv_s(c, PAD) + cv_s(c, 26);                 /* title */
    /* message: measure its wrapped height (at most 3 lines) */
    rc = (RECT){ 0, 0, inner, 0 };
    SelectObject(c->dc, c->font[CV_FONT_TEXT]);
    DrawTextW(c->dc, n->text, -1, &rc, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX);
    th = MIN((int)rc.bottom, cv_s(c, 60));
    n->text_rc = (rect_t){ x0, y + cv_s(c, 4), inner, MAX(th, cv_s(c, 20)) };
    y = n->text_rc.y + n->text_rc.h + cv_s(c, 6);
    n->detail_rc = (rect_t){ x0, y, inner, cv_s(c, 20) };
    y += cv_s(c, 20 + 14);
    n->button_rc = n->button[0] ? (rect_t){ n->w - cv_s(c, PAD + BTN_W), y, cv_s(c, BTN_W), cv_s(c, BTN_H) }
                                : (rect_t){ 0, 0, 0, 0 };
    n->h = y + (n->button[0] ? cv_s(c, BTN_H) : 0) + cv_s(c, PAD);
    n->dirty = true;
    return true;
}

void notice_size(notice *n, int *w, int *h)
{
    layout(n);
    *w = n->w;
    *h = n->h;
}

int notice_hit(notice *n, int x, int y)
{
    rect_t b;
    if (!layout(n) || x < 0 || y < 0 || x >= n->w || y >= n->h) return NOTICE_OUTSIDE;
    b = n->button_rc;
    if (b.w && x >= b.x && y >= b.y && x < b.x + b.w && y < b.y + b.h) return NOTICE_BUTTON;
    return NOTICE_CARD;
}

void notice_set_hover(notice *n, bool hover, bool pressed)
{
    if (hover == n->hover && pressed == n->pressed) return;
    n->hover = hover;
    n->pressed = pressed;
    n->dirty = true;
}

bool notice_dirty(const notice *n) { return n->dirty || !n->laid_out; }

const u32 *notice_render(notice *n, int *w, int *h)
{
    canvas *c = &n->cv;
    int r, x0;
    *w = *h = 0;
    if (!layout(n)) { n->dirty = false; return NULL; }
    *w = n->w;
    *h = n->h;
    if (!n->dirty && c->px && c->w == n->w && c->h == n->h) return c->px;
    if (!cv_begin(c, n->w, n->h)) { n->dirty = false; *w = *h = 0; return NULL; }
    r = cv_s(c, 12);
    x0 = cv_s(c, PAD + ICON_W);
    cv_fill(c, (rect_t){ 0, 0, n->w, n->h }, r, 0xF8202022u);
    cv_outline(c, (rect_t){ 0, 0, n->w, n->h }, r, 0x2BFFFFFFu);
    cv_text(c, (rect_t){ cv_s(c, PAD), cv_s(c, PAD), cv_s(c, ICON_W - 8), cv_s(c, 26) }, CV_FONT_ICON, L"", -1,
            DT_LEFT | DT_VCENTER | DT_SINGLELINE, CV_ACCENT);
    cv_text(c, (rect_t){ x0, cv_s(c, PAD), n->w - x0 - cv_s(c, PAD), cv_s(c, 26) }, CV_FONT_BOLD, n->title, -1,
            DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS, CV_TEXT);
    cv_text(c, n->text_rc, CV_FONT_TEXT, n->text, -1, DT_LEFT | DT_TOP | DT_WORDBREAK | DT_END_ELLIPSIS, 0xFFD6D6D6u);
    cv_text(c, n->detail_rc, CV_FONT_SMALL, n->detail, -1, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS,
            CV_TEXT_DIM);
    if (n->button[0]) {
        rect_t b = n->button_rc;
        cv_fill(c, b, cv_s(c, 6), n->pressed ? 0xFF2A2A2Du : n->hover ? 0xFF3A3A3Eu : CV_FIELD);
        cv_outline(c, b, cv_s(c, 6), CV_HAIRLINE);
        cv_text(c, b, CV_FONT_TEXT, n->button, -1, DT_CENTER | DT_VCENTER | DT_SINGLELINE, CV_TEXT);
    }
    n->dirty = false;
    return c->px;
}
