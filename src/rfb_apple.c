/*
 * Apple Screen Sharing dialect (RFB 3.889): encrypted record layer, display layout and
 * selection, server-side scaling, push updates, Apple pseudo-encodings and messages.
 * Byte layouts follow the public reverse engineering in docs/PROTOCOL.md.
 */
#include "rfb_internal.h"
#include "crypto.h"
#include "clip.h"
#include <stdio.h>

#define APPLE_MSG_SCALING      0x08
#define APPLE_MSG_AUTOUPDATE   0x09
#define APPLE_MSG_SETMODE      0x0a
#define APPLE_MSG_SETDISPLAY   0x0d
#define APPLE_MSG_ENCRYPTION   0x12
#define APPLE_MSG_MISCSTATUS   0x14
#define APPLE_MSG_AUTOPASTE    0x15
#define APPLE_MSG_PASTEBOARD   0x1f
#define APPLE_MSG_VIEWERINFO   0x21

/* ViewerInfo: "application class 1, id 2, version 6.1.0, OS 26.6.2" + capability bitmap. */
static const u8 k_viewer_info[66] = {
    APPLE_MSG_VIEWERINFO, 0x00, 0x00, 62,
    0x00, 0x01,                     /* application class 1 */
    0x00, 0x00, 0x00, 0x02,         /* id 2 */
    0, 0, 0, 6, 0, 0, 0, 1, 0, 0, 0, 0,     /* version 6.1.0 */
    0, 0, 0, 26, 0, 0, 0, 6, 0, 0, 0, 2,    /* OS 26.6.2 */
    0xB0, 0x00, 0x0C, 0x03, 0x90, 0x00, 0x00, 0x00, 0x00, 0x00, 0x40, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};

static double rd_f64(const u8 *p)
{
    u64 v = 0;
    double d;
    for (int i = 0; i < 8; i++) v = (v << 8) | p[i];
    memcpy(&d, &v, 8);
    return d;
}

static void wr_f64(u8 *p, double d)
{
    u64 v;
    memcpy(&v, &d, 8);
    for (int i = 7; i >= 0; i--) { p[i] = (u8)v; v >>= 8; }
}

static int rd_i16(const u8 *p) { return (int)(int16_t)rd16(p); }

/* ---------- encryption start-up ---------- */

bool apple_start_encryption(rfb_client *c)
{
    u8 m[66 + 4 + 8 + 12 + 8], *p = m, body[36], key[16], iv[16];
    bool ok;

    if (!c->have_wrap_key) return rfb_fail(c, "Chiave di sessione non disponibile (serve l'autenticazione macOS)");

    memcpy(p, k_viewer_info, sizeof k_viewer_info); p += sizeof k_viewer_info;
    /* SetMode: control (or observe) */
    p[0] = APPLE_MSG_SETMODE; p[1] = 0; p[2] = 0; p[3] = c->cfg.view_only ? 0 : 1; p += 4;
    /* AutoPasteboard: start (clipboard messages are skipped until the clipboard phase) */
    { static const u8 a[8] = { APPLE_MSG_AUTOPASTE, 0, 0, 1, 0, 0, 0, 0 }; memcpy(p, a, 8); p += 8; }
    /* SetEncryption, command 1 and command 2 */
    { static const u8 e1[12] = { APPLE_MSG_ENCRYPTION, 0, 0, 1, 0, 1, 0, 1, 0, 0, 0, 1 }; memcpy(p, e1, 12); p += 12; }
    { static const u8 e2[8] = { APPLE_MSG_ENCRYPTION, 0, 0, 2, 0, 1, 0, 0 }; memcpy(p, e2, 8); p += 8; }
    if (!rfb_write(c, m, (size_t)(p - m))) return false;
    LOG("apple: prelude sent (ViewerInfo, SetMode, AutoPasteboard, SetEncryption)");

    /* Wait for the session key: FramebufferUpdate with one 1103 rect. */
    for (;;) {
        u8 t, h[12];
        if (!rfb_read(c, &t, 1)) return false;
        if (t == 2) continue;                                  /* Bell */
        if (t == APPLE_MSG_MISCSTATUS) {
            u8 mh[3];
            if (!rfb_read(c, mh, 3) || !rfb_skip(c, rd16(mh + 1))) return false;
            continue;
        }
        if (t != 0) return rfb_fail(c, "Il Mac ha inviato il messaggio %u prima di attivare la cifratura", t);
        if (!rfb_read(c, h, 3)) return false;
        if (rd16(h + 1) == 0) continue;
        if (rd16(h + 1) != 1) return rfb_fail(c, "Aggiornamento inatteso prima della cifratura");
        if (!rfb_read(c, h, 12)) return false;
        if ((i32)rd32(h + 8) != RFB_ENC_APPLE_REKEY)
            return rfb_fail(c, "Encoding %d inatteso prima della cifratura", (int)(i32)rd32(h + 8));
        if (!rfb_read(c, body, sizeof body)) return false;
        break;
    }
    ok = crypto_aes128_ecb_decrypt(c->wrap_key, body + 4, key, 16) &&
         crypto_aes128_ecb_decrypt(c->wrap_key, body + 20, iv, 16) &&
         net_enable_records(&c->conn, key, iv);
    LOG("apple: session key generation %u, record layer %s", rd32(body), ok ? "active" : "FAILED");
    secure_zero(key, sizeof key);
    secure_zero(iv, sizeof iv);
    secure_zero(body, sizeof body);
    secure_zero(c->wrap_key, sizeof c->wrap_key);
    c->have_wrap_key = false;
    if (!ok) return rfb_fail(c, "Attivazione del canale cifrato fallita");
    return true;
}

/* ---------- client messages ---------- */

bool apple_send_scaling(rfb_client *c, double factor)
{
    u8 m[10];
    if (!(factor > 0 && factor <= 1)) factor = 1;
    if (c->no_server_scale) factor = 1;
    m[0] = APPLE_MSG_SCALING;
    m[1] = 0;
    wr_f64(m + 2, factor);
    LOG("apple: SetServerScaling %.3f", factor);
    c->scale_sent_ms = rfb_now_ms();
    return net_write(&c->conn, m, sizeof m);
}

/*
 * Protocol thread. 2026-12-11, Monterey at scale 0.8: the same layout every ~1.6 s, each followed
 * within 40-100 ms by an all-black full-screen frame (the black flashes), and empty Raw rects. The
 * whole-screen churn also sent the flow controller into focus mode, so the password field at the
 * lock screen updated every 1.5 s. At 1.0 Monterey does none of it: ask for 1.0 and let the PC scale.
 */
void apple_scaling_broken(rfb_client *c, const char *why)
{
    if (InterlockedExchange(&c->no_server_scale, 1)) return;
    LOG("apple: Mac-side scaling misbehaves (%s): 1.0 from now on, the PC scales the picture", why);
    c->cfg.server_scale = 1;
    if (apple_send_scaling(c, 1)) flow_note_scale(c, 1);
}

bool apple_send_set_display(rfb_client *c, u32 id)
{
    u8 m[8] = { APPLE_MSG_SETDISPLAY, 0, 0, 0 };
    wr32(m + 4, id);
    LOG("apple: SetDisplay id=%u", id);
    return net_write(&c->conn, m, sizeof m);
}

/* UI thread: show another display. The Mac answers with a new layout, which sets the crop. */
void rfb_select_display(rfb_client *c, u32 id)
{
    u8 m[8] = { APPLE_MSG_SETDISPLAY, 0, 0, 0 };
    if (!c) return;
    if (id == 0) {      /* main display */
        AcquireSRWLockShared(&c->fb_lock);
        for (int i = 0; i < c->ndisp_snap; i++)
            if (c->disp_snap[i].main) id = c->disp_snap[i].id;
        ReleaseSRWLockShared(&c->fb_lock);
        InterlockedExchange(&c->want_display, 0);
    } else {
        InterlockedExchange(&c->want_display, (LONG)id);
    }
    if (!id || !c->apple) return;
    wr32(m + 4, id);
    LOG("apple: SetDisplay id=%u (user choice)", id);
    rfb_send_gated(c, m, sizeof m);
}

int rfb_get_displays(rfb_client *c, rfb_display_info *out, int max, u32 *shown)
{
    int n;
    if (!c) return 0;
    AcquireSRWLockShared(&c->fb_lock);
    n = MIN(max, c->ndisp_snap);
    if (n > 0) memcpy(out, c->disp_snap, (size_t)n * sizeof *out);
    if (shown) *shown = c->disp_shown;
    ReleaseSRWLockShared(&c->fb_lock);
    return n;
}

/* AutoFBU: the Mac pushes changes inside r at most every interval_us (called by the flow controller). */
bool apple_arm_pushes(rfb_client *c, u32 interval_us, rect_t r)
{
    u8 m[16];
    m[0] = APPLE_MSG_AUTOUPDATE;
    m[1] = 0;
    wr16(m + 2, 1);
    wr32(m + 4, interval_us);
    wr16(m + 8, (u16)r.x);
    wr16(m + 10, (u16)r.y);
    wr16(m + 12, (u16)r.w);
    wr16(m + 14, (u16)r.h);
    LOG("apple: push updates every %u us on %dx%d at %d,%d", interval_us, r.w, r.h, r.x, r.y);
    return net_write(&c->conn, m, sizeof m);
}

bool apple_send_encodings(rfb_client *c)
{
    static const i32 k_apple_pseudo[] = {
        RFB_ENC_CURSOR, RFB_ENC_APPLE_CURSORPOS, RFB_ENC_DESKTOPSIZE, RFB_ENC_APPLE_DISPLAYINFO,
        RFB_ENC_APPLE_LAYOUT, RFB_ENC_APPLE_KEYSYMS, RFB_ENC_APPLE_KBSOURCE, RFB_ENC_APPLE_DEVICEINFO,
        RFB_ENC_APPLE_REKEY, RFB_ENC_LASTRECT,
    };
    static const i32 k_adaptive[] = { RFB_ENC_APPLE_ADAPTIVE, RFB_ENC_APPLE_THOUSANDS, RFB_ENC_ZRLE, RFB_ENC_ZLIB, RFB_ENC_RAW };
    static const i32 k_thousands[] = { RFB_ENC_APPLE_THOUSANDS, RFB_ENC_ZRLE, RFB_ENC_ZLIB, RFB_ENC_RAW };
    static const i32 k_full[] = { RFB_ENC_ZRLE, RFB_ENC_ZLIB, RFB_ENC_RAW };
    i32 list[8 + ARRAY_LEN(k_apple_pseudo)];
    u8 m[4 + 4 * ARRAY_LEN(list)];
    int n = 0;

    {
        const i32 *px = c->cfg.quality == RFB_QUALITY_FULL ? k_full
                      : c->cfg.quality == RFB_QUALITY_THOUSANDS ? k_thousands : k_adaptive;
        size_t np = c->cfg.quality == RFB_QUALITY_FULL ? ARRAY_LEN(k_full)
                  : c->cfg.quality == RFB_QUALITY_THOUSANDS ? ARRAY_LEN(k_thousands) : ARRAY_LEN(k_adaptive);
        for (size_t i = 0; i < np; i++) list[n++] = px[i];
    }
    for (size_t i = 0; i < ARRAY_LEN(k_apple_pseudo); i++) {
        bool have = false;
        for (int j = 0; j < n; j++) have |= list[j] == k_apple_pseudo[i];
        if (!have) list[n++] = k_apple_pseudo[i];
    }
    m[0] = 2; m[1] = 0;
    wr16(m + 2, (u16)n);
    for (int i = 0; i < n; i++) wr32(m + 4 + 4 * i, (u32)list[i]);
    LOG("apple: SetEncodings quality=%d (%d encodings, first %d)", c->cfg.quality, n, (int)list[0]);
    return rfb_write(c, m, 4 + 4 * (size_t)n);
}

bool apple_send_encodings_and_init(rfb_client *c)
{
    if (!apple_send_encodings(c)) return false;
    if (c->cfg.server_scale < 1 && !apple_send_scaling(c, c->cfg.server_scale)) return false;
    return rfb_send_update_request(c, false) || rfb_fail(c, "Invio richiesta fallito");
}

/* ---------- display layout ---------- */

static const rfb_display *find_display(const rfb_client *c, u32 id)
{
    for (int i = 0; i < c->ndisplays; i++)
        if (c->displays[i].id == id) return &c->displays[i];
    return NULL;
}

static const rfb_display *desired_display(const rfb_client *c)
{
    u32 id = (u32)c->want_display;
    const rfb_display *d = id ? find_display(c, id) : NULL;
    if (d) return d;
    for (int i = 0; i < c->ndisplays; i++)
        if (c->displays[i].flags & RFB_DISPLAY_MAIN) return &c->displays[i];
    return c->ndisplays ? &c->displays[0] : NULL;
}

/*
 * Experiment (2026-11-22): on the M4, sessions with Mac-side scaling set at the lock screen stall
 * at the unlock (5 of 5), sessions at 100% do not (2 of 2). The unlock shows up as a new layout
 * a few seconds after 0x0b (cursor hidden while the password is typed). Tell the new agent
 * about the scaling again, once, right then.
 */
static bool rescale_after_unlock(rfb_client *c)
{
    if (c->cfg.server_scale < 1 && c->cursor_hidden_ms > 0 && rfb_now_ms() - c->cursor_hidden_ms < 15000) {
        c->cursor_hidden_ms = 0;
        LOG("apple: layout right after a hidden cursor (unlock?): scaling sent again");
        if (!apple_send_scaling(c, c->cfg.server_scale)) return false;
    }
    return true;
}

/* *changed: false when the layout is the one in use (Monterey repeats it every ~1.6 s). */
static bool parse_layout(rfb_client *c, const u8 *p, size_t len, bool *changed)
{
    int fbw, fbh, count;
    u32 cur;
    const rfb_display *want;
    char summary[256];
    u8 sig[sizeof c->layout_sig];
    size_t siglen = 0;

    *changed = true;

    if (len < 0x14) return rfb_fail(c, "Layout schermi troppo corto");
    fbw = rd16(p + 6);
    fbh = rd16(p + 8);
    cur = rd32(p + 10);
    count = rd16(p + 18);
    {   /* 2026-12-11: does a Monterey layout carry more than its displays? (it precedes every desync) */
        static int odd;
        if (len != 0x14 + (size_t)count * 0x38 && odd++ < 10)
            LOG("apple: layout of %zu bytes for %d display(s) (expected %zu)", len, count, 0x14 + (size_t)count * 0x38);
    }
    if (count < 1 || count > RFB_MAX_DISPLAYS || 0x14 + (size_t)count * 0x38 > len)
        return rfb_fail(c, "Layout schermi non valido (%d schermi, %zu byte)", count, len);

    /*
     * The same layout again: nothing to do. Monterey with Mac-side scaling sends it every ~1.6 s
     * (2026-12-11, login window and desktop); taken as new, each one re-armed the pushes and asked
     * for the whole screen (~114 KB), so keys waited 0.4-1.4 s behind full repaints. Compared: the
     * picture size, the current display, each display's density, scale, id, rect and flags, and the
     * display the user picked.
     */
    memcpy(sig, p + 6, 8);
    memcpy(sig + 8, p + 18, 2);
    wr32(sig + 10, (u32)c->want_display);
    siglen = 14;
    for (int i = 0; i < count; i++) {
        const u8 *r = p + 0x14 + (size_t)i * 0x38;
        memcpy(sig + siglen, r, 20);
        memcpy(sig + siglen + 20, r + 28, 12);
        siglen += 32;
    }
    /* Not right after a hidden cursor: an unlock can bring the same layout from a new agent, which
       needs its pushes armed again (see rescale_after_unlock). */
    double now = rfb_now_ms(), last = c->layout_ms;
    c->layout_ms = now;
    if (siglen == c->layout_sig_len && !memcmp(sig, c->layout_sig, siglen) &&
        !(c->cursor_hidden_ms > 0 && now - c->cursor_hidden_ms < 15000)) {
        *changed = false;
        /*
         * Only unprompted repeats say the scaling is broken: Monterey's come alone, every ~1.6 s.
         * A slow Mac answers each SetServerScaling the watchdog sent again with one layout, all at
         * once when it catches up (macOS 15 on a remote link, 2026-12-13): not a fault.
         */
        if (now - last >= 1000 && now - c->scale_sent_ms >= 2000 && ++c->layout_idle_same >= 3 &&
            c->cfg.server_scale < 1)
            apple_scaling_broken(c, "the same layout again and again, unprompted");
        if (c->layout_same++ < 3 || c->layout_same % 100 == 0)
            LOG("apple: the same layout again (%u this session): pushes armed again, changes only", c->layout_same);
        flow_on_same_layout(c);
        return rescale_after_unlock(c);
    }
    memcpy(c->layout_sig, sig, siglen);
    c->layout_sig_len = siglen;

    c->ndisplays = 0;
    for (int i = 0; i < count; i++) {
        const u8 *r = p + 0x14 + (size_t)i * 0x38;
        rfb_display *d = &c->displays[c->ndisplays];
        d->density = rd_f64(r);
        d->scale = rd_f64(r + 8);
        d->id = rd32(r + 16);
        d->px_top = rd_i16(r + 28);
        d->px_left = rd_i16(r + 30);
        d->px_bottom = rd_i16(r + 32);
        d->px_right = rd_i16(r + 34);
        d->flags = rd32(r + 36);
        if (!(d->scale > 0 && d->scale <= 1)) d->scale = 1;
        LOG("apple: display id=%u %s%s pixels %d,%d-%d,%d density %.2f scale %.3f", d->id,
            (d->flags & RFB_DISPLAY_MAIN) ? "[main]" : "", (d->flags & RFB_DISPLAY_MIRROR) ? "[mirror]" : "",
            d->px_left, d->px_top, d->px_right, d->px_bottom, d->density, d->scale);
        if (d->px_right <= d->px_left || d->px_bottom <= d->px_top) continue;
        c->ndisplays++;
    }
    c->current_display = cur;
    LOG("apple: layout framebuffer %dx%d, current display %s%u", fbw, fbh,
        cur == RFB_DISPLAY_ALL ? "ALL/" : "", cur);
    if (fbw > 0 && fbh > 0 && !rfb_resize_fb(c, fbw, fbh)) return false;
    if (!rescale_after_unlock(c)) return false;

    want = desired_display(c);
    if (!want) return true;
    InterlockedExchange(&c->ptr_scale_milli, (LONG)(want->scale * 1000.0 + 0.5));

    /* Snapshot for the UI's display picker. */
    AcquireSRWLockExclusive(&c->fb_lock);
    c->ndisp_snap = 0;
    for (int i = 0; i < c->ndisplays; i++) {
        const rfb_display *d = &c->displays[i];
        c->disp_snap[c->ndisp_snap++] = (rfb_display_info){ d->id, (d->flags & RFB_DISPLAY_MAIN) != 0,
                                                            d->px_right - d->px_left, d->px_bottom - d->px_top, d->scale,
                                                            d->density };
    }
    c->disp_shown = want->id;
    ReleaseSRWLockExclusive(&c->fb_lock);

    if (c->ndisplays > 1 && cur != want->id) {
        /* Ask the Mac to encode only the wanted display (once per target). */
        if (c->requested_display != want->id) {
            c->requested_display = want->id;
            if (!apple_send_set_display(c, want->id)) return false;
        }
        if (cur == RFB_DISPLAY_ALL) {
            /* Until (or unless) the Mac switches, show only the wanted display's region. */
            int minx = want->px_left, miny = want->px_top, maxx = want->px_right, maxy = want->px_bottom;
            double sx, sy;
            for (int i = 0; i < c->ndisplays; i++) {
                const rfb_display *d = &c->displays[i];
                minx = MIN(minx, d->px_left); miny = MIN(miny, d->px_top);
                maxx = MAX(maxx, d->px_right); maxy = MAX(maxy, d->px_bottom);
            }
            sx = (double)c->fb_w / MAX(1, maxx - minx);
            sy = (double)c->fb_h / MAX(1, maxy - miny);
            rfb_set_crop(c, (rect_t){ (int)((want->px_left - minx) * sx + 0.5), (int)((want->px_top - miny) * sy + 0.5),
                                      (int)((want->px_right - want->px_left) * sx + 0.5),
                                      (int)((want->px_bottom - want->px_top) * sy + 0.5) });
        } else {
            rfb_set_crop(c, (rect_t){ 0, 0, c->fb_w, c->fb_h });
        }
    } else {
        rfb_set_crop(c, (rect_t){ 0, 0, c->fb_w, c->fb_h });
    }

    snprintf(summary, sizeof summary, "%s %d×%d%s", (want->flags & RFB_DISPLAY_MAIN) ? "Schermo principale" : "Schermo",
             want->px_right - want->px_left, want->px_bottom - want->px_top,
             c->ndisplays > 1 ? (cur == want->id ? "" : " (ritaglio)") : "");
    if (c->ndisplays > 1) {
        size_t k = strlen(summary);
        snprintf(summary + k, sizeof summary - k, " — 1 di %d", c->ndisplays);
    }
    rfb_post_text(c, RFB_EV_DISPLAYS, summary);
    return true;
}

/* ---------- incoming rects and messages ---------- */

static bool skip_u16_block(rfb_client *c, u8 *out, size_t outcap, size_t *outlen)
{
    u8 lb[2];
    size_t len, keep;
    if (!rfb_read(c, lb, 2)) return false;
    len = rd16(lb);
    keep = out ? MIN(len, outcap) : 0;
    if (keep && !rfb_read(c, out, keep)) return false;
    if (!rfb_skip(c, len - keep)) return false;
    if (outlen) *outlen = keep;
    return true;
}

int apple_handle_rect(rfb_client *c, int x, int y, int w, int h, i32 enc, bool *layout_changed)
{
    (void)x; (void)y; (void)w; (void)h;
    switch (enc) {
    case RFB_ENC_APPLE_CURSORPOS:
        return 1;                                   /* no body */
    case RFB_ENC_APPLE_DISPLAYINFO: {               /* older layout: not used, logged for older macOS */
        u8 hdr[10], body[64 * 0x1C];
        size_t n;
        if (!rfb_read(c, hdr, 10)) return -1;
        if (rd16(hdr + 8) > 64) { rfb_fail(c, "DisplayInfo non valido"); return -1; }
        n = (size_t)rd16(hdr + 8) * 0x1C;
        if (!rfb_read(c, body, n)) return -1;
        if (log_enabled()) {
            log_hex("apple: DisplayInfo (1101) header", hdr, sizeof hdr);
            for (size_t i = 0; i < n; i += 0x1C) log_hex("apple: DisplayInfo (1101) display", body + i, 0x1C);
        }
        return 1;
    }
    case RFB_ENC_APPLE_LAYOUT: {
        u8 lb[2], *buf;
        size_t len;
        bool changed;
        if (!rfb_read(c, lb, 2)) return -1;
        len = rd16(lb);
        buf = malloc(len ? len : 1);
        if (!buf) { rfb_fail(c, "Memoria insufficiente"); return -1; }
        if (!rfb_read(c, buf, len) || !parse_layout(c, buf, len, &changed)) { free(buf); return -1; }
        free(buf);
        if (changed) *layout_changed = true;
        return 1;
    }
    case RFB_ENC_APPLE_KEYSYMS:
    case RFB_ENC_APPLE_KBSOURCE:
        return skip_u16_block(c, NULL, 0, NULL) ? 1 : -1;
    case RFB_ENC_APPLE_DEVICEINFO: {
        u8 info[256];
        size_t n = 0;
        if (!skip_u16_block(c, info, sizeof info - 1, &n)) return -1;
        info[n] = 0;
        if (n > 16) LOG("apple: device %s", (const char *)info + 16);
        return 1;
    }
    case RFB_ENC_APPLE_REKEY:
        rfb_fail(c, "Cambio chiave durante la sessione non supportato");
        return -1;
    case RFB_ENC_APPLE_CURSOR:
        rfb_fail(c, "Cursore Apple (1104) non richiesto");
        return -1;
    default:
        return 0;
    }
}

bool apple_handle_message(rfb_client *c, u8 type, bool *handled)
{
    *handled = false;
    if (type == APPLE_MSG_MISCSTATUS) {
        u8 h[3], body[64];
        size_t len, keep;
        if (!rfb_read(c, h, 3)) return false;
        len = rd16(h + 1);
        keep = MIN(len, sizeof body);
        if (!rfb_read(c, body, keep) || !rfb_skip(c, len - keep)) return false;
        if (log_enabled()) {
            char label[48];
            snprintf(label, sizeof label, "apple: MiscStatus (u8 %u, len %zu)", h[0], len);
            log_hex(label, body, keep);
        }
        if (keep >= 4) {
            u16 cmd = rd16(body + 2);
            if (cmd == 1) { c->server_closed = true; rfb_post_text(c, RFB_EV_STATUS, "Il Mac ha chiuso la sessione"); }
            if (cmd == 2) rfb_post_text(c, RFB_EV_CLIP_CHANGED, "");   /* the Mac's pasteboard changed */
            if (cmd == 3) rfb_post_text(c, RFB_EV_CLIP_NEEDED, "");    /* the Mac wants ours (noVNC-ARD) */
            /* 5 / 6 come in bursts around display reconfigurations (not sleep / wake): log only. */
            /*
             * 0x0b / 0x0c: cursor hidden / visible (noVNC-ARD names; 0x0c comes many times a minute).
             * Typing the password hides the cursor and the unlock shows it, so they precede every
             * unlock stall seen so far: watch the Mac closely for a while (shorter liveness probe).
             */
            if (cmd == 0x0b || cmd == 0x0c) flow_note_transition(c);
            if (cmd == 0x0b) c->cursor_hidden_ms = rfb_now_ms();
        }
        *handled = true;
        return true;
    }
    if (type == APPLE_MSG_PASTEBOARD) {
        /* 1f | format u8 | flag u8 | pad u8 | id u32 | uncompressed u32 | compressed u32 | zlib */
        u8 h[15], *comp_buf = NULL, *data = NULL;
        u32 uncomp, comp;
        bool too_big;
        if (!rfb_read(c, h, sizeof h)) return false;
        uncomp = rd32(h + 7);
        comp = rd32(h + 11);
        if (comp > RFB_MAX_CHUNK) return rfb_fail(c, "Appunti del Mac troppo grandi");
        InterlockedExchange(&c->clip_mac_id, (LONG)rd32(h + 3));
        *handled = true;
        too_big = uncomp > RFB_CLIP_MAX_IN || comp > RFB_CLIP_MAX_COMP_IN;
        LOG("apple: pasteboard data %u bytes, %u compressed (format %u, flag %u, pad %u, id %u)%s", uncomp, comp, h[0], h[1], h[2], rd32(h + 3),
            too_big ? ": over the limit, the session is reopened instead of waiting" : "");
        if (too_big) {
            /*
             * The Mac streams pasteboards at ~90 KB/s (20:57 test: 6.4 MB in 69 s), with the screen
             * frozen meanwhile, and a message cannot be stopped halfway. Dropping the connection and
             * reconnecting costs 1-2 s instead. The waiting paste is told "too big".
             */
            EnterCriticalSection(&c->clip_cs);
            free(c->clip_data);
            c->clip_data = NULL;
            c->clip_len = 0;
            c->clip_too_big = true;
            c->clip_seq++;
            LeaveCriticalSection(&c->clip_cs);
            SetEvent(c->clip_event);
            c->clip_abort = true;
            return false;
        }
        if (comp == 0) {
            InterlockedExchange(&c->bulk_rx, 1);
            if (!rfb_skip(c, comp)) { InterlockedExchange(&c->bulk_rx, 0); return false; }
            InterlockedExchange(&c->bulk_rx, 0);
            flow_note_alive(c);
        } else {
            inflater z;
            const u8 *out = NULL;
            size_t outlen = 0;
            const char *err = NULL;
            if (!(comp_buf = malloc(comp))) return rfb_fail(c, "Memoria insufficiente per gli appunti");
            /*
             * A big pasteboard keeps the stream busy for seconds without screen updates: tell the
             * liveness probe it is alive (19:18 test: 6.4 MB were cut off as "the Mac is stuck").
             */
            InterlockedExchange(&c->bulk_rx, 1);
            {   /* read in 1 MB steps and log the pace (20:45 test: 6.4 MB took 39 s on the LAN) */
                double t0 = rfb_now_ms(), tl = t0;
                for (u32 got = 0; got < comp;) {
                    u32 k = MIN(comp - got, 1u << 20);
                    if (!rfb_read(c, comp_buf + got, k)) { InterlockedExchange(&c->bulk_rx, 0); free(comp_buf); return false; }
                    got += k;
                    if (comp > (2u << 20) && (rfb_now_ms() - tl > 2000 || got == comp)) {
                        LOG("apple: pasteboard %u of %u bytes in %.1f s (%.0f KB/s)", got, comp,
                            (rfb_now_ms() - t0) / 1000.0, got / 1024.0 / MAX(0.001, (rfb_now_ms() - t0) / 1000.0));
                        tl = rfb_now_ms();
                    }
                }
            }
            InterlockedExchange(&c->bulk_rx, 0);
            flow_note_alive(c);
            inflater_init(&z);
            if (inflater_run(&z, comp_buf, comp, uncomp, &out, &outlen, &err) && outlen == uncomp &&
                (data = malloc(MAX(outlen, 1))) != NULL)
                memcpy(data, out, outlen);
            else
                LOG("apple: pasteboard data could not be decompressed (%s)", err ? err : "size mismatch");
            /* How the Mac frames the stream (header and ending only, never the data): our sends copy it. */
            LOG("apple: pasteboard stream: zlib header %02x %02x, %s%s", comp_buf[0], comp > 1 ? comp_buf[1] : 0,
                z.stream_end ? "final block" : "no final block",
                comp >= 4 && !memcmp(comp_buf + comp - 4, "\x00\x00\xff\xff", 4) ? ", ends in a sync flush" : "");
            inflater_free(&z);
            free(comp_buf);
        }
        EnterCriticalSection(&c->clip_cs);
        free(c->clip_data);
        c->clip_data = data;
        c->clip_len = data ? uncomp : 0;
        c->clip_too_big = too_big;
        c->clip_seq++;
        LeaveCriticalSection(&c->clip_cs);
        SetEvent(c->clip_event);
        return true;
    }
    return true;
}

/* ---------- clipboard (Apple pasteboard) ---------- */

/* UI thread: asks the Mac for its pasteboard and waits for the archive (caller frees *data). */
int rfb_clip_fetch(rfb_client *c, DWORD timeout_ms, u8 **data, size_t *len)
{
    u8 m[8] = { 0x0b, 0, 0, 0 };          /* 0b | format 0 = pasteboard | pad | id u32 */
    LONG want;
    DWORD t0 = GetTickCount();
    *data = NULL;
    *len = 0;
    if (!c || !c->apple) return RFB_CLIP_FAILED;
    EnterCriticalSection(&c->clip_cs);
    want = c->clip_seq + 1;
    LeaveCriticalSection(&c->clip_cs);
    ResetEvent(c->clip_event);
    wr32(m + 4, (u32)InterlockedIncrement(&c->clip_req_id));
    if (!rfb_send_gated(c, m, sizeof m)) return RFB_CLIP_FAILED;
    LOG("apple: pasteboard requested");
    for (;;) {
        DWORD spent = GetTickCount() - t0;
        int r = RFB_CLIP_TIMEOUT;
        EnterCriticalSection(&c->clip_cs);
        if (c->clip_seq >= want) {
            r = c->clip_too_big ? RFB_CLIP_TOO_BIG : c->clip_data ? RFB_CLIP_OK : RFB_CLIP_FAILED;
            *data = c->clip_data;
            *len = c->clip_len;
            c->clip_data = NULL;
            c->clip_len = 0;
        }
        LeaveCriticalSection(&c->clip_cs);
        if (r != RFB_CLIP_TIMEOUT || spent >= timeout_ms) return r;
        WaitForSingleObject(c->clip_event, timeout_ms - spent);
    }
}

/* Any thread: sends a pasteboard archive (clip.c builds it) to the Mac. */
bool rfb_clip_send(rfb_client *c, const u8 *archive, size_t len)
{
    size_t zlen = 0;
    u8 *z, *m;
    bool ok;
    if (!c || !c->apple || len > RFB_CLIP_MAX_IN) return false;
    if (!(z = clip_zlib_stored(archive, len, &zlen))) return false;
    if (!(m = malloc(16 + zlen))) { free(z); return false; }
    m[0] = APPLE_MSG_PASTEBOARD; m[1] = 0; m[2] = 0; m[3] = 0;
    wr32(m + 4, (u32)c->clip_mac_id);            /* the Mac's last id, 0 before any (noVNC-ARD) */
    wr32(m + 8, (u32)len);
    wr32(m + 12, (u32)zlen);
    memcpy(m + 16, z, zlen);
    InterlockedExchange(&c->bulk_rx, 1);        /* the Mac is busy reading it: no false "stuck" */
    ok = rfb_send_gated(c, m, 16 + zlen);
    InterlockedExchange(&c->bulk_rx, 0);
    flow_note_alive(c);
    LOG("apple: pasteboard sent, %zu bytes (id %u, sync-flushed stream)%s", len, (u32)c->clip_mac_id, ok ? "" : " (failed)");
    free(z);
    free(m);
    return ok;
}
