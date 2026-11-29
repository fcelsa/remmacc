/*
 * Flow control (step 2): keep the link from filling up with stale frames.
 *
 *  - One paced update request: the next incremental request leaves only after an update has
 *    arrived and the pacing interval has passed. The Mac merges everything that changed in the
 *    meantime into one update, so intermediate animation frames are skipped at the source and
 *    never queue up in front of the frame that shows what the user just typed.
 *  - Pacing interval = max(1 / max_fps, 1.25 x the time the link needs for an average update,
 *    1.2 x the decode time). Apple push updates (0x09) are re-armed with the same interval.
 *  - Focus mode: when (almost) the whole picture keeps changing for 3 s in a row (animated login
 *    wallpaper, screen saver, full-screen video) and the user is not scrolling or dragging,
 *    live updates are limited to an area around the pointer; the rest of the view is refreshed
 *    every 1.5 s. It ends when the background calms down, or on scroll / drag.
 *  - Input first (option): while the user types, requests cover only the area where keystrokes
 *    were answered (rfb_attn.c), and the whole-view pushes slow down to 1.5 s, so the echo of a
 *    key never waits behind refinements or animations elsewhere. It ends 0.7 s after the last key.
 *  - Request mode (slow link): Apple pushes produce frames whether or not the previous ones were
 *    delivered, so on a slow link they queue up in the path and every later block arrives late
 *    (2026-11-23: a scaling change showed 7.7 s after it was sent). When the pacing interval stays
 *    above 1.5 frame times for 2 s, pushes slow to one every 1.5 s and the updates are driven by
 *    one request in flight: the next one leaves only when an update has arrived, so at most about
 *    one frame is ever on its way and the Mac merges everything else. Back to pushes after 20 s
 *    within 1.2 frame times.
 *  - Scaling watchdog: if the Mac has not applied a SetServerScaling after 1.5 s (longer on a slow
 *    link), resend it.
 *  - Paused (rfb_set_paused, 2026-11-27): the remmacc server sends the picture. One push every 30 s
 *    and the liveness probes only; resuming asks for the whole view.
 *
 * All writes from this thread happen under the shared gate, only while the session is up.
 */
#include "rfb_internal.h"

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

#define GRID_CELLS      (FLOW_GRID_W * FLOW_GRID_H)
/*
 * Thresholds, tuned on the 2026-11-22 test: the animated lock screen moves slowly, so the
 * first values (70% of cells, 25% of samples, diff 60) only fired after 33 s of animation.
 */
#define HOT_CELLS       (GRID_CELLS * 60 / 100)   /* "whole screen changing" */
#define COLD_CELLS      (GRID_CELLS * 30 / 100)
#define CELL_CHANGED    10                        /* % of a cell's samples that must change */
#define PIXEL_DIFF      24                        /* |dB|+|dG|+|dR| counted as a change */
#define WINDOW_MS       1000.0
#define HOT_WINDOWS     3
#define BG_PUSH_MS      1500.0                    /* focus mode: whole-view push interval */
#define BG_EVAL_MS      2000.0                    /* focus mode: evaluation window (>= one push) */
#define RETUNE_CHANGE   0.35                      /* re-arm pushes when the interval moves 35% */
#define PROBE_AFTER_MS  4000.0                    /* no update for this long: liveness probe */
#define PROBE_TIMEOUT_MS 3000.0                   /* probe unanswered: the Mac is stuck */
/*
 * Right after a session change (unlock / login: MiscStatus 0x0b/0x0c, new layout) the Mac often
 * drops the viewer without closing the socket (2026-11-22, 3 of 3 unlocks). Probe sooner then:
 * probes are answered within ~110 ms on the LAN.
 */
#define TRANSITION_MS   15000.0
#define PROBE_FAST_AFTER_MS 1500.0
#define PROBE_FAST_TIMEOUT_MS 2000.0
#define COLD_WINDOWS    2
#define INPUT_QUIET_MS  2000u                     /* no focus mode right after scroll / drag */
#define DRAG_PX         8
#define STALL_MS        2000.0
#define RECENTER_MS     250.0
#define RETUNE_MS       1000.0
#define SCALE_WAIT_MS   1500.0
#define SCALE_TRIES     3
#define MIN_INTERVAL_MS 16.7
#define MAX_INTERVAL_MS 1000.0
#define IDLE_WAIT_MS    50.0
#define ZONE_MAX_PCT    30                        /* input first only for a zone under 30% of the view */
#define REQ_ENTER_MS    2000.0                    /* slow this long: request mode */
#define REQ_EXIT_MS     20000.0                   /* good this long: pushes again */
#define PAUSE_PUSH_MS   30000.0                   /* paused (rfb_set_paused): one push every 30 s */

static double dabs(double v) { return v < 0 ? -v : v; }

/* ---------- protocol / UI thread hooks ---------- */

void flow_init(rfb_client *c)
{
    rfb_flow *f = &c->flow;
    InitializeSRWLock(&f->gate);
    InitializeCriticalSection(&f->cs);
    f->max_fps = c->cfg.max_fps > 0 ? c->cfg.max_fps : 30;
    f->focus_enabled = c->cfg.focus_anim;
    f->input_enabled = c->cfg.input_first;
}

void flow_set_active(rfb_client *c, bool active)
{
    rfb_flow *f = &c->flow;
    AcquireSRWLockExclusive(&f->gate);
    if (active) {
        /* Fresh schedule for this connection. */
        EnterCriticalSection(&f->cs);
        f->bw = f->avg_bytes = f->avg_cpu = 0;
        f->last_update_ms = rfb_now_ms();
        f->want_req = f->layout_reset = false;
        f->transition_ms = 0;
        f->scale_req_milli = 0;
        LeaveCriticalSection(&f->cs);
        f->interval_ms = 1000.0 / (double)f->max_fps;
        f->win_t0 = f->bg_t0 = f->recenter_ms = f->retune_ms = rfb_now_ms();
        f->hot = f->cold = 0;
        f->focus = f->pushes_armed = f->zone_on = f->reqmode = false;
        f->slow_since = f->good_since = 0;
        f->push_us = 0;
        f->samples_valid = false;
        f->probe_ms = 0;
        f->probe_stage = 0;
        f->paused_on = false;          /* a pause still asked for is applied again on this connection */
    } else {
        f->focus = f->zone_on = false;
    }
    f->active = active;
    ReleaseSRWLockExclusive(&f->gate);
    if (active) SetEvent(f->wake);
}

void flow_on_update(rfb_client *c, u64 bytes, double net_ms, double cpu_ms)
{
    rfb_flow *f = &c->flow;
    EnterCriticalSection(&f->cs);
    f->avg_bytes += ((double)bytes - f->avg_bytes) * 0.2;
    f->avg_cpu += (cpu_ms - f->avg_cpu) * 0.2;
    /* Only large updates say something about the link: small ones are latency, not bandwidth. */
    if (bytes >= 16384 && net_ms >= 5) {
        double s = (double)bytes / net_ms;
        f->bw = f->bw > 0 ? f->bw + (s - f->bw) * 0.3 : s;
    }
    f->want_req = true;
    f->last_update_ms = rfb_now_ms();
    LeaveCriticalSection(&f->cs);
    SetEvent(f->wake);
}

void flow_on_layout(rfb_client *c)
{
    rfb_flow *f = &c->flow;
    EnterCriticalSection(&f->cs);
    f->layout_reset = true;
    f->transition_ms = rfb_now_ms();
    LeaveCriticalSection(&f->cs);
    SetEvent(f->wake);
}

void flow_note_alive(rfb_client *c)
{
    rfb_flow *f = &c->flow;
    EnterCriticalSection(&f->cs);
    f->last_update_ms = rfb_now_ms();
    LeaveCriticalSection(&f->cs);
}

void flow_note_transition(rfb_client *c)
{
    rfb_flow *f = &c->flow;
    EnterCriticalSection(&f->cs);
    f->transition_ms = rfb_now_ms();
    LeaveCriticalSection(&f->cs);
}

void flow_note_scale(rfb_client *c, double factor)
{
    rfb_flow *f = &c->flow;
    EnterCriticalSection(&f->cs);
    f->scale_req_milli = (LONG)(factor * 1000.0 + 0.5);
    f->scale_req_ms = rfb_now_ms();
    f->scale_tries = 0;
    LeaveCriticalSection(&f->cs);
}

/* UI thread: x, y are the Mac coordinates actually sent. */
void flow_note_pointer(rfb_client *c, int x, int y, u8 buttons)
{
    rfb_flow *f = &c->flow;
    bool down = (buttons & (RFB_BTN_LEFT | RFB_BTN_MIDDLE | RFB_BTN_RIGHT)) != 0;
    InterlockedExchange(&f->ptr_known, 1);
    if (down && !f->pressed) { f->press_x = x; f->press_y = y; }
    else if (down && (abs(x - f->press_x) > DRAG_PX || abs(y - f->press_y) > DRAG_PX))
        InterlockedExchange64(&f->last_scroll_tick, (LONG64)GetTickCount64());
    f->pressed = down;
}

void flow_note_scroll(rfb_client *c)
{
    InterlockedExchange64(&c->flow.last_scroll_tick, (LONG64)GetTickCount64());
}

/* ---------- pacer ---------- */

static bool rect_eq(rect_t a, rect_t b) { return a.x == b.x && a.y == b.y && a.w == b.w && a.h == b.h; }

/* Clips r to v; false if nothing is left. */
static bool clip_to(rect_t *r, rect_t v)
{
    int x0 = MAX(r->x, v.x), y0 = MAX(r->y, v.y), x1 = MIN(r->x + r->w, v.x + v.w), y1 = MIN(r->y + r->h, v.y + v.h);
    if (x1 <= x0 || y1 <= y0) return false;
    *r = (rect_t){ x0, y0, x1 - x0, y1 - y0 };
    return true;
}

/*
 * Which cells of the picture really changed since the previous call? The Mac's adaptive codec
 * often re-sends the whole screen for a small change, so rect geometry says nothing: compare
 * 8x8 sampled pixels per cell with the snapshot taken last time (about 9k reads, microseconds).
 * Small refinement corrections stay under PIXEL_DIFF; moving pictures do not.
 */
static int changed_cells(rfb_client *c, rfb_flow *f)
{
    const int sw = FLOW_GRID_W * FLOW_CELL_SAMPLES, sh = FLOW_GRID_H * FLOW_CELL_SAMPLES;
    int changed = 0;
    bool valid;
    rect_t v;
    if (!f->samples) return 0;
    AcquireSRWLockShared(&c->fb_lock);
    v = c->crop;
    if (!c->fb || v.w < sw || v.h < sh) {
        ReleaseSRWLockShared(&c->fb_lock);
        f->samples_valid = false;
        return 0;
    }
    valid = f->samples_valid && rect_eq(v, f->sample_view);
    for (int gy = 0; gy < FLOW_GRID_H; gy++)
        for (int gx = 0; gx < FLOW_GRID_W; gx++) {
            u32 *s = f->samples + ((size_t)gy * FLOW_GRID_W + gx) * FLOW_CELL_SAMPLES * FLOW_CELL_SAMPLES;
            int n = 0;
            for (int sy = 0; sy < FLOW_CELL_SAMPLES; sy++) {
                int y = v.y + ((gy * FLOW_CELL_SAMPLES + sy) * 2 + 1) * v.h / (sh * 2);
                const u32 *row = c->fb + (size_t)y * c->fb_w;
                for (int sx = 0; sx < FLOW_CELL_SAMPLES; sx++) {
                    int x = v.x + ((gx * FLOW_CELL_SAMPLES + sx) * 2 + 1) * v.w / (sw * 2);
                    u32 p = row[x], q = *s;
                    int d = abs((int)(p & 0xff) - (int)(q & 0xff)) + abs((int)((p >> 8) & 0xff) - (int)((q >> 8) & 0xff)) +
                            abs((int)((p >> 16) & 0xff) - (int)((q >> 16) & 0xff));
                    n += d > PIXEL_DIFF;
                    *s++ = p;
                }
            }
            changed += n * 100 >= FLOW_CELL_SAMPLES * FLOW_CELL_SAMPLES * CELL_CHANGED;
        }
    ReleaseSRWLockShared(&c->fb_lock);
    f->sample_view = v;
    f->samples_valid = true;
    return valid ? changed : 0;
}

/*
 * Apple pushes always cover the whole view: a re-arm with a moving sub-rectangle was followed
 * twice by the Mac going silent (2026-11-22), and once it ignored the sub-rectangle anyway.
 */
static void arm(rfb_client *c, rfb_flow *f, rect_t r, double interval_ms)
{
    u32 us = (u32)(interval_ms * 1000.0 + 0.5);
    if (!c->apple) return;
    if (f->pushes_armed && us == f->push_us && rect_eq(r, f->push_rect)) return;
    if (apple_arm_pushes(c, us, r)) {
        f->pushes_armed = true;
        f->push_us = us;
        f->push_rect = r;
    }
}

static void send_req(rfb_client *c, rfb_flow *f, bool incremental, rect_t r)
{
    if (rfb_send_fbur(c, incremental, r)) f->last_req_ms = rfb_now_ms();
}

/* Pointer position in framebuffer coordinates (falls back to the view centre). */
static void pointer_fb(rfb_client *c, rect_t v, int *px, int *py)
{
    double s = c->ptr_scale_milli > 0 ? c->ptr_scale_milli / 1000.0 : 1.0;
    if (!c->flow.ptr_known) { *px = v.x + v.w / 2; *py = v.y + v.h / 2; return; }
    *px = (int)(c->last_ptr_x * s + 0.5);
    *py = (int)(c->last_ptr_y * s + 0.5);
}

static rect_t focus_around(rfb_client *c, rect_t v)
{
    int px, py, w = MAX(MIN(v.w, 800), v.w * 2 / 5), h = MAX(MIN(v.h, 480), v.h * 2 / 5);
    rect_t r;
    pointer_fb(c, v, &px, &py);
    r.w = w;
    r.h = h;
    r.x = MAX(v.x, MIN(px - w / 2, v.x + v.w - w));
    r.y = MAX(v.y, MIN(py - h / 2, v.y + v.h - h));
    return r;
}

static bool pointer_near_centre(rfb_client *c, rect_t v, rect_t r)
{
    int px, py;
    pointer_fb(c, v, &px, &py);
    return px >= r.x + r.w / 4 && px < r.x + r.w * 3 / 4 && py >= r.y + r.h / 4 && py < r.y + r.h * 3 / 4;
}

/* Interval for the Apple pushes: slowed to a background refresh while requests drive the updates. */
static double push_interval(const rfb_flow *f)
{
    return f->focus || f->zone_on || f->reqmode ? BG_PUSH_MS : f->interval_ms;
}

static void enter_focus(rfb_client *c, rfb_flow *f, rect_t v, double now)
{
    f->focus = true;
    f->cold = 0;
    f->focus_rect = focus_around(c, v);
    LOG("flow: whole screen animating for %d s: focus %dx%d at %d,%d, rest every %.1f s",
        HOT_WINDOWS, f->focus_rect.w, f->focus_rect.h, f->focus_rect.x, f->focus_rect.y, BG_PUSH_MS / 1000.0);
    /* The slowed whole-view pushes are the background refresh; requests feed the focus area. */
    arm(c, f, v, BG_PUSH_MS);
    changed_cells(c, f);
    send_req(c, f, true, f->focus_rect);
    f->bg_t0 = f->recenter_ms = now;
}

static void exit_focus(rfb_client *c, rfb_flow *f, rect_t v, double now, const char *why)
{
    f->focus = false;
    f->hot = 0;
    LOG("flow: focus mode off (%s)", why);
    arm(c, f, v, push_interval(f));
    changed_cells(c, f);
    if (f->reqmode) send_req(c, f, true, v);
    f->win_t0 = now;
}

/* One scheduling step; returns how long the pacer may sleep (ms). */
static double tick(rfb_client *c, rfb_flow *f)
{
    double now = rfb_now_ms(), bw, avg_bytes, avg_cpu, last_update, transition, wait = IDLE_WAIT_MS;
    bool want, layout_reset, quiet, fast;
    LONG scale_req;
    rect_t v;

    EnterCriticalSection(&f->cs);
    bw = f->bw;
    avg_bytes = f->avg_bytes;
    avg_cpu = f->avg_cpu;
    last_update = f->last_update_ms;
    want = f->want_req;
    layout_reset = f->layout_reset;
    f->layout_reset = false;
    transition = f->transition_ms;
    scale_req = f->scale_req_milli;
    LeaveCriticalSection(&f->cs);

    wait = MIN(wait, rfb_ptr_flush_due(c, now));
    if (!rfb_get_view(c, &v)) return wait;
    attn_poll(c, now);

    /* Pacing interval from the options and the measurements. */
    {
        double link_ms = bw > 0 ? avg_bytes / bw : 0;
        double iv = 1000.0 / (double)MAX(1, (int)f->max_fps);
        iv = MAX(iv, 1.25 * link_ms);
        iv = MAX(iv, 1.2 * avg_cpu);
        f->interval_ms = MAX(MIN_INTERVAL_MS, MIN(MAX_INTERVAL_MS, iv));
        /* One request in flight is its own pacing: no link term, only the fps cap and decode. */
        f->req_iv = MAX(MIN_INTERVAL_MS, MAX(1000.0 / (double)MAX(1, (int)f->max_fps), 1.2 * avg_cpu));
    }

    /* Paused: the picture comes from the remmacc server. Only the liveness probe and the scaling watchdog. */
    if (f->paused) {
        if (!f->paused_on) {
            f->paused_on = true;
            f->focus = f->zone_on = false;
            f->pushes_armed = false;
            arm(c, f, v, PAUSE_PUSH_MS);
            LOG("flow: paused (the picture comes from the remmacc server): a push every %.0f s, liveness probes",
                PAUSE_PUSH_MS / 1000.0);
        }
        goto liveness;
    }
    if (f->paused_on) {
        f->paused_on = false;
        f->pushes_armed = false;
        arm(c, f, v, push_interval(f));
        send_req(c, f, false, v);
        f->win_t0 = f->retune_ms = now;
        LOG("flow: resumed: pushes every %.0f ms, whole view requested", push_interval(f));
        return wait;
    }

    if (layout_reset) {
        /* New display layout: back to the whole view, pushes re-armed, full repaint. */
        if (f->focus) LOG("flow: focus mode off (new layout)");
        f->focus = f->zone_on = false;
        f->hot = 0;
        changed_cells(c, f);
        f->pushes_armed = false;
        arm(c, f, v, push_interval(f));
        send_req(c, f, false, v);
        f->win_t0 = f->retune_ms = now;
        return wait;
    }

    /* Request mode on a slow link. */
    {
        double frame = 1000.0 / (double)MAX(1, (int)f->max_fps);
        bool slow = f->interval_ms > 1.5 * frame, good = f->interval_ms <= 1.2 * frame;
        f->slow_since = slow ? (f->slow_since ? f->slow_since : now) : 0;
        f->good_since = good ? (f->good_since ? f->good_since : now) : 0;
        if (!f->reqmode && f->slow_since && now - f->slow_since >= REQ_ENTER_MS) {
            f->reqmode = true;
            LOG("flow: slow link (interval %.0f ms, link %.2f Mbit/s): request mode, pushes every %.1f s",
                f->interval_ms, bw * 8.0 / 1000.0, BG_PUSH_MS / 1000.0);
            arm(c, f, v, push_interval(f));
            if (!f->focus && !f->zone_on) send_req(c, f, true, v);
        } else if (f->reqmode && f->good_since && now - f->good_since >= REQ_EXIT_MS) {
            f->reqmode = false;
            LOG("flow: link good again (interval %.0f ms): pushes", f->interval_ms);
            arm(c, f, v, push_interval(f));
        }
    }

    /* Re-arm the Apple pushes only when the interval moved a lot (each re-arm is a risk). */
    if (f->pushes_armed && !f->focus && !f->zone_on && !f->reqmode && now - f->retune_ms >= RETUNE_MS) {
        double us = f->interval_ms * 1000.0;
        f->retune_ms = now;
        if (dabs(us - (double)f->push_us) > (double)f->push_us * RETUNE_CHANGE) {
            LOG("flow: interval %.0f ms (link %.2f Mbit/s, avg update %.1f KB, decode %.1f ms)",
                f->interval_ms, bw * 8.0 / 1000.0, avg_bytes / 1024.0, avg_cpu);
            arm(c, f, v, f->interval_ms);
        }
    }

    /* Focus mode. */
    quiet = GetTickCount64() - (u64)f->last_scroll_tick >= INPUT_QUIET_MS;
    if (!f->focus) {
        if (now - f->win_t0 >= WINDOW_MS) {
            int n = changed_cells(c, f);
            if (n >= 10) LOG("flow: %d/%d cells changed in the last second", n, GRID_CELLS);
            f->hot = n >= HOT_CELLS ? f->hot + 1 : 0;
            f->win_t0 = now;
            if (f->hot >= HOT_WINDOWS && f->focus_enabled && quiet && v.w >= 800 && v.h >= 500)
                enter_focus(c, f, v, now);
        }
    } else if (!f->focus_enabled) {
        exit_focus(c, f, v, now, "disabled");
    } else if (!quiet) {
        exit_focus(c, f, v, now, "scroll or drag");
    } else if (now - f->bg_t0 >= BG_EVAL_MS) {
        int n = changed_cells(c, f);
        LOG("flow: focus: %d/%d cells changed in the last %.1f s", n, GRID_CELLS, BG_EVAL_MS / 1000.0);
        f->cold = n < COLD_CELLS ? f->cold + 1 : 0;
        f->bg_t0 = now;
        if (f->cold >= COLD_WINDOWS) exit_focus(c, f, v, now, "background calm");
    } else if (now - f->recenter_ms >= RECENTER_MS && !pointer_near_centre(c, v, f->focus_rect)) {
        /* Only the next request moves; nothing is sent to the Mac for it. */
        f->recenter_ms = now;
        f->focus_rect = focus_around(c, v);
    }

    /* Input first. */
    {
        rect_t z;
        bool want_zone = f->input_enabled && !f->focus && attn_key_zone(c, now, &z) && clip_to(&z, v) &&
                         (u64)z.w * z.h * 100 <= (u64)v.w * v.h * ZONE_MAX_PCT;
        if (want_zone && !f->zone_on) {
            f->zone_on = true;
            f->zone = z;
            f->zone_t0 = now;
            f->zone_reqs = 1;
            LOG("flow: input first: %dx%d at %d,%d, rest every %.1f s", z.w, z.h, z.x, z.y, BG_PUSH_MS / 1000.0);
            arm(c, f, v, BG_PUSH_MS);
            EnterCriticalSection(&f->cs);
            f->want_req = false;
            LeaveCriticalSection(&f->cs);
            want = false;
            send_req(c, f, true, z);    /* waits at the Mac until the echo of the key is there */
        } else if (want_zone) {
            f->zone = z;                /* only the next request moves */
        } else if (f->zone_on) {
            f->zone_on = false;
            LOG("flow: input first off after %.0f ms (%d requests)", now - f->zone_t0, f->zone_reqs);
            if (!f->focus) arm(c, f, v, push_interval(f));
            if (f->reqmode) send_req(c, f, true, v);
        }
    }

    /*
     * With Apple pushes running on the whole view (normal mode) they alone drive the updates:
     * a request on top makes the Mac send the same pixels twice (16% duplicates, 2026-11-22).
     * Otherwise (focus mode, input first, request mode, before the first layout): one paced request in flight.
     */
    if (f->pushes_armed && !f->focus && !f->zone_on && !f->reqmode) {
        if (want) {
            EnterCriticalSection(&f->cs);
            f->want_req = false;
            LeaveCriticalSection(&f->cs);
            want = false;
        }
        double idle = MAX(3.0 * f->interval_ms, 150.0);
        /* Quiet screen, or pushes that stopped: one request waits at the Mac per quiet spell. */
        if (now - last_update > idle && (f->last_req_ms < last_update || now - f->last_req_ms > STALL_MS))
            send_req(c, f, true, v);
    } else if (want) {
        double due = f->last_req_ms + (f->reqmode && !f->focus && !f->zone_on ? f->req_iv : f->interval_ms);
        if (now >= due) {
            EnterCriticalSection(&f->cs);
            f->want_req = false;
            LeaveCriticalSection(&f->cs);
            f->zone_reqs += f->zone_on;
            send_req(c, f, true, f->focus ? f->focus_rect : f->zone_on ? f->zone : v);
        } else {
            wait = MIN(wait, due - now);
        }
    } else if (now - last_update > STALL_MS && now - f->last_req_ms > STALL_MS) {
        /* Nothing for a while: make sure a request is waiting at the Mac (harmless if one is). */
        send_req(c, f, true, f->focus ? f->focus_rect : f->zone_on ? f->zone : v);
    }

    /*
     * Liveness probe. A still screen sends nothing, a stuck Mac sends nothing either: tell them
     * apart with a small non-incremental request, which the Mac must answer even if nothing
     * changed. No answer within the timeout: abort the socket, the session reconnects.
     */
liveness:
    fast = transition > 0 && now - transition < TRANSITION_MS;
    if (c->bulk_rx) {             /* a pasteboard is streaming in: the Mac is alive, just busy */
        last_update = now;
        f->probe_ms = 0;
        f->probe_stage = 0;
    }
    if (f->probe_ms > 0 && last_update >= f->probe_ms) {
        if (f->probe_stage) LOG("flow: the Mac answered again after the re-arm");
        f->probe_ms = 0;
        f->probe_stage = 0;
    }
    if (f->probe_ms == 0 && now - last_update > (fast ? PROBE_FAST_AFTER_MS : PROBE_AFTER_MS) &&
        now - f->last_req_ms > 250) {
        rect_t p = { v.x, v.y, MIN(64, v.w), MIN(64, v.h) };
        send_req(c, f, false, p);
        f->probe_ms = now;
    } else if (f->probe_ms > 0 && now - f->probe_ms > (fast ? PROBE_FAST_TIMEOUT_MS : PROBE_TIMEOUT_MS)) {
        if (f->probe_stage == 0) {
            /* Last chance before reconnecting: arm the pushes again and ask for the whole view. */
            LOG("flow: no answer to a full request for %.1f s (last update %.1f s ago%s): re-arming pushes",
                (now - f->probe_ms) / 1000.0, (now - last_update) / 1000.0, fast ? ", after a session change" : "");
            f->probe_stage = 1;
            f->pushes_armed = false;
            arm(c, f, v, f->paused ? PAUSE_PUSH_MS : push_interval(f));
            send_req(c, f, false, v);
            f->probe_ms = now;
        } else {
            LOG("flow: still no answer %.1f s after the re-arm (last update %.1f s ago): the Mac is stuck, reconnecting",
                (now - f->probe_ms) / 1000.0, (now - last_update) / 1000.0);
            f->probe_ms = 0;
            f->probe_stage = 0;
            InterlockedExchange(&c->stalled, fast ? 2 : 1);
            net_abort(&c->conn);
        }
    }

    /* Scaling watchdog (Apple). */
    if (scale_req) {
        LONG cur = c->ptr_scale_milli;
        if (labs(cur - scale_req) <= 5) {
            LOG("flow: scaling %.3f applied", scale_req / 1000.0);
            EnterCriticalSection(&f->cs);
            if (f->scale_req_milli == scale_req) f->scale_req_milli = 0;
            LeaveCriticalSection(&f->cs);
        } else {
            bool resend = false, give_up = false;
            EnterCriticalSection(&f->cs);
            /* On a slow link the new layout queues behind the frames already on their way. */
            if (f->scale_req_milli == scale_req && now - f->scale_req_ms >= MAX(SCALE_WAIT_MS, 8.0 * f->interval_ms)) {
                if (f->scale_tries >= SCALE_TRIES) { f->scale_req_milli = 0; give_up = true; }
                else { f->scale_tries++; f->scale_req_ms = now; resend = true; }
            }
            LeaveCriticalSection(&f->cs);
            if (give_up) LOG("flow: the Mac did not apply scaling %.3f, giving up", scale_req / 1000.0);
            if (resend) {
                LOG("flow: scaling %.3f not applied yet (still %.3f): resending", scale_req / 1000.0, cur / 1000.0);
                /* A full repaint request costs a whole frame: not on a slow link. */
                if (apple_send_scaling(c, scale_req / 1000.0) && !f->reqmode) send_req(c, f, false, v);
            }
        }
    }
    return wait;
}

static DWORD WINAPI flow_thread(void *arg)
{
    rfb_client *c = arg;
    rfb_flow *f = &c->flow;
    double wait = IDLE_WAIT_MS;
    while (!f->quit) {
        if (f->timer) {
            /* High-resolution timer: pacing at 30-60 Hz needs better than the 15.6 ms tick. */
            HANDLE h[2] = { f->wake, f->timer };
            LARGE_INTEGER due;
            due.QuadPart = -(LONGLONG)(wait * 10000.0);
            if (SetWaitableTimer(f->timer, &due, 0, NULL, NULL, FALSE)) WaitForMultipleObjects(2, h, FALSE, INFINITE);
            else WaitForSingleObject(f->wake, (DWORD)wait + 1);
        } else {
            WaitForSingleObject(f->wake, (DWORD)wait + 1);
        }
        if (f->quit) break;
        wait = IDLE_WAIT_MS;
        AcquireSRWLockShared(&f->gate);
        if (f->active) wait = tick(c, f);
        ReleaseSRWLockShared(&f->gate);
        wait = MAX(1.0, wait);
    }
    return 0;
}

bool flow_start(rfb_client *c)
{
    rfb_flow *f = &c->flow;
    f->wake = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!f->wake) return false;
    f->timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!f->timer) f->timer = CreateWaitableTimerW(NULL, FALSE, NULL);
    f->samples = malloc(sizeof(u32) * FLOW_GRID_W * FLOW_GRID_H * FLOW_CELL_SAMPLES * FLOW_CELL_SAMPLES);
    f->thread = CreateThread(NULL, 0, flow_thread, c, 0, NULL);
    return f->thread != NULL;
}

void flow_stop(rfb_client *c)
{
    rfb_flow *f = &c->flow;
    if (!f->thread) return;
    InterlockedExchange(&f->quit, 1);
    SetEvent(f->wake);
    WaitForSingleObject(f->thread, INFINITE);
    CloseHandle(f->thread);
    f->thread = NULL;
}

void flow_free(rfb_client *c)
{
    rfb_flow *f = &c->flow;
    flow_stop(c);
    if (f->timer) CloseHandle(f->timer);
    if (f->wake) CloseHandle(f->wake);
    f->timer = f->wake = NULL;
    free(f->samples);
    f->samples = NULL;
    DeleteCriticalSection(&f->cs);
}
