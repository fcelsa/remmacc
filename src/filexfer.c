/* The file-transfer window: see filexfer.h. */
#define COBJMACROS
#include "filexfer.h"
#include "fxeng.h"
#include "srv_link.h"
#include <commctrl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <uxtheme.h>
#include <stdio.h>
#include <wchar.h>

enum {
    IDC_LLABEL = 101, IDC_LCOMBO, IDC_LPATH, IDC_LLIST,
    IDC_RLABEL = 111, IDC_RCOMBO, IDC_RPATH, IDC_RLIST,
    IDC_TO_MAC = 121, IDC_TO_PC, IDC_MKDIR, IDC_PREVIEW, IDC_REFRESH,
    IDC_PROGRESS = 131, IDC_STATUS, IDC_CANCEL,
};
#define WM_FX_DONE     (WM_APP + 40)
#define WM_FX_PROGRESS (WM_APP + 41)
#define WM_FX_ASK      (WM_APP + 42)
#define PING_MS 10000
#define HEAD_BYTES (64u << 10)
#define MAX_LROOTS 32

typedef enum { C_ROOTS, C_LIST, C_MKDIR, C_HEAD, C_COPY } ckind;

typedef struct cmd {
    ckind kind;
    char path[RMCP_MAX_PATH + 1];
    wchar_t select[FX_NAME];        /* LIST: the name to select once listed */
    fx_item item;                   /* HEAD: the entry previewed */
    fx_job job;                     /* COPY */
    fx_item *items;                 /* COPY: owned copy of the selection */
    /* results */
    int st;                         /* RMCP_F_* or -1 (connection) */
    wchar_t err[200];
    fx_list list;
    rmcp_froot roots[RMCP_F_MAX_ROOTS];
    int nroots;
    uint8_t *head;
    size_t head_len;
} cmd;

typedef struct pane {
    HWND label, combo, path, list;
    bool remote;
    fx_list items;
    bool has_parent;
    wchar_t lcwd[FX_LPATH];
    char rcwd[RMCP_MAX_PATH + 1];
    bool rknown;                    /* rcwd has been listed */
} pane;

static struct {
    HWND wnd, owner, preview;
    char host[256];
    HFONT font, bold, mono;
    int dpi;
    pane p[2];                      /* 0 = this PC, 1 = the Mac */
    int active;
    HIMAGELIST sysimg;
    int icon_dir, icon_file;
    struct { wchar_t ext[16]; int icon; } icons[128];
    int nicons;
    wchar_t lroots[MAX_LROOTS][FX_LPATH];
    int nlroots;
    rmcp_froot rroots[RMCP_F_MAX_ROOTS];
    int nrroots;
    /* worker */
    HANDLE thread, ev;
    CRITICAL_SECTION cs;            /* pending, conn, progress */
    cmd *pending;
    srv_conn *conn;
    volatile LONG quit, cancel;
    bool busy, copying, connected;
    fx_progress prog;
    wchar_t prog_name[FX_LPATH];
    bool prog_posted;
    bool inited;
} F;

static int S(int v) { return MulDiv(v, F.dpi ? F.dpi : 96, 96); }

/* ---------- formatting ---------- */

static void fmt_size(wchar_t *out, size_t cap, uint64_t b)
{
    static const wchar_t *const u[] = { L"KB", L"MB", L"GB", L"TB" };
    double v = (double)b;
    int i = -1;
    if (b < 1024) { _snwprintf(out, cap - 1, L"%llu byte", (unsigned long long)b); out[cap - 1] = 0; return; }
    while (v >= 1024 && i < 3) { v /= 1024; i++; }
    _snwprintf(out, cap - 1, v < 10 ? L"%.1f %ls" : L"%.0f %ls", v, u[i]);
    out[cap - 1] = 0;
    for (wchar_t *p = out; *p; p++) if (*p == L'.') *p = L',';
}

static void fmt_time(wchar_t *out, size_t cap, int64_t t)
{
    ULARGE_INTEGER u;
    FILETIME ft;
    SYSTEMTIME st, lt;
    wchar_t d[64], h[32];
    out[0] = 0;
    if (t <= 0) return;
    u.QuadPart = (ULONGLONG)(t + 11644473600LL) * 10000000ULL;
    ft.dwLowDateTime = u.LowPart;
    ft.dwHighDateTime = u.HighPart;
    if (!FileTimeToSystemTime(&ft, &st) || !SystemTimeToTzSpecificLocalTime(NULL, &st, &lt)) return;
    GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, DATE_SHORTDATE, &lt, NULL, d, ARRAY_LEN(d), NULL);
    GetTimeFormatEx(LOCALE_NAME_USER_DEFAULT, TIME_NOSECONDS, &lt, NULL, h, ARRAY_LEN(h));
    _snwprintf(out, cap - 1, L"%ls %ls", d, h);
    out[cap - 1] = 0;
}

static void status(const wchar_t *fmt, ...)
{
    wchar_t t[600];
    va_list ap;
    va_start(ap, fmt);
    _vsnwprintf(t, ARRAY_LEN(t) - 1, fmt, ap);
    va_end(ap);
    t[ARRAY_LEN(t) - 1] = 0;
    SetDlgItemTextW(F.wnd, IDC_STATUS, t);
}

static int icon_for(const fx_item *it)
{
    const wchar_t *ext;
    SHFILEINFOW sfi;
    if (it->dir) return F.icon_dir;
    ext = wcsrchr(it->name, L'.');
    if (!ext || wcslen(ext) >= 16) return F.icon_file;
    for (int i = 0; i < F.nicons; i++) if (!_wcsicmp(F.icons[i].ext, ext)) return F.icons[i].icon;
    memset(&sfi, 0, sizeof sfi);
    if (!SHGetFileInfoW(ext, FILE_ATTRIBUTE_NORMAL, &sfi, sizeof sfi, SHGFI_SYSICONINDEX | SHGFI_SMALLICON | SHGFI_USEFILEATTRIBUTES))
        return F.icon_file;
    if (F.nicons < (int)ARRAY_LEN(F.icons)) {
        wcscpy(F.icons[F.nicons].ext, ext);
        F.icons[F.nicons++].icon = sfi.iIcon;
    }
    return sfi.iIcon;
}

/* ---------- worker ---------- */

static bool link_send(void *ctx, const uint8_t *m, size_t n) { return srvlink_send(ctx, m, n); }
static bool link_recv(void *ctx, uint8_t *buf, size_t cap, size_t *n) { return srvlink_recv(ctx, buf, cap, n); }

static fx_answer ask_cb(void *ud, const wchar_t *name, bool *for_all)
{
    (void)ud;
    return (fx_answer)SendMessageW(F.wnd, WM_FX_ASK, (WPARAM)for_all, (LPARAM)name);
}

static void progress_cb(void *ud, const fx_progress *p)
{
    bool post;
    (void)ud;
    EnterCriticalSection(&F.cs);
    F.prog = *p;
    if (p->current) wcsncpy(F.prog_name, p->current, FX_LPATH - 1);
    F.prog.current = NULL;
    post = !F.prog_posted;
    F.prog_posted = true;
    LeaveCriticalSection(&F.cs);
    if (post) PostMessageW(F.wnd, WM_FX_PROGRESS, 0, 0);
}

static void drop_conn(fxe *e, bool *eng)
{
    srv_conn *c;
    EnterCriticalSection(&F.cs);
    c = F.conn;
    F.conn = NULL;
    LeaveCriticalSection(&F.cs);
    if (c) srvlink_close(c);
    if (*eng) fxe_free(e);
    *eng = false;
}

static int run(cmd *c, fxe *e)
{
    switch (c->kind) {
    case C_ROOTS: return c->st = fxe_roots(e, c->roots, &c->nroots);
    case C_LIST: return c->st = fxe_list(e, c->path, &c->list);
    case C_MKDIR: return c->st = fxe_mkdir(e, c->path);
    case C_HEAD:
        if (c->item.dir) return c->st = RMCP_F_OK;
        if (!(c->head = malloc(HEAD_BYTES))) return c->st = RMCP_F_IO;
        return c->st = fxe_read_head(e, c->path, c->head, HEAD_BYTES, &c->head_len);
    case C_COPY: {
        int r;
        c->job.ud = NULL;
        c->job.ask = ask_cb;
        c->job.progress = progress_cb;
        c->job.cancel = &F.cancel;
        r = fxe_copy(e, &c->job);
        return c->st = r < 0 ? -1 : r;
    }
    }
    return -1;
}

static DWORD WINAPI worker(void *arg)
{
    fxe e;
    bool eng = false;
    (void)arg;
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    for (;;) {
        DWORD w = WaitForSingleObject(F.ev, PING_MS);
        cmd *c;
        if (F.quit) break;
        EnterCriticalSection(&F.cs);
        c = F.pending;
        F.pending = NULL;
        LeaveCriticalSection(&F.cs);
        if (!c) {
            if (w == WAIT_TIMEOUT && eng && !fxe_ping(&e)) drop_conn(&e, &eng);    /* the server drops idle connections */
            continue;
        }
        for (int attempt = 0; attempt < 2; attempt++) {
            if (!eng) {
                rmcp_info info;
                char err[200];
                srv_conn *cn = srvlink_connect_files(F.host, &info, err, sizeof err);
                if (!cn) {
                    c->st = -1;
                    if (!MultiByteToWideChar(CP_UTF8, 0, err, -1, c->err, ARRAY_LEN(c->err))) c->err[0] = 0;
                    break;
                }
                srvlink_set_timeout(cn, 60000);       /* a macOS privacy prompt can hold a request for a while */
                EnterCriticalSection(&F.cs);
                F.conn = cn;
                LeaveCriticalSection(&F.cs);
                if (!fxe_init(&e, cn, link_send, link_recv)) { drop_conn(&e, &eng); c->st = -1; break; }
                eng = true;
            }
            if (run(c, &e) >= 0) break;
            drop_conn(&e, &eng);
            if (c->kind == C_COPY || F.quit) break;    /* a copy is not repeated by itself */
            fx_list_free(&c->list);
        }
        PostMessageW(F.wnd, WM_FX_DONE, 0, (LPARAM)c);
    }
    drop_conn(&e, &eng);
    CoUninitialize();
    return 0;
}

static void cmd_free(cmd *c)
{
    if (!c) return;
    fx_list_free(&c->list);
    free(c->items);
    free(c->head);
    free(c);
}

static bool post_cmd(cmd *c)
{
    if (F.busy) { cmd_free(c); MessageBeep(MB_OK); return false; }
    F.busy = true;
    EnterCriticalSection(&F.cs);
    F.pending = c;
    LeaveCriticalSection(&F.cs);
    SetEvent(F.ev);
    return true;
}

/* ---------- panes ---------- */

static void update_buttons(void);

static int selected_count(pane *p, int *first)
{
    int n = 0, i = -1;
    *first = -1;
    while ((i = ListView_GetNextItem(p->list, i, LVNI_SELECTED)) >= 0) {
        if (p->has_parent && i == 0) continue;
        if (*first < 0) *first = i;
        n++;
    }
    return n;
}

static fx_item *item_at(pane *p, int row)
{
    int k = row - (p->has_parent ? 1 : 0);
    return k >= 0 && k < p->items.n ? &p->items.v[k] : NULL;
}

static void show_items(pane *p, const wchar_t *select)
{
    int sel = 0;
    fx_list_sort(&p->items);
    ListView_SetItemCountEx(p->list, p->items.n + (p->has_parent ? 1 : 0), 0);
    if (select && select[0])
        for (int i = 0; i < p->items.n; i++)
            if (!_wcsicmp(p->items.v[i].name, select)) { sel = i + (p->has_parent ? 1 : 0); break; }
    ListView_SetItemState(p->list, -1, 0, LVIS_SELECTED | LVIS_FOCUSED);
    if (p->items.n + (p->has_parent ? 1 : 0) > 0) {
        ListView_SetItemState(p->list, sel, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
        ListView_EnsureVisible(p->list, sel, FALSE);
    }
    InvalidateRect(p->list, NULL, TRUE);
    update_buttons();
}

static bool local_is_root(const wchar_t *d) { return wcslen(d) <= 3; }       /* "C:\" */

static bool local_go(const wchar_t *dir, const wchar_t *select)
{
    pane *p = &F.p[0];
    fx_list l = { 0 };
    int er = fx_local_list(dir, &l);
    if (er) {
        wchar_t m[200];
        if (!FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, NULL, (DWORD)er, 0, m, ARRAY_LEN(m), NULL))
            _snwprintf(m, ARRAY_LEN(m) - 1, L"errore %d", er);
        m[ARRAY_LEN(m) - 1] = 0;
        status(L"%ls: %ls", dir, m);
        fx_list_free(&l);
        return false;
    }
    fx_list_free(&p->items);
    p->items = l;
    wcsncpy(p->lcwd, dir, FX_LPATH - 1);
    p->has_parent = !local_is_root(p->lcwd);
    SetWindowTextW(p->path, p->lcwd);
    show_items(p, select);
    return true;
}

static const rmcp_froot *root_of(const char *path)
{
    const rmcp_froot *best = NULL;
    for (int i = 0; i < F.nrroots; i++)
        if (rmcp_path_under(path, F.rroots[i].path) && (!best || strlen(F.rroots[i].path) > strlen(best->path))) best = &F.rroots[i];
    return best;
}

static void remote_go(const char *path, const wchar_t *select)
{
    cmd *c = calloc(1, sizeof *c);
    if (!c) return;
    c->kind = C_LIST;
    snprintf(c->path, sizeof c->path, "%s", path);
    if (select) wcsncpy(c->select, select, FX_NAME - 1);
    if (post_cmd(c)) status(L"Lettura della cartella del Mac…");
}

static void remote_shown(cmd *c)
{
    pane *p = &F.p[1];
    const rmcp_froot *r;
    wchar_t w[RMCP_MAX_PATH + 1];
    if (c->st != RMCP_F_OK) {
        if (!MultiByteToWideChar(CP_UTF8, 0, c->path, -1, w, ARRAY_LEN(w))) w[0] = 0;
        status(L"%ls: %ls%ls%ls", w, fx_status_text(c->st), c->err[0] ? L" — " : L"", c->err);
        return;
    }
    fx_list_free(&p->items);
    p->items = c->list;
    memset(&c->list, 0, sizeof c->list);
    snprintf(p->rcwd, sizeof p->rcwd, "%s", c->path);
    p->rknown = true;
    r = root_of(p->rcwd);
    p->has_parent = r && strcmp(r->path, p->rcwd) != 0;
    if (!MultiByteToWideChar(CP_UTF8, 0, p->rcwd, -1, w, ARRAY_LEN(w))) w[0] = 0;
    SetWindowTextW(p->path, w);
    if (r) SendMessageW(p->combo, CB_SETCURSEL, (WPARAM)(r - F.rroots), 0);
    show_items(p, c->select);
    status(L"Pronto");
}

static void go_up(pane *p)
{
    if (!p->has_parent) return;
    if (!p->remote) {
        wchar_t d[FX_LPATH], name[FX_NAME];
        wchar_t *s;
        wcscpy(d, p->lcwd);
        s = wcsrchr(d, L'\\');
        if (!s) return;
        wcsncpy(name, s + 1, FX_NAME - 1);
        name[FX_NAME - 1] = 0;
        if (s - d == 2) s[1] = 0;           /* "C:\x" -> "C:\" */
        else *s = 0;
        local_go(d, name);
    } else {
        char d[RMCP_MAX_PATH + 1];
        wchar_t name[FX_NAME];
        const char *s = strrchr(p->rcwd, '/');
        if (!s) return;
        if (!MultiByteToWideChar(CP_UTF8, 0, s + 1, -1, name, FX_NAME)) name[0] = 0;
        snprintf(d, sizeof d, "%s", p->rcwd);
        if (!fx_rpath_parent(d)) return;
        remote_go(d, name);
    }
}

static void preview_show(const fx_item *it, const wchar_t *where, const uint8_t *data, size_t len, bool truncated);

static void activate(pane *p, int row)
{
    fx_item *it;
    if (p->has_parent && row == 0) { go_up(p); return; }
    if (!(it = item_at(p, row))) return;
    if (!it->dir) {
        SendMessageW(F.wnd, WM_COMMAND, IDC_PREVIEW, 0);
        return;
    }
    if (!p->remote) {
        wchar_t d[FX_LPATH];
        fx_path_join(d, ARRAY_LEN(d), p->lcwd, it->name);
        local_go(d, NULL);
    } else {
        char d[RMCP_MAX_PATH + 1];
        if (fx_rpath_join(d, sizeof d, p->rcwd, it->name)) remote_go(d, NULL);
        else status(L"Percorso troppo lungo");
    }
}

static void refresh(pane *p, const wchar_t *select)
{
    if (!p->remote) local_go(p->lcwd, select);
    else if (p->rknown) remote_go(p->rcwd, select);
}

/* ---------- preview ---------- */

/* The text of a file's first bytes, or NULL if it does not look like text. Lines end in \r\n. */
static wchar_t *as_text(const uint8_t *b, size_t n, bool truncated)
{
    wchar_t *w = NULL, *out;
    int wn = 0;
    size_t o = 0;
    if (n >= 2 && ((b[0] == 0xff && b[1] == 0xfe) || (b[0] == 0xfe && b[1] == 0xff))) {     /* UTF-16 with a BOM */
        bool be = b[0] == 0xfe;
        wn = (int)((n - 2) / 2);
        if (!(w = malloc(((size_t)wn + 1) * sizeof *w))) return NULL;
        for (int i = 0; i < wn; i++) w[i] = be ? (wchar_t)(b[2 + 2 * i] << 8 | b[3 + 2 * i]) : (wchar_t)(b[2 + 2 * i] | b[3 + 2 * i] << 8);
    } else {
        size_t len = n;
        if (len >= 3 && b[0] == 0xef && b[1] == 0xbb && b[2] == 0xbf) { b += 3; len -= 3; }
        if (memchr(b, 0, len)) return NULL;
        if (truncated) {                                   /* a UTF-8 sequence cut by the 64 KB limit */
            size_t k = 0;
            while (k < 3 && k < len && (b[len - 1 - k] & 0xc0) == 0x80) k++;
            if (k < len && (b[len - 1 - k] & 0xc0) == 0xc0) len -= k + 1;
        }
        wn = len ? MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)b, (int)len, NULL, 0) : 0;
        if (len && wn > 0) {
            if (!(w = malloc(((size_t)wn + 1) * sizeof *w))) return NULL;
            MultiByteToWideChar(CP_UTF8, 0, (const char *)b, (int)len, w, wn);
        } else if (len) {                                  /* not UTF-8: Windows-1252, if it is mostly printable */
            size_t ctl = 0;
            for (size_t i = 0; i < len; i++) if (b[i] < 0x20 && b[i] != '\t' && b[i] != '\r' && b[i] != '\n' && b[i] != '\f') ctl++;
            if (ctl * 100 > len) return NULL;
            wn = MultiByteToWideChar(1252, 0, (const char *)b, (int)len, NULL, 0);
            if (wn <= 0 || !(w = malloc(((size_t)wn + 1) * sizeof *w))) return NULL;
            MultiByteToWideChar(1252, 0, (const char *)b, (int)len, w, wn);
        } else {
            wn = 0;
            if (!(w = malloc(sizeof *w))) return NULL;
        }
    }
    {   /* control characters other than tabs and line ends: not text */
        int ctl = 0;
        for (int i = 0; i < wn; i++) if (w[i] < 0x20 && w[i] != L'\t' && w[i] != L'\r' && w[i] != L'\n' && w[i] != L'\f') ctl++;
        if (ctl * 100 > wn + 1) { free(w); return NULL; }
    }
    if (!(out = malloc(((size_t)wn * 2 + 1) * sizeof *out))) { free(w); return NULL; }
    for (int i = 0; i < wn; i++) {
        if (w[i] == L'\r') { out[o++] = L'\r'; out[o++] = L'\n'; if (i + 1 < wn && w[i + 1] == L'\n') i++; }
        else if (w[i] == L'\n') { out[o++] = L'\r'; out[o++] = L'\n'; }
        else if (w[i]) out[o++] = w[i];
    }
    out[o] = 0;
    free(w);
    return out;
}

static LRESULT CALLBACK preview_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_SIZE: {
        HWND info = GetDlgItem(h, 1), text = GetDlgItem(h, 2);
        int w = LOWORD(lp), ht = HIWORD(lp), m = S(10), ih = S(110);
        MoveWindow(info, m, m, w - 2 * m, ih, TRUE);
        if (text) MoveWindow(text, m, m + ih + S(6), w - 2 * m, MAX(10, ht - ih - 2 * m - S(6)), TRUE);
        return 0;
    }
    case WM_CTLCOLORSTATIC:
        if ((HWND)lp == GetDlgItem(h, 2)) {               /* the text: on white, as an editor shows it */
            SetTextColor((HDC)wp, GetSysColor(COLOR_WINDOWTEXT));
            SetBkColor((HDC)wp, GetSysColor(COLOR_WINDOW));
            return (LRESULT)GetSysColorBrush(COLOR_WINDOW);
        }
        break;
    case WM_DESTROY:
        if (F.preview == h) F.preview = NULL;
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

static void preview_show(const fx_item *it, const wchar_t *where, const uint8_t *data, size_t len, bool truncated)
{
    static bool reg;
    wchar_t info[1600], sz[48], tm[96], title[FX_NAME + 32], *text = NULL;
    RECT r;
    HWND h, ctl;
    int w = S(760), ht = S(560);
    if (!reg) {
        WNDCLASSEXW wc = { sizeof wc };
        wc.lpfnWndProc = preview_proc;
        wc.hInstance = GetModuleHandleW(NULL);
        wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
        wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
        wc.lpszClassName = L"RemmaccPreview";
        wc.hIcon = LoadIconW(GetModuleHandleW(NULL), MAKEINTRESOURCEW(1));
        reg = RegisterClassExW(&wc) != 0;
    }
    if (F.preview) DestroyWindow(F.preview);
    if (!it->dir && data) text = as_text(data, len, truncated);
    fmt_size(sz, ARRAY_LEN(sz), it->size);
    fmt_time(tm, ARRAY_LEN(tm), it->mtime);
    {
        const wchar_t *ext = wcsrchr(it->name, L'.');
        wchar_t kind[64];
        if (it->dir) wcscpy(kind, L"Cartella");
        else if (ext && ext != it->name && wcslen(ext) < 20) _snwprintf(kind, ARRAY_LEN(kind) - 1, L"File %ls", ext + 1);
        else wcscpy(kind, L"File");
        kind[ARRAY_LEN(kind) - 1] = 0;
        _snwprintf(info, ARRAY_LEN(info) - 1, L"Nome:\t%ls\r\nPercorso:\t%ls\r\nTipo:\t%ls\r\n%ls%ls%ls\r\nModificato:\t%ls\r\n\r\n%ls",
                   it->name, where, kind, it->dir ? L"" : L"Dimensione:\t", it->dir ? L"" : sz, it->dir ? L"" : L"", tm,
                   it->dir ? L"" : text ? (truncated ? L"Contenuto (le prime 64 KB):" : L"Contenuto:")
                                        : L"Non è un file di testo: solo i dettagli.");
        info[ARRAY_LEN(info) - 1] = 0;
        if (!it->dir) {
            wchar_t bytes[64];
            _snwprintf(bytes, ARRAY_LEN(bytes) - 1, L" (%llu byte)", (unsigned long long)it->size);
            bytes[ARRAY_LEN(bytes) - 1] = 0;
            /* the size line gets the exact count too */
            {
                wchar_t *nl = wcsstr(info, L"\r\nModificato");
                if (nl && wcslen(info) + wcslen(bytes) < ARRAY_LEN(info) - 1) {
                    memmove(nl + wcslen(bytes), nl, (wcslen(nl) + 1) * sizeof *nl);
                    memcpy(nl, bytes, wcslen(bytes) * sizeof *nl);
                }
            }
        }
    }
    _snwprintf(title, ARRAY_LEN(title) - 1, L"Anteprima — %ls", it->name);
    title[ARRAY_LEN(title) - 1] = 0;
    GetWindowRect(F.wnd, &r);
    h = CreateWindowExW(0, L"RemmaccPreview", title, WS_OVERLAPPEDWINDOW, r.left + (r.right - r.left - w) / 2,
                        r.top + (r.bottom - r.top - ht) / 2, w, ht, F.wnd, NULL, GetModuleHandleW(NULL), NULL);
    if (!h) { free(text); return; }
    F.preview = h;
    ctl = CreateWindowExW(0, L"EDIT", info, WS_CHILD | WS_VISIBLE | ES_MULTILINE | ES_READONLY, 0, 0, 10, 10, h, (HMENU)1, NULL, NULL);
    SendMessageW(ctl, WM_SETFONT, (WPARAM)F.font, TRUE);
    {
        int tabs = 48;                                     /* dialog units: one tab stop after the labels */
        SendMessageW(ctl, EM_SETTABSTOPS, 1, (LPARAM)&tabs);
    }
    if (text) {
        ctl = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", text,
                              WS_CHILD | WS_VISIBLE | WS_VSCROLL | WS_HSCROLL | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | ES_AUTOHSCROLL | WS_TABSTOP,
                              0, 0, 10, 10, h, (HMENU)2, NULL, NULL);
        SendMessageW(ctl, EM_SETLIMITTEXT, 0, 0);
        SendMessageW(ctl, WM_SETFONT, (WPARAM)F.mono, TRUE);
        SetWindowTextW(ctl, text);
        free(text);
    } else {
        SetWindowPos(h, NULL, 0, 0, w, S(240), SWP_NOMOVE | SWP_NOZORDER);
    }
    ShowWindow(h, SW_SHOW);
    {
        RECT cr;
        GetClientRect(h, &cr);
        SendMessageW(h, WM_SIZE, 0, MAKELPARAM(cr.right, cr.bottom));
    }
    if (GetDlgItem(h, 2)) SetFocus(GetDlgItem(h, 2));
}

static void preview_local(pane *p, const fx_item *it)
{
    wchar_t path[FX_LPATH];
    uint8_t *buf = NULL;
    DWORD got = 0;
    fx_path_join(path, ARRAY_LEN(path), p->lcwd, it->name);
    if (!it->dir) {
        HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
        if (f != INVALID_HANDLE_VALUE) {
            if ((buf = malloc(HEAD_BYTES)) && !ReadFile(f, buf, HEAD_BYTES, &got, NULL)) got = 0;
            CloseHandle(f);
        }
    }
    preview_show(it, path, buf, got, it->size > got);
    free(buf);
}

/* ---------- small dialogs ---------- */

static fx_answer ask_conflict(const wchar_t *name, bool *for_all)
{
    TASKDIALOGCONFIG tc = { sizeof tc };
    TASKDIALOG_BUTTON b[3] = { { 100, L"Sostituisci" }, { 101, L"Mantieni entrambi" }, { 102, L"Salta" } };
    wchar_t text[FX_LPATH + 64];
    int btn = 0;
    BOOL all = FALSE;
    _snwprintf(text, ARRAY_LEN(text) - 1, L"«%ls» esiste già nella destinazione.", name);
    text[ARRAY_LEN(text) - 1] = 0;
    tc.hwndParent = F.wnd;
    tc.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION | TDF_POSITION_RELATIVE_TO_WINDOW;
    tc.dwCommonButtons = TDCBF_CANCEL_BUTTON;
    tc.pszWindowTitle = L"Trasferimento file";
    tc.pszMainInstruction = L"Un file con lo stesso nome esiste già";
    tc.pszContent = text;
    tc.cButtons = 3;
    tc.pButtons = b;
    tc.nDefaultButton = 101;
    tc.pszVerificationText = L"Fai lo stesso per gli altri file";
    if (FAILED(TaskDialogIndirect(&tc, &btn, NULL, &all))) return FX_SKIP;
    *for_all = all != FALSE;
    return btn == 100 ? FX_REPLACE : btn == 101 ? FX_KEEP_BOTH : btn == 102 ? FX_SKIP : FX_CANCEL;
}

static struct { HWND dlg, edit; bool done, ok; wchar_t *out; size_t cap; } A;

static LRESULT CALLBACK ask_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_COMMAND && (LOWORD(wp) == IDOK || LOWORD(wp) == IDCANCEL)) {
        if (LOWORD(wp) == IDOK) {
            GetWindowTextW(A.edit, A.out, (int)A.cap);
            A.ok = A.out[0] != 0;
        }
        A.done = true;
        return 0;
    }
    if (msg == WM_CLOSE) { A.done = true; return 0; }
    return DefWindowProcW(h, msg, wp, lp);
}

/* A name typed by the user (a small modal window). */
static bool ask_name(const wchar_t *prompt, wchar_t *out, size_t cap)
{
    static bool reg;
    RECT r;
    MSG m;
    int w = S(420), h = S(150);
    HWND ctl;
    if (!reg) {
        WNDCLASSEXW wc = { sizeof wc };
        wc.lpfnWndProc = ask_proc;
        wc.hInstance = GetModuleHandleW(NULL);
        wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
        wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
        wc.lpszClassName = L"RemmaccAsk";
        reg = RegisterClassExW(&wc) != 0;
    }
    memset(&A, 0, sizeof A);
    A.out = out;
    A.cap = cap;
    GetWindowRect(F.wnd, &r);
    A.dlg = CreateWindowExW(WS_EX_DLGMODALFRAME, L"RemmaccAsk", L"Nuova cartella", WS_POPUP | WS_CAPTION | WS_SYSMENU,
                            r.left + (r.right - r.left - w) / 2, r.top + (r.bottom - r.top - h) / 2, w, h, F.wnd, NULL, NULL, NULL);
    if (!A.dlg) return false;
    GetClientRect(A.dlg, &r);
    ctl = CreateWindowExW(0, L"STATIC", prompt, WS_CHILD | WS_VISIBLE, S(12), S(10), r.right - S(24), S(20), A.dlg, NULL, NULL, NULL);
    SendMessageW(ctl, WM_SETFONT, (WPARAM)F.font, TRUE);
    A.edit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", out, WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL, S(12), S(34),
                             r.right - S(24), S(26), A.dlg, (HMENU)1000, NULL, NULL);
    SendMessageW(A.edit, WM_SETFONT, (WPARAM)F.font, TRUE);
    SendMessageW(A.edit, EM_SETLIMITTEXT, FX_NAME - 1, 0);
    ctl = CreateWindowExW(0, L"BUTTON", L"Crea", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON, r.right - S(212), r.bottom - S(40),
                          S(96), S(28), A.dlg, (HMENU)IDOK, NULL, NULL);
    SendMessageW(ctl, WM_SETFONT, (WPARAM)F.font, TRUE);
    ctl = CreateWindowExW(0, L"BUTTON", L"Annulla", WS_CHILD | WS_VISIBLE | WS_TABSTOP, r.right - S(108), r.bottom - S(40), S(96), S(28),
                          A.dlg, (HMENU)IDCANCEL, NULL, NULL);
    SendMessageW(ctl, WM_SETFONT, (WPARAM)F.font, TRUE);
    EnableWindow(F.wnd, FALSE);
    ShowWindow(A.dlg, SW_SHOW);
    SetFocus(A.edit);
    SendMessageW(A.edit, EM_SETSEL, 0, -1);
    while (!A.done && GetMessageW(&m, NULL, 0, 0) > 0) {
        if (IsDialogMessageW(A.dlg, &m)) continue;
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    if (!A.done) PostQuitMessage((int)m.wParam);       /* WM_QUIT came: give it back to the main loop */
    EnableWindow(F.wnd, TRUE);
    DestroyWindow(A.dlg);
    SetActiveWindow(F.wnd);
    return A.ok;
}

/* ---------- commands ---------- */

static void update_buttons(void)
{
    int f, nl = selected_count(&F.p[0], &f), nr = selected_count(&F.p[1], &f), na = selected_count(&F.p[F.active], &f);
    bool remote_ok = F.connected && F.p[1].rknown && !F.busy;
    EnableWindow(GetDlgItem(F.wnd, IDC_TO_MAC), nl > 0 && remote_ok);
    EnableWindow(GetDlgItem(F.wnd, IDC_TO_PC), nr > 0 && remote_ok);
    EnableWindow(GetDlgItem(F.wnd, IDC_MKDIR), F.active == 0 || remote_ok);
    EnableWindow(GetDlgItem(F.wnd, IDC_PREVIEW), na == 1 && (F.active == 0 || remote_ok));
    EnableWindow(GetDlgItem(F.wnd, IDC_REFRESH), !F.busy || F.active == 0);
    EnableWindow(F.p[1].combo, !F.busy && F.nrroots > 0);
    ShowWindow(GetDlgItem(F.wnd, IDC_CANCEL), F.copying ? SW_SHOW : SW_HIDE);
    ShowWindow(GetDlgItem(F.wnd, IDC_PROGRESS), F.copying ? SW_SHOW : SW_HIDE);
}

static void start_copy(fx_dir dir, const fx_item *items, int n, const wchar_t *local_dir)
{
    cmd *c;
    if (n <= 0 || F.busy || !F.p[1].rknown) return;
    if (!(c = calloc(1, sizeof *c)) || !(c->items = malloc((size_t)n * sizeof *c->items))) { free(c); return; }
    c->kind = C_COPY;
    memcpy(c->items, items, (size_t)n * sizeof *c->items);
    c->job.dir = dir;
    c->job.items = c->items;
    c->job.nitems = n;
    wcsncpy(c->job.local_dir, local_dir, FX_LPATH - 1);
    snprintf(c->job.remote_dir, sizeof c->job.remote_dir, "%s", F.p[1].rcwd);
    InterlockedExchange(&F.cancel, 0);
    memset(&F.prog, 0, sizeof F.prog);
    F.prog_name[0] = 0;
    if (!post_cmd(c)) return;
    F.copying = true;
    SendDlgItemMessageW(F.wnd, IDC_PROGRESS, PBM_SETPOS, 0, 0);
    status(dir == FX_UPLOAD ? L"Preparazione della copia nel Mac…" : L"Preparazione della copia nel PC…");
    update_buttons();
}

static void copy_selected(int from)
{
    pane *p = &F.p[from];
    fx_item *items;
    int n = 0, i = -1, f;
    if (!selected_count(p, &f) || !(items = malloc((size_t)(p->items.n + 1) * sizeof *items))) return;
    while ((i = ListView_GetNextItem(p->list, i, LVNI_SELECTED)) >= 0) {
        fx_item *it = item_at(p, i);
        if (it) items[n++] = *it;
    }
    start_copy(from == 0 ? FX_UPLOAD : FX_DOWNLOAD, items, n, F.p[0].lcwd);
    free(items);
}

static void new_folder(void)
{
    pane *p = &F.p[F.active];
    wchar_t name[FX_NAME] = L"Nuova cartella";
    if (p->remote && (F.busy || !p->rknown)) return;
    if (!ask_name(p->remote ? L"Nome della nuova cartella sul Mac:" : L"Nome della nuova cartella su questo PC:", name, ARRAY_LEN(name)))
        return;
    if (!wcscmp(name, L".") || !wcscmp(name, L"..") || wcspbrk(name, p->remote ? L"/" : L"<>:\"/\\|?*")) {
        status(L"Nome non valido: «%ls»", name);
        return;
    }
    if (!p->remote) {
        wchar_t d[FX_LPATH];
        fx_path_join(d, ARRAY_LEN(d), p->lcwd, name);
        if (!CreateDirectoryW(d, NULL)) {
            status(GetLastError() == ERROR_ALREADY_EXISTS ? L"«%ls» esiste già" : L"Cartella «%ls» non creata", name);
            return;
        }
        local_go(p->lcwd, name);
        status(L"Cartella «%ls» creata", name);
    } else {
        cmd *c = calloc(1, sizeof *c);
        if (!c) return;
        c->kind = C_MKDIR;
        if (!fx_rpath_join(c->path, sizeof c->path, p->rcwd, name)) { free(c); status(L"Nome non valido: «%ls»", name); return; }
        wcsncpy(c->select, name, FX_NAME - 1);
        post_cmd(c);
    }
}

static void preview_selected(void)
{
    pane *p = &F.p[F.active];
    int f;
    fx_item *it;
    if (selected_count(p, &f) != 1 || !(it = item_at(p, f))) return;
    if (!p->remote) { preview_local(p, it); return; }
    {
        cmd *c = calloc(1, sizeof *c);
        if (!c) return;
        c->kind = C_HEAD;
        c->item = *it;
        if (!fx_rpath_join(c->path, sizeof c->path, p->rcwd, it->name)) { free(c); return; }
        if (post_cmd(c)) status(L"Lettura di «%ls»…", it->name);
    }
}

static void on_done(cmd *c)
{
    F.busy = false;
    if (c->st == -1 && c->kind != C_COPY) {
        F.connected = false;
        status(L"Server remmacc non raggiungibile%ls%ls", c->err[0] ? L": " : L"", c->err);
        cmd_free(c);
        update_buttons();
        return;
    }
    F.connected = true;
    switch (c->kind) {
    case C_ROOTS:
        F.nrroots = c->nroots;
        memcpy(F.rroots, c->roots, sizeof(rmcp_froot) * (size_t)c->nroots);
        SendMessageW(F.p[1].combo, CB_RESETCONTENT, 0, 0);
        for (int i = 0; i < F.nrroots; i++) {
            wchar_t n[300], l[340];
            if (!MultiByteToWideChar(CP_UTF8, 0, F.rroots[i].name, -1, n, ARRAY_LEN(n))) n[0] = 0;
            _snwprintf(l, ARRAY_LEN(l) - 1, F.rroots[i].kind == RMCP_F_HOME ? L"Cartella Inizio (%ls)" : L"Volume «%ls»", n);
            l[ARRAY_LEN(l) - 1] = 0;
            SendMessageW(F.p[1].combo, CB_ADDSTRING, 0, (LPARAM)l);
        }
        if (F.nrroots > 0) {
            SendMessageW(F.p[1].combo, CB_SETCURSEL, 0, 0);
            cmd_free(c);
            update_buttons();
            remote_go(F.rroots[0].path, NULL);
            return;
        }
        status(L"Il server non offre cartelle");
        break;
    case C_LIST:
        remote_shown(c);
        break;
    case C_MKDIR:
        if (c->st == RMCP_F_OK) {
            wchar_t sel[FX_NAME];
            wcscpy(sel, c->select);
            cmd_free(c);
            update_buttons();
            status(L"Cartella «%ls» creata sul Mac", sel);
            remote_go(F.p[1].rcwd, sel);
            return;
        }
        status(L"Cartella non creata: %ls", fx_status_text(c->st));
        break;
    case C_HEAD: {
        wchar_t where[RMCP_MAX_PATH + 1];
        if (!MultiByteToWideChar(CP_UTF8, 0, c->path, -1, where, ARRAY_LEN(where))) where[0] = 0;
        if (c->st != RMCP_F_OK) status(L"«%ls»: %ls", c->item.name, fx_status_text(c->st));
        else status(L"Pronto");
        preview_show(&c->item, where, c->st == RMCP_F_OK ? c->head : NULL, c->head_len, c->item.size > c->head_len);
        break;
    }
    case C_COPY: {
        fx_job *j = &c->job;
        wchar_t sz[48], t[700];
        bool up = j->dir == FX_UPLOAD;
        F.copying = false;
        fmt_size(sz, ARRAY_LEN(sz), j->bytes);
        _snwprintf(t, ARRAY_LEN(t) - 1, L"%ls: %d file copiati (%ls)%ls", c->st == 1 ? L"Copia interrotta" : c->st < 0 ? L"Connessione persa" : L"Copia finita",
                   j->files_ok, sz, up ? L" nel Mac" : L" nel PC");
        t[ARRAY_LEN(t) - 1] = 0;
        if (j->files_skipped) { size_t l = wcslen(t); _snwprintf(t + l, ARRAY_LEN(t) - 1 - l, L"  ·  %d saltati", j->files_skipped); }
        if (j->files_failed || j->first_error[0]) {
            size_t l = wcslen(t);
            _snwprintf(t + l, ARRAY_LEN(t) - 1 - l, L"  ·  %d non riusciti%ls%ls", j->files_failed, j->first_error[0] ? L": " : L"", j->first_error);
        }
        t[ARRAY_LEN(t) - 1] = 0;
        SetDlgItemTextW(F.wnd, IDC_STATUS, t);
        if (c->st < 0) F.connected = false;
        cmd_free(c);
        update_buttons();
        if (up) { if (F.connected) remote_go(F.p[1].rcwd, NULL); }
        else local_go(F.p[0].lcwd, NULL);
        return;
    }
    }
    cmd_free(c);
    update_buttons();
}

static void on_progress(void)
{
    fx_progress p;
    wchar_t name[FX_LPATH], done[48], total[48], rate[48];
    EnterCriticalSection(&F.cs);
    p = F.prog;
    wcscpy(name, F.prog_name);
    F.prog_posted = false;
    LeaveCriticalSection(&F.cs);
    if (!F.copying) return;
    fmt_size(done, ARRAY_LEN(done), p.done);
    fmt_size(total, ARRAY_LEN(total), p.total);
    fmt_size(rate, ARRAY_LEN(rate), (uint64_t)p.rate);
    SendDlgItemMessageW(F.wnd, IDC_PROGRESS, PBM_SETPOS, p.total ? (WPARAM)(p.done * 1000 / p.total) : 0, 0);
    status(L"%d di %d file  ·  %ls di %ls  ·  %ls/s  ·  %ls", MIN(p.files_done + 1, MAX(1, p.files_total)), p.files_total, done, total, rate, name);
}

/* ---------- window ---------- */

static void layout(void)
{
    RECT rc;
    int W, H, m = S(10), row = S(26), btn = S(30), sy, by, top, bottom, pw;
    GetClientRect(F.wnd, &rc);
    W = rc.right;
    H = rc.bottom;
    sy = H - m - row;
    by = sy - S(8) - btn;
    top = m;
    bottom = by - S(10);
    pw = (W - 3 * m) / 2;
    for (int i = 0; i < 2; i++) {
        pane *p = &F.p[i];
        int x = m + i * (pw + m), lw = S(70);
        MoveWindow(p->label, x, top + S(4), lw, row, TRUE);
        MoveWindow(p->combo, x + lw, top, pw - lw, S(300), TRUE);
        MoveWindow(p->path, x, top + row + S(8), pw, S(20), TRUE);
        MoveWindow(p->list, x, top + row + S(32), pw, MAX(S(40), bottom - (top + row + S(32))), TRUE);
    }
    {
        static const int ids[5] = { IDC_TO_MAC, IDC_TO_PC, IDC_MKDIR, IDC_PREVIEW, IDC_REFRESH };
        int bw = S(160), gap = S(8), total = 5 * bw + 4 * gap, x = MAX(m, (W - total) / 2);
        for (int i = 0; i < 5; i++) MoveWindow(GetDlgItem(F.wnd, ids[i]), x + i * (bw + gap), by, bw, btn, TRUE);
    }
    MoveWindow(GetDlgItem(F.wnd, IDC_PROGRESS), m, sy + S(4), S(200), row - S(8), TRUE);
    MoveWindow(GetDlgItem(F.wnd, IDC_STATUS), m + S(210), sy + S(4), W - 2 * m - S(210) - S(110), row, TRUE);
    MoveWindow(GetDlgItem(F.wnd, IDC_CANCEL), W - m - S(100), sy, S(100), row, TRUE);
}

static void make_fonts(void)
{
    NONCLIENTMETRICSW nm = { sizeof nm };
    LOGFONTW lf;
    if (F.font) DeleteObject(F.font);
    if (F.bold) DeleteObject(F.bold);
    if (F.mono) DeleteObject(F.mono);
    SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof nm, &nm, 0, (UINT)F.dpi);
    F.font = CreateFontIndirectW(&nm.lfMessageFont);
    lf = nm.lfMessageFont;
    lf.lfWeight = FW_SEMIBOLD;
    F.bold = CreateFontIndirectW(&lf);
    memset(&lf, 0, sizeof lf);
    lf.lfHeight = -MulDiv(10, F.dpi, 72);
    wcscpy(lf.lfFaceName, L"Consolas");
    F.mono = CreateFontIndirectW(&lf);
}

static void apply_fonts(void)
{
    HWND c = GetWindow(F.wnd, GW_CHILD);
    for (; c; c = GetWindow(c, GW_HWNDNEXT)) SendMessageW(c, WM_SETFONT, (WPARAM)F.font, TRUE);
    SendMessageW(F.p[0].label, WM_SETFONT, (WPARAM)F.bold, TRUE);
    SendMessageW(F.p[1].label, WM_SETFONT, (WPARAM)F.bold, TRUE);
    for (int i = 0; i < 2; i++) {
        ListView_SetColumnWidth(F.p[i].list, 0, S(260));
        ListView_SetColumnWidth(F.p[i].list, 1, S(90));
        ListView_SetColumnWidth(F.p[i].list, 2, S(130));
    }
}

static void add_lroot(const wchar_t *path, const wchar_t *label)
{
    wchar_t l[FX_LPATH + 64];
    if (F.nlroots >= MAX_LROOTS || !path || !path[0]) return;
    wcsncpy(F.lroots[F.nlroots], path, FX_LPATH - 1);
    _snwprintf(l, ARRAY_LEN(l) - 1, L"%ls", label);
    l[ARRAY_LEN(l) - 1] = 0;
    SendMessageW(F.p[0].combo, CB_ADDSTRING, 0, (LPARAM)l);
    F.nlroots++;
}

static void fill_local_roots(void)
{
    static const KNOWNFOLDERID *const ids[4] = { &FOLDERID_Profile, &FOLDERID_Desktop, &FOLDERID_Documents, &FOLDERID_Downloads };
    static const wchar_t *const names[4] = { L"Cartella utente", L"Scrivania", L"Documenti", L"Download" };
    wchar_t drives[26][8];
    int nd;
    for (int i = 0; i < 4; i++) {
        PWSTR p = NULL;
        if (SUCCEEDED(SHGetKnownFolderPath(ids[i], 0, NULL, &p)) && p) {
            wchar_t l[FX_LPATH + 64];
            _snwprintf(l, ARRAY_LEN(l) - 1, L"%ls (%ls)", names[i], p);
            l[ARRAY_LEN(l) - 1] = 0;
            add_lroot(p, l);
        }
        CoTaskMemFree(p);
    }
    nd = fx_local_drives(drives, 26);
    for (int i = 0; i < nd; i++) {
        wchar_t vol[MAX_PATH + 1] = L"", l[MAX_PATH + 32];
        GetVolumeInformationW(drives[i], vol, ARRAY_LEN(vol), NULL, NULL, NULL, NULL, 0);
        _snwprintf(l, ARRAY_LEN(l) - 1, vol[0] ? L"Disco %ls (%ls)" : L"Disco %ls", drives[i], vol);
        l[ARRAY_LEN(l) - 1] = 0;
        add_lroot(drives[i], l);
    }
}

static HWND make_list(int id)
{
    HWND l = CreateWindowExW(WS_EX_CLIENTEDGE, WC_LISTVIEWW, NULL,
                             WS_CHILD | WS_VISIBLE | WS_TABSTOP | LVS_REPORT | LVS_OWNERDATA | LVS_SHOWSELALWAYS,
                             0, 0, 10, 10, F.wnd, (HMENU)(INT_PTR)id, NULL, NULL);
    LVCOLUMNW c = { 0 };
    ListView_SetExtendedListViewStyle(l, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
    if (F.sysimg) ListView_SetImageList(l, F.sysimg, LVSIL_SMALL);
    c.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_FMT;
    c.cx = 260; c.pszText = L"Nome"; c.fmt = LVCFMT_LEFT;
    ListView_InsertColumn(l, 0, &c);
    c.cx = 90; c.pszText = L"Dimensione"; c.fmt = LVCFMT_RIGHT;
    ListView_InsertColumn(l, 1, &c);
    c.cx = 130; c.pszText = L"Modificato"; c.fmt = LVCFMT_LEFT;
    ListView_InsertColumn(l, 2, &c);
    SetWindowTheme(l, L"Explorer", NULL);
    return l;
}

static void create_controls(void)
{
    HINSTANCE in = GetModuleHandleW(NULL);
    SHFILEINFOW sfi;
    F.sysimg = (HIMAGELIST)SHGetFileInfoW(L"x", FILE_ATTRIBUTE_DIRECTORY, &sfi, sizeof sfi,
                                          SHGFI_SYSICONINDEX | SHGFI_SMALLICON | SHGFI_USEFILEATTRIBUTES);
    F.icon_dir = sfi.iIcon;
    SHGetFileInfoW(L"x", FILE_ATTRIBUTE_NORMAL, &sfi, sizeof sfi, SHGFI_SYSICONINDEX | SHGFI_SMALLICON | SHGFI_USEFILEATTRIBUTES);
    F.icon_file = sfi.iIcon;
    for (int i = 0; i < 2; i++) {
        pane *p = &F.p[i];
        p->remote = i == 1;
        p->label = CreateWindowExW(0, L"STATIC", i == 0 ? L"Questo PC" : L"Mac", WS_CHILD | WS_VISIBLE, 0, 0, 10, 10, F.wnd,
                                   (HMENU)(INT_PTR)(i == 0 ? IDC_LLABEL : IDC_RLABEL), in, NULL);
        p->combo = CreateWindowExW(0, WC_COMBOBOXW, NULL, WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_VSCROLL | CBS_DROPDOWNLIST, 0, 0, 10, 10,
                                   F.wnd, (HMENU)(INT_PTR)(i == 0 ? IDC_LCOMBO : IDC_RCOMBO), in, NULL);
        p->path = CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_PATHELLIPSIS | SS_NOPREFIX, 0, 0, 10, 10, F.wnd,
                                  (HMENU)(INT_PTR)(i == 0 ? IDC_LPATH : IDC_RPATH), in, NULL);
        p->list = make_list(i == 0 ? IDC_LLIST : IDC_RLIST);
    }
    CreateWindowExW(0, L"BUTTON", L"Copia nel Mac  →", WS_CHILD | WS_VISIBLE | WS_TABSTOP, 0, 0, 10, 10, F.wnd, (HMENU)IDC_TO_MAC, in, NULL);
    CreateWindowExW(0, L"BUTTON", L"←  Copia nel PC", WS_CHILD | WS_VISIBLE | WS_TABSTOP, 0, 0, 10, 10, F.wnd, (HMENU)IDC_TO_PC, in, NULL);
    CreateWindowExW(0, L"BUTTON", L"Nuova cartella (F7)", WS_CHILD | WS_VISIBLE | WS_TABSTOP, 0, 0, 10, 10, F.wnd, (HMENU)IDC_MKDIR, in, NULL);
    CreateWindowExW(0, L"BUTTON", L"Anteprima (F3)", WS_CHILD | WS_VISIBLE | WS_TABSTOP, 0, 0, 10, 10, F.wnd, (HMENU)IDC_PREVIEW, in, NULL);
    CreateWindowExW(0, L"BUTTON", L"Aggiorna (Ctrl+R)", WS_CHILD | WS_VISIBLE | WS_TABSTOP, 0, 0, 10, 10, F.wnd, (HMENU)IDC_REFRESH, in, NULL);
    CreateWindowExW(0, PROGRESS_CLASSW, NULL, WS_CHILD | PBS_SMOOTH, 0, 0, 10, 10, F.wnd, (HMENU)IDC_PROGRESS, in, NULL);
    SendDlgItemMessageW(F.wnd, IDC_PROGRESS, PBM_SETRANGE32, 0, 1000);
    CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_ENDELLIPSIS | SS_NOPREFIX, 0, 0, 10, 10, F.wnd, (HMENU)IDC_STATUS, in, NULL);
    CreateWindowExW(0, L"BUTTON", L"Interrompi", WS_CHILD | WS_TABSTOP, 0, 0, 10, 10, F.wnd, (HMENU)IDC_CANCEL, in, NULL);
    make_fonts();
    apply_fonts();
    fill_local_roots();
}

static void on_dispinfo(NMLVDISPINFOW *d)
{
    pane *p = d->hdr.idFrom == IDC_LLIST ? &F.p[0] : &F.p[1];
    LVITEMW *it = &d->item;
    fx_item *e;
    if (p->has_parent && it->iItem == 0) {
        if (it->mask & LVIF_TEXT) wcsncpy(it->pszText, it->iSubItem == 0 ? L".." : L"", (size_t)it->cchTextMax);
        if (it->mask & LVIF_IMAGE) it->iImage = F.icon_dir;
        return;
    }
    if (!(e = item_at(p, it->iItem))) return;
    if (it->mask & LVIF_IMAGE) it->iImage = icon_for(e);
    if (it->mask & LVIF_TEXT) {
        wchar_t t[96] = L"";
        if (it->iSubItem == 0) { wcsncpy(it->pszText, e->name, (size_t)it->cchTextMax); it->pszText[it->cchTextMax - 1] = 0; return; }
        if (it->iSubItem == 1 && !e->dir) fmt_size(t, ARRAY_LEN(t), e->size);
        if (it->iSubItem == 2) fmt_time(t, ARRAY_LEN(t), e->mtime);
        wcsncpy(it->pszText, t, (size_t)it->cchTextMax);
        it->pszText[it->cchTextMax - 1] = 0;
    }
}

static void on_key(pane *p, WORD vk)
{
    bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
    if (vk == VK_BACK) go_up(p);
    else if (vk == VK_F3) preview_selected();
    else if (vk == VK_F5) copy_selected(F.active);
    else if (vk == VK_F7) new_folder();
    else if (vk == 'R' && ctrl) refresh(p, NULL);
    else if (vk == 'A' && ctrl) ListView_SetItemState(p->list, -1, LVIS_SELECTED, LVIS_SELECTED);
}

static void on_drop(HDROP d)
{
    UINT n = DragQueryFileW(d, 0xFFFFFFFF, NULL, 0);
    POINT pt;
    RECT r;
    fx_item *items = n ? calloc(n, sizeof *items) : NULL;
    wchar_t parent[FX_LPATH] = L"";
    int k = 0, other = 0;
    DragQueryPoint(d, &pt);
    ClientToScreen(F.wnd, &pt);
    GetWindowRect(F.p[1].list, &r);
    if (!PtInRect(&r, pt)) {
        status(L"Trascina i file sull'elenco del Mac per copiarli lì");
    } else if (items) {
        for (UINT i = 0; i < n; i++) {
            wchar_t f[FX_LPATH], dir[FX_LPATH], *s;
            WIN32_FILE_ATTRIBUTE_DATA a;
            if (!DragQueryFileW(d, i, f, ARRAY_LEN(f)) || !(s = wcsrchr(f, L'\\')) || !s[1]) continue;   /* not a drive itself */
            wcsncpy(dir, f, (size_t)(s - f));
            dir[s - f] = 0;
            if (wcslen(dir) == 2) wcscat(dir, L"\\");          /* "C:" -> "C:\" */
            if (!parent[0]) wcscpy(parent, dir);
            else if (_wcsicmp(parent, dir)) { other++; continue; }
            if (!GetFileAttributesExW(f, GetFileExInfoStandard, &a)) continue;
            wcsncpy(items[k].name, s + 1, FX_NAME - 1);
            items[k].dir = (a.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
            items[k].size = items[k].dir ? 0 : ((uint64_t)a.nFileSizeHigh << 32 | a.nFileSizeLow);
            items[k].mtime = fx_filetime_to_unix(&a.ftLastWriteTime);
            k++;
        }
        if (k && !F.busy && F.p[1].rknown) start_copy(FX_UPLOAD, items, k, parent);
        else if (F.busy) status(L"Attendi la fine dell'operazione in corso");
        if (other) status(L"Copiati solo gli elementi della prima cartella trascinata");
    }
    free(items);
    DragFinish(d);
}

static LRESULT CALLBACK fx_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_SIZE:
        if (F.inited) layout();
        return 0;
    case WM_GETMINMAXINFO: {
        MINMAXINFO *mm = (MINMAXINFO *)lp;
        mm->ptMinTrackSize.x = S(860);
        mm->ptMinTrackSize.y = S(420);
        return 0;
    }
    case WM_DPICHANGED: {
        RECT *r = (RECT *)lp;
        F.dpi = HIWORD(wp);
        make_fonts();
        apply_fonts();
        SetWindowPos(h, NULL, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        layout();
        return 0;
    }
    case WM_CTLCOLORSTATIC:
        SetBkMode((HDC)wp, TRANSPARENT);
        return (LRESULT)GetSysColorBrush(COLOR_BTNFACE);
    case WM_NOTIFY: {
        NMHDR *n = (NMHDR *)lp;
        pane *p = n->idFrom == IDC_LLIST ? &F.p[0] : n->idFrom == IDC_RLIST ? &F.p[1] : NULL;
        if (!p) break;
        if (n->code == LVN_GETDISPINFOW) { on_dispinfo((NMLVDISPINFOW *)lp); return 0; }
        if (n->code == NM_SETFOCUS) { F.active = p->remote ? 1 : 0; update_buttons(); return 0; }
        if (n->code == LVN_ITEMCHANGED || n->code == LVN_ODSTATECHANGED) { update_buttons(); return 0; }
        if (n->code == LVN_ITEMACTIVATE) {
            int f;
            if (selected_count(p, &f) <= 1) activate(p, ((NMITEMACTIVATE *)lp)->iItem);
            return 0;
        }
        if (n->code == LVN_KEYDOWN) { on_key(p, ((NMLVKEYDOWN *)lp)->wVKey); return 0; }
        break;
    }
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case IDC_TO_MAC: copy_selected(0); break;
        case IDC_TO_PC: copy_selected(1); break;
        case IDC_MKDIR: new_folder(); break;
        case IDC_PREVIEW: preview_selected(); break;
        case IDC_REFRESH: refresh(&F.p[F.active], NULL); break;
        case IDC_CANCEL:
            InterlockedExchange(&F.cancel, 1);
            status(L"Interruzione…");
            break;
        case IDOK: {                                    /* Enter, through IsDialogMessage */
            HWND f = GetFocus();
            for (int i = 0; i < 2; i++)
                if (f == F.p[i].list) {
                    int row = ListView_GetNextItem(F.p[i].list, -1, LVNI_FOCUSED), sel;
                    if (row >= 0 && selected_count(&F.p[i], &sel) <= 1) activate(&F.p[i], row);
                }
            break;
        }
        case IDCANCEL:
            if (F.copying) { InterlockedExchange(&F.cancel, 1); status(L"Interruzione…"); }
            break;
        case IDC_LCOMBO:
            if (HIWORD(wp) == CBN_SELCHANGE) {
                int i = (int)SendMessageW(F.p[0].combo, CB_GETCURSEL, 0, 0);
                if (i >= 0 && i < F.nlroots) local_go(F.lroots[i], NULL);
                SetFocus(F.p[0].list);
            }
            break;
        case IDC_RCOMBO:
            if (HIWORD(wp) == CBN_SELCHANGE) {
                int i = (int)SendMessageW(F.p[1].combo, CB_GETCURSEL, 0, 0);
                if (i >= 0 && i < F.nrroots) remote_go(F.rroots[i].path, NULL);
                SetFocus(F.p[1].list);
            }
            break;
        }
        return 0;
    case WM_DROPFILES:
        on_drop((HDROP)wp);
        return 0;
    case WM_FX_DONE:
        on_done((cmd *)lp);
        return 0;
    case WM_FX_PROGRESS:
        on_progress();
        return 0;
    case WM_FX_ASK:
        if (F.quit) return FX_CANCEL;
        return ask_conflict((const wchar_t *)lp, (bool *)wp);
    case WM_CLOSE:
        if (F.copying && MessageBoxW(h, L"Una copia è in corso: interromperla e chiudere?", L"Trasferimento file",
                                     MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) != IDYES)
            return 0;
        fx_close();
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

void fx_open(HWND owner, const char *host)
{
    static bool reg;
    RECT r;
    int w, h;
    wchar_t title[320], wh[256];
    if (F.wnd) {
        if (strcmp(F.host, host)) fx_close();           /* another Mac: a new window */
        else {
            if (IsIconic(F.wnd)) ShowWindow(F.wnd, SW_RESTORE);
            SetForegroundWindow(F.wnd);
            return;
        }
    }
    if (!reg) {
        WNDCLASSEXW wc = { sizeof wc };
        INITCOMMONCONTROLSEX ic = { sizeof ic, ICC_LISTVIEW_CLASSES | ICC_PROGRESS_CLASS | ICC_STANDARD_CLASSES };
        InitCommonControlsEx(&ic);
        wc.lpfnWndProc = fx_proc;
        wc.hInstance = GetModuleHandleW(NULL);
        wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
        wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
        wc.lpszClassName = L"RemmaccFiles";
        wc.hIcon = LoadIconW(GetModuleHandleW(NULL), MAKEINTRESOURCEW(1));
        reg = RegisterClassExW(&wc) != 0;
        InitializeCriticalSection(&F.cs);
    }
    snprintf(F.host, sizeof F.host, "%s", host);
    F.owner = owner;
    F.dpi = (int)GetDpiForWindow(owner);
    F.quit = F.cancel = 0;
    F.busy = F.copying = F.connected = false;
    F.nlroots = F.nrroots = 0;
    F.active = 0;
    if (!MultiByteToWideChar(CP_UTF8, 0, host, -1, wh, ARRAY_LEN(wh))) wh[0] = 0;
    _snwprintf(title, ARRAY_LEN(title) - 1, L"Trasferimento file — %ls", wh);
    title[ARRAY_LEN(title) - 1] = 0;
    w = S(1120);
    h = S(700);
    GetWindowRect(owner, &r);
    F.wnd = CreateWindowExW(WS_EX_ACCEPTFILES, L"RemmaccFiles", title, WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
                            MAX(0, r.left + (r.right - r.left - w) / 2), MAX(0, r.top + (r.bottom - r.top - h) / 2), w, h,
                            NULL, NULL, GetModuleHandleW(NULL), NULL);
    if (!F.wnd) return;
    F.dpi = (int)GetDpiForWindow(F.wnd);
    create_controls();
    F.inited = true;
    layout();
    F.ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    F.thread = F.ev ? CreateThread(NULL, 0, worker, NULL, 0, NULL) : NULL;
    ShowWindow(F.wnd, SW_SHOW);
    if (F.nlroots > 0) {
        SendMessageW(F.p[0].combo, CB_SETCURSEL, 0, 0);
        local_go(F.lroots[0], NULL);
    }
    SetFocus(F.p[0].list);
    if (!F.thread) { status(L"Impossibile avviare il trasferimento file"); return; }
    {
        cmd *c = calloc(1, sizeof *c);
        if (c) { c->kind = C_ROOTS; post_cmd(c); }
    }
    status(L"Connessione al server remmacc…");
    update_buttons();
}

void fx_close(void)
{
    MSG m;
    if (!F.wnd) return;
    InterlockedExchange(&F.quit, 1);
    InterlockedExchange(&F.cancel, 1);
    EnterCriticalSection(&F.cs);
    if (F.conn) srvlink_abort(F.conn);              /* a pending read returns at once */
    LeaveCriticalSection(&F.cs);
    if (F.thread) {
        SetEvent(F.ev);
        /* the worker may be inside SendMessage (the conflict question): let it through */
        while (MsgWaitForMultipleObjects(1, &F.thread, FALSE, INFINITE, QS_SENDMESSAGE) == WAIT_OBJECT_0 + 1)
            PeekMessageW(&m, NULL, 0, 0, PM_NOREMOVE);
        CloseHandle(F.thread);
        F.thread = NULL;
    }
    if (F.ev) { CloseHandle(F.ev); F.ev = NULL; }
    while (PeekMessageW(&m, F.wnd, WM_FX_DONE, WM_FX_DONE, PM_REMOVE)) cmd_free((cmd *)m.lParam);
    EnterCriticalSection(&F.cs);
    cmd_free(F.pending);
    F.pending = NULL;
    LeaveCriticalSection(&F.cs);
    if (F.preview) DestroyWindow(F.preview);
    F.inited = false;
    DestroyWindow(F.wnd);
    F.wnd = NULL;
    for (int i = 0; i < 2; i++) { fx_list_free(&F.p[i].items); F.p[i].rknown = false; }
    if (F.font) { DeleteObject(F.font); F.font = NULL; }
    if (F.bold) { DeleteObject(F.bold); F.bold = NULL; }
    if (F.mono) { DeleteObject(F.mono); F.mono = NULL; }
    F.nicons = 0;
    if (F.owner && IsWindow(F.owner)) SetForegroundWindow(F.owner);
}

bool fx_dialog_message(MSG *m)
{
    if (!F.wnd) return false;
    if (F.preview && (m->hwnd == F.preview || IsChild(F.preview, m->hwnd))) {
        if (m->message == WM_KEYDOWN && m->wParam == VK_ESCAPE) { DestroyWindow(F.preview); return true; }
        return IsDialogMessageW(F.preview, m) != 0;
    }
    if (m->hwnd != F.wnd && !IsChild(F.wnd, m->hwnd)) return false;
    if (m->message == WM_KEYDOWN && m->wParam == VK_TAB && !(GetKeyState(VK_SHIFT) & 0x8000) && !(GetKeyState(VK_CONTROL) & 0x8000)) {
        HWND f = GetFocus();
        if (f == F.p[0].list || f == F.p[1].list) {         /* as in a two-panel manager: Tab goes to the other list */
            SetFocus(f == F.p[0].list ? F.p[1].list : F.p[0].list);
            return true;
        }
    }
    return IsDialogMessageW(F.wnd, m) != 0;
}
