/*
 * Attention: what really changed on screen, how fast the Mac answers the user's input, and where
 * the user is looking (for "input first" in rfb_flow.c).
 *
 *  - Change map. The 1011 codec often re-sends big rects for small changes, so rect geometry says
 *    little. After each decoded rect, 32x32 tiles are compared with a sampled copy (every 4 px,
 *    odd rows shifted by 2, so any feature 2 px wide is seen). A sample that moved by more than
 *    ATTN_DIFF is new content; a smaller move is a refinement pass sharpening what was there.
 *  - Input latency. For the first unanswered key, click or wheel event: time to the first update
 *    with new content ("first pixels"), bytes that arrived before it ("ahead": traffic queued in
 *    front of the answer), and time until changes stop ("settled", refinements included).
 *    Events on a screen that was already changing are counted apart ("busy").
 *  - Key zone. Where the answer to a keystroke appeared (the text caret, which the Mac does not
 *    report), kept for input first.
 *
 * Threads: the change map is the protocol thread's; the measurement and the zone are under `cs`
 * (input from the UI thread, updates from the protocol thread, reports from the pacer thread).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "rfb_internal.h"

#define T           ATTN_TILE
#define STEP        4
#define SPT         (T / STEP)          /* samples per tile side */
#define ATTN_DIFF   24                  /* |dB|+|dG|+|dR| above this is new content */
#define BUSY_TILES  4                   /* a background change this big marks the screen busy */
#define BUSY_SLOW_TILES 16              /* ...and so does a slow change this wide */
#define BUSY_MS     500.0               /* ...for this long */
#define NO_ANSWER_MS 3000.0             /* no new content this long after the input: give up */
#define SETTLE_MS   500.0               /* no change at all this long: the answer is complete */
#define REPORT_MS   30000.0
#define ZONE_MARGIN 64                  /* px around the answer to a keystroke */
#define ZONE_LIFE_MS 10000.0
#define KEY_HOLD_MS 700.0               /* input first stays on this long after a keystroke */

static const char *const k_kind[ATTN_KINDS] = { "key", "click", "wheel" };

void attn_init(rfb_client *c)
{
    InitializeCriticalSection(&c->attn.cs);
}

void attn_free(rfb_client *c)
{
    free(c->attn.samples);
    c->attn.samples = NULL;
    DeleteCriticalSection(&c->attn.cs);
}

/* ---------- change map (protocol thread) ---------- */

static u32 sample_at(const rfb_client *c, int tx, int ty, int r, int k, bool *in)
{
    int py = ty * T + r * STEP + 1, px = tx * T + k * STEP + ((r & 1) ? 3 : 1);
    *in = px < c->fb_w && py < c->fb_h;
    return *in ? c->fb[(size_t)py * c->fb_w + px] & 0xffffffu : 0;
}

/* (Re)builds the sampled copy for the current framebuffer, which then counts as "no change". */
static bool fit(rfb_client *c)
{
    rfb_attn *a = &c->attn;
    if (a->samples && a->fbw == c->fb_w && a->fbh == c->fb_h) return true;
    free(a->samples);
    a->samples = NULL;
    a->fbw = c->fb_w;
    a->fbh = c->fb_h;
    if (!c->fb || c->fb_w <= 0 || c->fb_h <= 0) return false;
    a->gw = (c->fb_w + T - 1) / T;
    a->gh = (c->fb_h + T - 1) / T;
    a->samples = malloc((size_t)a->gw * a->gh * SPT * SPT * sizeof(u32));
    if (!a->samples) return false;
    for (int ty = 0; ty < a->gh; ty++)
        for (int tx = 0; tx < a->gw; tx++) {
            u32 *s = a->samples + ((size_t)ty * a->gw + tx) * SPT * SPT;
            bool in;
            for (int r = 0; r < SPT; r++)
                for (int k = 0; k < SPT; k++) *s++ = sample_at(c, tx, ty, r, k, &in);
        }
    return true;
}

void attn_scan(rfb_client *c, int x, int y, int w, int h)
{
    rfb_attn *a = &c->attn;
    if (w <= 0 || h <= 0 || !fit(c)) return;
    for (int ty = y / T; ty <= (y + h - 1) / T; ty++)
        for (int tx = x / T; tx <= (x + w - 1) / T; tx++) {
            u32 *s = a->samples + ((size_t)ty * a->gw + tx) * SPT * SPT;
            int big = 0, small = 0;
            for (int r = 0; r < SPT; r++) {
                int py = ty * T + r * STEP + 1, off = (r & 1) ? 3 : 1;
                const u32 *row;
                if (py < y || py >= y + h) continue;
                row = c->fb + (size_t)py * c->fb_w;
                for (int k = 0; k < SPT; k++) {
                    int px = tx * T + k * STEP + off;
                    u32 p, q;
                    if (px < x || px >= x + w) continue;
                    p = row[px] & 0xffffffu;
                    q = s[r * SPT + k];
                    if (p == q) continue;
                    if (abs((int)(p & 0xff) - (int)(q & 0xff)) + abs((int)((p >> 8) & 0xff) - (int)((q >> 8) & 0xff)) +
                        abs((int)(p >> 16) - (int)(q >> 16)) > ATTN_DIFF) big++;
                    else small++;
                    s[r * SPT + k] = p;
                }
            }
            if (big) {
                if (!a->up_content++) { a->ux0 = a->ux1 = tx; a->uy0 = a->uy1 = ty; }
                a->ux0 = MIN(a->ux0, tx); a->ux1 = MAX(a->ux1, tx);
                a->uy0 = MIN(a->uy0, ty); a->uy1 = MAX(a->uy1, ty);
            } else if (small) {
                a->up_refine++;
            }
        }
}

/* ---------- measurements ---------- */

static void add_stat(attn_hist *hs, double v)
{
    hs->v[hs->next] = (float)v;
    hs->next = (hs->next + 1) % ATTN_HIST;
    if (hs->n < ATTN_HIST) hs->n++;
}

static int cmp_float(const void *x, const void *y)
{
    float a = *(const float *)x, b = *(const float *)y;
    return (a > b) - (a < b);
}

static void pct(const attn_hist *hs, double *p50, double *p90)
{
    float tmp[ATTN_HIST];
    memcpy(tmp, hs->v, sizeof(float) * (size_t)hs->n);
    qsort(tmp, (size_t)hs->n, sizeof(float), cmp_float);
    *p50 = tmp[hs->n / 2];
    *p90 = tmp[MIN(hs->n - 1, hs->n * 9 / 10)];
}

/* Under cs. Writes the log line into out (empty if nothing to say). */
static void finish(rfb_client *c, double now, char *out, size_t cap, const char *why)
{
    rfb_attn *a = &c->attn;
    attn_meas *m = &a->m;
    attn_kind_stats *ks = &a->stats[m->kind];
    out[0] = 0;
    if (!m->state) return;
    if (m->state == 1) {
        ks->none++;
        snprintf(out, cap, "attn: %s → no new pixels within %.1f s (%s, %.1f KB arrived)%s", k_kind[m->kind],
                 (now - m->t0) / 1000.0, why, (double)(c->conn.consumed - m->bytes0) / 1024.0, m->busy ? " [busy]" : "");
    } else {
        double settle = m->last_change - m->t0;
        if (m->busy) ks->busy++;
        else add_stat(&ks->settle, settle);
        snprintf(out, cap, "attn: %s → first pixels %.0f ms (%d updates, %.1f KB ahead), settled %.0f ms (+%.1f KB), "
                 "area %dx%d at %d,%d%s", k_kind[m->kind], m->first_ms, m->updates_ahead, m->ahead / 1024.0, settle,
                 m->after / 1024.0, m->w, m->h, m->x, m->y, m->busy ? " [busy]" : "");
    }
    m->state = 0;
}

void attn_note_input(rfb_client *c, int kind, int fbx, int fby)
{
    rfb_attn *a = &c->attn;
    double now = rfb_now_ms();
    char line[256];
    line[0] = 0;
    EnterCriticalSection(&a->cs);
    a->last_input[kind] = now;
    if (kind == ATTN_CLICK) {
        /* A click elsewhere moves the caret: forget the key zone (keep it for a click inside it). */
        if (fbx < a->zone.x || fby < a->zone.y || fbx >= a->zone.x + a->zone.w || fby >= a->zone.y + a->zone.h)
            a->zone_ms = 0;
    }
    if (a->m.state == 2) finish(c, now, line, sizeof line, "new input");
    if (!a->m.state) {
        attn_meas *m = &a->m;
        memset(m, 0, sizeof *m);
        m->state = 1;
        m->kind = kind;
        m->t0 = now;
        m->bytes0 = c->conn.consumed;   /* best effort from this thread: an aligned 64-bit read */
        m->busy = a->bg_change_ms > 0 && now - a->bg_change_ms < BUSY_MS;
        a->stats[kind].n++;
    }
    LeaveCriticalSection(&a->cs);
    if (line[0]) LOG("%s", line);
}

void attn_end_update(rfb_client *c, u64 bytes_before, u64 bytes_after)
{
    rfb_attn *a = &c->attn;
    attn_meas *m = &a->m;
    double now = rfb_now_ms();
    int content = a->up_content, refine = a->up_refine;
    rect_t box = { a->ux0 * T, a->uy0 * T, (a->ux1 - a->ux0 + 1) * T, (a->uy1 - a->uy0 + 1) * T };
    a->up_content = a->up_refine = 0;
    if (!content && !refine) return;
    box.w = MIN(box.w, c->fb_w - box.x);
    box.h = MIN(box.h, c->fb_h - box.y);

    EnterCriticalSection(&a->cs);
    if (m->state == 1) {
        if (content && bytes_before >= m->bytes0) {   /* an update already arriving at the input is no answer */
            m->state = 2;
            m->first_ms = now - m->t0;
            m->ahead = (double)(bytes_before - m->bytes0);
            m->after = (double)(bytes_after - bytes_before);
            m->last_change = now;
            m->x = box.x; m->y = box.y; m->w = box.w; m->h = box.h;
            if (!m->busy) {
                add_stat(&a->stats[m->kind].first, m->first_ms);
                add_stat(&a->stats[m->kind].ahead, m->ahead / 1024.0);
            }
            /* The answer to a keystroke shows where the caret is. */
            if (m->kind == ATTN_KEY && (u64)box.w * box.h * 8 <= (u64)c->fb_w * c->fb_h) {
                rect_t z = { MAX(0, box.x - ZONE_MARGIN), MAX(0, box.y - ZONE_MARGIN), 0, 0 };
                z.w = MIN(c->fb_w, box.x + box.w + ZONE_MARGIN) - z.x;
                z.h = MIN(c->fb_h, box.y + box.h + ZONE_MARGIN) - z.y;
                if (a->zone_ms > 0 && now - a->zone_ms < ZONE_LIFE_MS) {
                    /* Typing along a line: grow the zone while it stays small. */
                    int x0 = MIN(z.x, a->zone.x), y0 = MIN(z.y, a->zone.y);
                    int x1 = MAX(z.x + z.w, a->zone.x + a->zone.w), y1 = MAX(z.y + z.h, a->zone.y + a->zone.h);
                    if ((u64)(x1 - x0) * (y1 - y0) * 6 <= (u64)c->fb_w * c->fb_h) z = (rect_t){ x0, y0, x1 - x0, y1 - y0 };
                }
                a->zone = z;
                a->zone_ms = now;
            }
        } else {
            m->updates_ahead++;
        }
    } else if (m->state == 2) {
        m->last_change = now;
        m->after += (double)(bytes_after - bytes_before);
    } else if (content >= BUSY_TILES || refine >= BUSY_SLOW_TILES) {
        /*
         * Not an answer to input: the screen is changing by itself. A slow animation (the M4's lock
         * screen, 2026-11-22) moves each sample by less than ATTN_DIFF per frame, so it shows up as
         * many "refined" tiles instead.
         */
        a->bg_change_ms = now;
    }
    LeaveCriticalSection(&a->cs);
}

static void report(rfb_client *c, const char *when)
{
    rfb_attn *a = &c->attn;
    for (int k = 0; k < ATTN_KINDS; k++) {
        attn_kind_stats *ks = &a->stats[k];
        double f50, f90, s50 = 0, s90 = 0, a50, a90;
        if (!ks->n) continue;
        if (!ks->first.n) {
            LOG("attn %s: %s x%d (busy %d, no answer %d)", when, k_kind[k], ks->n, ks->busy, ks->none);
            continue;
        }
        pct(&ks->first, &f50, &f90);
        pct(&ks->ahead, &a50, &a90);
        if (ks->settle.n) pct(&ks->settle, &s50, &s90);
        LOG("attn %s: %s x%d (busy %d, no answer %d): first pixels p50 %.0f / p90 %.0f ms, settled p50 %.0f / p90 %.0f ms, "
            "ahead p50 %.1f / p90 %.1f KB", when, k_kind[k], ks->n, ks->busy, ks->none, f50, f90, s50, s90, a50, a90);
    }
}

void attn_poll(rfb_client *c, double now)
{
    rfb_attn *a = &c->attn;
    char line[256];
    bool rep = false;
    line[0] = 0;
    EnterCriticalSection(&a->cs);
    if (a->m.state == 1 && now - a->m.t0 > NO_ANSWER_MS) finish(c, now, line, sizeof line, "timeout");
    else if (a->m.state == 2 && now - a->m.last_change > SETTLE_MS) finish(c, now, line, sizeof line, "settled");
    if (a->report_ms == 0) a->report_ms = now;
    if (now - a->report_ms >= REPORT_MS) {
        a->report_ms = now;
        for (int k = 0; k < ATTN_KINDS; k++) if (a->stats[k].n != a->reported[k]) rep = true;
        for (int k = 0; k < ATTN_KINDS; k++) a->reported[k] = a->stats[k].n;
    }
    LeaveCriticalSection(&a->cs);
    if (line[0]) LOG("%s", line);
    if (rep) {
        EnterCriticalSection(&a->cs);
        report(c, "so far");
        LeaveCriticalSection(&a->cs);
    }
}

/* Session end (protocol thread, pacer idle): final report, fresh state for the next connection. */
void attn_session_end(rfb_client *c)
{
    rfb_attn *a = &c->attn;
    char line[256];
    EnterCriticalSection(&a->cs);
    if (a->m.state == 2) finish(c, rfb_now_ms(), line, sizeof line, "session ended");
    else line[0] = 0;
    a->m.state = 0;                /* an input still waiting is not "no answer": the session went */
    if (line[0]) LOG("%s", line);
    report(c, "session");
    memset(a->stats, 0, sizeof a->stats);
    memset(a->reported, 0, sizeof a->reported);
    memset(a->last_input, 0, sizeof a->last_input);
    a->zone_ms = a->bg_change_ms = a->report_ms = 0;
    LeaveCriticalSection(&a->cs);
    free(a->samples);              /* the next session starts from a fresh framebuffer */
    a->samples = NULL;
    a->up_content = a->up_refine = 0;
}

/* Pacer: the key zone, while the user is typing (keystroke within KEY_HOLD_MS, zone still fresh). */
bool attn_key_zone(rfb_client *c, double now, rect_t *zone)
{
    rfb_attn *a = &c->attn;
    bool on;
    EnterCriticalSection(&a->cs);
    on = a->last_input[ATTN_KEY] > 0 && now - a->last_input[ATTN_KEY] < KEY_HOLD_MS &&
         a->zone_ms > 0 && now - a->zone_ms < ZONE_LIFE_MS;
    if (on) *zone = a->zone;
    LeaveCriticalSection(&a->cs);
    return on;
}
