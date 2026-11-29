/*
 * File-transfer test (build.ps1 -Test): the client's engine (src/fxeng.c) against the server's
 * own files.c (mac/server, built here with FILES_SANDBOX: the protocol's "/" is a scratch folder),
 * through an in-memory channel. Roots, hidden names, paths outside the user's space, copies both
 * ways with folders, conflicts (keep both, replace, skip), cancellation, invalid requests.
 */
#include "common.h"
#include "fxeng.h"
#include "files.h"
#include "rmcp.h"
#include <shellapi.h>
#include <stdarg.h>
#include <stdio.h>
#include <wchar.h>

static int g_fail;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL: " __VA_ARGS__); printf("\n"); g_fail++; } } while (0)

/* ---- an in-memory, two-way channel of messages ---- */

typedef struct qmsg { struct qmsg *next; size_t n; uint8_t b[]; } qmsg;
typedef struct queue { CRITICAL_SECTION cs; CONDITION_VARIABLE cv; qmsg *head, *tail; bool closed; } queue;
static queue to_server, to_client;

static void q_init(queue *q) { InitializeCriticalSection(&q->cs); InitializeConditionVariable(&q->cv); q->head = q->tail = NULL; q->closed = false; }

static bool q_push(queue *q, const uint8_t *m, size_t n)
{
    qmsg *x = malloc(sizeof *x + n);
    if (!x) return false;
    x->next = NULL;
    x->n = n;
    memcpy(x->b, m, n);
    EnterCriticalSection(&q->cs);
    if (q->tail) q->tail->next = x; else q->head = x;
    q->tail = x;
    WakeAllConditionVariable(&q->cv);
    LeaveCriticalSection(&q->cs);
    return true;
}

static bool q_pop(queue *q, uint8_t *buf, size_t cap, size_t *n)
{
    qmsg *x;
    EnterCriticalSection(&q->cs);
    while (!q->head && !q->closed) SleepConditionVariableCS(&q->cv, &q->cs, INFINITE);
    x = q->head;
    if (x) { q->head = x->next; if (!q->head) q->tail = NULL; }
    LeaveCriticalSection(&q->cs);
    if (!x) return false;
    if (x->n > cap) { free(x); return false; }
    memcpy(buf, x->b, x->n);
    *n = x->n;
    free(x);
    return true;
}

static void q_close(queue *q) { EnterCriticalSection(&q->cs); q->closed = true; WakeAllConditionVariable(&q->cv); LeaveCriticalSection(&q->cs); }

static bool c_send(void *ctx, const uint8_t *m, size_t n) { (void)ctx; return q_push(&to_server, m, n); }
static bool c_recv(void *ctx, uint8_t *b, size_t cap, size_t *n) { (void)ctx; return q_pop(&to_client, b, cap, n); }
static bool s_send(void *ctx, const uint8_t *m, size_t n) { (void)ctx; return q_push(&to_client, m, n); }
static bool s_recv(void *ctx, uint8_t *b, size_t cap, size_t *n) { (void)ctx; return q_pop(&to_server, b, cap, n); }

static void s_log(const char *fmt, ...)
{
    va_list ap;
    if (!getenv("FX_DEBUG")) return;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    printf("\n");
}

static DWORD WINAPI server_thread(void *arg)
{
    (void)arg;
    files_session(NULL, s_send, s_recv, s_log, "test");
    q_close(&to_client);
    return 0;
}

/* ---- files ---- */

static wchar_t g_box[MAX_PATH], g_local[MAX_PATH];

static void wpath(wchar_t *out, const wchar_t *base, const wchar_t *rel)
{
    _snwprintf(out, FX_LPATH - 1, L"%ls\\%ls", base, rel);
    out[FX_LPATH - 1] = 0;
    for (wchar_t *p = out; *p; p++) if (*p == L'/') *p = L'\\';
}

static void write_file(const wchar_t *base, const wchar_t *rel, const void *data, size_t n)
{
    wchar_t p[FX_LPATH];
    HANDLE f;
    DWORD w;
    wpath(p, base, rel);
    f = CreateFileW(p, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) { printf("cannot create %ls\n", p); exit(1); }
    WriteFile(f, data, (DWORD)n, &w, NULL);
    CloseHandle(f);
}

static uint8_t *read_file(const wchar_t *base, const wchar_t *rel, size_t *n)
{
    wchar_t p[FX_LPATH];
    HANDLE f;
    LARGE_INTEGER sz;
    uint8_t *b;
    DWORD r;
    wpath(p, base, rel);
    f = CreateFileW(p, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return NULL;
    GetFileSizeEx(f, &sz);
    b = malloc((size_t)sz.QuadPart + 1);
    ReadFile(f, b, (DWORD)sz.QuadPart, &r, NULL);
    CloseHandle(f);
    *n = r;
    return b;
}

static bool same(const wchar_t *base, const wchar_t *rel, const void *data, size_t n)
{
    size_t got = 0;
    uint8_t *b = read_file(base, rel, &got);
    bool ok = b && got == n && !memcmp(b, data, n);
    free(b);
    return ok;
}

static bool exists(const wchar_t *base, const wchar_t *rel)
{
    wchar_t p[FX_LPATH];
    wpath(p, base, rel);
    return GetFileAttributesW(p) != INVALID_FILE_ATTRIBUTES;
}

static void mkd(const wchar_t *base, const wchar_t *rel)
{
    wchar_t p[FX_LPATH];
    wpath(p, base, rel);
    CreateDirectoryW(p, NULL);
}

/* No temporary file anywhere below dir (both sides use ".remmacc"). */
static int count_temps(const wchar_t *dir)
{
    wchar_t pat[FX_LPATH];
    WIN32_FIND_DATAW fd;
    HANDLE h;
    int n = 0;
    _snwprintf(pat, FX_LPATH - 1, L"%ls\\*", dir);
    pat[FX_LPATH - 1] = 0;
    h = FindFirstFileW(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    do {
        wchar_t sub[FX_LPATH];
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        if (wcsstr(fd.cFileName, L"remmacc")) n++;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            _snwprintf(sub, FX_LPATH - 1, L"%ls\\%ls", dir, fd.cFileName);
            sub[FX_LPATH - 1] = 0;
            n += count_temps(sub);
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return n;
}

static void rmtree(const wchar_t *dir)
{
    SHFILEOPSTRUCTW op = { 0 };
    wchar_t from[MAX_PATH + 2] = { 0 };
    wcsncpy(from, dir, MAX_PATH);
    op.wFunc = FO_DELETE;
    op.pFrom = from;
    op.fFlags = FOF_NO_UI;
    SHFileOperationW(&op);
}

/* ---- callbacks ---- */

static fx_answer g_answer;
static bool g_for_all;
static int g_asked;
static fx_answer ask(void *ud, const wchar_t *name, bool *for_all)
{
    (void)ud; (void)name;
    g_asked++;
    *for_all = g_for_all;
    return g_answer;
}

static volatile LONG g_cancel;
static int g_cancel_after = -1, g_progress_calls;
static void progress(void *ud, const fx_progress *p)
{
    (void)ud; (void)p;
    if (++g_progress_calls == g_cancel_after) InterlockedExchange(&g_cancel, 1);
}

static fx_job job(fx_dir dir, const char *rdir, const fx_item *items, int n, const wchar_t *ldir)
{
    fx_job j;
    memset(&j, 0, sizeof j);
    j.dir = dir;
    snprintf(j.remote_dir, sizeof j.remote_dir, "%s", rdir);
    wcsncpy(j.local_dir, ldir, FX_LPATH - 1);
    j.items = items;
    j.nitems = n;
    j.ask = ask;
    j.progress = progress;
    j.cancel = &g_cancel;
    return j;
}

static fx_item item(const wchar_t *name, bool dir)
{
    fx_item it;
    memset(&it, 0, sizeof it);
    wcsncpy(it.name, name, FX_NAME - 1);
    it.dir = dir;
    return it;
}

int wmain(void)
{
    static uint8_t big[300000], big2[1100000];
    wchar_t tmp[MAX_PATH], home[FX_LPATH], vol[FX_LPATH];
    char boxa[MAX_PATH * 3];
    fxe e;
    HANDLE th;
    rmcp_froot roots[RMCP_F_MAX_ROOTS];
    int n, st;
    fx_list l = { 0 };
    GetTempPathW(MAX_PATH, tmp);
    _snwprintf(g_box, MAX_PATH - 1, L"%lsremmacc_fx_%lu\\box", tmp, GetCurrentProcessId());
    _snwprintf(g_local, MAX_PATH - 1, L"%lsremmacc_fx_%lu\\pc", tmp, GetCurrentProcessId());
    {
        wchar_t top[MAX_PATH];
        _snwprintf(top, MAX_PATH - 1, L"%lsremmacc_fx_%lu", tmp, GetCurrentProcessId());
        CreateDirectoryW(top, NULL);
    }
    CreateDirectoryW(g_box, NULL);
    CreateDirectoryW(g_local, NULL);
    for (size_t i = 0; i < sizeof big; i++) big[i] = (uint8_t)(i * 31 + (i >> 9));
    for (size_t i = 0; i < sizeof big2; i++) big2[i] = (uint8_t)(i * 17 + (i >> 7));
    mkd(g_box, L"home"); mkd(g_box, L"home/sub"); mkd(g_box, L"home/sub/deep"); mkd(g_box, L"vol"); mkd(g_box, L"outside");
    write_file(g_box, L"home/a.txt", "hello\n", 6);
    write_file(g_box, L"home/sub/b.bin", big, sizeof big);
    write_file(g_box, L"home/sub/deep/c.txt", "deep", 4);
    write_file(g_box, L"home/.hidden", "x", 1);
    write_file(g_box, L"home/sub/.config", "cfg", 3);
    write_file(g_box, L"home/sub/.DS_Store", "junk", 4);
    write_file(g_box, L"outside/secret.txt", "no", 2);
    wpath(home, g_box, L"home");
    wpath(vol, g_box, L"vol");
    WideCharToMultiByte(CP_UTF8, 0, g_box, -1, boxa, sizeof boxa, NULL, NULL);
    files_set_sandbox(boxa);
    q_init(&to_server);
    q_init(&to_client);
    th = CreateThread(NULL, 0, server_thread, NULL, 0, NULL);
    if (!fxe_init(&e, NULL, c_send, c_recv)) { printf("FAIL: engine init\n"); return 1; }

    /* roots, listing, the user's space */
    st = fxe_roots(&e, roots, &n);
    CHECK(st == RMCP_F_OK && n == 2 && roots[0].kind == RMCP_F_HOME && !strcmp(roots[0].path, "/home") &&
          roots[1].kind == RMCP_F_VOLUME && !strcmp(roots[1].path, "/vol"), "roots (%d, %d)", st, n);
    st = fxe_list(&e, "/home", &l);
    fx_list_sort(&l);
    CHECK(st == RMCP_F_OK && l.n == 2 && l.v[0].dir && !wcscmp(l.v[0].name, L"sub") && !wcscmp(l.v[1].name, L"a.txt") &&
          l.v[1].size == 6, "list /home: folders first, no hidden names (%d, %d)", st, l.n);
    CHECK(fxe_list(&e, "/outside", &l) == RMCP_F_OUTSIDE, "a folder outside the roots is refused");
    CHECK(fxe_list(&e, "/", &l) == RMCP_F_OUTSIDE, "the sandbox root itself is refused");
    CHECK(fxe_list(&e, "/home/sub/../../outside", &l) == RMCP_F_INVALID, "'..' in a path is refused");
    CHECK(fxe_list(&e, "/home/a.txt", &l) == RMCP_F_NOT_DIR, "listing a file: not a folder");
    {
        rmcp_fentry ent;
        CHECK(fxe_stat(&e, "/home/nothing", &ent) == RMCP_F_NOT_FOUND, "stat of a missing file");
        CHECK(fxe_stat(&e, "/home/sub", &ent) == RMCP_F_OK && ent.type == RMCP_F_DIR, "stat of a folder");
        CHECK(fxe_stat(&e, "/outside/secret.txt", &ent) == RMCP_F_OUTSIDE, "stat outside refused");
    }
    CHECK(fxe_mkdir(&e, "/home/newdir") == RMCP_F_OK && exists(g_box, L"home/newdir"), "mkdir");
    CHECK(fxe_mkdir(&e, "/home/newdir") == RMCP_F_EXISTS, "mkdir twice: exists");
    CHECK(fxe_mkdir(&e, "/outside2") == RMCP_F_OUTSIDE, "mkdir outside refused");
    /* step 4b: to the Trash (the sandbox's is "box.trash" beside it), never a root or outside */
    CHECK(fxe_mkdir(&e, "/home/gone") == RMCP_F_OK && fxe_trash(&e, "/home/gone") == RMCP_F_OK && !exists(g_box, L"home/gone") &&
          exists(g_box, L"..\\box.trash\\gone-1"), "trash a folder");
    write_file(g_box, L"home/gone.txt", "x", 1);
    CHECK(fxe_trash(&e, "/home/gone.txt") == RMCP_F_OK && exists(g_box, L"..\\box.trash\\gone.txt-1"), "trash a file");
    CHECK(fxe_trash(&e, "/home/gone.txt") == RMCP_F_NOT_FOUND, "trash a missing file");
    CHECK(fxe_trash(&e, "/home") == RMCP_F_DENIED && exists(g_box, L"home/a.txt"), "a root is never trashed");
    CHECK(fxe_trash(&e, "/vol") == RMCP_F_DENIED, "a volume is never trashed");
    CHECK(fxe_trash(&e, "/outside/secret.txt") == RMCP_F_OUTSIDE && exists(g_box, L"outside/secret.txt"), "trash outside refused");
    CHECK(fxe_trash(&e, "/home/../outside") == RMCP_F_INVALID && fxe_trash(&e, "/") == RMCP_F_INVALID, "trash: bad paths refused");
    {
        uint8_t h[64];
        size_t got = 0;
        CHECK(fxe_read_head(&e, "/home/a.txt", h, sizeof h, &got) == RMCP_F_OK && got == 6 && !memcmp(h, "hello\n", 6), "read head");
        CHECK(fxe_read_head(&e, "/outside/secret.txt", h, sizeof h, &got) == RMCP_F_OUTSIDE, "read head outside refused");
    }
    CHECK(fxe_ping(&e), "ping");

    /* download: a file and a folder tree */
    {
        fx_item it[2] = { item(L"a.txt", false), item(L"sub", true) };
        fx_job j = job(FX_DOWNLOAD, "/home", it, 2, g_local);
        int r = fxe_copy(&e, &j);
        CHECK(r == 0 && j.files_ok == 4 && j.files_failed == 0 && j.dirs_made == 2, "download (%d: %d ok, %d failed, %d dirs, %ls)", r,
              j.files_ok, j.files_failed, j.dirs_made, j.first_error);
        CHECK(same(g_local, L"a.txt", "hello\n", 6) && same(g_local, L"sub/b.bin", big, sizeof big) && same(g_local, L"sub/deep/c.txt", "deep", 4),
              "downloaded files are identical");
        CHECK(same(g_local, L"sub/.config", "cfg", 3) && !exists(g_local, L"sub/.DS_Store"),
              "a folder copy takes hidden files, not the Mac's clutter");
        CHECK(count_temps(g_local) == 0, "no temporary file left after a download");
    }
    /* download again: conflicts, kept alongside */
    {
        fx_item it[2] = { item(L"a.txt", false), item(L"sub", true) };
        fx_job j = job(FX_DOWNLOAD, "/home", it, 2, g_local);
        int r;
        g_answer = FX_KEEP_BOTH;
        g_for_all = true;
        g_asked = 0;
        r = fxe_copy(&e, &j);
        CHECK(r == 0 && j.files_ok == 4 && g_asked == 1 && exists(g_local, L"a (2).txt") && exists(g_local, L"sub/b (2).bin") &&
              exists(g_local, L"sub/deep/c (2).txt"), "download again: kept both, asked once for all (%d, asked %d, %ls)", r, g_asked, j.first_error);
    }
    /* upload: a file and a folder */
    mkd(g_local, L"upf");
    write_file(g_local, L"up.txt", "first", 5);
    write_file(g_local, L"upf/x.bin", big2, sizeof big2);
    write_file(g_local, L"upf/empty.txt", "", 0);
    write_file(g_local, L"upf/.gitignore", "gi", 2);
    write_file(g_local, L"upf/desktop.ini", "ini", 3);
    {
        wchar_t di[FX_LPATH];
        wpath(di, g_local, L"upf/desktop.ini");
        SetFileAttributesW(di, FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_HIDDEN);
    }
    {
        fx_item it[2] = { item(L"up.txt", false), item(L"upf", true) };
        fx_job j = job(FX_UPLOAD, "/vol", it, 2, g_local);
        int r = fxe_copy(&e, &j);
        CHECK(r == 0 && j.files_ok == 4 && j.dirs_made == 1, "upload (%d: %d ok, %ls)", r, j.files_ok, j.first_error);
        CHECK(same(vol, L"up.txt", "first", 5) && same(vol, L"upf/x.bin", big2, sizeof big2) && same(vol, L"upf/empty.txt", "", 0),
              "uploaded files are identical");
        CHECK(same(vol, L"upf/.gitignore", "gi", 2) && !exists(vol, L"upf/desktop.ini"), "an upload takes hidden files, not system ones");
        CHECK(count_temps(vol) == 0, "no temporary file left after an upload");
    }
    /* upload again: replace, then skip */
    write_file(g_local, L"up.txt", "second!", 7);
    {
        fx_item it[1] = { item(L"up.txt", false) };
        fx_job j = job(FX_UPLOAD, "/vol", it, 1, g_local);
        int r;
        g_answer = FX_REPLACE;
        g_for_all = false;
        r = fxe_copy(&e, &j);
        CHECK(r == 0 && j.files_ok == 1 && same(vol, L"up.txt", "second!", 7), "upload with replace");
        write_file(g_local, L"up.txt", "third", 5);
        j = job(FX_UPLOAD, "/vol", it, 1, g_local);
        g_answer = FX_SKIP;
        r = fxe_copy(&e, &j);
        CHECK(r == 0 && j.files_skipped == 1 && j.files_ok == 0 && same(vol, L"up.txt", "second!", 7), "upload with skip");
    }
    /* cancellation in the middle of a big file: nothing left behind */
    {
        static uint8_t huge[4u << 20];
        fx_item it[1] = { item(L"huge.bin", false) };
        fx_job j;
        int r;
        for (size_t i = 0; i < sizeof huge; i++) huge[i] = (uint8_t)i;
        write_file(g_local, L"huge.bin", huge, sizeof huge);
        j = job(FX_UPLOAD, "/vol", it, 1, g_local);
        g_progress_calls = 0;
        g_cancel_after = 1;                 /* the first progress call, before the first chunk is acknowledged */
        InterlockedExchange(&g_cancel, 0);
        r = fxe_copy(&e, &j);
        g_cancel_after = -1;
        InterlockedExchange(&g_cancel, 0);
        CHECK(r == 1 && !exists(vol, L"huge.bin") && count_temps(vol) == 0, "upload cancelled: no file, no temporary (%d)", r);
        j = job(FX_DOWNLOAD, "/vol", it, 1, g_local);
        it[0] = item(L"up.txt", false);
        r = fxe_copy(&e, &j);              /* the connection is still in step after the cancellation */
        CHECK(r == 0 && j.files_ok + j.files_skipped == 1, "a copy after a cancelled one works (%d, %ls)", r, j.first_error);
    }
    /* invalid requests are answered, not fatal */
    {
        uint8_t m[128];
        size_t hl = rmcp_put_fwrite_hdr(m, sizeof m, 77, 999, 0), rn;
        uint32_t id;
        uint8_t rs;
        m[hl] = 1;
        c_send(NULL, m, hl + 1);
        CHECK(c_recv(NULL, e.rbuf, NOISE_MAX_MSG, &rn) && rmcp_get_fstatus(e.rbuf, rn, &id, &rs) && id == 77 && rs == RMCP_F_INVALID,
              "a write to an unknown handle: invalid");
        {
            rmcp_fopen o = { RMCP_F_WRITE_NEW, 3, 0 };
            c_send(NULL, m, rmcp_put_fopen(m, sizeof m, 78, &o, "/vol/up.txt"));
            CHECK(c_recv(NULL, e.rbuf, NOISE_MAX_MSG, &rn) && e.rbuf[0] == RMCP_F_OPEN_R && e.rbuf[5] == RMCP_F_EXISTS,
                  "creating a file that exists without replace: exists");
            c_send(NULL, m, rmcp_put_fopen(m, sizeof m, 79, &o, "/outside/new.txt"));
            CHECK(c_recv(NULL, e.rbuf, NOISE_MAX_MSG, &rn) && e.rbuf[5] == RMCP_F_OUTSIDE && !exists(g_box, L"outside/new.txt"),
                  "creating a file outside the roots: refused");
        }
        CHECK(fxe_ping(&e), "still in step after the invalid requests");
    }
    fx_list_free(&l);
    {
        uint8_t m[8];
        c_send(NULL, m, rmcp_put_bye(m, sizeof m, RMCP_BYE_NORMAL));
    }
    WaitForSingleObject(th, 5000);
    fxe_free(&e);
    {
        wchar_t top[MAX_PATH];
        _snwprintf(top, MAX_PATH - 1, L"%lsremmacc_fx_%lu", tmp, GetCurrentProcessId());
        rmtree(top);
    }
    printf("%s file transfer: engine against files.c (roots, user space, copies both ways, conflicts, cancel)\n", g_fail ? "FAIL" : "ok  ");
    return g_fail ? 1 : 0;
}
