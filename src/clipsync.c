/* Windows clipboard <-> Mac pasteboard (see clipsync.h). */
#include "clipsync.h"
#include "clip.h"
#include "img.h"
#include "rmcp.h"
#include <objbase.h>
#include <stdio.h>
#include <wchar.h>

#define FETCH_MS        60000     /* Screen Sharing: waiting for the Mac's pasteboard while an app pastes */
#define FETCH_SRV_MS    20000     /* the server: the rest of a clipboard already on its way (at most ~6 MB) */
#define FETCH_EXIT_MS   2000      /* the same, while remmacc is closing */
#define ECHO_MS         2000      /* Screen Sharing announces the change we just sent: ignore it */
#define DIB_MAX         (48u << 20)   /* bigger bitmaps are not even encoded: their PNG would not fit in 1 MB */

enum { SRC_NONE, SRC_RFB, SRC_SRV };     /* who our delayed formats come from */

/* A Windows clipboard on its way to the Mac: raw copies taken with the clipboard open, turned
   into a message on the worker thread. */
typedef struct push_job {
    bool srv;                     /* for the server (payload handed back to the UI thread) or Screen Sharing (sent there) */
    rfb_client *client;
    wchar_t *text;
    size_t text_bytes;
    u8 *rtf, *html, *png, *dib;   /* html: "HTML Format" as Windows has it */
    size_t rtf_len, html_len, png_len, dib_len;
    u8 *payload;                  /* server: rmcp_clip_build */
    size_t payload_len;
    uint8_t kinds;
    bool ok, image_big;
    char what[48];
} push_job;

static struct {
    HWND owner;
    rfb_client *client;
    srv_session *srv;
    bool enabled;
    DWORD sent_seq;               /* Windows clipboard sequence number already handled */
    DWORD sent_tick;              /* when we last sent to the Mac */
    UINT fmt_exclude, fmt_history, fmt_cloud, fmt_rtf, fmt_png, fmt_html;
    int src;
    uint32_t srv_seq;             /* the Mac clipboard offered by the server */

    /* the Mac's pasteboard, fetched once per change on the first paste */
    u8 *cache;
    size_t cache_len;
    clip_flavor fl[CLIP_MAX_FLAVORS];
    int nfl;                      /* -1 = not fetched */
    u32 *img_px;                  /* decoded image, shared by the PNG and DIB renders */
    int img_w, img_h;

    /* Windows -> Mac */
    HANDLE worker;
    volatile LONG busy;
    bool again;                   /* the clipboard changed while the worker ran */
} s = { .nfl = -1 };

static void cache_free(void)
{
    if (s.cache) { secure_zero(s.cache, s.cache_len); free(s.cache); }
    free(s.img_px);
    s.cache = NULL;
    s.cache_len = 0;
    s.img_px = NULL;
    s.nfl = -1;
}

static void zfree(void *p, size_t n)
{
    if (p) { secure_zero(p, n); free(p); }
}

static void job_free(push_job *j)
{
    if (!j) return;
    zfree(j->text, j->text_bytes);
    zfree(j->rtf, j->rtf_len);
    zfree(j->html, j->html_len);
    zfree(j->png, j->png_len);
    zfree(j->dib, j->dib_len);
    zfree(j->payload, j->payload_len);
    free(j);
}

void clipsync_init(HWND owner)
{
    s.owner = owner;
    s.fmt_exclude = RegisterClipboardFormatW(L"ExcludeClipboardContentFromMonitorProcessing");
    s.fmt_history = RegisterClipboardFormatW(L"CanIncludeInClipboardHistory");
    s.fmt_cloud = RegisterClipboardFormatW(L"CanUploadToCloudClipboard");
    s.fmt_rtf = RegisterClipboardFormatW(L"Rich Text Format");
    s.fmt_png = RegisterClipboardFormatW(L"PNG");
    s.fmt_html = RegisterClipboardFormatW(L"HTML Format");
    AddClipboardFormatListener(owner);
}

/* Waits for the worker thread (it has posted its result, or is about to). */
static void join_worker(void)
{
    if (!s.worker) return;
    WaitForSingleObject(s.worker, INFINITE);
    CloseHandle(s.worker);
    s.worker = NULL;
}

void clipsync_shutdown(void)
{
    if (s.owner) RemoveClipboardFormatListener(s.owner);
    join_worker();
    cache_free();
}

void clipsync_set_client(rfb_client *c)
{
    if (!c) {                     /* the caller stopped the session first: a send in progress fails and returns */
        join_worker();
    }
    s.client = c;
    s.sent_seq = 0;               /* a new session gets the current clipboard */
}

static bool use_srv(void) { return s.srv && srvs_level(s.srv) >= RMCP_LEVEL_STEP3; }

void clipsync_set_server(srv_session *srv)
{
    if (s.srv == srv) return;
    s.srv = srv;
    if (srv) {
        srvs_set_clip(srv, s.enabled);
        s.sent_seq = 0;           /* the current clipboard goes again, now through the server */
    }
}

void clipsync_enable(bool on)
{
    s.enabled = on;
    s.sent_seq = 0;
    if (s.srv) srvs_set_clip(s.srv, on);
}

/* ---- Windows -> Mac --------------------------------------------- */

/* A copy of a clipboard format (clipboard open) of at most max bytes. *too_big when it exists but is bigger. */
static u8 *read_format(UINT fmt, size_t max, size_t *len, bool *too_big)
{
    HANDLE h = fmt ? GetClipboardData(fmt) : NULL;
    const u8 *p;
    u8 *out = NULL;
    size_t n;
    if (too_big) *too_big = false;
    if (!h || !(p = GlobalLock(h))) return NULL;
    n = GlobalSize(h);
    if (n && n <= max && (out = malloc(n))) { memcpy(out, p, n); *len = n; }
    else if (n > max && too_big) *too_big = true;
    GlobalUnlock(h);
    return out;
}

static bool has_image(void)
{
    return (s.fmt_png && IsClipboardFormatAvailable(s.fmt_png)) || IsClipboardFormatAvailable(CF_DIB) ||
           IsClipboardFormatAvailable(CF_DIBV5);
}

static void what_add(push_job *j, const char *w)
{
    size_t l = strlen(j->what);
    snprintf(j->what + l, sizeof j->what - l, "%s%s", l ? " + " : "", w);
}

static DWORD WINAPI worker_proc(void *arg)
{
    push_job *j = arg;
    u8 *utf8 = NULL, *html = NULL, *png = j->png;
    size_t ulen = 0, hlen = 0, png_len = j->png_len, rtf_len = j->rtf_len;
    bool png_ours = false;
    CoInitializeEx(NULL, COINIT_MULTITHREADED);        /* WIC, for the PNG */
    if (j->text) {
        size_t chars = j->text_bytes / sizeof(wchar_t);
        j->text[chars ? chars - 1 : 0] = 0;            /* always terminated, whatever the owner wrote */
        utf8 = clip_text_to_mac(j->text, CLIPSYNC_TEXT_MAX, &ulen);
    }
    while (rtf_len && j->rtf[rtf_len - 1] == 0) rtf_len--;           /* the Windows format is NUL-terminated */
    if (j->html && (html = clip_html_from_cf(j->html, j->html_len, &hlen)) != NULL && hlen > CLIPSYNC_RICH_MAX) {
        zfree(html, hlen);
        html = NULL;
    }
    if (!png && j->dib) {
        png = img_dib_to_png(j->dib, j->dib_len, &png_len);
        png_ours = png != NULL;
    }
    if (png && png_len > CLIPSYNC_IMAGE_MAX) {
        j->image_big = true;
        if (png_ours) zfree(png, png_len);
        png = NULL;
        png_ours = false;
    }
    if (j->srv) {
        rmcp_clip_item it[RMCP_CLIP_MAX_ITEMS];
        int n = 0;
#define ADD(d, l, k, w) if ((d) && (l)) { it[n].kind = (k); it[n].data = (d); it[n].len = (uint32_t)(l); n++; j->kinds |= 1 << (k); what_add(j, w); }
        ADD(utf8, ulen, RMCP_CLIP_TEXT, "text")
        ADD(j->rtf, rtf_len, RMCP_CLIP_RTF, "RTF")
        ADD(html, hlen, RMCP_CLIP_HTML, "HTML")
        ADD(png, png_len, RMCP_CLIP_PNG, "image")
#undef ADD
        if (n > 0 && (j->payload = malloc(rmcp_clip_size(it, n))) != NULL) {
            j->payload_len = rmcp_clip_build(j->payload, rmcp_clip_size(it, n), it, n);
            j->ok = j->payload_len > 0;
        }
    } else {                                           /* Screen Sharing: text, RTF, PNG in Apple's archive */
        clip_flavor fl[3];
        int n = 0;
        size_t alen = 0;
        u8 *archive;
        if (utf8) { strcpy(fl[n].uti, CLIP_UTI_TEXT); fl[n].data = utf8; fl[n].len = (u32)ulen; n++; what_add(j, "text"); }
        if (j->rtf && rtf_len) { strcpy(fl[n].uti, CLIP_UTI_RTF); fl[n].data = j->rtf; fl[n].len = (u32)rtf_len; n++; what_add(j, "RTF"); }
        if (png) { strcpy(fl[n].uti, CLIP_UTI_PNG); fl[n].data = png; fl[n].len = (u32)png_len; n++; what_add(j, "image"); }
        if (n > 0 && (archive = clip_build(fl, n, &alen)) != NULL) {
            j->ok = rfb_clip_send(j->client, archive, alen);
            j->payload_len = alen;
            zfree(archive, alen);
        }
    }
    zfree(utf8, ulen);
    zfree(html, hlen);
    if (png_ours) zfree(png, png_len);
    CoUninitialize();
    PostMessageW(s.owner, WM_APP_CLIPSENT, 0, (LPARAM)j);
    return 0;
}

bool clipsync_push(bool force)
{
    DWORD seq = GetClipboardSequenceNumber();
    bool srv = use_srv(), big = false;
    push_job *j;
    size_t len = 0;
    if (!s.enabled || (!srv && !s.client)) return true;
    if (s.busy) { s.again = true; return true; }
    if (!force && seq == s.sent_seq) return true;
    if (GetClipboardOwner() == s.owner) { s.sent_seq = seq; return true; }      /* the Mac's own data */
    if (s.fmt_exclude && IsClipboardFormatAvailable(s.fmt_exclude)) {
        s.sent_seq = seq;
        LOG("clip: Windows clipboard marked private by its owner: not sent");
        return true;
    }
    if (!IsClipboardFormatAvailable(CF_UNICODETEXT) && !has_image()) { s.sent_seq = seq; return true; }
    if (!(j = calloc(1, sizeof *j))) return true;
    if (!OpenClipboard(s.owner)) { free(j); return false; }          /* busy: try again shortly */
    j->srv = srv;
    j->client = s.client;
    if ((j->text = (wchar_t *)read_format(CF_UNICODETEXT, (CLIPSYNC_TEXT_MAX + 1) * sizeof(wchar_t), &len, NULL)) != NULL)
        j->text_bytes = len;
    if ((j->rtf = read_format(s.fmt_rtf, CLIPSYNC_RICH_MAX, &len, NULL)) != NULL) j->rtf_len = len;
    if (srv && (j->html = read_format(s.fmt_html, CLIPSYNC_RICH_MAX + 4096, &len, NULL)) != NULL) j->html_len = len;
    if (s.fmt_png && IsClipboardFormatAvailable(s.fmt_png)) {
        if ((j->png = read_format(s.fmt_png, CLIPSYNC_IMAGE_MAX, &len, &big)) != NULL) j->png_len = len;
    } else if (IsClipboardFormatAvailable(CF_DIBV5) || IsClipboardFormatAvailable(CF_DIB)) {
        if ((j->dib = read_format(IsClipboardFormatAvailable(CF_DIBV5) ? CF_DIBV5 : CF_DIB, DIB_MAX, &len, &big)) != NULL) j->dib_len = len;
    }
    CloseClipboard();
    s.sent_seq = seq;
    if (big) PostMessageW(s.owner, WM_APP_CLIPBIG, 1, 0);
    if (!j->text && !j->png && !j->dib) {
        if (!big) LOG("clip: Windows clipboard not sent (empty or over the limits)");
        job_free(j);
        return true;
    }
    InterlockedExchange(&s.busy, 1);
    join_worker();
    if (!(s.worker = CreateThread(NULL, 0, worker_proc, j, 0, NULL))) {
        InterlockedExchange(&s.busy, 0);
        job_free(j);
        s.sent_seq = 0;
        return false;
    }
    return true;
}

bool clipsync_sent(WPARAM wp, LPARAM lp)
{
    push_job *j = (push_job *)lp;
    bool ok, retry = false;
    (void)wp;
    join_worker();
    InterlockedExchange(&s.busy, 0);
    if (!j) return true;
    if (j->image_big) PostMessageW(s.owner, WM_APP_CLIPBIG, 1, 0);
    if (j->srv) ok = j->ok && use_srv() && srvs_clip_send(s.srv, j->payload, j->payload_len, j->kinds);
    else ok = j->ok;
    if (ok) {
        s.sent_tick = GetTickCount();
        LOG("clip: Windows %s sent to the Mac (%zu bytes%s)", j->what, j->payload_len, j->srv ? ", through the server" : "");
    } else {
        s.sent_seq = 0;           /* not sent (the session was not up): tried again shortly, and at the next activation */
        retry = j->what[0] != 0;
        LOG("clip: Windows clipboard not sent%s", retry ? " (connection)" : " (nothing within the limits)");
    }
    job_free(j);
    if (s.again) {
        s.again = false;
        if (!clipsync_push(false)) retry = true;
    }
    return !retry;
}

/* ---- Mac -> Windows --------------------------------------------- */

/* Small DWORD formats that keep the Mac's data out of clipboard history and cloud sync. */
static void set_dword_format(UINT fmt, DWORD v)
{
    HGLOBAL h;
    DWORD *p;
    if (!fmt || !(h = GlobalAlloc(GMEM_MOVEABLE, sizeof v))) return;
    if ((p = GlobalLock(h)) != NULL) { *p = v; GlobalUnlock(h); }
    if (!p || !SetClipboardData(fmt, h)) GlobalFree(h);
}

void clipsync_mac_changed(void)
{
    if (!s.enabled || !s.client) return;
    if (use_srv()) return;                               /* the server carries the clipboard: Screen Sharing's is the same change */
    if (GetTickCount() - s.sent_tick < ECHO_MS) { LOG("clip: Mac change right after ours: ignored"); return; }
    if (!OpenClipboard(s.owner)) return;
    EmptyClipboard();                                    /* WM_DESTROYCLIPBOARD frees the old cache */
    cache_free();
    s.src = SRC_RFB;
    /* delayed: nothing travels until an application pastes one of these */
    SetClipboardData(CF_UNICODETEXT, NULL);
    if (s.fmt_rtf) SetClipboardData(s.fmt_rtf, NULL);
    if (s.fmt_png) SetClipboardData(s.fmt_png, NULL);
    SetClipboardData(CF_DIB, NULL);
    set_dword_format(s.fmt_history, 0);
    set_dword_format(s.fmt_cloud, 0);
    CloseClipboard();
    s.sent_seq = GetClipboardSequenceNumber();          /* our own change: nothing to send back */
    LOG("clip: the Mac's pasteboard changed: offered to Windows (fetched on paste)");
}

void clipsync_srv_changed(void)
{
    uint32_t seq;
    uint8_t kinds;
    if (!s.enabled || !use_srv() || !srvs_clip_offer(s.srv, &seq, &kinds)) return;
    if (!OpenClipboard(s.owner)) return;
    EmptyClipboard();
    cache_free();
    s.src = SRC_SRV;
    s.srv_seq = seq;
    /* only what the Mac has; the data is already on its way */
    if (kinds & (1 << RMCP_CLIP_TEXT)) SetClipboardData(CF_UNICODETEXT, NULL);
    if ((kinds & (1 << RMCP_CLIP_RTF | 1 << RMCP_CLIP_TEXT)) && s.fmt_rtf) SetClipboardData(s.fmt_rtf, NULL);
    if ((kinds & (1 << RMCP_CLIP_HTML)) && s.fmt_html) SetClipboardData(s.fmt_html, NULL);
    if (kinds & (1 << RMCP_CLIP_PNG)) {
        if (s.fmt_png) SetClipboardData(s.fmt_png, NULL);
        SetClipboardData(CF_DIB, NULL);
    }
    set_dword_format(s.fmt_history, 0);
    set_dword_format(s.fmt_cloud, 0);
    CloseClipboard();
    s.sent_seq = GetClipboardSequenceNumber();
    LOG("clip: the Mac's pasteboard changed (through the server, kinds 0x%02x): offered to Windows", kinds);
}

static const char *uti_of(uint8_t kind)
{
    switch (kind) {
    case RMCP_CLIP_TEXT: return CLIP_UTI_TEXT;
    case RMCP_CLIP_RTF: return CLIP_UTI_RTF;
    case RMCP_CLIP_HTML: return CLIP_UTI_HTML;
    default: return CLIP_UTI_PNG;
    }
}

static bool ensure_cache(DWORD timeout_ms)
{
    if (s.nfl >= 0) return true;
    if (s.src == SRC_SRV) {
        u8 *data = NULL;
        size_t len = 0;
        rmcp_clip_item it[RMCP_CLIP_MAX_ITEMS];
        int n;
        if (!use_srv() || !srvs_clip_wait(s.srv, s.srv_seq, timeout_ms, &data, &len)) {
            LOG("clip: the Mac's clipboard did not arrive from the server");
            s.nfl = 0;
            return false;
        }
        n = rmcp_clip_parse(data, len, it);
        s.cache = data;
        s.cache_len = len;
        s.nfl = 0;
        for (int i = 0; i < n; i++) {
            strcpy(s.fl[s.nfl].uti, uti_of(it[i].kind));
            s.fl[s.nfl].data = it[i].data;
            s.fl[s.nfl].len = it[i].len;
            s.nfl++;
        }
        if (n < 0) LOG("clip: malformed clipboard from the server (%zu bytes)", len);
        return true;
    }
    {
        int r;
        if (!s.client) return false;
        r = rfb_clip_fetch(s.client, timeout_ms, &s.cache, &s.cache_len);
        if (r != RFB_CLIP_OK) {
            LOG("clip: the Mac's pasteboard was not received (%s)",
                r == RFB_CLIP_TIMEOUT ? "timeout" : r == RFB_CLIP_TOO_BIG ? "over the limit" : "failed");
            s.cache = NULL;
            s.nfl = 0;                                   /* do not ask again for this change */
            if (r == RFB_CLIP_TOO_BIG) PostMessageW(s.owner, WM_APP_CLIPBIG, 0, 0);
            return false;
        }
        s.nfl = clip_parse(s.cache, s.cache_len, s.fl, CLIP_MAX_FLAVORS);
        if (s.nfl < 0) { LOG("clip: malformed pasteboard archive (%zu bytes)", s.cache_len); s.nfl = 0; }
    }
    for (int i = 0; i < s.nfl && log_enabled(); i++) {
        /*
         * The archive's structure, never its content: Monterey ignores the archives we send (2026-12-08,
         * no "pasteboard changed" after any of them), and its own archives show what it expects.
         * Alias names are type names; only the length of their values is logged.
         */
        char al[384] = "";
        size_t o = 0;
        const u8 *p = s.fl[i].alias_p, *end = p + s.fl[i].alias_len;
        for (u32 a = 0; a < s.fl[i].aliases && p && end - p >= 4 && o < sizeof al - 1; a++) {
            u32 k = rd32(p), v;
            if ((size_t)(end - p - 4) < k + 4) break;
            v = rd32(p + 4 + k);
            if ((size_t)(end - p - 8 - k) < v) break;
            const char *key = (const char *)p + 4, *val = (const char *)p + 8 + k;
            bool show = v <= 48;                     /* type names only: these four keys, printable */
            for (u32 b = 0; show && b < v; b++) show = val[b] >= 0x20 && val[b] < 0x7f;
            show = show && ((k == 16 && !memcmp(key, "com.apple.ostype", 16)) ||
                            (k == 16 && !memcmp(key, "public.mime-type", 16)) ||
                            (k == 23 && !memcmp(key, "com.apple.nspboard-type", 23)) ||
                            (k == 25 && !memcmp(key, "public.filename-extension", 25)));
            if (show)
                o += (size_t)snprintf(al + o, sizeof al - o, "%s%.*s=\"%.*s\"", a ? ", " : "", (int)MIN(k, 48u), key,
                                      (int)v, val);
            else
                o += (size_t)snprintf(al + o, sizeof al - o, "%s%.*s=(%u bytes)", a ? ", " : "", (int)MIN(k, 48u),
                                      key, v);
            p += 8 + k + v;
        }
        LOG("clip: Mac flavour %s, %u bytes, reserved 0x%08x, %u aliases%s%s", s.fl[i].uti, s.fl[i].len,
            s.fl[i].reserved, s.fl[i].aliases, al[0] ? ": " : "", al);
    }
    return true;
}

static void put_global(UINT fmt, const void *data, size_t len)
{
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, len);
    void *p;
    if (!h) return;
    if ((p = GlobalLock(h)) != NULL) { memcpy(p, data, len); GlobalUnlock(h); }
    if (!p || !SetClipboardData(fmt, h)) GlobalFree(h);
}

static wchar_t *mac_text(void)
{
    const clip_flavor *t = clip_find(s.fl, s.nfl, CLIP_UTI_TEXT);
    return t ? clip_text_from_mac(t->data, t->len, CLIPSYNC_TEXT_MAX) : NULL;
}

/* The Mac's image (PNG, or TIFF and the like) decoded once to BGRA. */
static bool mac_image(void)
{
    const clip_flavor *f;
    if (s.img_px) return true;
    if (!(f = clip_find(s.fl, s.nfl, CLIP_UTI_PNG)) && !(f = clip_find(s.fl, s.nfl, CLIP_UTI_TIFF))) return false;
    return img_decode(f->data, f->len, &s.img_px, &s.img_w, &s.img_h);
}

static void render(UINT fmt)
{
    if (!fmt) return;
    if (fmt == CF_UNICODETEXT) {
        wchar_t *w = mac_text();
        if (w) {
            size_t bytes = (wcslen(w) + 1) * sizeof *w;
            put_global(CF_UNICODETEXT, w, bytes);
            secure_zero(w, bytes);
            free(w);
        }
    } else if (fmt == s.fmt_rtf) {
        const clip_flavor *r = clip_find(s.fl, s.nfl, CLIP_UTI_RTF);
        if (r && r->len <= CLIPSYNC_RICH_MAX * 4) {
            u8 *z = malloc((size_t)r->len + 1);          /* Windows wants it NUL-terminated */
            if (z) { memcpy(z, r->data, r->len); z[r->len] = 0; put_global(fmt, z, (size_t)r->len + 1); free(z); }
        } else {
            wchar_t *w = mac_text();                     /* plain text only: a minimal RTF of it */
            size_t len = 0;
            char *rtf = w ? clip_rtf_from_text(w, CLIPSYNC_RICH_MAX * 4, &len) : NULL;
            if (rtf) put_global(fmt, rtf, len + 1);
            free(rtf);
            if (w) { secure_zero(w, wcslen(w) * sizeof *w); free(w); }
        }
    } else if (fmt == s.fmt_html) {
        const clip_flavor *h = clip_find(s.fl, s.nfl, CLIP_UTI_HTML);
        size_t len = 0;
        char *cf = h ? clip_html_to_cf(h->data, h->len, &len) : NULL;
        if (cf) { put_global(fmt, cf, len + 1); free(cf); }
    } else if (fmt == s.fmt_png) {
        const clip_flavor *p = clip_find(s.fl, s.nfl, CLIP_UTI_PNG);
        if (p) put_global(fmt, p->data, p->len);         /* the Mac's own PNG, untouched */
        else if (mac_image()) {
            size_t len = 0;
            u8 *png = img_encode_png(s.img_px, s.img_w, s.img_h, &len);
            if (png) { put_global(fmt, png, len); free(png); }
        }
    } else if (fmt == CF_DIB) {
        HGLOBAL h;
        if (mac_image() && (h = img_to_dib(s.img_px, s.img_w, s.img_h)) != NULL && !SetClipboardData(CF_DIB, h))
            GlobalFree(h);
    }
}

void clipsync_render(UINT format)
{
    if (ensure_cache(s.src == SRC_SRV ? FETCH_SRV_MS : FETCH_MS)) render(format);
}

void clipsync_render_all(void)
{
    if (!OpenClipboard(s.owner)) return;
    if (GetClipboardOwner() == s.owner && ensure_cache(FETCH_EXIT_MS)) {
        render(CF_UNICODETEXT);
        render(s.fmt_rtf);
        render(s.fmt_html);
        render(s.fmt_png);
        render(CF_DIB);
    }
    CloseClipboard();
}

void clipsync_destroyed(void) { cache_free(); }
