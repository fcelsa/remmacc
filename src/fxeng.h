/*
 * File-transfer engine (step 3): the requests to the server's files.c over a connection of its
 * own, the Windows side's files, and the copies in both directions. No UI: filexfer.c runs it on
 * its worker thread, tests/fx_test.c against files.c itself.
 *
 * Copies (user, 2026-11-28: copy both ways and new folders only, nothing renamed; since step 4b
 * items can go to the Recycle Bin / the Mac's Trash, after the user confirmed it in the panel):
 *   - folders are copied whole; an existing folder at the destination is merged into;
 *   - a file that exists at the destination is replaced, kept alongside ("name (2).ext") or
 *     skipped, as the ask callback answers (optionally for all the rest);
 *   - each file is written under a temporary name and gets its own only when complete, on both
 *     sides; a cancelled or failed one leaves nothing behind;
 *   - data flows in 60 KB requests kept in flight up to a window that shrinks when the round trip
 *     grows (the link's queue fills), so the video and the input keep their share of the link;
 *   - folder copies take hidden files too (.git...), but not Windows system files (desktop.ini,
 *     Thumbs.db), links / junctions, or the Mac's own clutter (.DS_Store...); the panels hide both.
 */
#ifndef REMMACC_FXENG_H
#define REMMACC_FXENG_H
#include "common.h"
#include "rmcp.h"

#define FX_LPATH 1024                     /* a Windows path, in wchar_t */
#define FX_NAME 260

typedef bool (*fxe_send_fn)(void *ctx, const uint8_t *m, size_t n);
typedef bool (*fxe_recv_fn)(void *ctx, uint8_t *buf, size_t cap, size_t *n);

typedef struct fxe {
    void *ctx;
    fxe_send_fn send;
    fxe_recv_fn recv;
    uint32_t next_id;
    uint8_t *rbuf, *sbuf;
    size_t win;                           /* bytes in flight allowed (kept across files) */
    double base_ms;                       /* lowest round trip seen */
    ULONGLONG last_cut;
} fxe;

typedef struct fx_item {
    wchar_t name[FX_NAME];
    bool dir;
    uint64_t size;
    int64_t mtime;                        /* seconds since 1970, UTC */
    uint8_t src;                          /* the panel's own use (which captures folder); 0 here */
} fx_item;

typedef struct fx_list { fx_item *v; int n, cap; } fx_list;
void fx_list_free(fx_list *l);
void fx_list_sort(fx_list *l);            /* folders first, then by name */

bool fxe_init(fxe *e, void *ctx, fxe_send_fn send, fxe_recv_fn recv);
void fxe_free(fxe *e);

/* Remote requests: RMCP_F_* status, or -1 when the connection failed. Paths are UTF-8. */
int fxe_roots(fxe *e, rmcp_froot *roots, int *n);
int fxe_list(fxe *e, const char *path, fx_list *out);
int fxe_stat(fxe *e, const char *path, rmcp_fentry *out);
int fxe_mkdir(fxe *e, const char *path);
int fxe_read_head(fxe *e, const char *path, uint8_t *buf, size_t cap, size_t *got);
/* Step 4b: to the Mac's Trash (a server at RMCP_LEVEL_TRASH; the caller asked the user first). */
int fxe_trash(fxe *e, const char *path);
bool fxe_ping(fxe *e);

/* Windows side. fx_local_list: 0 or a Win32 error. */
int fx_local_list(const wchar_t *dir, fx_list *out);
int fx_local_drives(wchar_t (*roots)[8], int max);     /* "C:\", local drives only (no network ones) */
/* Step 4b: full paths to the Recycle Bin, never deleted for good without Windows asking.
   0, or the SHFileOperation result (ERROR_CANCELLED when the user said no to Windows). */
int fx_local_trash(const wchar_t *const *paths, int n);
void fx_path_join(wchar_t *out, size_t cap, const wchar_t *dir, const wchar_t *name);
bool fx_rpath_join(char *out, size_t cap, const char *dir, const wchar_t *name);
bool fx_rpath_parent(char *path);                       /* in place; false at "/" */
int64_t fx_filetime_to_unix(const FILETIME *ft);
const wchar_t *fx_status_text(int st);

typedef enum { FX_UPLOAD, FX_DOWNLOAD } fx_dir;
typedef enum { FX_REPLACE, FX_KEEP_BOTH, FX_SKIP, FX_CANCEL } fx_answer;
typedef struct fx_progress {
    uint64_t done, total;                 /* bytes */
    int files_done, files_total;
    const wchar_t *current;               /* relative path of the file being copied */
    double rate;                          /* bytes per second, recent */
} fx_progress;

typedef struct fx_job {
    fx_dir dir;
    wchar_t local_dir[FX_LPATH];          /* source folder (upload) or destination (download) */
    char remote_dir[RMCP_MAX_PATH + 1];
    const fx_item *items;                 /* selected in the source folder */
    int nitems;
    void *ud;
    fx_answer (*ask)(void *ud, const wchar_t *name, bool *for_all);
    void (*progress)(void *ud, const fx_progress *p);
    volatile LONG *cancel;
    /* results */
    int files_ok, files_skipped, files_failed, dirs_made;
    uint64_t bytes;
    wchar_t first_error[300];
} fx_job;

/* 0 done (see the counters), 1 cancelled, -1 the connection was lost. */
int fxe_copy(fxe *e, fx_job *j);

#endif
