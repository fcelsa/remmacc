/* Connection screen (see connscreen.h). */
#include "connscreen.h"
#include "canvas.h"
#include <wchar.h>

/* Layout in DIPs. */
#define CARD_W      520
#define PAD         28
#define ROW_H       52
#define ROW_GAP     4
#define LABEL_H     22
#define FIELD_H     34
#define PORT_W      96
#define BTN_W       132
#define BTN_H       36
#define CARD_RADIUS 12
#define CTL_RADIUS  6

enum { F_HOST, F_PORT, F_USER, F_PASS, NFIELDS };
enum { FOCUS_REMEMBER = NFIELDS, FOCUS_BUTTON, NFOCUS };
enum { HIT_NONE, HIT_ROW, HIT_FORGET, HIT_FIELD, HIT_REMEMBER, HIT_BUTTON };
#define HIT(kind, i) ((kind) * 16 + (i))

typedef struct field {
    wchar_t text[256];
    int len, caret, max, scroll;
    bool all;                  /* whole text selected (Ctrl+A, double click) */
    bool secret, digits, nospace;
    const wchar_t *label, *hint;
    rect_t rc;
} field;

struct connscreen {
    canvas cv;
    int dpi, w, h;
    bool laid_out, dirty;
    cs_mac macs[CS_MAX_MACS];
    int nmacs;
    rect_t row_rc[CS_MAX_MACS], forget_rc[CS_MAX_MACS];
    int macs_y, form_y;
    field f[NFIELDS];
    rect_t remember_rc, button_rc, status_rc;
    bool remember, closable, caret_on;
    int focus, hover, state;
    wchar_t msg[256];
};

static bool in(rect_t r, int x, int y) { return x >= r.x && y >= r.y && x < r.x + r.w && y < r.y + r.h; }

connscreen *cs_create(void)
{
    connscreen *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    s->dpi = 96;
    s->f[F_HOST] = (field){ .max = 253, .nospace = true, .label = L"Indirizzo del Mac", .hint = L"es. 192.168.1.10 o mac.local" };
    s->f[F_PORT] = (field){ .max = 5, .digits = true, .label = L"Porta", .hint = L"5900" };
    s->f[F_USER] = (field){ .max = 63, .label = L"Utente macOS", .hint = L"nome breve" };
    s->f[F_PASS] = (field){ .max = 63, .secret = true, .label = L"Password", .hint = L"" };
    s->focus = F_HOST;
    s->caret_on = true;
    s->dirty = true;
    return s;
}

void cs_destroy(connscreen *s)
{
    if (!s) return;
    secure_zero(s->f[F_PASS].text, sizeof s->f[F_PASS].text);
    cv_free(&s->cv);
    secure_zero(s, sizeof *s);
    free(s);
}

void cs_set_dpi(connscreen *s, int dpi)
{
    if (dpi < 48) dpi = 96;
    if (dpi == s->dpi && s->laid_out) return;
    s->dpi = dpi;
    s->laid_out = false;
    s->dirty = true;
}

static void field_set(field *f, const wchar_t *t)
{
    size_t n = t ? wcslen(t) : 0;
    n = MIN(n, (size_t)f->max);
    if (n) memcpy(f->text, t, n * sizeof *t);
    f->text[n] = 0;
    f->len = f->caret = (int)n;
    f->all = false;
    f->scroll = 0;
}

void cs_set_macs(connscreen *s, const cs_mac *m, int n)
{
    s->nmacs = MAX(0, MIN(n, CS_MAX_MACS));
    if (s->nmacs) memcpy(s->macs, m, (size_t)s->nmacs * sizeof *m);
    s->laid_out = false;
    s->dirty = true;
}

void cs_set_form(connscreen *s, const wchar_t *host, int port, const wchar_t *user, bool remember)
{
    wchar_t p[8];
    _snwprintf(p, ARRAY_LEN(p) - 1, L"%d", port > 0 && port <= 65535 ? port : 5900);
    p[ARRAY_LEN(p) - 1] = 0;
    field_set(&s->f[F_HOST], host);
    field_set(&s->f[F_PORT], p);
    field_set(&s->f[F_USER], user);
    s->remember = remember;
    s->dirty = true;
}

void cs_focus_default(connscreen *s)
{
    s->focus = !s->f[F_HOST].len ? F_HOST : !s->f[F_USER].len ? F_USER : F_PASS;
    s->caret_on = true;
    s->dirty = true;
}

void cs_set_state(connscreen *s, int state, const wchar_t *msg)
{
    s->state = state;
    wcsncpy(s->msg, msg ? msg : L"", ARRAY_LEN(s->msg) - 1);
    s->msg[ARRAY_LEN(s->msg) - 1] = 0;
    if (state == CS_ERROR) cs_focus_default(s);
    s->dirty = true;
}

void cs_set_closable(connscreen *s, bool on) { if (s->closable != on) { s->closable = on; s->dirty = true; } }
int cs_state(const connscreen *s) { return s->state; }
bool cs_dirty(const connscreen *s) { return s->dirty || !s->laid_out; }

static bool layout(connscreen *s)
{
    canvas *c = &s->cv;
    int y, x0, inner, half;
    if (s->laid_out) return s->w > 0;
    s->laid_out = true;
    s->w = s->h = 0;
    if (!cv_set_dpi(c, s->dpi)) return false;
    s->w = cv_s(c, CARD_W);
    x0 = cv_s(c, PAD);
    inner = s->w - 2 * x0;
    y = cv_s(c, PAD) + cv_s(c, 36) + cv_s(c, 22);           /* title + subtitle */
    s->macs_y = y;
    if (s->nmacs) {
        y += cv_s(c, 30);                                   /* section caption */
        for (int i = 0; i < s->nmacs; i++) {
            s->row_rc[i] = (rect_t){ x0 - cv_s(c, 8), y, inner + cv_s(c, 16), cv_s(c, ROW_H) };
            s->forget_rc[i] = (rect_t){ s->row_rc[i].x + s->row_rc[i].w - cv_s(c, 44), y + (cv_s(c, ROW_H) - cv_s(c, 32)) / 2,
                                        cv_s(c, 32), cv_s(c, 32) };
            y += cv_s(c, ROW_H + ROW_GAP);
        }
    }
    s->form_y = y + cv_s(c, 8);
    y = s->form_y + cv_s(c, 30) + cv_s(c, LABEL_H);         /* section caption, field labels */
    s->f[F_HOST].rc = (rect_t){ x0, y, inner - cv_s(c, PORT_W + 12), cv_s(c, FIELD_H) };
    s->f[F_PORT].rc = (rect_t){ x0 + inner - cv_s(c, PORT_W), y, cv_s(c, PORT_W), cv_s(c, FIELD_H) };
    y += cv_s(c, FIELD_H + 14 + LABEL_H);
    half = (inner - cv_s(c, 12)) / 2;
    s->f[F_USER].rc = (rect_t){ x0, y, half, cv_s(c, FIELD_H) };
    s->f[F_PASS].rc = (rect_t){ x0 + inner - half, y, half, cv_s(c, FIELD_H) };
    y += cv_s(c, FIELD_H + 22);
    s->button_rc = (rect_t){ x0 + inner - cv_s(c, BTN_W), y, cv_s(c, BTN_W), cv_s(c, BTN_H) };
    s->remember_rc = (rect_t){ x0, y, s->button_rc.x - x0 - cv_s(c, 12), cv_s(c, BTN_H) };
    y += cv_s(c, BTN_H + 12);
    s->status_rc = (rect_t){ x0, y, inner, cv_s(c, 36) };
    s->h = y + cv_s(c, 36) + cv_s(c, PAD - 8);
    s->dirty = true;
    return true;
}

void cs_size(connscreen *s, int *w, int *h)
{
    layout(s);
    *w = s->w;
    *h = s->h;
}

/* ---- drawing ------------------------------------------------------ */

static void caption(canvas *c, int x, int y, int w, const wchar_t *t)
{
    cv_text(c, (rect_t){ x, y, w, cv_s(c, 22) }, CV_FONT_SMALL, t, -1, DT_LEFT | DT_VCENTER | DT_SINGLELINE, CV_TEXT_DIM);
}

static void draw_field(connscreen *s, int i)
{
    canvas *c = &s->cv;
    field *f = &s->f[i];
    rect_t r = f->rc, tr;
    bool focused = s->focus == i && s->state != CS_BUSY, hov = s->hover == HIT(HIT_FIELD, i);
    wchar_t shown[256];
    int pad = cv_s(c, 10), avail = r.w - 2 * pad, caret_x, first;
    int len = f->len;

    caption(c, r.x, r.y - cv_s(c, LABEL_H), r.w, f->label);
    cv_fill(c, r, cv_s(c, CTL_RADIUS), hov && !focused ? 0xFF333336u : CV_FIELD);
    cv_outline(c, r, cv_s(c, CTL_RADIUS), CV_HAIRLINE);
    if (focused)    /* Windows 11: accent underline on the focused field */
        cv_fill(c, (rect_t){ r.x + 1, r.y + r.h - cv_s(c, 2), r.w - 2, cv_s(c, 2) }, cv_s(c, 1), CV_ACCENT);

    if (f->secret) { for (int k = 0; k < len; k++) shown[k] = 0x2022; }
    else if (len) memcpy(shown, f->text, (size_t)len * sizeof *shown);
    shown[len] = 0;

    /* Horizontal scroll: keep the caret inside the field; text starts at character `first`. */
    caret_x = cv_text_w(c, CV_FONT_TEXT, shown, f->caret);
    if (caret_x - f->scroll > avail) f->scroll = caret_x - avail;
    if (caret_x < f->scroll) f->scroll = caret_x;
    if (f->scroll < 0) f->scroll = 0;
    first = f->scroll ? MIN(f->caret, cv_char_at(c, CV_FONT_TEXT, shown, len, f->scroll)) : 0;
    tr = (rect_t){ r.x + pad, r.y, avail, r.h };

    if (len == 0 && !focused) {
        cv_text(c, tr, CV_FONT_TEXT, f->hint, -1, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS, 0xFF77777Au);
    } else {
        if (f->all && focused && len) {
            int tw = cv_text_w(c, CV_FONT_TEXT, shown + first, len - first);
            cv_fill(c, (rect_t){ tr.x, r.y + cv_s(c, 7), MIN(tw, avail), r.h - cv_s(c, 14) }, 0, 0x8060CDFFu);
        }
        cv_text(c, tr, CV_FONT_TEXT, shown + first, len - first, DT_LEFT | DT_VCENTER | DT_SINGLELINE,
                s->state == CS_BUSY ? CV_TEXT_DIM : CV_TEXT);
        if (focused && s->caret_on && !f->all) {
            int cx = tr.x + cv_text_w(c, CV_FONT_TEXT, shown + first, f->caret - first);
            cv_fill(c, (rect_t){ MIN(cx, tr.x + avail), r.y + cv_s(c, 8), MAX(1, cv_s(c, 1)), r.h - cv_s(c, 16) }, 0, CV_TEXT);
        }
    }
    secure_zero(shown, sizeof shown);
}

const u32 *cs_render(connscreen *s, int *w, int *h)
{
    canvas *c = &s->cv;
    int x0, inner, r;
    bool busy = s->state == CS_BUSY;
    *w = *h = 0;
    if (!layout(s)) { s->dirty = false; return NULL; }
    *w = s->w;
    *h = s->h;
    if (!s->dirty && c->px && c->w == s->w && c->h == s->h) return c->px;
    if (!cv_begin(c, s->w, s->h)) { s->dirty = false; *w = *h = 0; return NULL; }
    x0 = cv_s(c, PAD);
    inner = s->w - 2 * x0;
    r = cv_s(c, CARD_RADIUS);

    cv_fill(c, (rect_t){ 0, 0, s->w, s->h }, r, CV_PANEL);
    cv_outline(c, (rect_t){ 0, 0, s->w, s->h }, r, CV_HAIRLINE);
    cv_text(c, (rect_t){ x0, cv_s(c, PAD), inner, cv_s(c, 36) }, CV_FONT_TITLE, L"remmacc", -1,
            DT_LEFT | DT_VCENTER | DT_SINGLELINE, CV_TEXT);
    cv_text(c, (rect_t){ x0, cv_s(c, PAD + 36), inner, cv_s(c, 22) }, CV_FONT_SMALL,
            L"Controllo remoto per macOS tramite Condivisione schermo", -1, DT_LEFT | DT_VCENTER | DT_SINGLELINE, CV_TEXT_DIM);
    if (s->closable)
        cv_text(c, (rect_t){ x0, cv_s(c, PAD), inner, cv_s(c, 36) }, CV_FONT_SMALL, L"Esc: torna alla sessione", -1,
                DT_RIGHT | DT_VCENTER | DT_SINGLELINE, CV_TEXT_DIM);

    if (s->nmacs) {
        caption(c, x0, s->macs_y + cv_s(c, 4), inner, L"MAC SALVATI");
        for (int i = 0; i < s->nmacs; i++) {
            const cs_mac *m = &s->macs[i];
            rect_t rr = s->row_rc[i];
            wchar_t sub[400];
            bool hov = !busy && (s->hover == HIT(HIT_ROW, i) || s->hover == HIT(HIT_FORGET, i));
            if (hov) cv_fill(c, rr, cv_s(c, 8), CV_HOVER);
            cv_text(c, (rect_t){ rr.x + cv_s(c, 8), rr.y, cv_s(c, 36), rr.h }, CV_FONT_ICON, L"", -1,
                    DT_CENTER | DT_VCENTER | DT_SINGLELINE, busy ? CV_TEXT_DIM : CV_ACCENT);
            cv_text(c, (rect_t){ rr.x + cv_s(c, 52), rr.y + cv_s(c, 6), rr.w - cv_s(c, 104), cv_s(c, 22) }, CV_FONT_BOLD,
                    m->name[0] ? m->name : m->host, -1, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS,
                    busy ? CV_TEXT_DIM : CV_TEXT);
            if (m->port != 5900) _snwprintf(sub, ARRAY_LEN(sub) - 1, L"%ls @ %ls:%d", m->user, m->host, m->port);
            else _snwprintf(sub, ARRAY_LEN(sub) - 1, L"%ls @ %ls", m->user, m->host);
            sub[ARRAY_LEN(sub) - 1] = 0;
            cv_text(c, (rect_t){ rr.x + cv_s(c, 52), rr.y + cv_s(c, 26), rr.w - cv_s(c, 104), cv_s(c, 20) }, CV_FONT_SMALL,
                    sub, -1, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS, CV_TEXT_DIM);
            if (hov) {
                rect_t fr = s->forget_rc[i];
                if (s->hover == HIT(HIT_FORGET, i)) cv_fill(c, fr, cv_s(c, CTL_RADIUS), CV_HOVER);
                cv_text(c, fr, CV_FONT_ICON, L"", -1, DT_CENTER | DT_VCENTER | DT_SINGLELINE, CV_TEXT_DIM);
            }
        }
    }

    caption(c, x0, s->form_y + cv_s(c, 4), inner, s->nmacs ? L"NUOVA CONNESSIONE" : L"CONNESSIONE");
    for (int i = 0; i < NFIELDS; i++) draw_field(s, i);

    {   /* remember checkbox */
        rect_t rr = s->remember_rc, box = { rr.x, rr.y + (rr.h - cv_s(c, 20)) / 2, cv_s(c, 20), cv_s(c, 20) };
        bool hov = s->hover == HIT(HIT_REMEMBER, 0), foc = s->focus == FOCUS_REMEMBER && !busy;
        if (s->remember) {
            cv_fill(c, box, cv_s(c, 4), hov ? 0xE660CDFFu : CV_ACCENT);
            cv_text(c, box, CV_FONT_ICON, L"", -1, DT_CENTER | DT_VCENTER | DT_SINGLELINE, CV_ON_ACCENT);
        } else {
            cv_fill(c, box, cv_s(c, 4), hov ? 0xFF333336u : CV_FIELD);
            cv_outline(c, box, cv_s(c, 4), 0x66FFFFFFu);
        }
        if (foc) cv_outline(c, (rect_t){ box.x - 3, box.y - 3, box.w + 6, box.h + 6 }, cv_s(c, 6), CV_ACCENT);
        cv_text(c, (rect_t){ box.x + box.w + cv_s(c, 10), rr.y, rr.w - box.w - cv_s(c, 10), rr.h }, CV_FONT_SMALL,
                L"Ricorda indirizzo e utente (mai la password)", -1,
                DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS, CV_TEXT);
    }
    {   /* Connect / Cancel */
        rect_t b = s->button_rc;
        bool hov = s->hover == HIT(HIT_BUTTON, 0), foc = s->focus == FOCUS_BUTTON && !busy;
        bool enabled = busy || s->f[F_HOST].len > 0;
        if (busy) {
            cv_fill(c, b, cv_s(c, CTL_RADIUS), hov ? 0xFF3A3A3Eu : CV_FIELD);
            cv_outline(c, b, cv_s(c, CTL_RADIUS), CV_HAIRLINE);
            cv_text(c, b, CV_FONT_TEXT, L"Annulla", -1, DT_CENTER | DT_VCENTER | DT_SINGLELINE, CV_TEXT);
        } else {
            cv_fill(c, b, cv_s(c, CTL_RADIUS), !enabled ? 0x5960CDFFu : hov ? 0xE660CDFFu : CV_ACCENT);
            cv_text(c, b, CV_FONT_BOLD, L"Connetti", -1, DT_CENTER | DT_VCENTER | DT_SINGLELINE, CV_ON_ACCENT);
            if (foc) cv_outline(c, (rect_t){ b.x - 3, b.y - 3, b.w + 6, b.h + 6 }, cv_s(c, CTL_RADIUS + 2), CV_TEXT);
        }
    }
    {   /* status line */
        const wchar_t *t = s->msg[0] ? s->msg
                         : L"Invio per connetterti · Tab per spostarti tra i campi";
        u32 col = s->state == CS_ERROR ? CV_ERROR_TEXT : CV_TEXT_DIM;
        cv_text(c, s->status_rc, CV_FONT_SMALL, t, -1, DT_LEFT | DT_TOP | DT_WORDBREAK | DT_END_ELLIPSIS, col);
    }
    s->dirty = false;
    return c->px;
}

/* ---- input -------------------------------------------------------- */

static int hit(connscreen *s, int x, int y)
{
    if (!layout(s)) return HIT_NONE;
    for (int i = 0; i < s->nmacs; i++) {
        if (in(s->forget_rc[i], x, y)) return HIT(HIT_FORGET, i);
        if (in(s->row_rc[i], x, y)) return HIT(HIT_ROW, i);
    }
    for (int i = 0; i < NFIELDS; i++)
        if (in(s->f[i].rc, x, y)) return HIT(HIT_FIELD, i);
    if (in(s->remember_rc, x, y)) return HIT(HIT_REMEMBER, 0);
    if (in(s->button_rc, x, y)) return HIT(HIT_BUTTON, 0);
    return HIT_NONE;
}

static void set_focus(connscreen *s, int f)
{
    if (s->focus < NFIELDS) s->f[s->focus].all = false;
    s->focus = (f + NFOCUS) % NFOCUS;
    s->caret_on = true;
    s->dirty = true;
}

static void pick(connscreen *s, int i)
{
    cs_set_form(s, s->macs[i].host, s->macs[i].port, s->macs[i].user, true);
    secure_zero(s->f[F_PASS].text, sizeof s->f[F_PASS].text);
    s->f[F_PASS].len = s->f[F_PASS].caret = 0;
    s->f[F_PASS].all = false;
    set_focus(s, F_PASS);
}

static int try_connect(connscreen *s)
{
    if (!s->f[F_HOST].len) { set_focus(s, F_HOST); return CS_REDRAW; }
    return CS_CONNECT;
}

int cs_mouse(connscreen *s, UINT msg, int x, int y, int *arg)
{
    int h = msg == WM_MOUSELEAVE ? HIT_NONE : hit(s, x, y), kind = h / 16, i = h % 16;
    if (msg == WM_MOUSEMOVE || msg == WM_MOUSELEAVE) {
        if (h == s->hover) return CS_NONE;
        s->hover = h;
        s->dirty = true;
        return CS_REDRAW;
    }
    if (msg != WM_LBUTTONDOWN && msg != WM_LBUTTONDBLCLK) return CS_NONE;
    if (s->state == CS_BUSY) return kind == HIT_BUTTON ? CS_CANCEL : CS_NONE;
    switch (kind) {
    case HIT_FORGET: *arg = i; return CS_FORGET;
    case HIT_ROW: pick(s, i); return CS_REDRAW;
    case HIT_REMEMBER: s->remember = !s->remember; set_focus(s, FOCUS_REMEMBER); return CS_REDRAW;
    case HIT_BUTTON: return try_connect(s);
    case HIT_FIELD: {
        field *f = &s->f[i];
        set_focus(s, i);
        if (msg == WM_LBUTTONDBLCLK) { f->all = true; return CS_REDRAW; }
        if (f->secret) { f->caret = f->len; return CS_REDRAW; }
        {
            canvas *c = &s->cv;
            int first = f->scroll ? cv_char_at(c, CV_FONT_TEXT, f->text, f->len, f->scroll) : 0;
            f->caret = first + cv_char_at(c, CV_FONT_TEXT, f->text + first, f->len - first,
                                          x - f->rc.x - cv_s(c, 10));
            f->caret = MIN(f->caret, f->len);
        }
        return CS_REDRAW;
    }
    default: return CS_NONE;
    }
}

int cs_cursor(connscreen *s, int x, int y)
{
    int kind = hit(s, x, y) / 16;
    if (s->state == CS_BUSY) return kind == HIT_BUTTON ? CS_CURSOR_HAND : CS_CURSOR_ARROW;
    return kind == HIT_FIELD ? CS_CURSOR_IBEAM : kind != HIT_NONE ? CS_CURSOR_HAND : CS_CURSOR_ARROW;
}

static bool accepts(const field *f, wchar_t ch)
{
    if (ch < 32 || ch == 127 || (ch >= 0xD800 && ch <= 0xDFFF)) return false;
    if (f->digits) return ch >= L'0' && ch <= L'9';
    if (f->nospace && ch == L' ') return false;
    return true;
}

static void clear_all(field *f)
{
    if (!f->all) return;
    secure_zero(f->text, sizeof f->text);
    f->len = f->caret = 0;
    f->all = false;
}

static bool insert(field *f, wchar_t ch)
{
    if (!accepts(f, ch)) return false;
    clear_all(f);
    if (f->len >= f->max) return false;
    memmove(f->text + f->caret + 1, f->text + f->caret, (size_t)(f->len - f->caret) * sizeof *f->text);
    f->text[f->caret++] = ch;
    f->text[++f->len] = 0;
    return true;
}

int cs_char(connscreen *s, wchar_t ch)
{
    if (s->state == CS_BUSY || s->focus >= NFIELDS) return CS_NONE;
    if (!insert(&s->f[s->focus], ch)) return CS_NONE;
    s->caret_on = true;
    s->dirty = true;
    if (s->state == CS_ERROR) { s->state = CS_IDLE; s->msg[0] = 0; }
    return CS_REDRAW;
}

static void paste(connscreen *s, HWND hwnd)
{
    field *f = &s->f[s->focus];
    HANDLE hmem;
    const wchar_t *p;
    if (!IsClipboardFormatAvailable(CF_UNICODETEXT) || !OpenClipboard(hwnd)) return;
    hmem = GetClipboardData(CF_UNICODETEXT);
    p = hmem ? GlobalLock(hmem) : NULL;
    if (p) {
        size_t cap = GlobalSize(hmem) / sizeof(wchar_t);
        clear_all(f);
        /* one line only; leading / trailing blanks dropped for addresses and names */
        for (size_t k = 0; k < cap && p[k] && p[k] != L'\r' && p[k] != L'\n'; k++) {
            wchar_t next = k + 1 < cap ? p[k + 1] : 0;
            if (!f->secret && p[k] == L' ' && (f->len == 0 || next == 0 || next == L'\r' || next == L'\n'))
                continue;
            insert(f, p[k]);
        }
        GlobalUnlock(hmem);
    }
    CloseClipboard();
}

static void copy(connscreen *s, HWND hwnd)
{
    field *f = &s->f[s->focus];
    HGLOBAL h;
    if (f->secret || !f->len || !OpenClipboard(hwnd)) return;     /* the password never leaves */
    EmptyClipboard();
    h = GlobalAlloc(GMEM_MOVEABLE, (size_t)(f->len + 1) * sizeof(wchar_t));
    if (h) {
        wchar_t *d = GlobalLock(h);
        if (d) { memcpy(d, f->text, (size_t)(f->len + 1) * sizeof(wchar_t)); GlobalUnlock(h); }
        if (!d || !SetClipboardData(CF_UNICODETEXT, h)) GlobalFree(h);
    }
    CloseClipboard();
}

int cs_key(connscreen *s, HWND hwnd, UINT vk, bool ctrl, bool shift)
{
    field *f = s->focus < NFIELDS ? &s->f[s->focus] : NULL;
    if (vk == VK_ESCAPE) {
        if (s->state == CS_BUSY) return CS_CANCEL;
        if (f && f->all) { f->all = false; s->dirty = true; return CS_REDRAW; }
        return s->closable ? CS_CLOSE : CS_NONE;
    }
    if (s->state == CS_BUSY) return CS_NONE;
    s->caret_on = true;
    s->dirty = true;
    switch (vk) {
    case VK_TAB: set_focus(s, s->focus + (shift ? -1 : 1)); return CS_REDRAW;
    case VK_RETURN:
        if (s->focus == FOCUS_REMEMBER) { s->remember = !s->remember; return CS_REDRAW; }
        return try_connect(s);
    case VK_SPACE:
        if (s->focus == FOCUS_REMEMBER) { s->remember = !s->remember; return CS_REDRAW; }
        if (s->focus == FOCUS_BUTTON) return try_connect(s);
        return CS_NONE;          /* the space itself arrives as WM_CHAR */
    case VK_UP: case VK_DOWN:
        if (f) set_focus(s, s->focus + (vk == VK_UP ? -2 : 2));
        return CS_REDRAW;
    default: break;
    }
    if (!f) return CS_NONE;
    if (ctrl) {
        if (vk == 'A') { f->all = f->len > 0; return CS_REDRAW; }
        if (vk == 'V') { paste(s, hwnd); return CS_REDRAW; }
        if (vk == 'C') { copy(s, hwnd); return CS_NONE; }
        if (vk == 'X') { copy(s, hwnd); if (!f->secret) { f->all = true; clear_all(f); } return CS_REDRAW; }
        return CS_NONE;
    }
    switch (vk) {
    case VK_BACK:
        if (f->all) clear_all(f);
        else if (f->caret > 0) {
            memmove(f->text + f->caret - 1, f->text + f->caret, (size_t)(f->len - f->caret + 1) * sizeof *f->text);
            f->caret--; f->len--;
        }
        break;
    case VK_DELETE:
        if (f->all) clear_all(f);
        else if (f->caret < f->len) {
            memmove(f->text + f->caret, f->text + f->caret + 1, (size_t)(f->len - f->caret) * sizeof *f->text);
            f->len--;
        }
        break;
    case VK_LEFT: f->all = false; if (f->caret > 0) f->caret--; break;
    case VK_RIGHT: f->all = false; if (f->caret < f->len) f->caret++; break;
    case VK_HOME: f->all = false; f->caret = 0; break;
    case VK_END: f->all = false; f->caret = f->len; break;
    default: return CS_NONE;
    }
    if (f->len < (int)ARRAY_LEN(f->text)) f->text[f->len] = 0;
    return CS_REDRAW;
}

int cs_blink(connscreen *s)
{
    if (s->state == CS_BUSY || s->focus >= NFIELDS) return CS_NONE;
    s->caret_on = !s->caret_on;
    s->dirty = true;
    return CS_REDRAW;
}

bool cs_get_form(connscreen *s, wchar_t *host, size_t hostn, int *port, wchar_t *user, size_t usern, bool *remember)
{
    long p = wcstol(s->f[F_PORT].text, NULL, 10);
    if (!s->f[F_HOST].len || !hostn || !usern) return false;
    wcsncpy(host, s->f[F_HOST].text, hostn - 1);
    host[hostn - 1] = 0;
    wcsncpy(user, s->f[F_USER].text, usern - 1);
    user[usern - 1] = 0;
    *port = s->f[F_PORT].len ? (int)p : 5900;
    *remember = s->remember;
    return *port > 0 && *port <= 65535;
}

void cs_take_password(connscreen *s, wchar_t *out, size_t n)
{
    field *f = &s->f[F_PASS];
    if (n) {
        size_t k = MIN((size_t)f->len, n - 1);
        memcpy(out, f->text, k * sizeof *out);
        out[k] = 0;
    }
    secure_zero(f->text, sizeof f->text);
    f->len = f->caret = 0;
    f->all = false;
    s->dirty = true;
}
