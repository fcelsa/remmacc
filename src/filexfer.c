/* The file-transfer panel, drawn over the view: see filexfer.h. */
#include "filexfer.h"
#include "fxeng.h"
#include "canvas.h"
#include "srv_link.h"
#include "img.h"
#include <shellapi.h>
#include <shlobj.h>
#include <stdio.h>
#include <wchar.h>
#include <wctype.h>

#define FX_MSG_DONE     (FX_MSG_FIRST + 0)     /* lParam: the finished cmd */
#define FX_MSG_PROGRESS (FX_MSG_FIRST + 1)
#define FX_MSG_ASK      (FX_MSG_FIRST + 2)     /* a file exists at the destination: the worker waits */
#define PING_MS 10000
#define HEAD_BYTES (64u << 10)
#define MAX_LROOTS 8
#define MAX_LINE_DRAW 400                      /* characters of a preview line drawn at most */
#define IMG_FILE_MAX (64u << 20)               /* an image previewed is read whole: at most this */

/* ---------- colours: a dark terminal ---------- */
#define C_CARD     0xF60D0F13u
#define C_PANE     0xFF14171Cu
#define C_PANE_ACT 0xFF161A21u
#define C_EDGE     0x22FFFFFFu
#define C_EDGE_ACT 0x9960CDFFu
#define C_ROW_CUR  0x3860CDFFu
#define C_ROW_IDLE 0x16FFFFFFu
#define C_TEXT     0xFFE4E6EAu
#define C_DIM      0xFF868C96u
#define C_FAINT    0xFF5A606Au
#define C_DIR      0xFF7CC7FFu
#define C_MARK     0xFFFFD866u
#define C_PROMPT   0xFF7EE0A1u
#define C_ERR      0xFFFF8A8Au
#define C_BADGE    0xFF262B34u
#define C_BADGE_HI 0xFF323946u
#define C_SHADE    0x99000000u
#define C_DLG      0xFF181B21u

typedef enum { C_ROOTS, C_LIST, C_MKDIR, C_HEAD, C_COPY, C_TRASH, C_LTRASH } ckind;

typedef struct cmd {
    ckind kind;
    char path[RMCP_MAX_PATH + 1];   /* TRASH: the Mac folder of the items */
    wchar_t select[FX_NAME];        /* LIST: the name to put the cursor on once listed */
    fx_item item;                   /* HEAD: the entry previewed */
    fx_job job;                     /* COPY */
    fx_item *items;                 /* COPY, TRASH: owned copy of the selection */
    int nitems;                     /* TRASH */
    wchar_t **lpaths;               /* LTRASH: full paths on this PC */
    int nlpaths;
    int n_ok, n_fail;               /* TRASH, LTRASH */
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
    bool remote;
    fx_list items;
    bool *mark;                     /* per item */
    int nmark;
    bool has_parent;                /* row 0 is ".." */
    int cur, top, rows;             /* cursor row, first row shown, rows that fit */
    int root;                       /* index of the root it is under, -1 unknown */
    wchar_t lcwd[FX_LPATH];
    char rcwd[RMCP_MAX_PATH + 1];
    bool rknown;                    /* rcwd has been listed */
    bool caps;                      /* this PC: the Catture root (lcwd empty; item.src says the folder) */
} pane;

/* caps: "Catture", the screenshots and recordings folders listed together, newest first (step 4b). */
typedef struct lroot { wchar_t label[32]; wchar_t path[FX_LPATH]; bool caps; } lroot;

enum { M_NONE, M_ROOTS, M_ASK, M_NAME, M_PREVIEW, M_DELETE };
enum { A_NONE, A_PREVIEW, A_COPY, A_MKDIR, A_MARK, A_TAB, A_REFRESH, A_CLOSE, A_STOP, A_CHIP0, A_CHIP1,
       A_DLG0, A_DLG1, A_DLG2, A_DLG3, A_CHECK, A_DELETE };

typedef struct preview {
    wchar_t name[FX_NAME], where[FX_LPATH], kind[64], size[96], when[64];
    bool dir, is_text, truncated;
    wchar_t *text;                  /* lines, each NUL-terminated */
    wchar_t **line;
    int nlines, top, left;
    u32 *img;                       /* an image of this PC, decoded (BGRA) */
    int iw, ih;
    u32 *simg;                      /* the same scaled to the last size drawn */
    int sw, sh;
} preview;

typedef struct lay {
    rect_t title, close, pane[2], chip[2], path[2], cols[2], list[2], foot[2], status, stop, keys;
    rect_t key[8];
    int key_act[8], nkeys;
    rect_t dlg, dlg_btn[4], check, field, text;
    int ndlg_btn;
    int row_h, text_rows, text_cols;
} lay;

static struct {
    HWND notify;
    char host[256];
    canvas cv;
    int w, h;
    bool open, visible, dirty;
    pane p[2];                      /* 0 = this PC, 1 = the Mac */
    int active;
    lroot lroots[MAX_LROOTS];
    int nlroots;
    rmcp_froot rroots[RMCP_F_MAX_ROOTS];
    int nrroots;
    wchar_t status[600];
    bool status_err;
    wchar_t note[600];
    int hover;
    lay L;
    /* modal parts */
    int modal, mpane, msel;
    wchar_t name[FX_NAME];
    int caret;
    bool fresh, caret_on;
    int ask_btn;
    bool ask_all;
    wchar_t ask_name[FX_LPATH];
    preview pv;
    int level;                      /* the server's ServerInfo.version (RMCP_LEVEL_TRASH: F8 on the Mac) */
    wchar_t capdir[2][FX_LPATH];    /* Pictures\remmacc, Videos\remmacc */
    /* F8: what the question is about */
    fx_item *del_items;
    int del_n, del_pane, del_btn;
    /* a copy from Catture of both folders: the second half, started when the first ends */
    fx_item *next_items;
    int next_n;
    wchar_t next_dir[FX_LPATH];
    /* worker */
    HANDLE thread, ev, ask_ev;
    CRITICAL_SECTION cs;            /* pending, conn, progress, the question */
    bool cs_ok;
    cmd *pending;
    srv_conn *conn;
    volatile LONG quit, cancel;
    bool busy, copying, connected;
    fx_progress prog;
    wchar_t prog_name[FX_LPATH];
    bool prog_posted;
    fx_answer ask_answer;
    bool ask_for_all;
} F;

static int S(int v) { return cv_s(&F.cv, v); }
static void redraw(void) { F.dirty = true; }
static void cmd_free(cmd *c);

/* ---------- formatting ---------- */

static void fmt_size(wchar_t *out, size_t cap, uint64_t b)
{
    static const wchar_t *const u[] = { L"KB", L"MB", L"GB", L"TB" };
    double v = (double)b;
    int i = -1;
    if (b < 1024) { _snwprintf(out, cap - 1, L"%llu B", (unsigned long long)b); out[cap - 1] = 0; return; }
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
    out[0] = 0;
    if (t <= 0) return;
    u.QuadPart = (ULONGLONG)(t + 11644473600LL) * 10000000ULL;
    ft.dwLowDateTime = u.LowPart;
    ft.dwHighDateTime = u.HighPart;
    if (!FileTimeToSystemTime(&ft, &st) || !SystemTimeToTzSpecificLocalTime(NULL, &st, &lt)) return;
    _snwprintf(out, cap - 1, L"%04u-%02u-%02u %02u:%02u", lt.wYear, lt.wMonth, lt.wDay, lt.wHour, lt.wMinute);
    out[cap - 1] = 0;
}

static void set_status(bool err, const wchar_t *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    _vsnwprintf(F.status, ARRAY_LEN(F.status) - 1, fmt, ap);
    va_end(ap);
    F.status[ARRAY_LEN(F.status) - 1] = 0;
    F.status_err = err;
    redraw();
}

static void to_wide(const char *s, wchar_t *out, int cap)
{
    if (!MultiByteToWideChar(CP_UTF8, 0, s, -1, out, cap)) out[0] = 0;
}

/* ---------- worker ---------- */

static bool link_send(void *ctx, const uint8_t *m, size_t n) { return srvlink_send(ctx, m, n); }
static bool link_recv(void *ctx, uint8_t *buf, size_t cap, size_t *n) { return srvlink_recv(ctx, buf, cap, n); }

/* Worker: a file exists at the destination. The panel asks; the worker waits for the answer. */
static fx_answer ask_cb(void *ud, const wchar_t *name, bool *for_all)
{
    fx_answer a;
    (void)ud;
    EnterCriticalSection(&F.cs);
    wcsncpy(F.ask_name, name, FX_LPATH - 1);
    F.ask_name[FX_LPATH - 1] = 0;
    LeaveCriticalSection(&F.cs);
    ResetEvent(F.ask_ev);
    PostMessageW(F.notify, FX_MSG_ASK, 0, 0);
    while (WaitForSingleObject(F.ask_ev, 200) == WAIT_TIMEOUT)
        if (F.quit) return FX_CANCEL;
    EnterCriticalSection(&F.cs);
    a = F.ask_answer;
    *for_all = F.ask_for_all;
    LeaveCriticalSection(&F.cs);
    return a;
}

static void progress_cb(void *ud, const fx_progress *p)
{
    bool post;
    (void)ud;
    EnterCriticalSection(&F.cs);
    F.prog = *p;
    if (p->current) { wcsncpy(F.prog_name, p->current, FX_LPATH - 1); F.prog_name[FX_LPATH - 1] = 0; }
    F.prog.current = NULL;
    post = !F.prog_posted;
    F.prog_posted = true;
    LeaveCriticalSection(&F.cs);
    if (post) PostMessageW(F.notify, FX_MSG_PROGRESS, 0, 0);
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
    case C_TRASH:                   /* one request per item; the first failure is what the panel tells */
        c->st = RMCP_F_OK;
        for (int i = 0; i < c->nitems && !F.quit; i++) {
            char p[RMCP_MAX_PATH + 1];
            int st = fx_rpath_join(p, sizeof p, c->path, c->items[i].name) ? fxe_trash(e, p) : RMCP_F_INVALID;
            if (st < 0) return c->st = -1;
            if (st == RMCP_F_OK) c->n_ok++;
            else { c->n_fail++; if (c->st == RMCP_F_OK) c->st = st; }
        }
        return c->st;
    case C_LTRASH: break;           /* ltrash_thread */
    }
    return -1;
}

/* The Recycle Bin of this PC, on a thread of its own: SHFileOperation wants a single-threaded
   apartment, and needs no server. If the panel is gone meanwhile, fx_wndmsg frees the result. */
static DWORD WINAPI ltrash_thread(void *arg)
{
    cmd *c = arg;
    HRESULT co = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    c->st = fx_local_trash((const wchar_t *const *)c->lpaths, c->nlpaths);
    if (SUCCEEDED(co)) CoUninitialize();
    if (!PostMessageW(F.notify, FX_MSG_DONE, 0, (LPARAM)c)) cmd_free(c);
    return 0;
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
        PostMessageW(F.notify, FX_MSG_DONE, 0, (LPARAM)c);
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
    for (int i = 0; i < c->nlpaths; i++) free(c->lpaths[i]);
    free(c->lpaths);
    free(c);
}

static bool post_cmd(cmd *c)
{
    if (F.busy || !F.thread) { cmd_free(c); MessageBeep(MB_OK); return false; }
    F.busy = true;
    EnterCriticalSection(&F.cs);
    F.pending = c;
    LeaveCriticalSection(&F.cs);
    SetEvent(F.ev);
    redraw();
    return true;
}

/* ---------- panes ---------- */

static int nrows(const pane *p) { return p->items.n + (p->has_parent ? 1 : 0); }

static fx_item *item_at(pane *p, int row)
{
    int k = row - (p->has_parent ? 1 : 0);
    return k >= 0 && k < p->items.n ? &p->items.v[k] : NULL;
}

static bool remote_ok(void) { return F.connected && F.p[1].rknown && !F.busy; }

static void ensure_visible(pane *p)
{
    int n = nrows(p), rows = MAX(1, p->rows);
    p->cur = MAX(0, MIN(n - 1, p->cur));
    if (p->cur < p->top) p->top = p->cur;
    if (p->cur >= p->top + rows) p->top = p->cur - rows + 1;
    p->top = MAX(0, MIN(p->top, MAX(0, n - rows)));
}

static int cmp_newest(const void *a, const void *b)
{
    const fx_item *x = a, *y = b;
    return x->mtime != y->mtime ? (x->mtime < y->mtime ? 1 : -1) : _wcsicmp(y->name, x->name);
}

/* A new listing for the pane; the cursor goes to `select` when given. */
static void set_items(pane *p, fx_list *l, const wchar_t *select)
{
    fx_list_free(&p->items);
    p->items = *l;
    memset(l, 0, sizeof *l);
    if (p->caps) { if (p->items.n > 1) qsort(p->items.v, (size_t)p->items.n, sizeof *p->items.v, cmp_newest); }
    else fx_list_sort(&p->items);
    free(p->mark);
    p->mark = p->items.n ? calloc((size_t)p->items.n, sizeof *p->mark) : NULL;
    p->nmark = 0;
    p->cur = 0;
    p->top = 0;
    if (select && select[0])
        for (int i = 0; i < p->items.n; i++)
            if (!_wcsicmp(p->items.v[i].name, select)) { p->cur = i + (p->has_parent ? 1 : 0); break; }
    ensure_visible(p);
    redraw();
}

static int local_root_of(const wchar_t *d)
{
    int best = -1;
    size_t bl = 0;
    for (int i = 0; i < F.nlroots; i++) {
        size_t l = wcslen(F.lroots[i].path);
        if (F.lroots[i].caps || !l) continue;
        if (_wcsnicmp(d, F.lroots[i].path, l) || (d[l] && d[l] != L'\\')) continue;
        if (l > bl) { best = i; bl = l; }
    }
    return best;
}

/* Lists a folder of this PC, only under one of the user's folders. */
static bool local_go(const wchar_t *dir, const wchar_t *select)
{
    pane *p = &F.p[0];
    fx_list l = { 0 };
    int root = local_root_of(dir), er;
    if (root < 0) { set_status(true, L"%ls: fuori dalle cartelle dell'utente", dir); return false; }
    er = fx_local_list(dir, &l);
    if (er) {
        wchar_t m[200];
        if (!FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, NULL, (DWORD)er, 0, m, ARRAY_LEN(m), NULL))
            _snwprintf(m, ARRAY_LEN(m) - 1, L"errore %d", er);
        m[ARRAY_LEN(m) - 1] = 0;
        for (wchar_t *s = m + wcslen(m); s > m && (s[-1] == L'\n' || s[-1] == L'\r' || s[-1] == L'.'); ) *--s = 0;
        set_status(true, L"%ls: %ls", dir, m);
        fx_list_free(&l);
        return false;
    }
    wcsncpy(p->lcwd, dir, FX_LPATH - 1);
    p->lcwd[FX_LPATH - 1] = 0;
    p->root = root;
    p->caps = false;
    p->has_parent = _wcsicmp(p->lcwd, F.lroots[root].path) != 0;
    set_items(p, &l, select);
    return true;
}

static int caps_root(void)
{
    for (int i = 0; i < F.nlroots; i++) if (F.lroots[i].caps) return i;
    return -1;
}

/* Catture: the files of both captures folders, newest first (a folder not made yet is empty). */
static void caps_go(const wchar_t *select)
{
    pane *p = &F.p[0];
    fx_list all = { 0 };
    int root = caps_root();
    if (root < 0) return;
    for (int k = 0; k < 2; k++) {
        fx_list l = { 0 };
        if (!F.capdir[k][0] || fx_local_list(F.capdir[k], &l)) { fx_list_free(&l); continue; }
        for (int i = 0; i < l.n; i++) {
            fx_item *nv;
            if (l.v[i].dir) continue;
            if (all.n == all.cap) {
                int nc = all.cap ? all.cap * 2 : 64;
                if (!(nv = realloc(all.v, (size_t)nc * sizeof *nv))) break;
                all.v = nv;
                all.cap = nc;
            }
            all.v[all.n] = l.v[i];
            all.v[all.n++].src = (uint8_t)(k + 1);
        }
        fx_list_free(&l);
    }
    p->lcwd[0] = 0;
    p->root = root;
    p->caps = true;
    p->has_parent = false;
    set_items(p, &all, select);
}

/* The full path of an item of this PC's pane. */
static void item_lpath(const pane *p, const fx_item *it, wchar_t *out, size_t cap)
{
    if (p->caps && it->src >= 1 && it->src <= 2) fx_path_join(out, cap, F.capdir[it->src - 1], it->name);
    else fx_path_join(out, cap, p->lcwd, it->name);
}

static int remote_root_of(const char *path)
{
    int best = -1;
    for (int i = 0; i < F.nrroots; i++)
        if (rmcp_path_under(path, F.rroots[i].path) && (best < 0 || strlen(F.rroots[i].path) > strlen(F.rroots[best].path))) best = i;
    return best;
}

static void remote_go(const char *path, const wchar_t *select)
{
    cmd *c = calloc(1, sizeof *c);
    if (!c) return;
    c->kind = C_LIST;
    snprintf(c->path, sizeof c->path, "%s", path);
    if (select) wcsncpy(c->select, select, FX_NAME - 1);
    if (post_cmd(c)) set_status(false, L"Lettura della cartella del Mac…");
}

static void remote_shown(cmd *c)
{
    pane *p = &F.p[1];
    if (c->st != RMCP_F_OK) {
        wchar_t w[RMCP_MAX_PATH + 1];
        to_wide(c->path, w, ARRAY_LEN(w));
        set_status(true, L"%ls: %ls%ls%ls", w, fx_status_text(c->st), c->err[0] ? L" — " : L"", c->err);
        return;
    }
    snprintf(p->rcwd, sizeof p->rcwd, "%s", c->path);
    p->rknown = true;
    p->root = remote_root_of(p->rcwd);
    p->has_parent = p->root >= 0 && strcmp(F.rroots[p->root].path, p->rcwd) != 0;
    set_items(p, &c->list, c->select);
    set_status(false, L"Pronto");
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
        if (!s || !remote_ok()) return;
        if (!MultiByteToWideChar(CP_UTF8, 0, s + 1, -1, name, FX_NAME)) name[0] = 0;
        snprintf(d, sizeof d, "%s", p->rcwd);
        if (!fx_rpath_parent(d)) return;
        remote_go(d, name);
    }
}

static void preview_cursor(void);

static void activate(pane *p)
{
    fx_item *it;
    if (p->has_parent && p->cur == 0) { go_up(p); return; }
    if (!(it = item_at(p, p->cur))) return;
    if (!it->dir && p->caps) {          /* a capture opens in its Windows app (images and videos only) */
        static const wchar_t *const exts[] = { L".png", L".jpg", L".jpeg", L".mp4" };
        const wchar_t *ext = wcsrchr(it->name, L'.');
        wchar_t path[FX_LPATH];
        bool media = false;
        for (size_t i = 0; ext && i < ARRAY_LEN(exts); i++) if (!_wcsicmp(ext, exts[i])) media = true;
        if (!media) { preview_cursor(); return; }
        item_lpath(p, it, path, ARRAY_LEN(path));
        if ((INT_PTR)ShellExecuteW(NULL, L"open", path, NULL, NULL, SW_SHOWNORMAL) <= 32)
            set_status(true, L"«%ls»: nessuna applicazione per aprirlo", it->name);
        return;
    }
    if (!it->dir) { preview_cursor(); return; }
    if (!p->remote) {
        wchar_t d[FX_LPATH];
        fx_path_join(d, ARRAY_LEN(d), p->lcwd, it->name);
        local_go(d, NULL);
    } else if (remote_ok()) {
        char d[RMCP_MAX_PATH + 1];
        if (fx_rpath_join(d, sizeof d, p->rcwd, it->name)) remote_go(d, NULL);
        else set_status(true, L"Percorso troppo lungo");
    }
}

static void refresh(pane *p)
{
    fx_item *it = item_at(p, p->cur);
    wchar_t sel[FX_NAME] = L"";
    if (it) wcscpy(sel, it->name);
    if (!p->remote && p->caps) caps_go(sel);
    else if (!p->remote) local_go(p->lcwd, sel);
    else if (!F.nrroots && !F.busy) {                    /* never reached the server: try again */
        cmd *c = calloc(1, sizeof *c);
        if (c) { c->kind = C_ROOTS; if (post_cmd(c)) set_status(false, L"Connessione al server remmacc…"); }
    } else if (p->rknown && remote_ok()) remote_go(p->rcwd, sel);
}

static void go_root(int pi, int r)
{
    if (pi == 0 && r >= 0 && r < F.nlroots && F.lroots[r].caps) caps_go(NULL);
    else if (pi == 0 && r >= 0 && r < F.nlroots) local_go(F.lroots[r].path, NULL);
    else if (pi == 1 && r >= 0 && r < F.nrroots && remote_ok()) remote_go(F.rroots[r].path, NULL);
}

static void toggle_mark(pane *p, int row)
{
    int k = row - (p->has_parent ? 1 : 0);
    if (k < 0 || k >= p->items.n || !p->mark) return;
    p->mark[k] = !p->mark[k];
    p->nmark += p->mark[k] ? 1 : -1;
    redraw();
}

static void mark_all(pane *p)
{
    bool on = p->nmark < p->items.n;
    for (int i = 0; i < p->items.n; i++) p->mark[i] = on;
    p->nmark = on ? p->items.n : 0;
    redraw();
}

/* ---------- preview ---------- */

static void preview_free(void)
{
    free(F.pv.text);
    free(F.pv.line);
    free(F.pv.img);
    free(F.pv.simg);
    memset(&F.pv, 0, sizeof F.pv);
}

static bool is_image(const wchar_t *name)
{
    static const wchar_t *const exts[] = { L".png", L".jpg", L".jpeg", L".bmp", L".gif", L".tif", L".tiff", L".webp" };
    const wchar_t *ext = wcsrchr(name, L'.');
    for (size_t i = 0; ext && i < ARRAY_LEN(exts); i++) if (!_wcsicmp(ext, exts[i])) return true;
    return false;
}

/* An image file of this PC, decoded for the preview (bounded: file size, then pixels in img_decode). */
static void preview_image(const wchar_t *path, uint64_t size)
{
    HANDLE f;
    uint8_t *buf;
    DWORD got = 0;
    if (size == 0 || size > IMG_FILE_MAX) return;
    f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return;
    if ((buf = malloc((size_t)size)) && ReadFile(f, buf, (DWORD)size, &got, NULL) && got > 0)
        if (!img_decode(buf, got, &F.pv.img, &F.pv.iw, &F.pv.ih)) F.pv.img = NULL;
    free(buf);
    CloseHandle(f);
}

/* The image scaled to fit w x h (area average when reducing), kept until the size changes. */
static void preview_scale(int w, int h)
{
    preview *v = &F.pv;
    double k;
    int sw, sh;
    if (!v->img || w <= 0 || h <= 0) return;
    k = MIN(1.0, MIN((double)w / v->iw, (double)h / v->ih));
    sw = MAX(1, (int)(v->iw * k));
    sh = MAX(1, (int)(v->ih * k));
    if (v->simg && v->sw == sw && v->sh == sh) return;
    free(v->simg);
    if (!(v->simg = malloc((size_t)sw * sh * 4))) return;
    v->sw = sw;
    v->sh = sh;
    for (int y = 0; y < sh; y++) {
        int y0 = (int)((int64_t)y * v->ih / sh), y1 = MAX(y0 + 1, (int)((int64_t)(y + 1) * v->ih / sh));
        for (int x = 0; x < sw; x++) {
            int x0 = (int)((int64_t)x * v->iw / sw), x1 = MAX(x0 + 1, (int)((int64_t)(x + 1) * v->iw / sw));
            uint32_t r = 0, g = 0, b = 0, n = 0;
            /* at most 16 x 16 samples per pixel: a 5K picture in a small preview stays quick */
            int sx = MAX(1, (x1 - x0) / 16), sy = MAX(1, (y1 - y0) / 16);
            for (int yy = y0; yy < y1; yy += sy)
                for (int xx = x0; xx < x1; xx += sx) {
                    u32 c = v->img[(size_t)yy * v->iw + xx];
                    uint32_t al = c >> 24;
                    /* straight alpha over the preview's dark background (0x0B0D10) */
                    b += ((c & 255) * al + 0x10 * (255 - al)) / 255;
                    g += (((c >> 8) & 255) * al + 0x0D * (255 - al)) / 255;
                    r += (((c >> 16) & 255) * al + 0x0B * (255 - al)) / 255;
                    n++;
                }
            v->simg[(size_t)y * sw + x] = 0xFF000000u | (r / n) << 16 | (g / n) << 8 | (b / n);
        }
    }
}

/* The text of a file's first bytes as lines (tabs expanded), or false if it does not look like text. */
static bool as_lines(const uint8_t *b, size_t n, bool truncated)
{
    wchar_t *w = NULL;
    int wn = 0, col = 0, nl = 1, k = 0;
    size_t o = 0;
    if (n >= 2 && ((b[0] == 0xff && b[1] == 0xfe) || (b[0] == 0xfe && b[1] == 0xff))) {     /* UTF-16 with a BOM */
        bool be = b[0] == 0xfe;
        wn = (int)((n - 2) / 2);
        if (!(w = malloc(((size_t)wn + 1) * sizeof *w))) return false;
        for (int i = 0; i < wn; i++) w[i] = be ? (wchar_t)(b[2 + 2 * i] << 8 | b[3 + 2 * i]) : (wchar_t)(b[2 + 2 * i] | b[3 + 2 * i] << 8);
    } else {
        size_t len = n;
        if (len >= 3 && b[0] == 0xef && b[1] == 0xbb && b[2] == 0xbf) { b += 3; len -= 3; }
        if (memchr(b, 0, len)) return false;
        if (truncated) {                                   /* a UTF-8 sequence cut by the 64 KB limit */
            size_t q = 0;
            while (q < 3 && q < len && (b[len - 1 - q] & 0xc0) == 0x80) q++;
            if (q < len && (b[len - 1 - q] & 0xc0) == 0xc0) len -= q + 1;
        }
        wn = len ? MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)b, (int)len, NULL, 0) : 0;
        if (len && wn > 0) {
            if (!(w = malloc(((size_t)wn + 1) * sizeof *w))) return false;
            MultiByteToWideChar(CP_UTF8, 0, (const char *)b, (int)len, w, wn);
        } else if (len) {                                  /* not UTF-8: Windows-1252, if it is mostly printable */
            size_t ctl = 0;
            for (size_t i = 0; i < len; i++) if (b[i] < 0x20 && b[i] != '\t' && b[i] != '\r' && b[i] != '\n' && b[i] != '\f') ctl++;
            if (ctl * 100 > len) return false;
            wn = MultiByteToWideChar(1252, 0, (const char *)b, (int)len, NULL, 0);
            if (wn <= 0 || !(w = malloc(((size_t)wn + 1) * sizeof *w))) return false;
            MultiByteToWideChar(1252, 0, (const char *)b, (int)len, w, wn);
        } else {
            wn = 0;
            if (!(w = malloc(sizeof *w))) return false;
        }
    }
    {   /* control characters other than tabs and line ends: not text */
        int ctl = 0;
        for (int i = 0; i < wn; i++) if (w[i] < 0x20 && w[i] != L'\t' && w[i] != L'\r' && w[i] != L'\n' && w[i] != L'\f') ctl++;
        if (ctl * 100 > wn + 1) { free(w); return false; }
    }
    for (int i = 0; i < wn; i++) if (w[i] == L'\n' || (w[i] == L'\r' && !(i + 1 < wn && w[i + 1] == L'\n'))) nl++;
    /* worst case: every character a tab of 4 columns, plus a NUL per line */
    if (!(F.pv.text = malloc(((size_t)wn * 4 + (size_t)nl + 1) * sizeof *F.pv.text)) ||
        !(F.pv.line = malloc((size_t)nl * sizeof *F.pv.line))) {
        free(w);
        free(F.pv.text);
        F.pv.text = NULL;
        return false;
    }
    F.pv.line[k++] = F.pv.text;
    for (int i = 0; i < wn; i++) {
        wchar_t ch = w[i];
        if (ch == L'\r' || ch == L'\n') {
            if (ch == L'\r' && i + 1 < wn && w[i + 1] == L'\n') i++;
            F.pv.text[o++] = 0;
            if (k < nl) F.pv.line[k++] = F.pv.text + o;
            col = 0;
        } else if (ch == L'\t') {
            do { F.pv.text[o++] = L' '; col++; } while (col % 4);
        } else if (ch >= 0x20 || ch == L'\f') {
            F.pv.text[o++] = ch == L'\f' ? L' ' : ch;
            col++;
        }
    }
    F.pv.text[o] = 0;
    F.pv.nlines = k;
    free(w);
    return true;
}

static void preview_open(const fx_item *it, const wchar_t *where, const uint8_t *data, size_t len, bool truncated)
{
    const wchar_t *ext = wcsrchr(it->name, L'.');
    preview_free();
    wcsncpy(F.pv.name, it->name, FX_NAME - 1);
    wcsncpy(F.pv.where, where, FX_LPATH - 1);
    F.pv.dir = it->dir;
    if (it->dir) wcscpy(F.pv.kind, L"cartella");
    else if (ext && ext != it->name && wcslen(ext) < 20) _snwprintf(F.pv.kind, ARRAY_LEN(F.pv.kind) - 1, L"file %ls", ext + 1);
    else wcscpy(F.pv.kind, L"file");
    if (!it->dir) {
        wchar_t sz[48];
        fmt_size(sz, ARRAY_LEN(sz), it->size);
        _snwprintf(F.pv.size, ARRAY_LEN(F.pv.size) - 1, L"%ls (%llu byte)", sz, (unsigned long long)it->size);
    }
    fmt_time(F.pv.when, ARRAY_LEN(F.pv.when), it->mtime);
    F.pv.truncated = truncated;
    F.pv.is_text = !it->dir && data && as_lines(data, len, truncated);
    F.modal = M_PREVIEW;
    redraw();
}

static void preview_cursor(void)
{
    pane *p = &F.p[F.active];
    fx_item *it = item_at(p, p->cur);
    if (!it) return;
    if (!p->remote) {
        wchar_t path[FX_LPATH];
        uint8_t *buf = NULL;
        DWORD got = 0;
        bool img = !it->dir && is_image(it->name);
        item_lpath(p, it, path, ARRAY_LEN(path));
        if (!it->dir && !img) {
            HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
            if (f != INVALID_HANDLE_VALUE) {
                if ((buf = malloc(HEAD_BYTES)) && !ReadFile(f, buf, HEAD_BYTES, &got, NULL)) got = 0;
                CloseHandle(f);
            }
        }
        preview_open(it, path, buf, got, it->size > got);
        if (img) {
            preview_image(path, it->size);
            if (F.pv.img) {
                wchar_t sz[96 + 32];
                _snwprintf(sz, ARRAY_LEN(sz) - 1, L"%ls  ·  %d × %d pixel", F.pv.size, F.pv.iw, F.pv.ih);
                sz[ARRAY_LEN(sz) - 1] = 0;
                wcsncpy(F.pv.size, sz, ARRAY_LEN(F.pv.size) - 1);
            }
        }
        free(buf);
        return;
    }
    if (!remote_ok()) return;
    {
        cmd *c = calloc(1, sizeof *c);
        if (!c) return;
        c->kind = C_HEAD;
        c->item = *it;
        if (!fx_rpath_join(c->path, sizeof c->path, p->rcwd, it->name)) { free(c); return; }
        if (post_cmd(c)) set_status(false, L"Lettura di «%ls»…", it->name);
    }
}

/* ---------- commands ---------- */

static int selection(pane *p, fx_item **out)
{
    int n = 0;
    fx_item *it;
    *out = NULL;
    if (p->nmark > 0) {
        if (!(*out = malloc((size_t)p->nmark * sizeof **out))) return 0;
        for (int i = 0; i < p->items.n; i++) if (p->mark[i]) (*out)[n++] = p->items.v[i];
        return n;
    }
    if (!(it = item_at(p, p->cur)) || !(*out = malloc(sizeof **out))) return 0;
    (*out)[0] = *it;
    return 1;
}

static bool can_copy(void)
{
    pane *p = &F.p[F.active];
    return remote_ok() && (p->nmark > 0 || item_at(p, p->cur) != NULL);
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
    set_status(false, dir == FX_UPLOAD ? L"Preparazione della copia nel Mac…" : L"Preparazione della copia nel PC…");
}

static void copy_selected(void)
{
    pane *p = &F.p[F.active];
    fx_item *items;
    int n;
    if (!can_copy()) { MessageBeep(MB_OK); return; }
    if (F.active == 1 && F.p[0].caps) {
        set_status(true, L"In Catture si copia solo verso il Mac: per copiare nel PC scegli un'altra cartella");
        return;
    }
    n = selection(p, &items);
    if (n > 0 && F.active == 0 && p->caps) {
        /* Catture shows two folders: one copy per folder, the second started when the first ends */
        int k = 0, src0 = items[0].src;
        fx_item *rest = malloc((size_t)n * sizeof *rest);
        free(F.next_items);
        F.next_items = NULL;
        F.next_n = 0;
        for (int i = 0; i < n; i++) {
            if (items[i].src == src0) items[k++] = items[i];
            else if (rest) rest[F.next_n++] = items[i];
        }
        if (F.next_n && src0 >= 1 && src0 <= 2) {
            F.next_items = rest;
            wcscpy(F.next_dir, F.capdir[2 - src0]);
            rest = NULL;
        } else {
            F.next_n = 0;
        }
        free(rest);
        if (src0 >= 1 && src0 <= 2) start_copy(FX_UPLOAD, items, k, F.capdir[src0 - 1]);
    } else if (n > 0) {
        start_copy(F.active == 0 ? FX_UPLOAD : FX_DOWNLOAD, items, n, F.p[0].lcwd);
    }
    if (n > 0 && F.copying) { memset(p->mark, 0, (size_t)p->items.n * sizeof *p->mark); p->nmark = 0; }
    free(items);
}

/* ---------- F8: to the Recycle Bin / the Mac's Trash, after the user says so ---------- */

static bool can_delete(void)
{
    pane *p = &F.p[F.active];
    if (p->nmark == 0 && !item_at(p, p->cur)) return false;
    return p->remote ? remote_ok() : !F.busy;
}

static void delete_open(void)
{
    pane *p = &F.p[F.active];
    if (!can_delete()) { MessageBeep(MB_OK); return; }
    if (p->remote && F.level < RMCP_LEVEL_TRASH) {
        set_status(true, L"Per eliminare sul Mac serve il server remmacc aggiornato (ricompila remmacc Server sul Mac)");
        return;
    }
    free(F.del_items);
    F.del_n = selection(p, &F.del_items);
    if (F.del_n <= 0) { F.del_items = NULL; return; }
    F.del_pane = F.active;
    F.del_btn = 0;                              /* "Annulla": Enter alone never deletes */
    F.modal = M_DELETE;
    redraw();
}

static void delete_close(void)
{
    free(F.del_items);
    F.del_items = NULL;
    F.del_n = 0;
    F.modal = M_NONE;
    redraw();
}

static void delete_confirmed(void)
{
    pane *p = &F.p[F.del_pane];
    cmd *c = calloc(1, sizeof *c);
    if (!c) { delete_close(); return; }
    if (p->remote) {
        c->kind = C_TRASH;
        snprintf(c->path, sizeof c->path, "%s", p->rcwd);
        c->items = F.del_items;
        c->nitems = F.del_n;
        F.del_items = NULL;
        delete_close();
        if (post_cmd(c)) set_status(false, L"Spostamento nel Cestino del Mac…");
        return;
    }
    c->kind = C_LTRASH;
    if (!(c->lpaths = calloc((size_t)F.del_n, sizeof *c->lpaths))) { cmd_free(c); delete_close(); return; }
    for (int i = 0; i < F.del_n; i++) {
        wchar_t path[FX_LPATH];
        item_lpath(p, &F.del_items[i], path, ARRAY_LEN(path));
        if (!(c->lpaths[c->nlpaths] = _wcsdup(path))) break;
        c->nlpaths++;
    }
    delete_close();
    if (F.busy || c->nlpaths == 0) { cmd_free(c); MessageBeep(MB_OK); return; }
    {
        HANDLE t;
        F.busy = true;
        if (!(t = CreateThread(NULL, 0, ltrash_thread, c, 0, NULL))) { F.busy = false; cmd_free(c); return; }
        CloseHandle(t);
    }
    set_status(false, L"Spostamento nel Cestino…");
}

static void name_open(void)
{
    pane *p = &F.p[F.active];
    if (p->remote && !remote_ok()) { MessageBeep(MB_OK); return; }
    if (p->caps) { set_status(true, L"In Catture non si creano cartelle"); return; }
    wcscpy(F.name, L"Nuova cartella");
    F.caret = (int)wcslen(F.name);
    F.fresh = true;
    F.caret_on = true;
    F.mpane = F.active;
    F.modal = M_NAME;
    redraw();
}

static void name_done(void)
{
    pane *p = &F.p[F.mpane];
    wchar_t *name = F.name;
    size_t l;
    while (*name == L' ') name++;
    l = wcslen(name);
    while (l && (name[l - 1] == L' ' || name[l - 1] == L'.')) name[--l] = 0;
    if (!name[0]) { MessageBeep(MB_OK); return; }
    if (!wcscmp(name, L".") || !wcscmp(name, L"..") || wcspbrk(name, p->remote ? L"/" : L"<>:\"/\\|?*")) {
        set_status(true, L"Nome non valido: «%ls»", name);
        return;
    }
    F.modal = M_NONE;
    if (!p->remote) {
        wchar_t d[FX_LPATH];
        fx_path_join(d, ARRAY_LEN(d), p->lcwd, name);
        if (!CreateDirectoryW(d, NULL)) {
            set_status(true, GetLastError() == ERROR_ALREADY_EXISTS ? L"«%ls» esiste già" : L"Cartella «%ls» non creata", name);
            return;
        }
        local_go(p->lcwd, name);
        set_status(false, L"Cartella «%ls» creata", name);
    } else {
        cmd *c = calloc(1, sizeof *c);
        if (!c) return;
        c->kind = C_MKDIR;
        if (!fx_rpath_join(c->path, sizeof c->path, p->rcwd, name)) { free(c); set_status(true, L"Nome non valido: «%ls»", name); return; }
        wcsncpy(c->select, name, FX_NAME - 1);
        post_cmd(c);
    }
    redraw();
}

static void ask_answer(fx_answer a)
{
    EnterCriticalSection(&F.cs);
    F.ask_answer = a;
    F.ask_for_all = F.ask_all;
    LeaveCriticalSection(&F.cs);
    F.modal = M_NONE;
    SetEvent(F.ask_ev);
    if (a == FX_CANCEL) set_status(false, L"Interruzione…");
    redraw();
}

static void stop_copy(void)
{
    if (!F.copying) return;
    InterlockedExchange(&F.cancel, 1);
    set_status(false, L"Interruzione…");
}

static int do_action(int a)
{
    pane *p = &F.p[F.active];
    switch (a) {
    case A_PREVIEW: if (item_at(p, p->cur)) preview_cursor(); break;
    case A_COPY: copy_selected(); break;
    case A_MKDIR: name_open(); break;
    case A_DELETE: delete_open(); break;
    case A_MARK: toggle_mark(p, p->cur); if (p->cur + 1 < nrows(p)) { p->cur++; ensure_visible(p); } break;
    case A_TAB: F.active ^= 1; redraw(); break;
    case A_REFRESH: refresh(p); break;
    case A_CLOSE: return FX_HIDE;
    case A_STOP: stop_copy(); break;
    case A_CHIP0: case A_CHIP1:
        F.mpane = a == A_CHIP0 ? 0 : 1;
        if (F.mpane == 1 && (!remote_ok() || !F.nrroots)) { MessageBeep(MB_OK); break; }
        F.active = F.mpane;
        F.msel = MAX(0, F.p[F.mpane].root);
        F.modal = M_ROOTS;
        redraw();
        break;
    default: break;
    }
    return F.dirty ? FX_REDRAW : FX_NONE;
}

static void on_done(cmd *c)
{
    F.busy = false;
    redraw();
    if (c->kind == C_LTRASH) {
        pane *p = &F.p[0];
        if (c->st == 0) set_status(false, L"%d elementi spostati nel Cestino di questo PC", c->nlpaths);
        else if (c->st == ERROR_CANCELLED) set_status(true, L"Eliminazione annullata");
        else set_status(true, L"Non tutto è stato spostato nel Cestino (errore %d)", c->st);
        cmd_free(c);
        if (p->caps) caps_go(NULL);
        else if (p->root >= 0) local_go(p->lcwd, NULL);
        return;
    }
    if (c->st == -1 && c->kind != C_COPY) {
        F.connected = false;
        set_status(true, L"Server remmacc non raggiungibile%ls%ls", c->err[0] ? L": " : L"", c->err);
        cmd_free(c);
        return;
    }
    F.connected = true;
    switch (c->kind) {
    case C_ROOTS:
        F.nrroots = c->nroots;
        memcpy(F.rroots, c->roots, sizeof(rmcp_froot) * (size_t)c->nroots);
        if (F.nrroots > 0) {
            cmd_free(c);
            remote_go(F.rroots[0].path, NULL);
            return;
        }
        set_status(true, L"Il server non offre cartelle");
        break;
    case C_LIST:
        remote_shown(c);
        break;
    case C_MKDIR:
        if (c->st == RMCP_F_OK) {
            wchar_t sel[FX_NAME];
            wcscpy(sel, c->select);
            cmd_free(c);
            set_status(false, L"Cartella «%ls» creata sul Mac", sel);
            remote_go(F.p[1].rcwd, sel);
            return;
        }
        set_status(true, L"Cartella non creata: %ls", fx_status_text(c->st));
        break;
    case C_TRASH:
        if (c->n_fail == 0) set_status(false, L"%d elementi spostati nel Cestino del Mac", c->n_ok);
        else set_status(true, L"%d spostati nel Cestino del Mac, %d no: %ls", c->n_ok, c->n_fail, fx_status_text(c->st));
        cmd_free(c);
        remote_go(F.p[1].rcwd, NULL);
        return;
    case C_LTRASH: break;
    case C_HEAD: {
        wchar_t where[RMCP_MAX_PATH + 1];
        to_wide(c->path, where, ARRAY_LEN(where));
        if (c->st != RMCP_F_OK) set_status(true, L"«%ls»: %ls", c->item.name, fx_status_text(c->st));
        else set_status(false, L"Pronto");
        if (F.modal == M_NONE)
            preview_open(&c->item, where, c->st == RMCP_F_OK ? c->head : NULL, c->head_len, c->item.size > c->head_len);
        break;
    }
    case C_COPY: {
        fx_job *j = &c->job;
        wchar_t sz[48];
        size_t l;
        bool up = j->dir == FX_UPLOAD;
        F.copying = false;
        fmt_size(sz, ARRAY_LEN(sz), j->bytes);
        _snwprintf(F.note, ARRAY_LEN(F.note) - 1, L"%ls: %d file copiati (%ls)%ls",
                   c->st == 1 ? L"Copia interrotta" : c->st < 0 ? L"Connessione persa" : L"Copia finita",
                   j->files_ok, sz, up ? L" nel Mac" : L" nel PC");
        F.note[ARRAY_LEN(F.note) - 1] = 0;
        l = wcslen(F.note);
        if (j->files_skipped) _snwprintf(F.note + l, ARRAY_LEN(F.note) - 1 - l, L"  ·  %d saltati", j->files_skipped);
        l = wcslen(F.note);
        if (j->files_failed || j->first_error[0])
            _snwprintf(F.note + l, ARRAY_LEN(F.note) - 1 - l, L"  ·  %d non riusciti%ls%ls", j->files_failed,
                       j->first_error[0] ? L": " : L"", j->first_error);
        F.note[ARRAY_LEN(F.note) - 1] = 0;
        set_status(c->st != 0 || j->files_failed > 0, L"%ls", F.note);
        if (c->st < 0) F.connected = false;
        if (up && F.next_n > 0 && F.next_items) {            /* Catture: now the other folder, unless stopped */
            fx_item *items = F.next_items;
            int n = F.next_n;
            bool go_on = c->st == 0 && F.connected;
            F.next_items = NULL;
            F.next_n = 0;
            cmd_free(c);
            if (go_on) start_copy(FX_UPLOAD, items, n, F.next_dir);
            free(items);
            if (!F.copying && F.connected) remote_go(F.p[1].rcwd, NULL);
            return;
        }
        cmd_free(c);
        if (up) { if (F.connected) remote_go(F.p[1].rcwd, NULL); }
        else if (F.p[0].caps) caps_go(NULL);
        else local_go(F.p[0].lcwd, NULL);
        return;
    }
    }
    cmd_free(c);
}

static void on_progress(void)
{
    EnterCriticalSection(&F.cs);
    F.prog_posted = false;
    LeaveCriticalSection(&F.cs);
    if (F.copying) redraw();
}

/* ---------- layout ---------- */

static void layout(void)
{
    lay *L = &F.L;
    int pad = S(14), gap = S(10), title_h = S(38), keys_h = S(30), status_h = S(30);
    int top, bottom, pw;
    memset(L, 0, sizeof *L);
    L->row_h = S(22);
    L->title = (rect_t){ pad, S(6), F.w - 2 * pad, title_h - S(6) };
    L->close = (rect_t){ F.w - pad - S(30), S(8), S(30), S(26) };
    L->keys = (rect_t){ pad, F.h - pad - keys_h, F.w - 2 * pad, keys_h };
    L->status = (rect_t){ pad, L->keys.y - S(6) - status_h, F.w - 2 * pad, status_h };
    L->stop = (rect_t){ L->status.x + L->status.w - S(110), L->status.y + S(3), S(110), status_h - S(6) };
    top = title_h + S(4);
    bottom = L->status.y - S(8);
    pw = (F.w - 2 * pad - gap) / 2;
    for (int i = 0; i < 2; i++) {
        rect_t pr = { pad + i * (pw + gap), top, pw, MAX(S(120), bottom - top) };
        int y = pr.y + S(8), inset = S(10);
        L->pane[i] = pr;
        L->chip[i] = (rect_t){ pr.x + inset, y, MIN(S(260), pr.w - 2 * inset), S(26) };
        y += S(30);
        L->path[i] = (rect_t){ pr.x + inset, y, pr.w - 2 * inset, S(24) };
        y += S(26);
        L->cols[i] = (rect_t){ pr.x + S(4), y, pr.w - S(8), S(20) };
        y += S(22);
        L->foot[i] = (rect_t){ pr.x + inset, pr.y + pr.h - S(26), pr.w - 2 * inset, S(22) };
        L->list[i] = (rect_t){ pr.x + S(4), y, pr.w - S(8), MAX(L->row_h, L->foot[i].y - S(4) - y) };
        F.p[i].rows = MAX(1, L->list[i].h / L->row_h);
        ensure_visible(&F.p[i]);
    }
}

/* ---------- drawing ---------- */

static void text(rect_t r, int font, const wchar_t *s, UINT fmt, u32 col)
{
    cv_text(&F.cv, r, font, s, -1, fmt | DT_SINGLELINE | DT_VCENTER, col);
}

static int tw(int font, const wchar_t *s) { return cv_text_w(&F.cv, font, s, (int)wcslen(s)); }

/* s cut at the left with "…" so that it fits in maxw. */
static const wchar_t *fit_left(const wchar_t *s, int font, int maxw, wchar_t *buf, size_t cap)
{
    size_t n = wcslen(s), k = 0;
    if (tw(font, s) <= maxw) return s;
    while (k + 1 < n) {
        k += MAX((size_t)1, (n - k) / 16);
        _snwprintf(buf, cap - 1, L"…%ls", s + MIN(k, n));
        buf[cap - 1] = 0;
        if (tw(font, buf) <= maxw) return buf;
    }
    return L"…";
}

/* A key badge and its label; returns the width used. */
static int key_badge(int x, int y, int h, const wchar_t *key, const wchar_t *label, bool enabled, bool hover, rect_t *out)
{
    int kw = tw(CV_FONT_MONO_BOLD, key) + S(12), lw = tw(CV_FONT_MONO_SMALL, label);
    rect_t all = { x, y, kw + S(6) + lw + S(8), h };
    if (hover && enabled) cv_fill(&F.cv, all, S(5), C_BADGE);
    cv_fill(&F.cv, (rect_t){ x, y + S(3), kw, h - S(6) }, S(4), hover && enabled ? C_BADGE_HI : C_BADGE);
    text((rect_t){ x, y + S(3), kw, h - S(6) }, CV_FONT_MONO_BOLD, key, DT_CENTER, enabled ? CV_ACCENT : C_FAINT);
    text((rect_t){ x + kw + S(6), y, lw + S(4), h }, CV_FONT_MONO_SMALL, label, DT_LEFT, enabled ? C_TEXT : C_FAINT);
    *out = all;
    return all.w;
}

static void draw_button(rect_t r, const wchar_t *s, bool primary, bool hover)
{
    cv_fill(&F.cv, r, S(5), primary ? (hover ? 0xFF7AD6FFu : CV_ACCENT) : (hover ? C_BADGE_HI : C_BADGE));
    text(r, CV_FONT_MONO_BOLD, s, DT_CENTER, primary ? CV_ON_ACCENT : C_TEXT);
}

static void root_label(int pi, int r, wchar_t *out, size_t cap)
{
    out[0] = 0;
    if (pi == 0 && r >= 0 && r < F.nlroots) { wcsncpy(out, F.lroots[r].label, cap - 1); out[cap - 1] = 0; }
    else if (pi == 1 && r >= 0 && r < F.nrroots) {
        wchar_t n[256];
        to_wide(F.rroots[r].name, n, ARRAY_LEN(n));
        if (F.rroots[r].kind == RMCP_F_HOME) _snwprintf(out, cap - 1, L"Inizio (%ls)", n);
        else _snwprintf(out, cap - 1, L"%ls", n);
        out[cap - 1] = 0;
    }
}

/* The folder shown as a prompt line: "Documenti\progetti" on the PC, "~/Documents" on the Mac. */
static void pane_path(int pi, wchar_t *out, size_t cap)
{
    pane *p = &F.p[pi];
    out[0] = 0;
    if (!p->remote && p->caps) {
        _snwprintf(out, cap - 1, L"Catture  (Immagini\\remmacc + Video\\remmacc, le più recenti prima)");
    } else if (!p->remote) {
        if (p->root < 0) return;
        _snwprintf(out, cap - 1, L"%ls%ls", F.lroots[p->root].label, p->lcwd + wcslen(F.lroots[p->root].path));
    } else if (p->rknown) {
        wchar_t w[RMCP_MAX_PATH + 1];
        const rmcp_froot *r = p->root >= 0 ? &F.rroots[p->root] : NULL;
        if (r && r->kind == RMCP_F_HOME) {
            to_wide(p->rcwd + strlen(r->path), w, ARRAY_LEN(w));
            _snwprintf(out, cap - 1, L"~%ls", w);
        } else {
            to_wide(p->rcwd, w, ARRAY_LEN(w));
            _snwprintf(out, cap - 1, L"%ls", w);
        }
    }
    out[cap - 1] = 0;
}

static void draw_pane(int pi)
{
    lay *L = &F.L;
    pane *p = &F.p[pi];
    bool act = F.active == pi && F.modal == M_NONE;
    rect_t pr = L->pane[pi], lr = L->list[pi];
    wchar_t t[FX_LPATH + 64], buf[FX_LPATH + 64];
    int sizew = S(84), datew = pr.w > S(460) ? S(132) : 0, x0 = lr.x + S(8), n = nrows(p);
    int namew = lr.w - S(8) - S(18) - sizew - (datew ? datew + S(12) : 0) - S(14);

    cv_fill(&F.cv, pr, S(8), act ? C_PANE_ACT : C_PANE);
    cv_outline(&F.cv, pr, S(8), act ? C_EDGE_ACT : C_EDGE);

    /* header: which machine, and the root as a chip that opens the list of roots */
    {
        rect_t c = L->chip[pi];
        int tagw = tw(CV_FONT_MONO_BOLD, pi == 0 ? L"PC" : L"MAC") + S(14);
        rect_t tag = { c.x, c.y + S(3), tagw, c.h - S(6) };
        cv_fill(&F.cv, tag, S(4), act ? CV_ACCENT : C_BADGE);
        text(tag, CV_FONT_MONO_BOLD, pi == 0 ? L"PC" : L"MAC", DT_CENTER, act ? CV_ON_ACCENT : C_DIM);
        root_label(pi, p->root, t, ARRAY_LEN(t));
        if (!t[0]) wcscpy(t, pi == 1 ? L"…" : L"");
        c.x += tagw + S(8);
        c.w -= tagw + S(8);
        L->chip[pi] = c;
        cv_fill(&F.cv, c, S(5), F.hover == (pi ? A_CHIP1 : A_CHIP0) ? C_BADGE_HI : C_BADGE);
        text((rect_t){ c.x + S(10), c.y, c.w - S(34), c.h }, CV_FONT_MONO, t, DT_LEFT | DT_END_ELLIPSIS, C_TEXT);
        text((rect_t){ c.x + c.w - S(26), c.y, S(20), c.h }, CV_FONT_ICON, L"\xE70D", DT_CENTER, C_DIM);
    }
    /* the folder, as a prompt */
    {
        rect_t r = L->path[pi];
        int pw0 = tw(CV_FONT_MONO_BOLD, pi == 0 ? L"pc" : L"mac");
        text(r, CV_FONT_MONO_BOLD, pi == 0 ? L"pc" : L"mac", DT_LEFT, C_PROMPT);
        text((rect_t){ r.x + pw0 + S(4), r.y, S(16), r.h }, CV_FONT_MONO_BOLD, L"›", DT_LEFT, C_DIM);
        pane_path(pi, t, ARRAY_LEN(t));
        r.x += pw0 + S(18);
        r.w -= pw0 + S(18);
        text(r, CV_FONT_MONO, fit_left(t, CV_FONT_MONO, r.w, buf, ARRAY_LEN(buf)), DT_LEFT, C_DIR);
    }
    /* columns */
    {
        rect_t c = L->cols[pi];
        text((rect_t){ x0 + S(18), c.y, namew, c.h }, CV_FONT_MONO_SMALL, L"nome", DT_LEFT, C_FAINT);
        text((rect_t){ lr.x + lr.w - S(14) - (datew ? datew + S(12) : 0) - sizew, c.y, sizew, c.h }, CV_FONT_MONO_SMALL,
             L"dimensione", DT_RIGHT, C_FAINT);
        if (datew) text((rect_t){ lr.x + lr.w - S(14) - datew, c.y, datew, c.h }, CV_FONT_MONO_SMALL, L"modificato", DT_LEFT, C_FAINT);
        cv_fill(&F.cv, (rect_t){ c.x + S(6), c.y + c.h, c.w - S(12), 1 }, 0, C_EDGE);
    }
    /* rows */
    if (p->remote && !p->rknown) {
        text(lr, CV_FONT_MONO, F.busy ? L"connessione al Mac…" : L"Mac non collegato  ·  Ctrl+R per riprovare", DT_CENTER, C_DIM);
    } else if (n == 0) {
        text(lr, CV_FONT_MONO, L"(cartella vuota)", DT_CENTER, C_FAINT);
    }
    for (int row = p->top; row < MIN(n, p->top + p->rows); row++) {
        int y = lr.y + (row - p->top) * L->row_h;
        rect_t rr = { lr.x + S(2), y, lr.w - S(4), L->row_h };
        fx_item *it = item_at(p, row);
        int k = row - (p->has_parent ? 1 : 0);
        bool marked = it && p->mark && p->mark[k];
        u32 col = !it ? C_DIM : marked ? C_MARK : it->dir ? C_DIR : C_TEXT;
        if (row == p->cur) {
            cv_fill(&F.cv, rr, S(4), act ? C_ROW_CUR : C_ROW_IDLE);
            if (act) cv_fill(&F.cv, (rect_t){ rr.x, rr.y + S(3), S(3), rr.h - S(6) }, S(1), CV_ACCENT);
        }
        if (marked) cv_fill(&F.cv, (rect_t){ x0 + S(2), y + L->row_h / 2 - S(3), S(6), S(6) }, S(2), C_MARK);
        if (!it) {
            text((rect_t){ x0 + S(18), y, namew, L->row_h }, CV_FONT_MONO, L"../", DT_LEFT, C_DIM);
            continue;
        }
        _snwprintf(t, ARRAY_LEN(t) - 1, it->dir ? L"%ls/" : L"%ls", it->name);
        t[ARRAY_LEN(t) - 1] = 0;
        text((rect_t){ x0 + S(18), y, namew, L->row_h }, it->dir ? CV_FONT_MONO_BOLD : CV_FONT_MONO, t, DT_LEFT | DT_END_ELLIPSIS, col);
        if (!it->dir) fmt_size(t, ARRAY_LEN(t), it->size);
        else wcscpy(t, L"—");
        text((rect_t){ lr.x + lr.w - S(14) - (datew ? datew + S(12) : 0) - sizew, y, sizew, L->row_h }, CV_FONT_MONO_SMALL, t,
             DT_RIGHT, it->dir ? C_FAINT : marked ? C_MARK : C_DIM);
        if (datew) {
            fmt_time(t, ARRAY_LEN(t), it->mtime);
            text((rect_t){ lr.x + lr.w - S(14) - datew, y, datew, L->row_h }, CV_FONT_MONO_SMALL, t, DT_LEFT, C_DIM);
        }
    }
    /* scroll position */
    if (n > p->rows) {
        int th = MAX(S(16), lr.h * p->rows / n), ty = lr.y + (lr.h - th) * p->top / MAX(1, n - p->rows);
        cv_fill(&F.cv, (rect_t){ lr.x + lr.w - S(4), ty, S(3), th }, S(1), 0x55FFFFFFu);
    }
    /* footer: what is selected */
    {
        rect_t f = L->foot[pi];
        if (p->nmark > 0) {
            uint64_t sum = 0;
            wchar_t sz[48];
            for (int i = 0; i < p->items.n; i++) if (p->mark[i] && !p->items.v[i].dir) sum += p->items.v[i].size;
            fmt_size(sz, ARRAY_LEN(sz), sum);
            _snwprintf(t, ARRAY_LEN(t) - 1, L"%d selezionati  ·  %ls", p->nmark, sz);
            text(f, CV_FONT_MONO_SMALL, t, DT_LEFT, C_MARK);
        } else if (!p->remote || p->rknown) {
            int nd = 0;
            for (int i = 0; i < p->items.n; i++) nd += p->items.v[i].dir;
            if (p->caps) _snwprintf(t, ARRAY_LEN(t) - 1, L"%d catture", p->items.n);
            else _snwprintf(t, ARRAY_LEN(t) - 1, L"%d cartelle  ·  %d file", nd, p->items.n - nd);
            text(f, CV_FONT_MONO_SMALL, t, DT_LEFT, C_FAINT);
        }
        t[ARRAY_LEN(t) - 1] = 0;
    }
}

static void draw_status(void)
{
    lay *L = &F.L;
    rect_t r = L->status;
    wchar_t t[FX_LPATH + 200];
    cv_fill(&F.cv, r, S(6), C_PANE);
    if (F.copying) {
        fx_progress p;
        wchar_t name[FX_LPATH], done[48], total[48], rate[48];
        int bw = S(180), x = r.x + S(10);
        EnterCriticalSection(&F.cs);
        p = F.prog;
        wcscpy(name, F.prog_name);
        LeaveCriticalSection(&F.cs);
        cv_fill(&F.cv, (rect_t){ x, r.y + r.h / 2 - S(3), bw, S(6) }, S(3), C_BADGE);
        if (p.total) cv_fill(&F.cv, (rect_t){ x, r.y + r.h / 2 - S(3), (int)((uint64_t)bw * MIN(p.done, p.total) / p.total), S(6) }, S(3), CV_ACCENT);
        fmt_size(done, ARRAY_LEN(done), p.done);
        fmt_size(total, ARRAY_LEN(total), p.total);
        fmt_size(rate, ARRAY_LEN(rate), (uint64_t)p.rate);
        if (p.files_total)
            _snwprintf(t, ARRAY_LEN(t) - 1, L"%d/%d  ·  %ls di %ls  ·  %ls/s  ·  %ls", MIN(p.files_done + 1, MAX(1, p.files_total)), p.files_total,
                       done, total, rate, name);
        else wcscpy(t, F.status);
        t[ARRAY_LEN(t) - 1] = 0;
        text((rect_t){ x + bw + S(12), r.y, L->stop.x - x - bw - S(20), r.h }, CV_FONT_MONO_SMALL, t, DT_LEFT | DT_END_ELLIPSIS, C_TEXT);
        draw_button(L->stop, L"Interrompi", false, F.hover == A_STOP);
    } else {
        text((rect_t){ r.x + S(10), r.y, r.w - S(20), r.h }, CV_FONT_MONO_SMALL, F.status, DT_LEFT | DT_END_ELLIPSIS,
             F.status_err ? C_ERR : C_DIM);
    }
}

static void draw_keys(void)
{
    lay *L = &F.L;
    pane *p = &F.p[F.active];
    bool on_item = item_at(p, p->cur) != NULL;
    struct { int act; const wchar_t *key, *label; bool en; } k[] = {
        { A_PREVIEW, L"F3", L"Anteprima", on_item && (!p->remote || remote_ok()) },
        { A_COPY, L"F5", F.active == 0 ? L"Copia nel Mac" : L"Copia nel PC", can_copy() },
        { A_MKDIR, L"F7", L"Nuova cartella", p->remote ? remote_ok() : !p->caps },
        { A_DELETE, L"F8", L"Elimina", can_delete() },
        { A_MARK, L"Ins", L"Seleziona", on_item },
        { A_TAB, L"Tab", L"Altro pannello", true },
        { A_REFRESH, L"Ctrl+R", L"Aggiorna", !F.busy || !p->remote },
        { A_CLOSE, L"Esc", L"Chiudi", true },
    };
    int x = L->keys.x;
    L->nkeys = 0;
    for (size_t i = 0; i < ARRAY_LEN(k) && L->nkeys < (int)ARRAY_LEN(L->key); i++) {
        rect_t r;
        int w = key_badge(x, L->keys.y, L->keys.h, k[i].key, k[i].label, k[i].en, F.hover == k[i].act, &r);
        if (x + w > L->keys.x + L->keys.w) break;
        L->key[L->nkeys] = r;
        L->key_act[L->nkeys++] = k[i].en ? k[i].act : A_NONE;
        x += w + S(6);
    }
}

static rect_t dialog_rect(int w, int h)
{
    w = MIN(w, F.w - S(40));
    h = MIN(h, F.h - S(40));
    return (rect_t){ (F.w - w) / 2, (F.h - h) / 2, w, h };
}

static void dialog_frame(rect_t d, const wchar_t *title)
{
    cv_fill(&F.cv, (rect_t){ 0, 0, F.w, F.h }, S(10), C_SHADE);
    cv_fill(&F.cv, d, S(10), C_DLG);
    cv_outline(&F.cv, d, S(10), C_EDGE_ACT);
    text((rect_t){ d.x + S(18), d.y + S(10), d.w - S(36), S(26) }, CV_FONT_MONO_BOLD, title, DT_LEFT | DT_END_ELLIPSIS, CV_ACCENT);
}

static void draw_buttons(rect_t d, const wchar_t *const *labels, int n, int focus)
{
    lay *L = &F.L;
    int bh = S(30), gap = S(8), x = d.x + d.w - S(18), y = d.y + d.h - S(16) - bh;
    L->ndlg_btn = n;
    for (int i = n - 1; i >= 0; i--) {
        int bw = tw(CV_FONT_MONO_BOLD, labels[i]) + S(28);
        x -= bw;
        L->dlg_btn[i] = (rect_t){ x, y, bw, bh };
        draw_button(L->dlg_btn[i], labels[i], i == focus, F.hover == A_DLG0 + i);
        x -= gap;
    }
}

static void draw_roots_menu(void)
{
    lay *L = &F.L;
    rect_t c = L->chip[F.mpane];
    int n = F.mpane == 0 ? F.nlroots : F.nrroots, rh = S(28);
    wchar_t t[300];
    L->dlg = (rect_t){ c.x, c.y + c.h + S(4), MAX(c.w, S(280)), n * rh + S(12) };
    cv_fill(&F.cv, (rect_t){ 0, 0, F.w, F.h }, S(10), 0x55000000u);
    cv_fill(&F.cv, L->dlg, S(8), C_DLG);
    cv_outline(&F.cv, L->dlg, S(8), C_EDGE_ACT);
    for (int i = 0; i < n; i++) {
        rect_t r = { L->dlg.x + S(6), L->dlg.y + S(6) + i * rh, L->dlg.w - S(12), rh };
        if (i == F.msel) cv_fill(&F.cv, r, S(4), C_ROW_CUR);
        root_label(F.mpane, i, t, ARRAY_LEN(t));
        text((rect_t){ r.x + S(10), r.y, r.w - S(20), r.h }, CV_FONT_MONO, t, DT_LEFT | DT_END_ELLIPSIS,
             i == F.p[F.mpane].root ? C_DIR : C_TEXT);
    }
}

static void draw_name(void)
{
    lay *L = &F.L;
    rect_t d = dialog_rect(S(520), S(170));
    static const wchar_t *const b[2] = { L"Annulla", L"Crea" };
    int cx;
    L->dlg = d;
    dialog_frame(d, F.p[F.mpane].remote ? L"Nuova cartella sul Mac" : L"Nuova cartella su questo PC");
    L->field = (rect_t){ d.x + S(18), d.y + S(50), d.w - S(36), S(32) };
    cv_fill(&F.cv, L->field, S(5), 0xFF0B0D10u);
    cv_outline(&F.cv, L->field, S(5), C_EDGE_ACT);
    if (F.fresh && F.name[0]) {
        int w = tw(CV_FONT_MONO, F.name);
        cv_fill(&F.cv, (rect_t){ L->field.x + S(10), L->field.y + S(6), MIN(w, L->field.w - S(20)), L->field.h - S(12) }, S(2), 0x6660CDFFu);
    }
    text((rect_t){ L->field.x + S(10), L->field.y, L->field.w - S(20), L->field.h }, CV_FONT_MONO, F.name, DT_LEFT, C_TEXT);
    cx = L->field.x + S(10) + cv_text_w(&F.cv, CV_FONT_MONO, F.name, F.caret);
    if (F.caret_on && !F.fresh) cv_fill(&F.cv, (rect_t){ cx, L->field.y + S(7), MAX(1, S(2)), L->field.h - S(14) }, 0, CV_ACCENT);
    draw_buttons(d, b, 2, 1);
}

static void draw_ask(void)
{
    lay *L = &F.L;
    rect_t d = dialog_rect(S(640), S(210));
    static const wchar_t *const b[4] = { L"Sostituisci", L"Mantieni entrambi", L"Salta", L"Annulla" };
    wchar_t t[FX_LPATH + 64];
    L->dlg = d;
    dialog_frame(d, L"Esiste già un file con lo stesso nome");
    _snwprintf(t, ARRAY_LEN(t) - 1, L"«%ls»", F.ask_name);
    t[ARRAY_LEN(t) - 1] = 0;
    text((rect_t){ d.x + S(18), d.y + S(44), d.w - S(36), S(24) }, CV_FONT_MONO, t, DT_LEFT | DT_PATH_ELLIPSIS, C_TEXT);
    text((rect_t){ d.x + S(18), d.y + S(68), d.w - S(36), S(22) }, CV_FONT_MONO_SMALL, L"è già nella destinazione: che cosa faccio?",
         DT_LEFT, C_DIM);
    L->check = (rect_t){ d.x + S(18), d.y + S(100), S(330), S(26) };
    cv_fill(&F.cv, (rect_t){ L->check.x, L->check.y + S(5), S(16), S(16) }, S(3), F.ask_all ? CV_ACCENT : C_BADGE);
    if (F.ask_all) text((rect_t){ L->check.x, L->check.y + S(5), S(16), S(16) }, CV_FONT_ICON, L"\xE73E", DT_CENTER, CV_ON_ACCENT);
    text((rect_t){ L->check.x + S(24), L->check.y, L->check.w - S(24), L->check.h }, CV_FONT_MONO_SMALL,
         L"fai lo stesso per gli altri  (Spazio)", DT_LEFT, F.hover == A_CHECK ? C_TEXT : C_DIM);
    draw_buttons(d, b, 4, F.ask_btn);
}

/* F8: what goes, from where, where it can be got back; "Annulla" has the focus at first. */
static void draw_delete(void)
{
    lay *L = &F.L;
    pane *p = &F.p[F.del_pane];
    int shown = MIN(F.del_n, 5);
    rect_t d = dialog_rect(S(660), S(44 + 24 + 30 + 52 + 62) + S(22) * (shown + (F.del_n > shown)));
    static const wchar_t *const b[2] = { L"Annulla", L"Sposta nel Cestino" };
    wchar_t t[FX_LPATH + 160], where[FX_LPATH + 64];
    int nd = 0, y;
    for (int i = 0; i < F.del_n; i++) nd += F.del_items[i].dir;
    L->dlg = d;
    dialog_frame(d, p->remote ? L"Spostare nel Cestino del Mac?" : L"Spostare nel Cestino di questo PC?");
    if (F.del_n == 1)
        _snwprintf(t, ARRAY_LEN(t) - 1, nd ? L"1 cartella, con tutto il suo contenuto:" : L"1 file:");
    else if (nd)
        _snwprintf(t, ARRAY_LEN(t) - 1, L"%d elementi (%d file, %d cartelle con tutto il loro contenuto):", F.del_n, F.del_n - nd, nd);
    else
        _snwprintf(t, ARRAY_LEN(t) - 1, L"%d file:", F.del_n);
    t[ARRAY_LEN(t) - 1] = 0;
    y = d.y + S(44);
    text((rect_t){ d.x + S(18), y, d.w - S(36), S(22) }, CV_FONT_MONO_SMALL, t, DT_LEFT, C_DIM);
    y += S(24);
    for (int i = 0; i < shown; i++) {
        _snwprintf(t, ARRAY_LEN(t) - 1, F.del_items[i].dir ? L"  %ls/" : L"  %ls", F.del_items[i].name);
        t[ARRAY_LEN(t) - 1] = 0;
        text((rect_t){ d.x + S(18), y, d.w - S(36), S(22) }, F.del_items[i].dir ? CV_FONT_MONO_BOLD : CV_FONT_MONO, t,
             DT_LEFT | DT_END_ELLIPSIS, F.del_items[i].dir ? C_DIR : C_TEXT);
        y += S(22);
    }
    if (F.del_n > shown) {
        _snwprintf(t, ARRAY_LEN(t) - 1, L"  … e altri %d", F.del_n - shown);
        t[ARRAY_LEN(t) - 1] = 0;
        text((rect_t){ d.x + S(18), y, d.w - S(36), S(22) }, CV_FONT_MONO_SMALL, t, DT_LEFT, C_DIM);
        y += S(22);
    }
    pane_path(F.del_pane, where, ARRAY_LEN(where));
    _snwprintf(t, ARRAY_LEN(t) - 1, L"da  %ls › %ls", p->remote ? L"mac" : L"pc", where);
    t[ARRAY_LEN(t) - 1] = 0;
    text((rect_t){ d.x + S(18), y + S(6), d.w - S(36), S(22) }, CV_FONT_MONO_SMALL, t, DT_LEFT | DT_PATH_ELLIPSIS, C_DIM);
    text((rect_t){ d.x + S(18), d.y + d.h - S(108), d.w - S(36), S(22) }, CV_FONT_MONO_SMALL,
         p->remote ? L"Si recuperano dal Cestino del Mac." : L"Si recuperano dal Cestino di Windows.", DT_LEFT | DT_END_ELLIPSIS, C_MARK);
    text((rect_t){ d.x + S(18), d.y + d.h - S(86), d.w - S(36), S(22) }, CV_FONT_MONO_SMALL,
         p->remote ? L"Un volume senza Cestino (rete) non viene toccato." : L"Se il Cestino non li può tenere, Windows chiede prima.",
         DT_LEFT | DT_END_ELLIPSIS, C_DIM);
    draw_buttons(d, b, 2, F.del_btn);
}

static void draw_preview(void)
{
    lay *L = &F.L;
    preview *v = &F.pv;
    rect_t d = dialog_rect(MAX(S(560), F.w - S(120)), MAX(S(300), F.h - S(100)));
    static const wchar_t *const b[1] = { L"Chiudi" };
    struct { const wchar_t *k, *v; } info[] = {
        { L"percorso", v->where }, { L"tipo", v->kind }, { L"dimensione", v->size }, { L"modificato", v->when },
    };
    int y, lh = S(20), cw = MAX(1, tw(CV_FONT_MONO, L"M"));
    wchar_t t[64];
    L->dlg = d;
    dialog_frame(d, v->name);
    y = d.y + S(42);
    for (size_t i = 0; i < ARRAY_LEN(info); i++) {
        if (!info[i].v[0]) continue;
        text((rect_t){ d.x + S(18), y, S(110), lh }, CV_FONT_MONO_SMALL, info[i].k, DT_LEFT, C_FAINT);
        text((rect_t){ d.x + S(130), y, d.w - S(148), lh }, CV_FONT_MONO_SMALL, info[i].v, DT_LEFT | DT_PATH_ELLIPSIS, C_TEXT);
        y += lh;
    }
    y += S(8);
    L->text = (rect_t){ d.x + S(18), y, d.w - S(36), d.y + d.h - S(62) - y };
    L->text_rows = MAX(1, (L->text.h - S(12)) / L->row_h);
    L->text_cols = MAX(1, (L->text.w - S(24)) / cw);
    cv_fill(&F.cv, L->text, S(6), 0xFF0B0D10u);
    if (v->img) {
        preview_scale(L->text.w - S(12), L->text.h - S(12));
        if (v->simg)
            cv_blit(&F.cv, L->text.x + (L->text.w - v->sw) / 2, L->text.y + (L->text.h - v->sh) / 2, v->simg, v->sw, v->sh);
    } else if (!v->is_text) {
        text(L->text, CV_FONT_MONO, v->dir ? L"(cartella)" : L"non è un file di testo: solo i dettagli", DT_CENTER, C_DIM);
    } else {
        v->top = MAX(0, MIN(v->top, MAX(0, v->nlines - L->text_rows)));
        for (int i = v->top; i < MIN(v->nlines, v->top + L->text_rows); i++) {
            const wchar_t *s = v->line[i];
            size_t len = wcslen(s);
            int ry = L->text.y + S(6) + (i - v->top) * L->row_h;
            _snwprintf(t, ARRAY_LEN(t) - 1, L"%5d", i + 1);
            t[ARRAY_LEN(t) - 1] = 0;
            text((rect_t){ L->text.x + S(6), ry, S(52), L->row_h }, CV_FONT_MONO_SMALL, t, DT_RIGHT, C_FAINT);
            if ((size_t)v->left < len)
                cv_text(&F.cv, (rect_t){ L->text.x + S(68), ry, L->text.w - S(76), L->row_h }, CV_FONT_MONO, s + v->left,
                        (int)MIN(len - (size_t)v->left, (size_t)MAX_LINE_DRAW), DT_LEFT | DT_SINGLELINE | DT_VCENTER, C_TEXT);
        }
    }
    {
        wchar_t hint[160];
        if (v->img && v->simg)
            _snwprintf(hint, ARRAY_LEN(hint) - 1, L"%d%% della dimensione reale", (int)((int64_t)v->sw * 100 / MAX(1, v->iw)));
        else if (v->is_text && !v->img)
            _snwprintf(hint, ARRAY_LEN(hint) - 1, L"righe %d–%d di %d%ls  ·  frecce e PagSu/PagGiù per scorrere", v->top + 1,
                       MIN(v->nlines, v->top + L->text_rows), v->nlines, v->truncated ? L" (le prime 64 KB)" : L"");
        else hint[0] = 0;
        hint[ARRAY_LEN(hint) - 1] = 0;
        text((rect_t){ d.x + S(18), d.y + d.h - S(46), d.w - S(160), S(30) }, CV_FONT_MONO_SMALL, hint, DT_LEFT, C_FAINT);
    }
    draw_buttons(d, b, 1, 0);
}

const u32 *fx_render(int *w, int *h)
{
    lay *L = &F.L;
    wchar_t host[256], t[300];
    *w = *h = 0;
    if (!F.open || F.w <= 0 || F.h <= 0 || !cv_begin(&F.cv, F.w, F.h)) return NULL;
    layout();
    cv_fill(&F.cv, (rect_t){ 0, 0, F.w, F.h }, S(10), C_CARD);
    cv_outline(&F.cv, (rect_t){ 0, 0, F.w, F.h }, S(10), C_EDGE);
    /* title */
    to_wide(F.host, host, ARRAY_LEN(host));
    {
        int x = L->title.x + S(2), w0 = tw(CV_FONT_MONO_BOLD, L"remmacc");
        text((rect_t){ x, L->title.y, w0 + S(4), L->title.h }, CV_FONT_MONO_BOLD, L"remmacc", DT_LEFT, CV_ACCENT);
        x += w0;
        text((rect_t){ x, L->title.y, S(200), L->title.h }, CV_FONT_MONO_BOLD, L":files", DT_LEFT, C_TEXT);
        x += tw(CV_FONT_MONO_BOLD, L":files") + S(14);
        _snwprintf(t, ARRAY_LEN(t) - 1, L"questo PC  ⇄  %ls", host);
        t[ARRAY_LEN(t) - 1] = 0;
        text((rect_t){ x, L->title.y, L->close.x - x - S(10), L->title.h }, CV_FONT_MONO_SMALL, t, DT_LEFT | DT_END_ELLIPSIS, C_DIM);
        if (F.hover == A_CLOSE) cv_fill(&F.cv, L->close, S(5), C_BADGE_HI);
        text(L->close, CV_FONT_ICON, L"\xE711", DT_CENTER, F.hover == A_CLOSE ? C_TEXT : C_DIM);
    }
    draw_pane(0);
    draw_pane(1);
    draw_status();
    draw_keys();
    switch (F.modal) {
    case M_ROOTS: draw_roots_menu(); break;
    case M_NAME: draw_name(); break;
    case M_ASK: draw_ask(); break;
    case M_PREVIEW: draw_preview(); break;
    case M_DELETE: draw_delete(); break;
    default: break;
    }
    F.dirty = false;
    *w = F.w;
    *h = F.h;
    return F.cv.px;
}

/* ---------- input ---------- */

static bool in(rect_t r, int x, int y) { return x >= r.x && y >= r.y && x < r.x + r.w && y < r.y + r.h; }

/* What is under the point: an A_* action, or A_NONE. */
static int hit(int x, int y)
{
    lay *L = &F.L;
    switch (F.modal) {
    case M_NAME: case M_ASK: case M_PREVIEW: case M_DELETE:
        for (int i = 0; i < L->ndlg_btn; i++) if (in(L->dlg_btn[i], x, y)) return A_DLG0 + i;
        if (F.modal == M_ASK && in(L->check, x, y)) return A_CHECK;
        return A_NONE;
    case M_ROOTS:
        return A_NONE;
    default: break;
    }
    if (in(L->close, x, y)) return A_CLOSE;
    if (F.copying && in(L->stop, x, y)) return A_STOP;
    if (in(L->chip[0], x, y)) return A_CHIP0;
    if (in(L->chip[1], x, y)) return A_CHIP1;
    for (int i = 0; i < L->nkeys; i++) if (in(L->key[i], x, y)) return L->key_act[i];
    return A_NONE;
}

static int row_at(int pi, int y)
{
    lay *L = &F.L;
    int r = F.p[pi].top + (y - L->list[pi].y) / L->row_h;
    return r < nrows(&F.p[pi]) ? r : -1;
}

static void dialog_button(int i)
{
    if (F.modal == M_ASK) {
        static const fx_answer a[4] = { FX_REPLACE, FX_KEEP_BOTH, FX_SKIP, FX_CANCEL };
        ask_answer(a[i]);
    } else if (F.modal == M_NAME) {
        if (i == 1) name_done();
        else { F.modal = M_NONE; redraw(); }
    } else if (F.modal == M_PREVIEW) {
        F.modal = M_NONE;
        preview_free();
        redraw();
    } else if (F.modal == M_DELETE) {
        if (i == 1) delete_confirmed();
        else delete_close();
    }
}

int fx_mouse(UINT msg, int x, int y, WPARAM wp)
{
    lay *L = &F.L;
    int a;
    if (!F.visible) return FX_NONE;
    if (msg == WM_MOUSEMOVE || msg == WM_MOUSELEAVE) {
        int hv = msg == WM_MOUSELEAVE ? A_NONE : hit(x, y);
        if (hv != F.hover) { F.hover = hv; redraw(); }
        return F.dirty ? FX_REDRAW : FX_NONE;
    }
    if (msg != WM_LBUTTONDOWN && msg != WM_LBUTTONDBLCLK && msg != WM_RBUTTONDOWN) return FX_NONE;
    if (F.modal == M_ROOTS) {
        int n = F.mpane == 0 ? F.nlroots : F.nrroots, rh = S(28), i = (y - L->dlg.y - S(6)) / rh;
        F.modal = M_NONE;
        if (in(L->dlg, x, y) && i >= 0 && i < n) go_root(F.mpane, i);
        redraw();
        return FX_REDRAW;
    }
    a = hit(x, y);
    if (F.modal != M_NONE) {
        if (a >= A_DLG0 && a <= A_DLG3) dialog_button(a - A_DLG0);
        else if (a == A_CHECK) { F.ask_all = !F.ask_all; redraw(); }
        return F.dirty ? FX_REDRAW : FX_NONE;
    }
    if (a != A_NONE) {
        if (msg == WM_RBUTTONDOWN) return FX_NONE;
        return do_action(a);
    }
    for (int pi = 0; pi < 2; pi++) {
        pane *p = &F.p[pi];
        int row;
        if (!in(L->pane[pi], x, y)) continue;
        if (F.active != pi) { F.active = pi; redraw(); }
        if (!in(L->list[pi], x, y) || (row = row_at(pi, y)) < 0) break;
        if (msg == WM_RBUTTONDOWN) {                 /* as in a terminal file manager: right click marks */
            p->cur = row;
            toggle_mark(p, row);
        } else if (wp & MK_CONTROL) {
            p->cur = row;
            toggle_mark(p, row);
        } else if (wp & MK_SHIFT) {
            int a0 = MIN(p->cur, row), a1 = MAX(p->cur, row);
            for (int r = a0; r <= a1; r++) {
                int k = r - (p->has_parent ? 1 : 0);
                if (k >= 0 && k < p->items.n && !p->mark[k]) { p->mark[k] = true; p->nmark++; }
            }
            p->cur = row;
        } else {
            p->cur = row;
            if (msg == WM_LBUTTONDBLCLK) activate(p);
        }
        ensure_visible(p);
        redraw();
        break;
    }
    return F.dirty ? FX_REDRAW : FX_NONE;
}

int fx_wheel(int x, int y, int delta)
{
    int steps = -delta / WHEEL_DELTA * 3;
    if (!F.visible || !steps) return FX_NONE;
    if (F.modal == M_PREVIEW) { F.pv.top = MAX(0, F.pv.top + steps); redraw(); return FX_REDRAW; }
    if (F.modal != M_NONE) return FX_NONE;
    for (int pi = 0; pi < 2; pi++) {
        pane *p = &F.p[pi];
        int n = nrows(p);
        if (!in(F.L.pane[pi], x, y)) continue;
        p->top = MAX(0, MIN(p->top + steps, MAX(0, n - p->rows)));
        p->cur = MAX(p->top, MIN(p->cur, p->top + p->rows - 1));
        redraw();
        return FX_REDRAW;
    }
    return FX_NONE;
}

int fx_cursor(int x, int y)
{
    if (F.modal == M_NAME && in(F.L.field, x, y)) return FX_CURSOR_IBEAM;
    return hit(x, y) != A_NONE ? FX_CURSOR_HAND : FX_CURSOR_ARROW;
}

static int key_preview(UINT vk)
{
    preview *v = &F.pv;
    int page = MAX(1, F.L.text_rows - 1);
    switch (vk) {
    case VK_ESCAPE: case VK_F3: case VK_RETURN: case VK_F10: dialog_button(0); break;
    case VK_UP: v->top--; break;
    case VK_DOWN: v->top++; break;
    case VK_PRIOR: v->top -= page; break;
    case VK_NEXT: case VK_SPACE: v->top += page; break;
    case VK_HOME: v->top = 0; v->left = 0; break;
    case VK_END: v->top = v->nlines; break;
    case VK_LEFT: v->left = MAX(0, v->left - 8); break;
    case VK_RIGHT: v->left += 8; break;
    default: return FX_NONE;
    }
    v->top = MAX(0, MIN(v->top, MAX(0, v->nlines - F.L.text_rows)));
    redraw();
    return FX_REDRAW;
}

static int key_name(UINT vk, bool ctrl)
{
    int n = (int)wcslen(F.name);
    switch (vk) {
    case VK_ESCAPE: F.modal = M_NONE; break;
    case VK_RETURN: name_done(); break;
    case VK_LEFT: if (F.fresh) F.caret = 0; else F.caret = MAX(0, F.caret - 1); F.fresh = false; break;
    case VK_RIGHT: F.caret = MIN(n, F.caret + 1); F.fresh = false; break;
    case VK_HOME: F.caret = 0; F.fresh = false; break;
    case VK_END: F.caret = n; F.fresh = false; break;
    case VK_BACK:
        if (F.fresh) { F.name[0] = 0; F.caret = 0; F.fresh = false; }
        else if (F.caret > 0) { memmove(F.name + F.caret - 1, F.name + F.caret, (size_t)(n - F.caret + 1) * sizeof(wchar_t)); F.caret--; }
        break;
    case VK_DELETE:
        if (F.fresh) { F.name[0] = 0; F.caret = 0; F.fresh = false; }
        else if (F.caret < n) memmove(F.name + F.caret, F.name + F.caret + 1, (size_t)(n - F.caret) * sizeof(wchar_t));
        break;
    case 'A': if (!ctrl) return FX_NONE; F.fresh = true; break;
    default: return FX_NONE;
    }
    F.caret_on = true;
    redraw();
    return FX_REDRAW;
}

static int key_ask(UINT vk)
{
    switch (vk) {
    case VK_ESCAPE: ask_answer(FX_CANCEL); break;
    case VK_RETURN: dialog_button(F.ask_btn); break;
    case VK_LEFT: F.ask_btn = (F.ask_btn + 3) % 4; break;
    case VK_RIGHT: case VK_TAB: F.ask_btn = (F.ask_btn + 1) % 4; break;
    case VK_SPACE: F.ask_all = !F.ask_all; break;
    default: return FX_NONE;
    }
    redraw();
    return FX_REDRAW;
}

static int key_delete(UINT vk)
{
    switch (vk) {
    case VK_ESCAPE: delete_close(); break;
    case VK_RETURN: dialog_button(F.del_btn); break;
    case VK_LEFT: case VK_RIGHT: case VK_TAB: F.del_btn ^= 1; break;
    default: return FX_NONE;
    }
    redraw();
    return FX_REDRAW;
}

static int key_roots(UINT vk)
{
    int n = F.mpane == 0 ? F.nlroots : F.nrroots;
    switch (vk) {
    case VK_ESCAPE: F.modal = M_NONE; break;
    case VK_UP: F.msel = MAX(0, F.msel - 1); break;
    case VK_DOWN: F.msel = MIN(n - 1, F.msel + 1); break;
    case VK_HOME: F.msel = 0; break;
    case VK_END: F.msel = n - 1; break;
    case VK_RETURN: F.modal = M_NONE; go_root(F.mpane, F.msel); break;
    default: return FX_NONE;
    }
    redraw();
    return FX_REDRAW;
}

int fx_key(UINT vk, bool ctrl, bool shift, bool alt)
{
    pane *p = &F.p[F.active];
    int n = nrows(p), page = MAX(1, p->rows - 1), old = p->cur;
    if (!F.visible) return FX_NONE;
    switch (F.modal) {
    case M_PREVIEW: return key_preview(vk);
    case M_NAME: return key_name(vk, ctrl);
    case M_ASK: return key_ask(vk);
    case M_ROOTS: return key_roots(vk);
    case M_DELETE: return key_delete(vk);
    default: break;
    }
    if (alt && (vk == VK_F1 || vk == VK_F2)) return do_action(vk == VK_F1 ? A_CHIP0 : A_CHIP1);
    switch (vk) {
    case VK_ESCAPE: case VK_F10: return FX_HIDE;
    case VK_TAB: return do_action(A_TAB);
    case VK_F3: return do_action(A_PREVIEW);
    case VK_F5: return do_action(A_COPY);
    case VK_F7: return do_action(A_MKDIR);
    case VK_F8: return do_action(A_DELETE);
    case VK_INSERT: case VK_SPACE: return do_action(A_MARK);
    case VK_RETURN: activate(p); break;
    case VK_BACK: case VK_LEFT: go_up(p); break;
    case VK_RIGHT: { fx_item *it = item_at(p, p->cur); if (it && it->dir) activate(p); break; }
    case VK_UP: p->cur--; break;
    case VK_DOWN: p->cur++; break;
    case VK_PRIOR: p->cur -= page; break;
    case VK_NEXT: p->cur += page; break;
    case VK_HOME: p->cur = 0; break;
    case VK_END: p->cur = n - 1; break;
    case 'R': if (!ctrl) return FX_NONE; return do_action(A_REFRESH);
    case 'A': if (!ctrl) return FX_NONE; mark_all(p); break;
    default: return FX_NONE;
    }
    if (shift && (vk == VK_UP || vk == VK_DOWN) && old != p->cur) toggle_mark(p, old);
    ensure_visible(p);
    redraw();
    return FX_REDRAW;
}

int fx_char(wchar_t ch)
{
    if (!F.visible) return FX_NONE;
    if (F.modal == M_NAME) {
        int n;
        if (ch < 0x20 || ch == 0x7f) return FX_NONE;
        if (F.fresh) { F.name[0] = 0; F.caret = 0; F.fresh = false; }
        n = (int)wcslen(F.name);
        if (n >= FX_NAME - 1) { MessageBeep(MB_OK); return FX_NONE; }
        memmove(F.name + F.caret + 1, F.name + F.caret, (size_t)(n - F.caret + 1) * sizeof(wchar_t));
        F.name[F.caret++] = ch;
        F.caret_on = true;
        redraw();
        return FX_REDRAW;
    }
    if (F.modal == M_NONE && ch > 0x20 && ch != 0x7f) {      /* type to jump: the next name starting with ch */
        pane *p = &F.p[F.active];
        int n = nrows(p);
        for (int i = 1; i <= n; i++) {
            int r = (p->cur + i) % n;
            fx_item *it = item_at(p, r);
            if (it && towlower(it->name[0]) == towlower(ch)) { p->cur = r; ensure_visible(p); redraw(); return FX_REDRAW; }
        }
    }
    return FX_NONE;
}

int fx_blink(void)
{
    if (!F.visible || F.modal != M_NAME) return FX_NONE;
    F.caret_on = !F.caret_on;
    redraw();
    return FX_REDRAW;
}

int fx_drop(HDROP d, int x, int y)
{
    UINT n = DragQueryFileW(d, 0xFFFFFFFF, NULL, 0);
    fx_item *items = n ? calloc(n, sizeof *items) : NULL;
    wchar_t parent[FX_LPATH] = L"";
    int k = 0, other = 0;
    if (!F.visible || F.modal != M_NONE) {
        /* nothing */
    } else if (!in(F.L.pane[1], x, y)) {
        set_status(true, L"Trascina i file sul pannello del Mac per copiarli lì");
    } else if (!remote_ok()) {
        set_status(true, F.busy ? L"Attendi la fine dell'operazione in corso" : L"Il Mac non è collegato");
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
        if (k) { F.active = 1; start_copy(FX_UPLOAD, items, k, parent); }
        if (other) set_status(true, L"Copiati solo gli elementi della prima cartella trascinata");
    }
    free(items);
    DragFinish(d);
    return F.dirty ? FX_REDRAW : FX_NONE;
}

int fx_wndmsg(UINT msg, WPARAM wp, LPARAM lp, LRESULT *res)
{
    (void)wp;
    *res = 0;
    switch (msg) {
    case FX_MSG_DONE: {
        bool was_copy;
        if (!F.open) { cmd_free((cmd *)lp); return FX_NONE; }
        was_copy = ((cmd *)lp)->kind == C_COPY;
        on_done((cmd *)lp);
        return was_copy && !F.visible ? FX_NOTE : F.visible ? FX_REDRAW : FX_NONE;
    }
    case FX_MSG_PROGRESS:
        on_progress();
        return F.visible ? FX_REDRAW : FX_NONE;
    case FX_MSG_ASK:
        if (!F.open) return FX_NONE;
        if (F.modal == M_PREVIEW) preview_free();
        F.modal = M_ASK;
        F.ask_btn = 1;
        F.ask_all = false;
        redraw();
        return F.visible ? FX_REDRAW : FX_SHOW;
    }
    return FX_NONE;
}

const wchar_t *fx_note(void) { return F.note; }

/* ---------- life ---------- */

static void fill_local_roots(void)
{
    static const KNOWNFOLDERID *const ids[] = { &FOLDERID_Desktop, &FOLDERID_Documents, &FOLDERID_Downloads,
                                                &FOLDERID_Pictures, &FOLDERID_Music, &FOLDERID_Videos };
    static const wchar_t *const names[] = { L"Scrivania", L"Documenti", L"Download", L"Immagini", L"Musica", L"Video" };
    F.nlroots = 0;
    for (size_t i = 0; i < ARRAY_LEN(ids) && F.nlroots < MAX_LROOTS; i++) {
        PWSTR p = NULL;
        if (SUCCEEDED(SHGetKnownFolderPath(ids[i], KF_FLAG_DONT_VERIFY, NULL, &p)) && p && wcslen(p) < FX_LPATH - 1) {
            DWORD at = GetFileAttributesW(p);
            bool dup = false;
            for (int k = 0; k < F.nlroots; k++) if (!_wcsicmp(F.lroots[k].path, p)) dup = true;
            if (!dup && at != INVALID_FILE_ATTRIBUTES && (at & FILE_ATTRIBUTE_DIRECTORY)) {
                wcscpy(F.lroots[F.nlroots].path, p);
                wcscpy(F.lroots[F.nlroots].label, names[i]);
                F.nlroots++;
            }
        }
        CoTaskMemFree(p);
    }
    /* Catture (step 4): screenshots and recordings together, even before the folders exist */
    for (int k = 0; k < 2; k++) {
        PWSTR p = NULL;
        F.capdir[k][0] = 0;
        if (SUCCEEDED(SHGetKnownFolderPath(k ? &FOLDERID_Videos : &FOLDERID_Pictures, KF_FLAG_DONT_VERIFY, NULL, &p)) && p &&
            wcslen(p) + 10 < FX_LPATH)
            fx_path_join(F.capdir[k], FX_LPATH, p, L"remmacc");
        CoTaskMemFree(p);
    }
    if (F.nlroots < MAX_LROOTS && (F.capdir[0][0] || F.capdir[1][0])) {
        lroot *r = &F.lroots[F.nlroots++];
        wcscpy(r->label, L"Catture");
        r->path[0] = 0;
        r->caps = true;
    }
}

bool fx_visible(void) { return F.open && F.visible; }
bool fx_copying(void) { return F.open && F.copying; }
bool fx_dirty(void) { return F.open && F.dirty; }

void fx_set_dpi(int dpi)
{
    if (!F.open) return;
    cv_set_dpi(&F.cv, dpi);
    if (F.w > 0) layout();
    redraw();
}

void fx_set_size(int w, int h)
{
    if (!F.open || (w == F.w && h == F.h)) return;
    F.w = w;
    F.h = h;
    if (w > 0 && h > 0) layout();
    redraw();
}

void fx_hide(void)
{
    if (!F.visible) return;
    F.visible = false;
    F.hover = A_NONE;
    if (F.modal == M_ROOTS || F.modal == M_PREVIEW || F.modal == M_NAME || F.modal == M_DELETE) {
        if (F.modal == M_PREVIEW) preview_free();
        if (F.modal == M_DELETE) delete_close();     /* never confirmed while hidden */
        F.modal = M_NONE;
    }
}

void fx_open(HWND notify, const char *host, int level, int dpi)
{
    if (F.open && strcmp(F.host, host)) fx_close();           /* another Mac: start over */
    F.level = level;
    if (F.open) {
        F.visible = true;
        cv_set_dpi(&F.cv, dpi);
        if (F.p[0].root >= 0) refresh(&F.p[0]);          /* the PC's folder may have changed meanwhile */
        redraw();
        return;
    }
    if (!F.cs_ok) { InitializeCriticalSection(&F.cs); F.cs_ok = true; }
    snprintf(F.host, sizeof F.host, "%s", host);
    F.notify = notify;
    F.quit = F.cancel = 0;
    F.busy = F.copying = F.connected = false;
    F.nrroots = 0;
    F.active = 0;
    F.modal = M_NONE;
    F.hover = A_NONE;
    F.w = F.h = 0;
    F.note[0] = 0;
    for (int i = 0; i < 2; i++) {
        memset(&F.p[i], 0, sizeof F.p[i]);
        F.p[i].remote = i == 1;
        F.p[i].root = -1;
    }
    cv_set_dpi(&F.cv, dpi);
    fill_local_roots();
    F.open = F.visible = true;
    F.ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    F.ask_ev = CreateEventW(NULL, TRUE, FALSE, NULL);
    F.thread = F.ev && F.ask_ev ? CreateThread(NULL, 0, worker, NULL, 0, NULL) : NULL;
    if (F.nlroots > 0) local_go(F.lroots[0].path, NULL);
    else set_status(true, L"Nessuna cartella dell'utente trovata su questo PC");
    if (!F.thread) { set_status(true, L"Impossibile avviare il trasferimento file"); return; }
    {
        cmd *c = calloc(1, sizeof *c);
        if (c) { c->kind = C_ROOTS; post_cmd(c); }
    }
    set_status(false, L"Connessione al server remmacc…");
}

void fx_close(void)
{
    MSG m;
    if (!F.open) return;
    InterlockedExchange(&F.quit, 1);
    InterlockedExchange(&F.cancel, 1);
    EnterCriticalSection(&F.cs);
    if (F.conn) srvlink_abort(F.conn);              /* a pending read returns at once */
    LeaveCriticalSection(&F.cs);
    if (F.ask_ev) SetEvent(F.ask_ev);
    if (F.thread) {
        SetEvent(F.ev);
        WaitForSingleObject(F.thread, INFINITE);
        CloseHandle(F.thread);
        F.thread = NULL;
    }
    if (F.ev) { CloseHandle(F.ev); F.ev = NULL; }
    if (F.ask_ev) { CloseHandle(F.ask_ev); F.ask_ev = NULL; }
    if (F.notify)
        while (PeekMessageW(&m, F.notify, FX_MSG_DONE, FX_MSG_DONE, PM_REMOVE)) cmd_free((cmd *)m.lParam);
    EnterCriticalSection(&F.cs);
    cmd_free(F.pending);
    F.pending = NULL;
    LeaveCriticalSection(&F.cs);
    preview_free();
    free(F.del_items);
    F.del_items = NULL;
    F.del_n = 0;
    free(F.next_items);
    F.next_items = NULL;
    F.next_n = 0;
    for (int i = 0; i < 2; i++) {
        fx_list_free(&F.p[i].items);
        free(F.p[i].mark);
        F.p[i].mark = NULL;
        F.p[i].rknown = false;
    }
    cv_free(&F.cv);
    F.open = F.visible = false;
    F.copying = F.busy = false;
    F.modal = M_NONE;
}
