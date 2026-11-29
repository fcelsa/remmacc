/*
 * remmaccd file transfer (step 3): browse and copy inside the user's space only, on a connection
 * of its own so that a big copy never sits in front of the video or the input.
 *
 *   - the roots are the home folder and the volumes mounted under /Volumes (external disks,
 *     network shares); nothing else is reachable;
 *   - every path is checked twice: its syntax (rmcp_path_ok: absolute, no "." or ".." component)
 *     and, once resolved by realpath with symbolic links followed, that it is still inside a root.
 *     A link that leads outside is not listed and cannot be opened;
 *   - nothing is ever renamed or deleted for good on request (user, 2026-11-28); since step 4b
 *     (2026-11-29) an item can be moved to the Trash (F_TRASH), after the user confirmed it on the
 *     PC. Otherwise the only writes are new folders and new files. A file is written under a hidden temporary name in its folder and
 *     gets its own name only when complete (F_CLOSE with commit); it replaces an existing file only
 *     when the client said so (RMCP_F_WRITE_REPLACE, after asking the user), never through a link;
 *   - hidden names (starting with '.') are not listed for browsing; a folder copy (F_LIST_ALL) gets
 *     them too (.git, .gitignore...), but never the Mac's own clutter (.DS_Store, ._ files, the
 *     volume indexes) nor our temporary files.
 *
 * Plain POSIX C. The Windows test build (tests/fx_test.c, FILES_SANDBOX) maps the protocol's "/"
 * onto a scratch directory through the small fs_* layer below, so this same code is exercised
 * against the client's transfer engine before it runs on a Mac.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#ifdef FILES_SANDBOX
#  include <windows.h>
#  include <io.h>
#  include <direct.h>
#  include <sys/utime.h>
#else
#  include <sys/param.h>
#  include <sys/mount.h>
#  include <sys/time.h>
#  include <limits.h>
#  include <pwd.h>
#  include <unistd.h>
#endif
#include "files.h"
#include "rmcp.h"

#define MAX_HANDLES 8
#define MAX_LIST 100000            /* entries in one folder listing */
#define OUT_CAP (RMCP_F_CHUNK + 1024)   /* one reply record: a full READ answer and its header fit */

typedef struct fx_info { bool dir, regular, link; uint64_t size; int64_t mtime; } fx_info;

/* ---------- the filesystem layer (POSIX, or the Windows sandbox of the tests) ---------- */

#ifdef FILES_SANDBOX
static char g_box[1024];           /* real directory for "/", '/' separators, no trailing '/' */

void files_set_sandbox(const char *dir)
{
    char full[1024];
    if (!_fullpath(full, dir, sizeof full)) snprintf(full, sizeof full, "%s", dir);
    for (char *p = full; *p; p++) if (*p == '\\') *p = '/';
    while (strlen(full) > 3 && full[strlen(full) - 1] == '/') full[strlen(full) - 1] = 0;
    snprintf(g_box, sizeof g_box, "%s", full);
}

static const char *real_of(const char *vp, char *buf, size_t cap)
{
    snprintf(buf, cap, "%s%s", g_box, strcmp(vp, "/") ? vp : "");
    return buf;
}
#define REALBUF char rb_[2048]
#define REAL(vp) real_of((vp), rb_, sizeof rb_)
#else
#define REALBUF
#define REAL(vp) (vp)
#endif

static bool fs_realpath(const char *vp, char out[RMCP_MAX_PATH + 1])
{
#ifdef FILES_SANDBOX
    char full[2048];
    size_t bl = strlen(g_box);
    REALBUF;
    if (GetFileAttributesA(REAL(vp)) == INVALID_FILE_ATTRIBUTES) { errno = ENOENT; return false; }
    if (!_fullpath(full, REAL(vp), sizeof full)) { errno = EINVAL; return false; }
    for (char *p = full; *p; p++) if (*p == '\\') *p = '/';
    if (_strnicmp(full, g_box, bl) || (full[bl] && full[bl] != '/')) { errno = EACCES; return false; }
    snprintf(out, RMCP_MAX_PATH + 1, "%s", full[bl] ? full + bl : "/");
    return true;
#else
    char tmp[PATH_MAX];
    if (!realpath(vp, tmp)) return false;
    if (strlen(tmp) > RMCP_MAX_PATH) { errno = ENAMETOOLONG; return false; }
    strcpy(out, tmp);
    return true;
#endif
}

static void fill_info(const struct stat *st, fx_info *fi)
{
    fi->dir = S_ISDIR(st->st_mode);
    fi->regular = S_ISREG(st->st_mode);
    fi->size = fi->regular ? (uint64_t)st->st_size : 0;
    fi->mtime = (int64_t)st->st_mtime;
}

static bool fs_stat(const char *vp, fx_info *fi, bool follow)
{
    struct stat st;
    REALBUF;
    memset(fi, 0, sizeof *fi);
#ifdef FILES_SANDBOX
    (void)follow;
    if (stat(REAL(vp), &st) != 0) return false;
#else
    if ((follow ? stat(vp, &st) : lstat(vp, &st)) != 0) return false;
    fi->link = S_ISLNK(st.st_mode);
#endif
    fill_info(&st, fi);
    return true;
}

static DIR *fs_opendir(const char *vp) { REALBUF; return opendir(REAL(vp)); }

static bool fs_mkdir(const char *vp)
{
    REALBUF;
#ifdef FILES_SANDBOX
    return _mkdir(REAL(vp)) == 0;
#else
    return mkdir(vp, 0755) == 0;
#endif
}

static int fs_open_read(const char *vp)
{
    REALBUF;
#ifdef FILES_SANDBOX
    return _open(REAL(vp), _O_RDONLY | _O_BINARY);
#else
    return open(vp, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
#endif
}

static int fs_create(const char *vp)
{
    REALBUF;
#ifdef FILES_SANDBOX
    return _open(REAL(vp), _O_WRONLY | _O_CREAT | _O_EXCL | _O_BINARY, _S_IREAD | _S_IWRITE);
#else
    return open(vp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
#endif
}

static long fs_pread(int fd, void *buf, size_t len, uint64_t off)
{
#ifdef FILES_SANDBOX
    if (_lseeki64(fd, (long long)off, SEEK_SET) < 0) return -1;
    return _read(fd, buf, (unsigned)len);
#else
    return (long)pread(fd, buf, len, (off_t)off);
#endif
}

static bool fs_write_all(int fd, const uint8_t *p, size_t n)
{
    while (n) {
#ifdef FILES_SANDBOX
        int r = _write(fd, p, (unsigned)n);
#else
        ssize_t r = write(fd, p, n);
#endif
        if (r <= 0) {
            if (r < 0 && errno == EINTR) continue;
            if (r == 0) errno = EIO;
            return false;
        }
        p += r;
        n -= (size_t)r;
    }
    return true;
}

static void fs_close(int fd)
{
#ifdef FILES_SANDBOX
    _close(fd);
#else
    close(fd);
#endif
}

static bool fs_finish(int fd, int64_t mtime)    /* modification time, then to disk */
{
#ifdef FILES_SANDBOX
    struct __utimbuf64 u = { mtime, mtime };
    _futime64(fd, &u);
    return _commit(fd) == 0;
#else
    struct timeval tv[2] = { { (time_t)mtime, 0 }, { (time_t)mtime, 0 } };
    futimes(fd, tv);
    return fsync(fd) == 0;
#endif
}

static bool fs_rename(const char *from, const char *to, bool replace)
{
#ifdef FILES_SANDBOX
    char a[2048], b[2048];
    real_of(from, a, sizeof a);
    real_of(to, b, sizeof b);
    if (MoveFileExA(a, b, replace ? MOVEFILE_REPLACE_EXISTING : 0)) return true;
    errno = GetLastError() == ERROR_ALREADY_EXISTS || GetLastError() == ERROR_FILE_EXISTS ? EEXIST : EIO;
    return false;
#else
    return replace ? rename(from, to) == 0 : renamex_np(from, to, RENAME_EXCL) == 0;
#endif
}

static void fs_unlink(const char *vp)
{
    REALBUF;
#ifdef FILES_SANDBOX
    _unlink(REAL(vp));
#else
    unlink(vp);
#endif
}

/* To the Trash (never deleted for good): NSFileManager on the Mac (trash.m), a folder beside the
   sandbox in the tests. Sets errno: ENOTSUP when the volume has no Trash. */
static bool fs_trash(const char *vp, bool dir)
{
#ifdef FILES_SANDBOX
    char to[2300];
    const char *leaf = strrchr(vp, '/');
    REALBUF;
    (void)dir;
    snprintf(to, sizeof to, "%s.trash", g_box);
    _mkdir(to);
    for (int k = 1; k < 1000; k++) {
        snprintf(to, sizeof to, "%s.trash/%s-%d", g_box, leaf ? leaf + 1 : vp, k);
        if (GetFileAttributesA(to) == INVALID_FILE_ATTRIBUTES) break;
    }
    if (MoveFileExA(REAL(vp), to, 0)) return true;
    errno = GetLastError() == ERROR_FILE_NOT_FOUND || GetLastError() == ERROR_PATH_NOT_FOUND ? ENOENT : EACCES;
    return false;
#else
    return files_trash_item(vp, dir);
#endif
}

static uint32_t fs_random(void)
{
#ifdef FILES_SANDBOX
    return (uint32_t)rand() << 16 ^ (uint32_t)rand();
#else
    return arc4random();
#endif
}

/* The home folder and the volumes under /Volumes. */
static int roots_get(rmcp_froot *r, int max)
{
    int n = 0;
#ifdef FILES_SANDBOX
    static const char *const vps[2] = { "/home", "/vol" };
    for (int i = 0; i < 2 && n < max; i++) {
        fx_info fi;
        if (!fs_stat(vps[i], &fi, true) || !fi.dir) continue;
        r[n].kind = i == 0 ? RMCP_F_HOME : RMCP_F_VOLUME;
        snprintf(r[n].name, sizeof r[n].name, "%s", vps[i] + 1);
        snprintf(r[n].path, sizeof r[n].path, "%s", vps[i]);
        n++;
    }
#else
    const char *home = getenv("HOME");
    char rp[PATH_MAX];
    int cnt;
    if (!home || home[0] != '/') {
        struct passwd *pw = getpwuid(getuid());
        home = pw ? pw->pw_dir : NULL;
    }
    if (home && realpath(home, rp) && strcmp(rp, "/") && strlen(rp) < sizeof r[0].path && rmcp_path_ok(rp) && n < max) {
        r[n].kind = RMCP_F_HOME;
        snprintf(r[n].name, sizeof r[n].name, "%s", strrchr(rp, '/') + 1);
        snprintf(r[n].path, sizeof r[n].path, "%s", rp);
        n++;
    }
    cnt = getfsstat(NULL, 0, MNT_NOWAIT);
    if (cnt > 0) {
        struct statfs *fs = calloc((size_t)cnt + 4, sizeof *fs);
        if (fs) {
            cnt = getfsstat(fs, (int)(((size_t)cnt + 4) * sizeof *fs), MNT_NOWAIT);
            for (int i = 0; i < cnt && n < max; i++) {
                const char *mp = fs[i].f_mntonname;
                /* /Volumes/<name>: not hidden, not the system volume, not one the Finder hides */
                if (strncmp(mp, "/Volumes/", 9) || !mp[9] || mp[9] == '.' || strchr(mp + 9, '/')) continue;
                if (fs[i].f_flags & (MNT_DONTBROWSE | MNT_ROOTFS)) continue;
                if (!realpath(mp, rp) || strcmp(rp, mp) || strlen(rp) >= sizeof r[0].path || !rmcp_path_ok(rp)) continue;
                r[n].kind = RMCP_F_VOLUME;
                snprintf(r[n].name, sizeof r[n].name, "%s", mp + 9);
                snprintf(r[n].path, sizeof r[n].path, "%s", mp);
                n++;
            }
            free(fs);
        }
    }
#endif
    return n;
}

/* ---------- path checks ---------- */

static uint8_t err_status(int e)
{
    switch (e) {
    case ENOENT: return RMCP_F_NOT_FOUND;
    case EEXIST: return RMCP_F_EXISTS;
    case EACCES: case EPERM: case ELOOP: return RMCP_F_DENIED;
    case ENOTDIR: return RMCP_F_NOT_DIR;
    case EISDIR: return RMCP_F_IS_DIR;
    case ENOSPC:
#ifdef EDQUOT
    case EDQUOT:
#endif
        return RMCP_F_NO_SPACE;
    case ENAMETOOLONG: case EINVAL: return RMCP_F_INVALID;
    default: return RMCP_F_IO;
    }
}

typedef struct fx_handle {
    bool used, write, failed;
    int fd;
    uint8_t mode;
    uint32_t id;
    uint64_t pos, size;
    int64_t mtime;
    char tmp[RMCP_MAX_PATH + 32], final[RMCP_MAX_PATH + 1];
} fx_handle;

typedef struct fsess {
    void *ctx;
    files_send_fn send;
    files_log_fn log;
    const char *peer;
    rmcp_froot roots[RMCP_F_MAX_ROOTS];
    int nroots;
    fx_handle h[MAX_HANDLES];
    uint32_t gen;
    uint8_t out[OUT_CAP];
    char p1[RMCP_MAX_PATH + 1], p2[RMCP_MAX_PATH + 1], p3[RMCP_MAX_PATH + 1];
    long files_in, files_out, refused, trashed;
    uint64_t bytes_in, bytes_out;
} fsess;

static bool inside(fsess *s, const char *p)
{
    for (int i = 0; i < s->nroots; i++)
        if (rmcp_path_under(p, s->roots[i].path)) return true;
    return false;
}

/* An existing path, resolved (links followed), inside a root. */
static uint8_t resolve(fsess *s, const char *vp, char out[RMCP_MAX_PATH + 1])
{
    if (!rmcp_path_ok(vp)) return RMCP_F_INVALID;
    if (!fs_realpath(vp, out)) return err_status(errno);
    if (!inside(s, out)) { s->refused++; return RMCP_F_OUTSIDE; }
    return RMCP_F_OK;
}

/* A path that may not exist yet: a root, or a name in an existing folder inside a root. */
static uint8_t resolve_new(fsess *s, const char *vp, char out[RMCP_MAX_PATH + 1])
{
    char parent[RMCP_MAX_PATH + 1];
    const char *slash, *leaf;
    uint8_t st;
    if (!rmcp_path_ok(vp) || !strcmp(vp, "/")) return RMCP_F_INVALID;
    for (int i = 0; i < s->nroots; i++)
        if (!strcmp(vp, s->roots[i].path)) { strcpy(out, vp); return RMCP_F_OK; }
    slash = strrchr(vp, '/');
    leaf = slash + 1;
    memcpy(parent, vp, (size_t)(slash - vp));
    parent[slash - vp] = 0;
    if (!parent[0]) strcpy(parent, "/");
    if ((st = resolve(s, parent, out)) != RMCP_F_OK) return st;
    if (strlen(out) + 1 + strlen(leaf) > RMCP_MAX_PATH) return RMCP_F_INVALID;
    if (strcmp(out, "/")) strcat(out, "/");
    strcat(out, leaf);
    return RMCP_F_OK;
}

/* lstat of a resolved path; a link is followed only if it stays inside a root. */
static uint8_t info_of(fsess *s, const char *real, fx_info *fi)
{
    if (!fs_stat(real, fi, false)) return err_status(errno);
    if (fi->link) {
        char rp[RMCP_MAX_PATH + 1];
        if (!fs_realpath(real, rp)) return err_status(errno);
        if (!inside(s, rp)) { s->refused++; return RMCP_F_OUTSIDE; }
        if (!fs_stat(rp, fi, true)) return err_status(errno);
        fi->link = true;
    }
    return RMCP_F_OK;
}

static const char *base_name(const char *vp)
{
    const char *b = strrchr(vp, '/');
    return b && b[1] ? b + 1 : vp;
}

/* ---------- requests ---------- */

static bool reply(fsess *s, size_t n) { return n && s->send(s->ctx, s->out, n); }

/* Names a folder copy leaves out: the Finder's and the volumes' own files, and our temporary ones. */
static bool clutter(const char *n)
{
    static const char *const names[] = { ".DS_Store", ".Trashes", ".Spotlight-V100", ".fseventsd", ".TemporaryItems",
                                         ".DocumentRevisions-V100", ".VolumeIcon.icns", ".apdisk", ".localized" };
    if (!strncmp(n, "._", 2) || !strncmp(n, ".remmacc-", 9)) return true;
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) if (!strcmp(n, names[i])) return true;
    return false;
}

static bool do_list(fsess *s, uint32_t id, const char *vp, bool all)
{
    rmcp_lw lw;
    fx_info fi;
    DIR *d = NULL;
    struct dirent *de;
    int total = 0;
    uint8_t st = resolve(s, vp, s->p1);
    if (st == RMCP_F_OK && (!fs_stat(s->p1, &fi, true) || !fi.dir)) st = fs_stat(s->p1, &fi, true) ? RMCP_F_NOT_DIR : err_status(errno);
    if (st == RMCP_F_OK && !(d = fs_opendir(s->p1))) st = err_status(errno);
    rmcp_list_init(&lw, s->out, sizeof s->out, id, st);
    while (d && (de = readdir(d)) != NULL && total < MAX_LIST) {
        rmcp_fentry e;
        const char *name = de->d_name;
        size_t pl = strlen(s->p1);
        if ((name[0] == '.' && (!all || clutter(name))) || !rmcp_name_ok(name)) continue;   /* hidden, or not a valid name */
        if (pl + 1 + strlen(name) > RMCP_MAX_PATH) continue;
        snprintf(s->p2, sizeof s->p2, "%s%s%s", s->p1, strcmp(s->p1, "/") ? "/" : "", name);
        if (info_of(s, s->p2, &fi) != RMCP_F_OK || (!fi.dir && !fi.regular)) continue;
        e.type = fi.dir ? RMCP_F_DIR : RMCP_F_FILE;
        e.size = fi.size;
        e.mtime = fi.mtime;
        snprintf(e.name, sizeof e.name, "%s", name);
        if (!rmcp_list_add(&lw, &e)) {
            if (!reply(s, rmcp_list_finish(&lw, true))) { closedir(d); return false; }
            rmcp_list_init(&lw, s->out, sizeof s->out, id, RMCP_F_OK);
            if (!rmcp_list_add(&lw, &e)) continue;
        }
        total++;
    }
    if (d) closedir(d);
    return reply(s, rmcp_list_finish(&lw, false));
}

static bool do_stat(fsess *s, uint32_t id, const char *vp)
{
    rmcp_fentry e;
    fx_info fi;
    uint8_t st = resolve_new(s, vp, s->p1);
    if (st == RMCP_F_OK) st = info_of(s, s->p1, &fi);
    if (st == RMCP_F_OK && !fi.dir && !fi.regular) st = RMCP_F_INVALID;
    memset(&e, 0, sizeof e);
    if (st == RMCP_F_OK) {
        e.type = fi.dir ? RMCP_F_DIR : RMCP_F_FILE;
        e.size = fi.size;
        e.mtime = fi.mtime;
        snprintf(e.name, sizeof e.name, "%s", rmcp_name_ok(base_name(vp)) ? base_name(vp) : "-");
    }
    return reply(s, rmcp_put_fstat_r(s->out, sizeof s->out, id, st, &e));
}

static bool do_mkdir(fsess *s, uint32_t id, const char *vp)
{
    fx_info fi;
    uint8_t st = resolve_new(s, vp, s->p1);
    if (st == RMCP_F_OK) {
        if (fs_stat(s->p1, &fi, false)) st = RMCP_F_EXISTS;
        else if (!fs_mkdir(s->p1)) st = err_status(errno);
    }
    return reply(s, rmcp_put_fstatus(s->out, sizeof s->out, id, st));
}

/*
 * Step 4b: to the Trash, after the user confirmed it on the PC. Like a new name, the path is the
 * resolved folder plus the last name, never followed: a link goes to the Trash itself, not what it
 * points to. A root (the home folder, a volume) is never moved.
 */
static bool do_trash(fsess *s, uint32_t id, const char *vp)
{
    fx_info fi;
    uint8_t st = resolve_new(s, vp, s->p1);
    for (int i = 0; st == RMCP_F_OK && i < s->nroots; i++)
        if (!strcmp(vp, s->roots[i].path) || !strcmp(s->p1, s->roots[i].path)) st = RMCP_F_DENIED;
    if (st == RMCP_F_OK && !fs_stat(s->p1, &fi, false)) st = err_status(errno);
    if (st == RMCP_F_OK && !fs_trash(s->p1, fi.dir && !fi.link)) st = errno == ENOTSUP ? RMCP_F_NO_TRASH : err_status(errno);
    if (st == RMCP_F_OK) s->trashed++;
    return reply(s, rmcp_put_fstatus(s->out, sizeof s->out, id, st));
}

static fx_handle *handle_get(fsess *s, uint32_t h)
{
    fx_handle *f = &s->h[h & (MAX_HANDLES - 1)];
    return f->used && f->id == h ? f : NULL;
}

static void handle_drop(fsess *s, fx_handle *f, bool remove_tmp)
{
    if (!f->used) return;
    fs_close(f->fd);
    if (f->write && remove_tmp) fs_unlink(f->tmp);
    f->used = false;
}

static bool do_open(fsess *s, uint32_t id, const rmcp_fopen *o, const char *vp)
{
    fx_handle *f = NULL;
    fx_info fi;
    uint8_t st;
    int slot = -1;
    for (int i = 0; i < MAX_HANDLES; i++) if (!s->h[i].used) { slot = i; break; }
    if (slot < 0) return reply(s, rmcp_put_fopen_r(s->out, sizeof s->out, id, RMCP_F_BUSY, 0, 0, 0));
    f = &s->h[slot];
    memset(f, 0, sizeof *f);
    if (o->mode == RMCP_F_READ_MODE) {
        st = resolve(s, vp, s->p1);
        if (st == RMCP_F_OK && !fs_stat(s->p1, &fi, true)) st = err_status(errno);
        if (st == RMCP_F_OK && fi.dir) st = RMCP_F_IS_DIR;
        if (st == RMCP_F_OK && !fi.regular) st = RMCP_F_INVALID;
        if (st == RMCP_F_OK && (f->fd = fs_open_read(s->p1)) < 0) st = err_status(errno);
        if (st != RMCP_F_OK) return reply(s, rmcp_put_fopen_r(s->out, sizeof s->out, id, st, 0, 0, 0));
        f->size = fi.size;
        f->mtime = fi.mtime;
    } else {
        char *slash;
        st = resolve_new(s, vp, s->p1);
        if (st == RMCP_F_OK && fs_stat(s->p1, &fi, false)) {
            if (fi.link) st = RMCP_F_DENIED;                 /* never written through a link */
            else if (fi.dir) st = RMCP_F_IS_DIR;
            else if (o->mode == RMCP_F_WRITE_NEW) st = RMCP_F_EXISTS;
        } else if (st == RMCP_F_OK && errno != ENOENT) {
            st = err_status(errno);
        }
        if (st != RMCP_F_OK) return reply(s, rmcp_put_fopen_r(s->out, sizeof s->out, id, st, 0, 0, 0));
        snprintf(f->final, sizeof f->final, "%s", s->p1);
        slash = strrchr(s->p1, '/');
        *slash = 0;
        f->fd = -1;
        for (int k = 0; k < 4 && f->fd < 0; k++) {          /* a hidden temporary name in the same folder */
            snprintf(f->tmp, sizeof f->tmp, "%s/.remmacc-%08x.part", s->p1[0] ? s->p1 : "", (unsigned)fs_random());
            f->fd = fs_create(f->tmp);
            if (f->fd < 0 && errno != EEXIST) break;
        }
        if (f->fd < 0) return reply(s, rmcp_put_fopen_r(s->out, sizeof s->out, id, err_status(errno), 0, 0, 0));
        f->write = true;
        f->mode = o->mode;
        f->size = o->size;
        f->mtime = o->mtime;
    }
    f->used = true;
    f->id = (++s->gen << 4 | (uint32_t)slot) & 0x7fffffff;
    if (!f->id) f->id = (uint32_t)slot | 1u << 8;
    return reply(s, rmcp_put_fopen_r(s->out, sizeof s->out, id, RMCP_F_OK, f->id, f->size, f->mtime));
}

static bool do_read(fsess *s, uint32_t id, uint32_t h, uint64_t off, uint32_t len)
{
    fx_handle *f = handle_get(s, h);
    size_t n = rmcp_put_fdata_hdr(s->out, sizeof s->out, id, RMCP_F_OK, off);
    long got;
    if (!f || f->write || !n || n + len > sizeof s->out)
        return reply(s, rmcp_put_fdata_hdr(s->out, sizeof s->out, id, RMCP_F_INVALID, off));
    got = fs_pread(f->fd, s->out + n, len, off);
    if (got < 0) return reply(s, rmcp_put_fdata_hdr(s->out, sizeof s->out, id, err_status(errno), off));
    s->bytes_out += (uint64_t)got;
    return reply(s, n + (size_t)got);
}

static bool do_write(fsess *s, uint32_t id, uint32_t h, uint64_t off, const uint8_t *d, size_t len)
{
    fx_handle *f = handle_get(s, h);
    uint8_t st = RMCP_F_OK;
    if (!f || !f->write || f->failed || off != f->pos || f->pos + len > f->size) st = RMCP_F_INVALID;
    else if (!fs_write_all(f->fd, d, len)) st = err_status(errno);
    if (f && st != RMCP_F_OK) f->failed = true;
    if (st == RMCP_F_OK) { f->pos += len; s->bytes_in += len; }
    return reply(s, rmcp_put_fstatus(s->out, sizeof s->out, id, st));
}

static bool do_close(fsess *s, uint32_t id, uint32_t h, bool commit)
{
    fx_handle *f = handle_get(s, h);
    uint8_t st = RMCP_F_OK;
    if (!f) return reply(s, rmcp_put_fstatus(s->out, sizeof s->out, id, RMCP_F_INVALID));
    if (!f->write) {
        handle_drop(s, f, false);
        s->files_out++;
    } else if (!commit) {
        handle_drop(s, f, true);
    } else if (f->failed || f->pos != f->size) {
        handle_drop(s, f, true);
        st = RMCP_F_INVALID;
    } else {
        bool ok = fs_finish(f->fd, f->mtime);
        int e = errno;
        fs_close(f->fd);
        f->used = false;
        if (!ok) st = err_status(e);
        else if (!fs_rename(f->tmp, f->final, f->mode == RMCP_F_WRITE_REPLACE)) st = err_status(errno);
        if (st != RMCP_F_OK) fs_unlink(f->tmp);
        else s->files_in++;
    }
    return reply(s, rmcp_put_fstatus(s->out, sizeof s->out, id, st));
}

void files_session(void *ctx, files_send_fn send, files_recv_fn recv, files_log_fn log, const char *peer)
{
    fsess *s = calloc(1, sizeof *s);
    uint8_t *m = malloc(65536);
    char *path = malloc(RMCP_MAX_PATH + 1);
    if (!s || !m || !path) { free(s); free(m); free(path); return; }
    s->ctx = ctx;
    s->send = send;
    s->log = log;
    s->peer = peer;
    s->nroots = roots_get(s->roots, RMCP_F_MAX_ROOTS);
    log("%s: file transfer: %d root(s)", peer, s->nroots);
    for (;;) {
        size_t n;
        uint32_t id, h, len;
        uint64_t off, v;
        rmcp_fopen o;
        const uint8_t *d;
        size_t dl;
        bool ok = true, commit;
        if (!recv(ctx, m, 65536, &n) || n == 0) break;
        if (m[0] != RMCP_F_READ && m[0] != RMCP_F_WRITE && m[0] != RMCP_PING)
            s->nroots = roots_get(s->roots, RMCP_F_MAX_ROOTS);      /* a volume may come or go */
        switch (m[0]) {
        case RMCP_PING:
            ok = rmcp_get_u64(m, n, RMCP_PING, &v) && reply(s, rmcp_put_u64(s->out, sizeof s->out, RMCP_PONG, v));
            break;
        case RMCP_F_ROOTS:
            ok = rmcp_get_id(m, n, RMCP_F_ROOTS, &id) && reply(s, rmcp_put_froots(s->out, sizeof s->out, id, s->roots, s->nroots));
            break;
        case RMCP_F_LIST:
        case RMCP_F_LIST_ALL:
            ok = rmcp_get_fpath(m, n, m[0], &id, path) && do_list(s, id, path, m[0] == RMCP_F_LIST_ALL);
            break;
        case RMCP_F_STAT:
            ok = rmcp_get_fpath(m, n, RMCP_F_STAT, &id, path) && do_stat(s, id, path);
            break;
        case RMCP_F_MKDIR:
            ok = rmcp_get_fpath(m, n, RMCP_F_MKDIR, &id, path) && do_mkdir(s, id, path);
            break;
        case RMCP_F_TRASH:
            ok = rmcp_get_fpath(m, n, RMCP_F_TRASH, &id, path) && do_trash(s, id, path);
            break;
        case RMCP_F_OPEN:
            ok = rmcp_get_fopen(m, n, &id, &o, path) && do_open(s, id, &o, path);
            break;
        case RMCP_F_READ:
            ok = rmcp_get_fread(m, n, &id, &h, &off, &len) && do_read(s, id, h, off, len);
            break;
        case RMCP_F_WRITE:
            ok = rmcp_get_fwrite(m, n, &id, &h, &off, &d, &dl) && do_write(s, id, h, off, d, dl);
            break;
        case RMCP_F_CLOSE:
            ok = rmcp_get_fclose(m, n, &id, &h, &commit) && do_close(s, id, h, commit);
            break;
        case RMCP_BYE:
            ok = false;
            break;
        default:
            log("%s: file transfer: unexpected message type %u: closing", peer, m[0]);
            ok = false;
        }
        if (!ok) break;
    }
    for (int i = 0; i < MAX_HANDLES; i++) handle_drop(s, &s->h[i], true);    /* unfinished files are not kept */
    log("%s: file transfer ended: %ld file(s) received (%.1f MB), %ld sent (%.1f MB), %ld moved to the Trash%s", peer,
        s->files_in, (double)s->bytes_in / 1048576.0, s->files_out, (double)s->bytes_out / 1048576.0, s->trashed,
        s->refused ? ", some paths outside the user's space refused" : "");
    free(path);
    free(m);
    free(s);
}
