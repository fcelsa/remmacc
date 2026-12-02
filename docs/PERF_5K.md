# Performance with the server, on a 5K Retina Mac over Tailscale (analysis, 2026-12-01/02)

Status: **implemented 2026-12-02** (section 9), not compiled on the Mac yet: awaiting the Mac build and a test on the same link. Sections 1–8 are the analysis that led there.

User, 2026-12-01: the system works, but on the same connection it is far from RustDesk; the Mac
now has a **5K Retina** display. User, 2026-12-02, after the first test: App Nap was "No" from
the start; **both sides are on cable, joined by Tailscale across the internet, and the Mac's
side is a radio link of 30/10 Mbit/s**; CPU during a session: remmaccd under 1 %,
screensharingd 2–5 %, WindowServer 12–15 %.

## 1. The first version was wrong

It assumed a LAN: a 1.6 ms TCP round trip read in a macOS kernel summary (from another day's
connection) made 25–130 ms look like delay added inside remmaccd, and App Nap the cause. App
Nap is off, and the 35–50 ms are simply the real path: Tailscale over the internet. The video
leaves the Mac on a **10 Mbit/s uplink over radio** (jitter, bursts). The App Nap test changed
nothing, as expected now.

## 2. What the logs show (2026-12-01 23:59 – 2026-12-02 00:03)

| Measure | Seen |
|---|---|
| Ping (client → server → client) | 36–86 ms, mostly 40–50: the network itself |
| Base RTT seen by the video (frame → acknowledgement, minimum over 10 s) | 28–72 ms |
| Link estimate | jumps between **1.4 and 29.8 Mbit/s** (the uplink is 10) |
| Bitrate target | follows it: **2.0 – 10.2 Mbit/s**, often 2–4 |
| Input → new picture | p50 **100–660 ms** (single values of 2–9 s are clicks that changed nothing: the metric then waits for the next change) |
| Frames sent while working | 4–12 fps; ~40/s captured and discarded as unchanged |
| Refinements | 1–5 every 5 s, also right after a change, while the user goes on |
| Client: decode, decoded → presented | 0.3 ms; 1–6 ms |
| CPU on the Mac | remmaccd < 1 % in Activity Monitor (2–14 % by our own count, with the capture's system work) |

The PC side is fine and the Mac is not busy. What costs is **how the stream uses a narrow,
jittery uplink**.

## 3. Causes

### 3.1 The rate estimate fades while nothing is sent, so the next burst starts poor

The bottleneck rate is the best sample of the last 10 s, and with no big frames it fades by 30 %
every 5 s. During normal work (read, then act) the screen is mostly still: in a minute the
estimate sinks from ~10 to 1.4–3 Mbit/s and the target to 2 Mbit/s. The next scroll or window
then comes out at 2 Mbit/s: blocky, and sharpened only later by refinements, which take the link
exactly when the user goes on. On the other side single bursts read 18–30 Mbit/s (they fill the
radio link's buffers, not the link): the target overshoots, queues, and is cut by a quarter.
A still screen says nothing about the link: the estimate should **stay** where the last real
measurements put it.

### 3.2 Refinements compete with the user's next input

After a large frame, once the screen is still for 250 ms, the same picture is encoded again up to
3 times, sharper (and bigger). On 10 Mbit/s a 100–200 KB refinement occupies the uplink for
80–160 ms; with at most 2 frames in flight, the frame of the next keystroke or scroll waits for it
to be sent and acknowledged. That is a large part of the 200–600 ms. A refinement should never
delay a new picture: started later (≥ 500 ms of stillness, and no input meanwhile), smaller, and
dropped as soon as something changes or an input arrives.

### 3.3 Frame size against the uplink

A 1440p frame of a scroll or of a window being moved is easily 50–150 KB: 40–120 ms of uplink
each. Two in flight plus the round trip make 150–300 ms before the newest picture can even start.
What a 10 Mbit/s uplink can carry smoothly is ~4–6 Mbit/s of video, ~10–25 KB per frame at
20–30 fps: for 2560×1440 that is little. Two levers:
- **cap each frame's size** (VideoToolbox data rate limits per short window), so a burst is spread
  over a few smaller frames instead of one huge one;
- **adapt the capture size to the link** as Screen Sharing does with "Auto" (×0.8 / ×0.6 on a slow
  link): fewer pixels, smaller frames, the PC enlarges with the *Nitido* filter. RustDesk does the
  equivalent with its quality setting.

### 3.4 In flight counted in frames, not in bytes

Two frames in flight: fine for big frames, too few for small ones (typing, a cursor's blink cost
one round trip each: ~22 fps at most at 45 ms), too many for huge ones. Counting **bytes in
flight**, kept near the link's bandwidth-delay product (7 Mbit/s × 45 ms ≈ 40 KB, plus a margin),
lets small frames flow and keeps big ones from queuing.

### 3.5 What we cannot see yet

The logs give the totals, not where each frame's time goes: capture → encoded, encoded →
written to the socket, written → acknowledged, and how long a changed picture waited for a free
slot. Without this every change above is an informed guess. A per-frame breakdown (p50/p90 every
5 s) costs nothing and should come first.

### 3.6 Not the cause

App Nap (off); the Mac's CPU; the PC's decoding and drawing; the logs; Screen Sharing during the
server's video (screensharingd 2–5 %).

### 3.7 To check: the path

Tailscale may relay through its DERP servers when it cannot connect the two sides directly: more
delay, and a rate cap. `tailscale ping <mac>` from the PC says "via DERP" or the direct address.
And does RustDesk go through Tailscale too, or its own path?

## 4. Proposed changes, in order

| # | Change | Expected effect |
|---|---|---|
| 1 | **Per-frame breakdown** in the server's 5 s log line (capture→encoded, waiting for a slot, encoded→written, written→ack, frame size p50/p90) | we see where the time goes |
| 2 | **Rate estimate that does not fade while idle**; bursts above the last stable estimate do not count until confirmed | no 2 Mbit/s start after a pause; no overshoot |
| 3 | **Refinements behind input**: after ≥ 500 ms still and no input, smaller, dropped when anything changes | input never waits for a refinement |
| 4 | **Bytes in flight** instead of 2 frames, near the bandwidth-delay product | typing flows; big frames do not queue |
| 5 | **Frame size cap** (VideoToolbox data rate limits) | no single 150 KB frame blocking the uplink |
| 6 | **Capture size adapted to the link** (×1 / ×0.8 / ×0.6 with hysteresis, keyframe on change) | smaller frames on a 10 Mbit/s uplink; the PC enlarges |

1–4 are internal to the server (one Mac rebuild, no protocol change). 5 and 6 change what the
picture looks like and want the user's judgment after a test.

## 5. Decisions for the user

1. Start with 1–4 together and measure (recommended), or 1 alone first.
2. Then 5 and 6 (adaptive capture size), after the measurements, or not at all.
3. The path check (`tailscale ping`) and how RustDesk connects.

## 6. What RustDesk does (its source, master, read 2026-12-02)

The user, 2026-12-02: `tailscale ping` starts via DERP, then goes direct, 40–90 ms; RustDesk uses
the same connection, so the comparison is fair. Files read: `src/server/video_qos.rs`,
`video_service.rs`, `video_service/static_refresh.rs`, `connection.rs`, `src/client/io_loop.rs`,
`libs/scrap/src/common/{codec,mod,hwcodec,vpxcodec,quartz}.rs`, `libs/scrap/src/quartz/*`.

| | RustDesk on macOS | remmacc today |
|---|---|---|
| Capture | CGDisplayStream, **physical pixels** (5120×2880 on a 5K Retina, `ENABLE_RETINA` on by default), BGRA, queue 3, no cursor, YUV conversion on the CPU, a full-frame compare to skip identical frames | ScreenCaptureKit at the client's picture size (2560×1440), BGRA, queue 6, no cursor, tile hashes under the dirty rectangles |
| Codec | "auto: H265 > H264 > AV1/VP9/VP8" when both sides can (hardware on the Mac), else VP9 software | HEVC (H.264 fallback), VideoToolbox |
| Rate control | **CBR** (libvpx `VPX_CBR`, hardware `RC_CBR`) | VideoToolbox low-latency, average bit rate only |
| Bitrate target | **from the resolution and a quality ratio**, not from a link estimate: `base_bitrate(w,h)` (presets, e.g. 2560×1440 = 3000 kbps, 3840×2160 = 5000) × ratio (Best 1.5, Balanced 0.67, Low 0.5), H.265 ×~1.1–1.5. A 5K picture at Balanced ≈ **6–6.5 Mbit/s** | from a link-rate estimate over frame acknowledgements: 1.4–30 Mbit/s read, target 2–10 |
| Adapting | a delay probe every second (`TestDelay`) against a slowly rising baseline: under 50 ms of excess **fps up, ratio ×1.15** every 3 s (only while the screen moves); from 150 ms **fps down**, ratio ×0.95…×0.5 | the target follows the link estimate; −25 % when frames queue |
| Frame rate | **paced**: one frame every 1/fps, fps 15 at start, 5–30 by delay (custom up to 120) | frames on change, up to 60, not paced |
| In flight | **one frame**: the capture loop waits until the client has fetched the frame (up to 3 s) | two frames |
| Still screen | **static refresh**: the last picture re-encoded and sent again, small, at the same rate, every 100 ms then every 1/fps, up to 20 (VP9) – 90 (H.265 VideoToolbox) times; **stopped by any new frame** | up to 3 refinements, from 250 ms, each possibly 100–200 KB, two in flight |
| Keyframes | none periodic (240 only while recording) | at start and on request |
| Downscaling | none (the client scales the picture) | none (we capture at the picture's size) |

## 7. What makes the difference here

RustDesk does not send fewer pixels (it sends four times ours) nor a better codec. On a
10 Mbit/s jittery uplink it wins by **keeping every frame small and regular**:

1. **CBR at a paced frame rate**: the per-frame budget is bounded (6 Mbit/s at 20 fps is ~37 KB).
   A big change is spread over several frames that keep coming; the picture is usable at once
   and sharpens over the next ones. We send one huge frame after a pause, then big refinements.
2. **A modest, stable target** from the resolution, lowered only when the delay grows. It never
   chases a link estimate, so a still minute does not drop it to 2 Mbit/s and a burst does not
   push it to 10.
3. **Sharpening by many small repeats, always preempted** by a new picture. With one frame in
   flight, a keystroke waits at most one small repeat frame, never a 150 KB refinement.
4. **Frame rate driven by delay**, which is what the user feels: fewer frames when the link
   queues, before the quality goes.

## 8. Revised proposal, and decisions for the user

Keep ScreenCaptureKit, HEVC, the tile hashes and the picture size; change how the stream is
paced and sized, the RustDesk way:

| # | Change | Where |
|---|---|---|
| 1 | Per-frame breakdown in the log (capture→encoded, waiting, written, acknowledged, size p50/p90) | video.m |
| 2 | **CBR + low latency** in VideoToolbox (`ConstantBitRate`, macOS 13+), with a per-frame size cap | video.m |
| 3 | **Paced frame rate**: at most one new frame per 1/fps; fps from 15 up to the client's choice, adapted to the delay (up below 50 ms of excess, down from 150 ms) | video.m |
| 4 | **Target from resolution × quality** (RustDesk's presets for the picture size, × ratio), lowered on delay, raised slowly while the screen moves; the link-rate estimator goes | video.m |
| 5 | **Static refresh instead of refinements**: the last picture re-encoded every 100 ms then 1/fps, up to ~30 times, dropped at once by a new picture | video.m |
| 6 | **One frame in flight** (as RustDesk), the acknowledgement as the "fetched" signal | video.m |
| 7 | A **quality choice** in the ⋯ menu: *Veloce* / *Bilanciata* (default) / *Migliore* — the client sends it as the bitrate ceiling it already sends (`max_kbps`), so no protocol change | main.c |

Server only, apart from 7: one Mac rebuild, no new protocol messages.

Decisions:
1. Adopt this model (2–6 together, after 1), as recommended; or step by step with a test after
   each.
2. The quality choice (7): yes, with *Bilanciata* as default; or not now.
3. The picture size stays the client's (2560×1440 in full screen); capturing at 5K like RustDesk
   is not proposed: four times the pixels for the same uplink.

## 9. As implemented (2026-12-02)

User, 2026-12-02: do not copy RustDesk one to one, the aim is to beat it, above all on little
bandwidth; for example a Retina display need not be captured at all its pixels; watch for
regressions and remove what becomes dead or obsolete (e.g. the user's choice of target fps).

**Where remmacc now differs from RustDesk on purpose**

| | RustDesk | remmacc |
|---|---|---|
| Pixels | the Retina display's physical pixels (5120×2880) | **at most the display's points** (2560×1440 on a 5K), and the client's picture size if smaller: a quarter of the pixels. The PC enlarges (*Nitido*). The ceiling is scaled down with the pixels when the server captures less than asked |
| Frame size | CBR at a fixed frame rate: every frame costs the budget, static ones included | **a per-frame budget without padding**: the encoder sees a regular 30 fps clock (`nextPts`) whatever the real gaps, so after a pause it does not spend the saved-up bits on one frame; frames only on change, so a still screen costs nothing |
| Pacing | a fixed fps, 5–30 by delay; one frame in flight | **no fps at all**: a frame leaves as soon as there is room: always one in flight, up to 3 while the bytes in flight fit the bandwidth-delay product. Typing (small frames) flows at the capture rate (60), a scroll (big frames) goes one at a time |
| Sharpening a still picture | re-sends the same picture 20–90 times at the same rate | **passes until they converge**: one at a time within the budget, stopped when a pass is under 2 KB or after 12, only after 200 ms still and **300 ms without input** (the server tells the video of every input), dropped by any change |
| Bitrate | resolution × quality ratio, raised ×1.05–1.15 every 3 s while the delay is low | the client's **quality** for its picture (600 / 1000 / 1700 kbit/s per megapixel) as the ceiling; start at 80 %; **only the queueing delay moves it** (each frame's round trip beyond the base and its own transmission): > 120 ms −20 %, > 300 ms −40 %, < 40 ms +10 % per second while the screen moves |

**Removed (dead or obsolete)**
- Server: the link-rate estimator (bottleneck samples, half windows, fading, `LINK_SHARE`,
  `RATE_MIN_BYTES`, `START_KBPS`, `CONGEST_MS`), the fixed 2 frames in flight, the 3 big
  refinements, the encoder's clock from the wall clock, the frame rate asked by the client as the
  encoder's expected rate.
- Client: the *Aggiornamenti al secondo* chips, `--fps`, the `MaxFps` setting (deleted from the
  registry at the next save), `srvs_set_fps`, `SRV_MAX_KBPS`. Screen Sharing keeps 30 updates/s
  at most (`RFB_MAX_FPS`), its default until now.

**Added**
- Client: *Qualità dell'immagine* chips in the ⋯ menu (with a paired server): Veloce /
  Bilanciata (default) / Migliore, setting `ImageQuality`; a change restarts the stream at the new
  ceiling (one keyframe). `srvs_ceiling_kbps`.
- Server: `video_input`; the 5 s log line with fps, refinements, Mbit/s, target of ceiling, frame
  KB p50/p90, and in ms p50/p90: wait for room, encode, write, acknowledgement (with the base).

**Not done yet** (after the measurements): capture in YUV 4:2:0 and luma-only hashing (CPU);
a send queue apart from the encoder's thread; a capture size below the points when even
*Veloce* queues (×0.8 / ×0.67, with hysteresis).

## 10. After the first test of section 9 (2026-12-02 23:03–23:10)

User: big changes clearly react better; clicks and typing still need to be quicker, and **good
pictures arrive too late**. Full screen should show a display at its real size, not enlarged.

Log: the target stays at the quality's ceiling (2.1–3.7 Mbit/s, one cut to 2.1 for a second, no
collapse); frames p50 1–10 KB but p90 20–80 KB with peaks of 142 and 219 KB (the per-frame budget
is ~15 KB: the low-latency encoder follows it on average, not per frame); encode 8–12 ms; ack p50
~55 ms (base ~30); waiting for room p90 50–240 ms behind the big frames. On the PC input → picture
p50 150–400 ms: 100–300 ms are not seen by the server's numbers.

Changes:
- **Measured**: input → first captured change (after a key press, a click or the wheel: the
  server tells the video which input expects a picture), and ScreenCaptureKit's delivery delay
  (the frame's display time to its arrival). The log line is written only while frames are sent.
- **Sharper sooner**: refinements from 150 ms of stillness (was 200), each pass with four budgets
  (`REFINE_TICKS`: the encoder's clock jumps four ticks, the link is idle then).
- **A hard size limit per frame** asked of the encoder (`DataRateLimits`: four budgets per tick,
  and the target over half a second); whether the low-latency encoder accepts it is logged. A
  dropped frame is encoded again from the same picture (a keyframe again if it was one); if the
  encoder drops twice in a row, the limit is removed (it would drop the same picture forever).
- **Client**: full screen shows the display at most 1:1, centred.
