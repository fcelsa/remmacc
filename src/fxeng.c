/* File-transfer engine: see fxeng.h. */
#include "fxeng.h"
#include <shellapi.h>
#include <stdio.h>
#include <wchar.h>

#define BUF (NOISE_MAX_MSG + 64)
#define WIN_START (256u << 10)
#define WIN_MIN (64u << 10)
#define WIN_MAX (16u << 20)
#define QUEUE_MS 100.0              /* round trip above the lowest one: the link's queue is filling */
#define SLOW_BASE_MS 60.0           /* above this round trip, smaller requests (less in front of the video) */
#define SMALL_CHUNK 16384u
#define MAX_INFLIGHT 512
#define MAX_DEPTH 64
#define MAX_OPS 200000
#define PROGRESS_MS 100

/* ---------- helpers ---------- */

static double now_ms(void)
{
    static LARGE_INTEGER f;
    LARGE_INTEGER t;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t);
    return (double)t.QuadPart * 1000.0 / (double)f.QuadPart;
}

/* Long paths through the \\?\ prefix (our paths are always absolute and built from names). */
static const wchar_t *lp(const wchar_t *p, wchar_t *buf, size_t cap)
{
    if (wcslen(p) < 240 || !wcsncmp(p, L"\\\\", 2)) return p;
    _snwprintf(buf, cap - 1, L"\\\\?\\%ls", p);
    buf[cap - 1] = 0;
    return buf;
}

int64_t fx_filetime_to_unix(const FILETIME *ft)
{
    ULARGE_INTEGER u;
    u.LowPart = ft->dwLowDateTime;
    u.HighPart = ft->dwHighDateTime;
    return (int64_t)(u.QuadPart / 10000000ULL) - 11644473600LL;
}

static FILETIME unix_to_filetime(int64_t t)
{
    ULARGE_INTEGER u;
    FILETIME ft;
    if (t < -11644473600LL) t = -11644473600LL;
    u.QuadPart = (ULONGLONG)(t + 11644473600LL) * 10000000ULL;
    ft.dwLowDateTime = u.LowPart;
    ft.dwHighDateTime = u.HighPart;
    return ft;
}

static bool utf8_of(const wchar_t *w, char *out, size_t cap)
{
    int n = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, w, -1, out, (int)cap, NULL, NULL);
    return n > 0;
}

void fx_list_free(fx_list *l)
{
    free(l->v);
    l->v = NULL;
    l->n = l->cap = 0;
}

static bool list_add(fx_list *l, const wchar_t *name, bool dir, uint64_t size, int64_t mtime)
{
    if (l->n == l->cap) {
        int nc = l->cap ? l->cap * 2 : 64;
        fx_item *nv = realloc(l->v, (size_t)nc * sizeof *nv);
        if (!nv) return false;
        l->v = nv;
        l->cap = nc;
    }
    wcsncpy(l->v[l->n].name, name, FX_NAME - 1);
    l->v[l->n].name[FX_NAME - 1] = 0;
    l->v[l->n].dir = dir;
    l->v[l->n].size = size;
    l->v[l->n].mtime = mtime;
    l->v[l->n].src = 0;
    l->n++;
    return true;
}

static int cmp_item(const void *a, const void *b)
{
    const fx_item *x = a, *y = b;
    if (x->dir != y->dir) return x->dir ? -1 : 1;
    return CompareStringEx(LOCALE_NAME_USER_DEFAULT, LINGUISTIC_IGNORECASE | SORT_DIGITSASNUMBERS, x->name, -1, y->name, -1, NULL, NULL, 0) - 2;
}

void fx_list_sort(fx_list *l)
{
    if (l->n > 1) qsort(l->v, (size_t)l->n, sizeof *l->v, cmp_item);
}

void fx_path_join(wchar_t *out, size_t cap, const wchar_t *dir, const wchar_t *name)
{
    size_t dl = wcslen(dir);
    _snwprintf(out, cap - 1, L"%ls%ls%ls", dir, dl && dir[dl - 1] == L'\\' ? L"" : L"\\", name);
    out[cap - 1] = 0;
}

bool fx_rpath_join(char *out, size_t cap, const char *dir, const wchar_t *name)
{
    char n[RMCP_MAX_FNAME + 1];
    if (!utf8_of(name, n, sizeof n) || !rmcp_name_ok(n)) return false;
    if (strlen(dir) + 1 + strlen(n) > RMCP_MAX_PATH || strlen(dir) + 2 + strlen(n) > cap) return false;
    snprintf(out, cap, "%s%s%s", dir, strcmp(dir, "/") ? "/" : "", n);
    return true;
}

bool fx_rpath_parent(char *path)
{
    char *s;
    if (!strcmp(path, "/") || !(s = strrchr(path, '/'))) return false;
    if (s == path) path[1] = 0;
    else *s = 0;
    return true;
}

const wchar_t *fx_status_text(int st)
{
    switch (st) {
    case RMCP_F_OK: return L"";
    case RMCP_F_NOT_FOUND: return L"non trovato";
    case RMCP_F_EXISTS: return L"esiste già";
    case RMCP_F_OUTSIDE: return L"fuori dallo spazio utente";
    case RMCP_F_DENIED: return L"accesso negato dal Mac (permessi, o privacy di macOS: consenti l'accesso a remmaccd)";
    case RMCP_F_IO: return L"errore di lettura o scrittura";
    case RMCP_F_INVALID: return L"richiesta non valida";
    case RMCP_F_NOT_DIR: return L"non è una cartella";
    case RMCP_F_IS_DIR: return L"è una cartella";
    case RMCP_F_NO_SPACE: return L"spazio esaurito";
    case RMCP_F_BUSY: return L"troppi file aperti";
    case RMCP_F_NO_TRASH: return L"il volume non ha un Cestino: non eliminato";
    default: return L"connessione con il server interrotta";
    }
}

/* ---------- requests ---------- */

bool fxe_init(fxe *e, void *ctx, fxe_send_fn send, fxe_recv_fn recv)
{
    memset(e, 0, sizeof *e);
    e->ctx = ctx;
    e->send = send;
    e->recv = recv;
    e->next_id = 1;
    e->win = WIN_START;
    e->base_ms = 1e9;
    e->rbuf = malloc(BUF);
    e->sbuf = malloc(BUF);
    if (!e->rbuf || !e->sbuf) { fxe_free(e); return false; }
    return true;
}

void fxe_free(fxe *e)
{
    free(e->rbuf);
    free(e->sbuf);
    e->rbuf = e->sbuf = NULL;
}

static bool tx(fxe *e, size_t n) { return n && e->send(e->ctx, e->sbuf, n); }
static bool rx(fxe *e, size_t *n) { return e->recv(e->ctx, e->rbuf, BUF, n) && *n > 0; }

bool fxe_ping(fxe *e)
{
    size_t n;
    uint64_t v;
    return tx(e, rmcp_put_u64(e->sbuf, BUF, RMCP_PING, 1)) && rx(e, &n) && rmcp_get_u64(e->rbuf, n, RMCP_PONG, &v);
}

int fxe_roots(fxe *e, rmcp_froot *roots, int *count)
{
    uint32_t id = e->next_id++, rid;
    size_t n;
    *count = 0;
    if (!tx(e, rmcp_put_id(e->sbuf, BUF, RMCP_F_ROOTS, id)) || !rx(e, &n)) return -1;
    if (!rmcp_get_froots(e->rbuf, n, &rid, roots, count) || rid != id) return -1;
    return RMCP_F_OK;
}

static int list_req(fxe *e, uint8_t type, const char *path, fx_list *out)
{
    uint32_t id = e->next_id++;
    out->n = 0;
    if (!tx(e, rmcp_put_fpath(e->sbuf, BUF, type, id, path))) return -1;
    for (;;) {
        uint32_t rid;
        uint8_t st;
        bool more;
        int count;
        size_t n, pos;
        rmcp_fentry ent;
        if (!rx(e, &n) || !rmcp_get_list(e->rbuf, n, &rid, &st, &more, &count, &pos) || rid != id) return -1;
        if (st != RMCP_F_OK) return st;
        while (rmcp_list_next(e->rbuf, n, &pos, &ent)) {
            wchar_t w[FX_NAME];
            if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, ent.name, -1, w, FX_NAME) <= 0) continue;   /* too long for Windows */
            if (!list_add(out, w, ent.type == RMCP_F_DIR, ent.size, ent.mtime)) return RMCP_F_IO;
        }
        if (!more) return RMCP_F_OK;
    }
}

int fxe_list(fxe *e, const char *path, fx_list *out) { return list_req(e, RMCP_F_LIST, path, out); }

/* With hidden names (folder copies). */
static int fxe_list_all(fxe *e, const char *path, fx_list *out) { return list_req(e, RMCP_F_LIST_ALL, path, out); }

int fxe_stat(fxe *e, const char *path, rmcp_fentry *out)
{
    uint32_t id = e->next_id++, rid;
    uint8_t st;
    size_t n;
    if (!tx(e, rmcp_put_fpath(e->sbuf, BUF, RMCP_F_STAT, id, path)) || !rx(e, &n)) return -1;
    if (!rmcp_get_fstat_r(e->rbuf, n, &rid, &st, out) || rid != id) return -1;
    return st;
}

int fxe_mkdir(fxe *e, const char *path)
{
    uint32_t id = e->next_id++, rid;
    uint8_t st;
    size_t n;
    if (!tx(e, rmcp_put_fpath(e->sbuf, BUF, RMCP_F_MKDIR, id, path)) || !rx(e, &n)) return -1;
    if (!rmcp_get_fstatus(e->rbuf, n, &rid, &st) || rid != id) return -1;
    return st;
}

int fxe_trash(fxe *e, const char *path)
{
    uint32_t id = e->next_id++, rid;
    uint8_t st;
    size_t n;
    if (!tx(e, rmcp_put_fpath(e->sbuf, BUF, RMCP_F_TRASH, id, path)) || !rx(e, &n)) return -1;
    if (!rmcp_get_fstatus(e->rbuf, n, &rid, &st) || rid != id) return -1;
    return st;
}

int fx_local_trash(const wchar_t *const *paths, int n)
{
    SHFILEOPSTRUCTW op;
    size_t len = 1;
    wchar_t *list, *q;
    int r;
    if (n <= 0) return 0;
    for (int i = 0; i < n; i++) len += wcslen(paths[i]) + 1;
    if (!(list = malloc(len * sizeof *list))) return ERROR_NOT_ENOUGH_MEMORY;
    q = list;
    for (int i = 0; i < n; i++) { size_t l = wcslen(paths[i]) + 1; memcpy(q, paths[i], l * sizeof *q); q += l; }
    *q = 0;                                  /* the list ends with an empty name */
    memset(&op, 0, sizeof op);
    op.wFunc = FO_DELETE;
    op.pFrom = list;
    /*
     * To the Recycle Bin, without Windows' own questions (the panel asked already), except one:
     * an item the Recycle Bin cannot take (too big, a drive without one) would be deleted for good,
     * and FOF_WANTNUKEWARNING makes Windows ask about that instead.
     */
    op.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_SILENT | FOF_NOERRORUI | FOF_WANTNUKEWARNING;
    r = SHFileOperationW(&op);
    free(list);
    if (r == 0 && op.fAnyOperationsAborted) return ERROR_CANCELLED;
    return r;
}

static int ropen(fxe *e, const char *path, uint8_t mode, uint64_t size, int64_t mtime, uint32_t *h, uint64_t *rsize, int64_t *rmtime)
{
    rmcp_fopen o = { mode, size, mtime };
    uint32_t id = e->next_id++, rid;
    uint8_t st;
    uint64_t sz;
    int64_t mt;
    size_t n;
    if (!tx(e, rmcp_put_fopen(e->sbuf, BUF, id, &o, path)) || !rx(e, &n)) return -1;
    if (!rmcp_get_fopen_r(e->rbuf, n, &rid, &st, h, &sz, &mt) || rid != id) return -1;
    if (rsize) *rsize = sz;
    if (rmtime) *rmtime = mt;
    return st;
}

static int rclose(fxe *e, uint32_t h, bool commit)
{
    uint32_t id = e->next_id++, rid;
    uint8_t st;
    size_t n;
    if (!tx(e, rmcp_put_fclose(e->sbuf, BUF, id, h, commit)) || !rx(e, &n)) return -1;
    if (!rmcp_get_fstatus(e->rbuf, n, &rid, &st) || rid != id) return -1;
    return st;
}

int fxe_read_head(fxe *e, const char *path, uint8_t *buf, size_t cap, size_t *got)
{
    uint32_t h;
    int st = ropen(e, path, RMCP_F_READ_MODE, 0, 0, &h, NULL, NULL), cst;
    *got = 0;
    if (st != RMCP_F_OK) return st;
    while (*got < cap) {
        uint32_t id = e->next_id++, rid, len = (uint32_t)MIN(cap - *got, (size_t)RMCP_F_CHUNK);
        uint64_t off;
        uint8_t rs;
        const uint8_t *d;
        size_t n, dl;
        if (!tx(e, rmcp_put_fread(e->sbuf, BUF, id, h, *got, len)) || !rx(e, &n)) return -1;
        if (!rmcp_get_fdata(e->rbuf, n, &rid, &rs, &off, &d, &dl) || rid != id) return -1;
        if (rs != RMCP_F_OK) { st = rs; break; }
        memcpy(buf + *got, d, dl);
        *got += dl;
        if (dl < len) break;
    }
    cst = rclose(e, h, false);
    return cst < 0 ? -1 : st;
}

/* ---------- Windows side ---------- */

/* A link or junction, which leads somewhere else on the disk: never listed nor followed. A cloud
   placeholder (OneDrive files on demand) is a reparse point too, but an ordinary file or folder. */
static bool is_link(const WIN32_FIND_DATAW *fd)
{
    DWORD t = fd->dwReserved0;
    if (!(fd->dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) return false;
    return (t & 0xFFFF0FFFu) != 0x9000001Au && t != 0x80000021u;      /* IO_REPARSE_TAG_CLOUD_*, _ONEDRIVE */
}

int fx_local_list(const wchar_t *dir, fx_list *out)
{
    wchar_t pat[FX_LPATH + 8], lb[FX_LPATH + 16];
    WIN32_FIND_DATAW fd;
    HANDLE h;
    out->n = 0;
    fx_path_join(pat, ARRAY_LEN(pat), dir, L"*");
    h = FindFirstFileExW(lp(pat, lb, ARRAY_LEN(lb)), FindExInfoBasic, &fd, FindExSearchNameMatch, NULL, FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD er = GetLastError();
        return er == ERROR_FILE_NOT_FOUND || er == ERROR_NO_MORE_FILES ? 0 : (int)er;
    }
    do {
        ULARGE_INTEGER sz;
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        if ((fd.dwFileAttributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) || fd.cFileName[0] == L'.') continue;   /* as on the Mac */
        if (is_link(&fd)) continue;
        sz.LowPart = fd.nFileSizeLow;
        sz.HighPart = fd.nFileSizeHigh;
        if (!list_add(out, fd.cFileName, (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0,
                      (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? 0 : sz.QuadPart, fx_filetime_to_unix(&fd.ftLastWriteTime)))
            break;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return 0;
}

int fx_local_drives(wchar_t (*roots)[8], int max)
{
    DWORD mask = GetLogicalDrives();
    int n = 0;
    for (int i = 0; i < 26 && n < max; i++) {
        wchar_t r[8] = { (wchar_t)(L'A' + i), L':', L'\\', 0 };
        UINT t;
        if (!(mask & (1u << i))) continue;
        t = GetDriveTypeW(r);
        if (t == DRIVE_FIXED || t == DRIVE_REMOVABLE || t == DRIVE_CDROM || t == DRIVE_RAMDISK) wcscpy(roots[n++], r);
    }
    return n;
}

/* ---------- copies ---------- */

typedef struct op {
    wchar_t *lrel;                /* relative, '\\' separated; Windows-safe names */
    char *rrel;                   /* relative, '/' separated; the Mac's names */
    bool dir;
    uint64_t size;
} op;

typedef struct plan { op *v; int n, cap; uint64_t total; int files; bool overflow; } plan;

static void plan_free(plan *p)
{
    for (int i = 0; i < p->n; i++) { free(p->v[i].lrel); free(p->v[i].rrel); }
    free(p->v);
    memset(p, 0, sizeof *p);
}

static bool plan_add(plan *p, const wchar_t *lrel, const char *rrel, bool dir, uint64_t size)
{
    if (p->n >= MAX_OPS) { p->overflow = true; return false; }
    if (p->n == p->cap) {
        int nc = p->cap ? p->cap * 2 : 64;
        op *nv = realloc(p->v, (size_t)nc * sizeof *nv);
        if (!nv) return false;
        p->v = nv;
        p->cap = nc;
    }
    p->v[p->n].lrel = _wcsdup(lrel);
    p->v[p->n].rrel = _strdup(rrel);
    if (!p->v[p->n].lrel || !p->v[p->n].rrel) { free(p->v[p->n].lrel); free(p->v[p->n].rrel); return false; }
    p->v[p->n].dir = dir;
    p->v[p->n].size = size;
    p->n++;
    if (!dir) { p->total += size; p->files++; }
    return true;
}

/* A Mac name as a Windows name: characters Windows refuses become '_', reserved device names get a '_' in front. */
static void sanitize(wchar_t *n)
{
    static const wchar_t *const reserved[] = { L"CON", L"PRN", L"AUX", L"NUL", L"COM1", L"COM2", L"COM3", L"COM4", L"COM5", L"COM6",
                                              L"COM7", L"COM8", L"COM9", L"LPT1", L"LPT2", L"LPT3", L"LPT4", L"LPT5", L"LPT6",
                                              L"LPT7", L"LPT8", L"LPT9" };
    size_t len = wcslen(n);
    for (size_t i = 0; i < len; i++) if (n[i] < 32 || wcschr(L"<>:\"/\\|?*", n[i])) n[i] = L'_';
    if (len && (n[len - 1] == L'.' || n[len - 1] == L' ')) n[len - 1] = L'_';
    for (size_t i = 0; i < ARRAY_LEN(reserved); i++) {
        size_t rl = wcslen(reserved[i]);
        if (!_wcsnicmp(n, reserved[i], rl) && (n[rl] == 0 || n[rl] == L'.') && len + 1 < FX_NAME) {
            memmove(n + 1, n, (len + 1) * sizeof *n);
            n[0] = L'_';
            break;
        }
    }
}

static void wjoin(wchar_t *out, size_t cap, const wchar_t *a, const wchar_t *b)
{
    _snwprintf(out, cap - 1, L"%ls%ls%ls", a, a[0] ? L"\\" : L"", b);
    out[cap - 1] = 0;
}

static bool rjoin(char *out, size_t cap, const char *a, const wchar_t *b)
{
    char n[RMCP_MAX_FNAME + 1];
    if (!utf8_of(b, n, sizeof n) || !rmcp_name_ok(n) || strlen(a) + 1 + strlen(n) >= cap) return false;
    snprintf(out, cap, "%s%s%s", a, a[0] ? "/" : "", n);
    return true;
}

static void set_error(fx_job *j, const wchar_t *rel, const wchar_t *what)
{
    if (j->first_error[0]) return;
    _snwprintf(j->first_error, ARRAY_LEN(j->first_error) - 1, L"%ls: %ls", rel, what);
    j->first_error[ARRAY_LEN(j->first_error) - 1] = 0;
}

static const wchar_t *win_error(DWORD er, wchar_t *buf, size_t cap)
{
    if (!FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, NULL, er, 0, buf, (DWORD)cap, NULL))
        _snwprintf(buf, cap - 1, L"errore %lu", (unsigned long)er);
    buf[cap - 1] = 0;
    for (size_t l = wcslen(buf); l && (buf[l - 1] == L'\n' || buf[l - 1] == L'\r' || buf[l - 1] == L'.'); l--) buf[l - 1] = 0;
    return buf;
}

/* Upload plan: the local folder's content, recursively (no hidden or system files, no links). */
static void plan_local(fx_job *j, plan *p, const wchar_t *lrel, const char *rrel, int depth)
{
    wchar_t dir[FX_LPATH], pat[FX_LPATH + 8], lb[FX_LPATH + 16];
    WIN32_FIND_DATAW fd;
    HANDLE h;
    if (depth > MAX_DEPTH || p->overflow) return;
    fx_path_join(dir, ARRAY_LEN(dir), j->local_dir, lrel);
    fx_path_join(pat, ARRAY_LEN(pat), dir, L"*");
    h = FindFirstFileExW(lp(pat, lb, ARRAY_LEN(lb)), FindExInfoBasic, &fd, FindExSearchNameMatch, NULL, FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        wchar_t cl[FX_LPATH];
        char cr[RMCP_MAX_PATH + 1];
        bool isdir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        ULARGE_INTEGER sz;
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        /* hidden content goes too (.git...), not system files (desktop.ini, Thumbs.db), links or our temporary files */
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_SYSTEM) || is_link(&fd)) continue;
        if (wcslen(fd.cFileName) > 13 && !wcscmp(fd.cFileName + wcslen(fd.cFileName) - 13, L".remmacc-part")) continue;
        wjoin(cl, ARRAY_LEN(cl), lrel, fd.cFileName);
        if (!rjoin(cr, sizeof cr, rrel, fd.cFileName)) { j->files_failed++; set_error(j, cl, L"nome non valido sul Mac"); continue; }
        sz.LowPart = fd.nFileSizeLow;
        sz.HighPart = fd.nFileSizeHigh;
        if (!plan_add(p, cl, cr, isdir, isdir ? 0 : sz.QuadPart)) break;
        if (isdir) plan_local(j, p, cl, cr, depth + 1);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

/* Download plan: the Mac folder's content, recursively. -1 if the connection was lost. */
static int plan_remote(fxe *e, fx_job *j, plan *p, const wchar_t *lrel, const char *rrel, int depth)
{
    char path[RMCP_MAX_PATH + 1];
    fx_list l = { 0 };
    int st;
    if (depth > MAX_DEPTH || p->overflow) return 0;
    if (strlen(j->remote_dir) + 1 + strlen(rrel) > RMCP_MAX_PATH) return 0;
    snprintf(path, sizeof path, "%s%s%s", j->remote_dir, strcmp(j->remote_dir, "/") ? "/" : "", rrel);
    st = fxe_list_all(e, path, &l);
    if (st < 0) { fx_list_free(&l); return -1; }
    if (st != RMCP_F_OK) { j->files_failed++; set_error(j, lrel, fx_status_text(st)); fx_list_free(&l); return 0; }
    for (int i = 0; i < l.n && !p->overflow; i++) {
        wchar_t cl[FX_LPATH], safe[FX_NAME];
        char cr[RMCP_MAX_PATH + 1];
        wcscpy(safe, l.v[i].name);
        sanitize(safe);
        wjoin(cl, ARRAY_LEN(cl), lrel, safe);
        if (!rjoin(cr, sizeof cr, rrel, l.v[i].name)) continue;
        if (!plan_add(p, cl, cr, l.v[i].dir, l.v[i].size)) break;
        if (l.v[i].dir && plan_remote(e, j, p, cl, cr, depth + 1) < 0) { fx_list_free(&l); return -1; }
    }
    fx_list_free(&l);
    return 0;
}

typedef struct flight { uint32_t id, len; uint64_t off; double t; } flight;

typedef struct xstate {
    fx_job *j;
    fx_progress pr;
    double last_progress, rate_t0;
    uint64_t rate_bytes0;
} xstate;

static void flow_sample(fxe *e, double rtt)
{
    ULONGLONG now = GetTickCount64();
    if (rtt < e->base_ms) e->base_ms = rtt;
    if (rtt > e->base_ms + QUEUE_MS) {
        if (now - e->last_cut > (ULONGLONG)rtt) {         /* once per round trip */
            e->win = MAX((size_t)WIN_MIN, e->win * 3 / 4);
            e->last_cut = now;
        }
    } else if (rtt < e->base_ms + QUEUE_MS * 0.4) {
        e->win = MIN((size_t)WIN_MAX, e->win + RMCP_F_CHUNK / 2);
    }
}

static uint32_t chunk_of(fxe *e) { return e->base_ms > SLOW_BASE_MS && e->base_ms < 1e8 ? SMALL_CHUNK : RMCP_F_CHUNK; }

static void progress(xstate *x, bool force)
{
    double t = now_ms();
    if (!x->j->progress || (!force && t - x->last_progress < PROGRESS_MS)) return;
    if (t - x->rate_t0 >= 1000.0) {
        double r = (double)(x->pr.done - x->rate_bytes0) * 1000.0 / (t - x->rate_t0);
        x->pr.rate = x->pr.rate > 0 ? x->pr.rate * 0.5 + r * 0.5 : r;
        x->rate_t0 = t;
        x->rate_bytes0 = x->pr.done;
    }
    x->last_progress = t;
    x->j->progress(x->j->ud, &x->pr);
}

static bool cancelled(fx_job *j) { return j->cancel && *j->cancel; }

/* 0 ok, 1 cancelled, 2 failed (error set), -1 connection lost. */
static int xfer_down(fxe *e, xstate *x, const char *rpath, const wchar_t *lfinal, bool replace, const wchar_t *rel)
{
    static flight fl[MAX_INFLIGHT];
    wchar_t tmp[FX_LPATH + 32], lb[FX_LPATH + 48], lb2[FX_LPATH + 48], eb[160];
    uint32_t h;
    uint64_t size, req = 0;
    int64_t mtime;
    size_t infl = 0;
    int head = 0, n = 0, st, errst = 0, rc;
    DWORD werr = 0;
    bool stop = false, cancel = false;
    HANDLE f;
    st = ropen(e, rpath, RMCP_F_READ_MODE, 0, 0, &h, &size, &mtime);
    if (st < 0) return -1;
    if (st != RMCP_F_OK) { set_error(x->j, rel, fx_status_text(st)); return 2; }
    _snwprintf(tmp, ARRAY_LEN(tmp) - 1, L"%ls.remmacc-part", lfinal);
    tmp[ARRAY_LEN(tmp) - 1] = 0;
    f = CreateFileW(lp(tmp, lb, ARRAY_LEN(lb)), GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_HIDDEN, NULL);
    if (f == INVALID_HANDLE_VALUE) {
        werr = GetLastError();
        if (rclose(e, h, false) < 0) return -1;
        set_error(x->j, rel, win_error(werr, eb, ARRAY_LEN(eb)));
        return 2;
    }
    x->pr.current = rel;
    progress(x, true);
    for (;;) {
        while (!stop && req < size && infl < e->win && n < MAX_INFLIGHT) {
            uint32_t len = (uint32_t)MIN(size - req, (uint64_t)chunk_of(e)), id = e->next_id++;
            int k = (head + n) % MAX_INFLIGHT;
            if (!tx(e, rmcp_put_fread(e->sbuf, BUF, id, h, req, len))) { CloseHandle(f); DeleteFileW(lp(tmp, lb, ARRAY_LEN(lb))); return -1; }
            fl[k] = (flight){ id, len, req, now_ms() };
            n++;
            req += len;
            infl += len;
        }
        if (n == 0) break;
        {
            size_t rn, dl;
            uint32_t rid;
            uint8_t rs;
            uint64_t off;
            const uint8_t *d;
            flight cur = fl[head];
            if (!rx(e, &rn) || !rmcp_get_fdata(e->rbuf, rn, &rid, &rs, &off, &d, &dl) || rid != cur.id || dl > cur.len) {
                CloseHandle(f);
                DeleteFileW(lp(tmp, lb, ARRAY_LEN(lb)));
                return -1;
            }
            head = (head + 1) % MAX_INFLIGHT;
            n--;
            infl -= cur.len;
            if (stop) continue;                                   /* draining what is still on its way */
            if (rs != RMCP_F_OK) { errst = rs; stop = true; continue; }
            if (dl) {
                DWORD w = 0;
                if (!WriteFile(f, d, (DWORD)dl, &w, NULL) || w != dl) { werr = GetLastError(); stop = true; continue; }
                x->pr.done += dl;
            }
            if (dl < cur.len) stop = true;                         /* the file got shorter meanwhile: what there is */
            flow_sample(e, now_ms() - cur.t);
            progress(x, false);
            if (cancelled(x->j)) { cancel = true; stop = true; }
        }
    }
    rc = rclose(e, h, false);
    if (rc < 0) { CloseHandle(f); DeleteFileW(lp(tmp, lb, ARRAY_LEN(lb))); return -1; }
    if (!errst && !werr && !cancel) {
        FILETIME ft = unix_to_filetime(mtime);
        SetFileTime(f, NULL, NULL, &ft);
    }
    CloseHandle(f);
    if (errst || werr || cancel) {
        DeleteFileW(lp(tmp, lb, ARRAY_LEN(lb)));
        if (cancel) return 1;
        set_error(x->j, rel, errst ? fx_status_text(errst) : win_error(werr, eb, ARRAY_LEN(eb)));
        return 2;
    }
    if (!MoveFileExW(lp(tmp, lb, ARRAY_LEN(lb)), lp(lfinal, lb2, ARRAY_LEN(lb2)), replace ? MOVEFILE_REPLACE_EXISTING : 0)) {
        werr = GetLastError();
        DeleteFileW(lp(tmp, lb, ARRAY_LEN(lb)));
        set_error(x->j, rel, win_error(werr, eb, ARRAY_LEN(eb)));
        return 2;
    }
    SetFileAttributesW(lp(lfinal, lb2, ARRAY_LEN(lb2)), FILE_ATTRIBUTE_NORMAL);     /* the temporary one was hidden */
    return 0;
}

static int xfer_up(fxe *e, xstate *x, const wchar_t *lpath, const char *rfinal, bool replace, const wchar_t *rel)
{
    static flight fl[MAX_INFLIGHT];
    wchar_t lb[FX_LPATH + 48], eb[160];
    LARGE_INTEGER fsz;
    FILETIME ft;
    uint32_t h;
    uint64_t size, sent = 0;
    size_t infl = 0;
    int head = 0, n = 0, st, errst = 0, rc;
    DWORD werr = 0;
    bool stop = false, cancel = false;
    HANDLE f = CreateFileW(lp(lpath, lb, ARRAY_LEN(lb)), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                           OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    if (f == INVALID_HANDLE_VALUE) { set_error(x->j, rel, win_error(GetLastError(), eb, ARRAY_LEN(eb))); return 2; }
    if (!GetFileSizeEx(f, &fsz) || !GetFileTime(f, NULL, NULL, &ft)) {
        set_error(x->j, rel, win_error(GetLastError(), eb, ARRAY_LEN(eb)));
        CloseHandle(f);
        return 2;
    }
    size = (uint64_t)fsz.QuadPart;
    st = ropen(e, rfinal, replace ? RMCP_F_WRITE_REPLACE : RMCP_F_WRITE_NEW, size, fx_filetime_to_unix(&ft), &h, NULL, NULL);
    if (st < 0) { CloseHandle(f); return -1; }
    if (st != RMCP_F_OK) { set_error(x->j, rel, fx_status_text(st)); CloseHandle(f); return 2; }
    x->pr.current = rel;
    progress(x, true);
    for (;;) {
        while (!stop && sent < size && infl < e->win && n < MAX_INFLIGHT) {
            uint32_t len = (uint32_t)MIN(size - sent, (uint64_t)chunk_of(e)), id = e->next_id++;
            size_t hl = rmcp_put_fwrite_hdr(e->sbuf, BUF, id, h, sent);
            DWORD got = 0;
            int k = (head + n) % MAX_INFLIGHT;
            if (!ReadFile(f, e->sbuf + hl, len, &got, NULL) || got != len) {      /* the file changed while being read */
                werr = got != len && !GetLastError() ? ERROR_HANDLE_EOF : GetLastError();
                stop = true;
                break;
            }
            if (!tx(e, hl + len)) { CloseHandle(f); return -1; }
            fl[k] = (flight){ id, len, sent, now_ms() };
            n++;
            sent += len;
            infl += len;
        }
        if (n == 0) break;
        {
            size_t rn;
            uint32_t rid;
            uint8_t rs;
            flight cur = fl[head];
            if (!rx(e, &rn) || !rmcp_get_fstatus(e->rbuf, rn, &rid, &rs) || rid != cur.id) { CloseHandle(f); return -1; }
            head = (head + 1) % MAX_INFLIGHT;
            n--;
            infl -= cur.len;
            if (stop) continue;
            if (rs != RMCP_F_OK) { errst = rs; stop = true; continue; }
            x->pr.done += cur.len;
            flow_sample(e, now_ms() - cur.t);
            progress(x, false);
            if (cancelled(x->j)) { cancel = true; stop = true; }
        }
    }
    CloseHandle(f);
    rc = rclose(e, h, !errst && !werr && !cancel && sent == size);
    if (rc < 0) return -1;
    if (cancel) return 1;
    if (errst || werr || rc != RMCP_F_OK) {
        set_error(x->j, rel, errst ? fx_status_text(errst) : werr ? win_error(werr, eb, ARRAY_LEN(eb)) : fx_status_text(rc));
        return 2;
    }
    return 0;
}

/* "name (k).ext" that does not exist yet at the destination; false if none was found. */
static int unique_name(fxe *e, fx_job *j, const wchar_t *lrel, const char *rrel, wchar_t *lout, char *rout)
{
    const wchar_t *base = wcsrchr(lrel, L'\\');
    wchar_t name[FX_NAME], stem[FX_NAME], ext[FX_NAME] = L"", dirpart[FX_LPATH] = L"";
    base = base ? base + 1 : lrel;
    wcsncpy(name, base, FX_NAME - 1);
    name[FX_NAME - 1] = 0;
    if (base != lrel) { wcsncpy(dirpart, lrel, (size_t)(base - lrel - 1)); dirpart[base - lrel - 1] = 0; }
    wcscpy(stem, name);
    {
        wchar_t *dot = wcsrchr(stem, L'.');
        if (dot && dot != stem) { wcscpy(ext, dot); *dot = 0; }
    }
    for (int k = 2; k < 1000; k++) {
        wchar_t cand[FX_NAME], lfull[FX_LPATH], lb[FX_LPATH + 16];
        char rdir[RMCP_MAX_PATH + 1], rfull[RMCP_MAX_PATH + 1];
        const char *slash;
        _snwprintf(cand, FX_NAME - 1, L"%ls (%d)%ls", stem, k, ext);
        cand[FX_NAME - 1] = 0;
        wjoin(lout, FX_LPATH, dirpart, cand);
        slash = strrchr(rrel, '/');
        if (slash) { memcpy(rdir, rrel, (size_t)(slash - rrel)); rdir[slash - rrel] = 0; } else rdir[0] = 0;
        if (!rjoin(rout, RMCP_MAX_PATH + 1, rdir, cand)) return 0;
        if (j->dir == FX_DOWNLOAD) {
            fx_path_join(lfull, ARRAY_LEN(lfull), j->local_dir, lout);
            if (GetFileAttributesW(lp(lfull, lb, ARRAY_LEN(lb))) == INVALID_FILE_ATTRIBUTES) return 1;
        } else {
            rmcp_fentry ent;
            int st;
            if (strlen(j->remote_dir) + 1 + strlen(rout) > RMCP_MAX_PATH) return 0;
            snprintf(rfull, sizeof rfull, "%s%s%s", j->remote_dir, strcmp(j->remote_dir, "/") ? "/" : "", rout);
            st = fxe_stat(e, rfull, &ent);
            if (st < 0) return -1;
            if (st == RMCP_F_NOT_FOUND) return 1;
        }
    }
    return 0;
}

int fxe_copy(fxe *e, fx_job *j)
{
    plan p = { 0 };
    xstate x;
    wchar_t failed_dir[FX_LPATH] = L"";
    fx_answer all = FX_SKIP;
    bool all_set = false;
    int result = 0;
    memset(&x, 0, sizeof x);
    x.j = j;
    x.rate_t0 = now_ms();
    /* the plan: every folder and file, in order (a folder before its content) */
    for (int i = 0; i < j->nitems; i++) {
        wchar_t safe[FX_NAME];
        char rrel[RMCP_MAX_PATH + 1];
        const fx_item *it = &j->items[i];
        wcscpy(safe, it->name);
        if (j->dir == FX_DOWNLOAD) sanitize(safe);
        if (!rjoin(rrel, sizeof rrel, "", it->name)) { j->files_failed++; set_error(j, it->name, L"nome non valido sul Mac"); continue; }
        if (!plan_add(&p, safe, rrel, it->dir, it->size)) break;
        if (it->dir) {
            if (j->dir == FX_UPLOAD) plan_local(j, &p, safe, rrel, 1);
            else if (plan_remote(e, j, &p, safe, rrel, 1) < 0) { plan_free(&p); return -1; }
        }
        if (cancelled(j)) { plan_free(&p); return 1; }
    }
    if (p.overflow) set_error(j, L"", L"troppi elementi: copiati solo i primi");
    x.pr.total = p.total;
    x.pr.files_total = p.files;
    for (int i = 0; i < p.n && result == 0; i++) {
        op *o = &p.v[i];
        wchar_t lfull[FX_LPATH], lb[FX_LPATH + 16], eb[160];
        char rfull[RMCP_MAX_PATH + 1];
        bool exists = false, exists_dir = false, replace = false;
        size_t fl = wcslen(failed_dir);
        if (fl && !wcsncmp(o->lrel, failed_dir, fl) && o->lrel[fl] == L'\\') {      /* inside a folder that could not be made */
            if (!o->dir) { j->files_failed++; x.pr.files_done++; x.pr.done += o->size; }
            continue;
        }
        if (cancelled(j)) { result = 1; break; }
        fx_path_join(lfull, ARRAY_LEN(lfull), j->local_dir, o->lrel);
        if (strlen(j->remote_dir) + 1 + strlen(o->rrel) > RMCP_MAX_PATH) {
            j->files_failed++;
            set_error(j, o->lrel, L"percorso troppo lungo sul Mac");
            continue;
        }
        snprintf(rfull, sizeof rfull, "%s%s%s", j->remote_dir, strcmp(j->remote_dir, "/") ? "/" : "", o->rrel);
        /* what is at the destination */
        if (j->dir == FX_DOWNLOAD) {
            DWORD a = GetFileAttributesW(lp(lfull, lb, ARRAY_LEN(lb)));
            exists = a != INVALID_FILE_ATTRIBUTES;
            exists_dir = exists && (a & FILE_ATTRIBUTE_DIRECTORY);
        } else {
            rmcp_fentry ent;
            int st = fxe_stat(e, rfull, &ent);
            if (st < 0) { result = -1; break; }
            exists = st == RMCP_F_OK;
            exists_dir = exists && ent.type == RMCP_F_DIR;
        }
        if (o->dir) {
            if (exists && !exists_dir) {
                set_error(j, o->lrel, L"esiste già un file con questo nome");
                wcsncpy(failed_dir, o->lrel, FX_LPATH - 1);
                continue;
            }
            if (!exists) {
                if (j->dir == FX_DOWNLOAD) {
                    if (!CreateDirectoryW(lp(lfull, lb, ARRAY_LEN(lb)), NULL)) {
                        set_error(j, o->lrel, win_error(GetLastError(), eb, ARRAY_LEN(eb)));
                        wcsncpy(failed_dir, o->lrel, FX_LPATH - 1);
                        continue;
                    }
                } else {
                    int st = fxe_mkdir(e, rfull);
                    if (st < 0) { result = -1; break; }
                    if (st != RMCP_F_OK) {
                        set_error(j, o->lrel, fx_status_text(st));
                        wcsncpy(failed_dir, o->lrel, FX_LPATH - 1);
                        continue;
                    }
                }
                j->dirs_made++;
            }
            continue;
        }
        if (exists_dir) {
            j->files_failed++;
            x.pr.files_done++;
            x.pr.done += o->size;
            set_error(j, o->lrel, L"esiste già una cartella con questo nome");
            continue;
        }
        if (exists) {
            fx_answer a = all;
            if (!all_set) {
                bool for_all = false;
                a = j->ask ? j->ask(j->ud, o->lrel, &for_all) : FX_SKIP;
                if (for_all) { all = a; all_set = true; }
            }
            if (a == FX_CANCEL) { result = 1; break; }
            if (a == FX_SKIP) { j->files_skipped++; x.pr.files_done++; x.pr.done += o->size; progress(&x, true); continue; }
            if (a == FX_REPLACE) replace = true;
            else {                                                   /* keep both: a new name */
                wchar_t nl[FX_LPATH];
                char nr[RMCP_MAX_PATH + 1];
                int u = unique_name(e, j, o->lrel, o->rrel, nl, nr);
                if (u < 0) { result = -1; break; }
                if (u == 0) { j->files_failed++; set_error(j, o->lrel, L"nessun nome libero"); continue; }
                /* only the destination gets the new name: the source stays where it is */
                if (j->dir == FX_DOWNLOAD) fx_path_join(lfull, ARRAY_LEN(lfull), j->local_dir, nl);
                else snprintf(rfull, sizeof rfull, "%s%s%s", j->remote_dir, strcmp(j->remote_dir, "/") ? "/" : "", nr);
            }
        }
        {
            uint64_t before = x.pr.done;
            int r = j->dir == FX_DOWNLOAD ? xfer_down(e, &x, rfull, lfull, replace, o->lrel) : xfer_up(e, &x, lfull, rfull, replace, o->lrel);
            if (r < 0) { result = -1; break; }
            if (r == 1) { result = 1; break; }
            x.pr.files_done++;
            if (r == 0) { j->files_ok++; j->bytes += x.pr.done - before; }
            else { j->files_failed++; }
            x.pr.done = before + o->size;                            /* the plan's size, whatever was read */
            progress(&x, true);
        }
    }
    plan_free(&p);
    return result;
}
