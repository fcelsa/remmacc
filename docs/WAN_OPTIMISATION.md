# WAN optimisation of the server's video path (analysis, 2026-12-03)

Status: **closed** (2026-12-08, end of section 5): UDP dropped, Screen Sharing becomes the main path. Kept as a record of the survey. The rule
(user, 2026-12-03): no technique is adopted because it is fast in another product; each one is
weighed for *our* case, a 10 Mbit/s radio uplink on the Mac's side and 40–90 ms of round trip over
Tailscale, against image quality, latency, CPU/GPU on both sides, complexity, regressions and the
security design.

Background: [PERF_5K.md](PERF_5K.md) (sections 9–10: the pacing design as implemented and the last
test), [SERVER.md](SERVER.md) (step 0 measurements: HEVC text at 48–54 dB, the lossless layer
dropped). The virtual display is closed for good ([VIRTUAL_DISPLAY.md](VIRTUAL_DISPLAY.md)) and is
not part of this study.

## 1. Where the time goes today

Last live test: 2026-12-02 23:35–23:47, `build/remmaccd.log` and `build/gui.log`. Display 2 is the
5K Retina captured at 2560×1440 (its points); display 3 is 1920×1200 with an animated wallpaper.

| Step of one click or key press | Measured | Notes |
|---|---|---|
| PC → Mac (half the round trip) | ~20–45 ms | ping 31–118 ms, mostly 40–55 |
| The Mac's own reaction (app + WindowServer) | best 25–60 ms, often 100–900 ms | not measurable exactly yet, see below |
| ScreenCaptureKit delivery | p50 1–9, p90 3–16 ms | |
| Waiting for room in flight | p50 0, **p90 50–300 ms** | behind big frames and refinements |
| Encode | 8–12 ms (15–46 ms at a stream start) | |
| Write to the socket | 0 / 0 ms | the kernel takes everything at once |
| Transmission on the uplink | 2 KB ≈ 2 ms, 30 KB ≈ 25 ms, 80 KB ≈ 65 ms | at 10 Mbit/s |
| Acknowledgement round trip | **p50 45–80, p90 80–250 ms** (base 28–47) | jitter and queueing of the radio link |
| Decode, present | 0.3–1.8 ms, then ≤ 1 vsync (17 ms) | `Present(1, 0)`, frame latency 1 |

**Client, whole session: input → new picture p50 112 / p90 730 ms over 184 inputs.**

What the numbers say:
1. **The uplink is almost idle on average**: 0.1–1.2 Mbit/s sent, the target at its ceiling
   (2.3–3.7 Mbit/s) and never cut for long. Bandwidth is not the limit; **the tail is**: the p90
   comes from a new picture waiting behind a big frame or a refinement already in flight, and from
   the radio link's jitter.
2. **The size limit per frame is not honoured strictly**: with a limit of 29–47 KB, frames of
   62–80 KB still go out (p90), and the encoder also **drops** frames at the limit (1–7 per 5 s,
   mostly at stream starts: the keyframe). Each drop costs one more encode (~12 ms) of the same
   picture before anything leaves.
3. **The reaction measure is biased.** Both sides take "the first change after an input". On
   display 3 the animated wallpaper changes 20 times a second, so the server reads 8–53 ms and the
   client 36–45 ms, less than one round trip: that is the wallpaper, not the click. On display 2 a
   click that changes nothing is matched with whatever changes next (values of 0.9–1.7 s). Neither
   the Mac's real reaction nor our real input → picture time is known; the comparison with
   RustDesk is by feel only.
4. **We do not know whether the uplink loses packets.** TCP inside Tailscale (WireGuard over UDP)
   retransmits silently; a loss on the radio link stalls every byte behind it for at least one
   round trip (head-of-line blocking). It would show as the ack p90, but so does plain jitter.

## 2. How other products do it

### Microsoft RDP (graphics pipeline, MS-RDPEGFX)
- **Content classes**: RemoteFX tells text, synthetic images, natural images and video apart and
  gives each its own codec; in "mixed mode" text (about 80 % of the data, per Microsoft) goes
  through a text codec and the rest through H.264. Mixed mode is software encoding only; full-screen
  AVC/HEVC is the alternative and does worse on text-heavy screens.
  ([RemoteFX adaptive graphics](https://techcommunity.microsoft.com/blog/microsoft-security-blog/remotefx-adaptive-graphics-in-windows-server-2012-and-windows-8/247454),
  [AVD graphics encoding](https://learn.microsoft.com/en-us/azure/virtual-desktop/graphics-encoding))
- **AVC444**: 4:4:4 text quality through 4:2:0 hardware encoders and decoders (two 4:2:0 streams);
  4:2:0 is the default, and 4:4:4 "will use more bandwidth".
  ([RDP 10 AVC/H.264 improvements](https://techcommunity.microsoft.com/t5/microsoft-security-and/remote-desktop-protocol-rdp-10-avc-h-264-improvements-in-windows/ba-p/249588),
  [AVC444 bitmap stream](https://learn.microsoft.com/en-us/openspecs/windows_protocols/ms-rdpegfx/844018a5-d717-4bc9-bddb-8b4d6be5dd3f))
- **Progressive codec**: a picture is sent in passes of rising quality; if the screen changes
  before the last pass, the remaining passes are cancelled. On a WAN the first pass is coarser.
  ([progressive codec](https://learn.microsoft.com/en-us/openspecs/windows_protocols/ms-rdpegfx/f8c3c134-bf99-45eb-be7e-d22c8178255f),
  RemoteFX adaptive graphics above)
- **Caches**: a bitmap cache (100 MB by default, persistent bitmaps, cache import at connection).
  ([cache import reply](https://msdn.microsoft.com/en-us/library/0c4d88f8-50dc-465a-ab00-88a3fe0ec3c5))
- **Flow control**: the client acknowledges every frame (`RDPGFX_FRAME_ACKNOWLEDGE_PDU`) with the
  bytes it still has queued (`queueDepth`); the server throttles on it.
  ([frame acknowledge](https://msdn.microsoft.com/en-us/library/hh536537.aspx))
- **UDP transport** (MS-RDPEUDP): a reliable mode with retransmission and a lossy mode without,
  both with forward error correction, secured with TLS / DTLS; Azure's RDP Shortpath uses its own
  rate control (URCP). ([MS-RDPEUDP](https://learn.microsoft.com/en-us/openspecs/windows_protocols/ms-rdpeudp/2744a3ee-04fb-407b-a9e3-b3b2ded422b1),
  [RDP Shortpath](https://learn.microsoft.com/en-us/azure/virtual-desktop/rdp-shortpath))

### Sunshine / Moonlight (game streaming)
- Video as RTP over UDP, Reed-Solomon FEC per block of a frame, **20 % by default** (the encoder's
  bitrate is lowered by as much). Video encryption is optional; input is always encrypted.
- Loss: **reference frame invalidation** (the next frame references an older good one) where the
  decoder and encoder support it, otherwise a new IDR; the client can even predict a loss from
  the missing packets.
- The host repeats frames to keep a minimum rate (`minimum_fps_target`, default half the fps).
- Bitrate is the user's choice (the host may cap it); no adaptive control was found in the parts
  read. A LAN-first design.
  ([moonlight-common-c](https://github.com/moonlight-stream/moonlight-common-c),
  [RtpVideoQueue.c](https://github.com/moonlight-stream/moonlight-common-c/blob/master/src/RtpVideoQueue.c),
  [Sunshine configuration](https://docs.lizardbyte.dev/projects/sunshine/latest/md_docs_2configuration.html))

### Parsec
- Own protocol "BUD" on UDP with DTLS 1.2: TCP-like reliability, but **no TCP congestion control**:
  the bitrate itself is the control, adjusted continuously; no buffers on video, so congestion must
  be detected before it builds up.
  ([Parsec's protocol post](https://parsec.app/blog/a-networking-protocol-built-for-the-lowest-latency-interactive-game-streaming-1fd5a03a6007),
  [technology page](https://parsec.app/technology))
- Related research: cloud-gaming congestion control aiming at near-zero self-induced queueing
  ([Pudica, NSDI '24](https://www.usenix.org/system/files/nsdi24-wang-shibo.pdf)).

### AnyDesk
- Proprietary "DeskRT" codec made for user interfaces; it sends the parts of the screen that
  change. Only vendor claims are public (60 fps, ~100 kbit/s); no internals.
  ([AnyDesk performance](https://anydesk.com/en/performance))

### AskLink (连连控, Shanghai Kongkong Technology)
- A cross-platform remote control app. The app notes say a TCP forwarding mode is used **when UDP
  is not available**, so UDP is its main transport; everything else published is marketing
  (high frame rate, "acceleration" on weak networks, lower CPU).
  ([asklink.com](https://asklink.com/), [App Store](https://apps.apple.com/app/id6444908701))
- To confirm with the user: AskLink is what was meant, or AnyDesk.

### NoMachine (NX)
- H.264, VP8 or MJPEG inside the NX protocol; video and audio go over **UDP by default** with TCP as
  fallback. Lossless or lossy, with **progressive (multi-pass) refinement chosen from the activity on
  screen**.
  ([NoMachine KB: codecs](https://kb.nomachine.com/?p=761), [KB](https://kb.nomachine.com/?p=836),
  [KB](https://kb.nomachine.com/?p=893))

### HP Anyware (Teradici PCoIP)
- UDP ("better suited… than TCP… over high latency networks"), **build-to-lossless** (a lossy
  picture refined to exact). PCoIP Ultra switches between CPU and GPU encoding by the amount of
  pixel change.
  ([About PCoIP](https://anyware.hp.com/web-help/pcoip/anyware-architecture-guide/2024.10/about-pcoip),
  [PCoIP Ultra](https://anyware.hp.com/web-help/pcoip_client/mac/22.07/features/pcoip/ultra-common))

### HP ZCentral Remote Boost (HP RGS)
- Default codec HP3, 4:4:4, sending only the pixels that change; "Advanced Video Compression"
  (4:2:2) for video and 3D, not advised for fine lines; both capped at 30 updates/s by default;
  lossless codecs for medical imaging.
  ([HP community: codecs](https://h30434.www3.hp.com/t5/HP-ZCentral-Remote-Boost-and-Connect/Technical-Specifications-on-the-different-CODECs/m-p/7887498),
  [Remote Boost configuration guide](https://h30434.www3.hp.com/psg/attachments/psg/RGS/5040/1/Remote%20Boost%20Configuration%20Guide.pdf))

### Chrome Remote Desktop (WebRTC)
- The encoder's bitrate is changed **only when it moves by more than 30 %**, because the encoder
  loses quality each time it is reconfigured; when the link is underused the encoder would pick its
  finest quantizer and make frames too big, so a coarser minimum is set and "the quality will be
  topped off later". Frames carry a quality value, 100 = lossless.
  ([webrtc_frame_scheduler_simple.cc](https://chromium.googlesource.com/chromium/src/+/69.0.3466.2/remoting/protocol/webrtc_frame_scheduler_simple.cc),
  [video_stats.proto](https://sources.debian.org/src/chromium/139.0.7258.127-1/remoting/proto/video_stats.proto))

### Apple
- **Screen Sharing on slow links (Apple's own fix, 2011)**: on a 500 kbit/s, 50 ms link, 125 KB
  waited unsent in the 128 KB send buffer, about two seconds per byte. The fix was
  `TCP_NOTSENT_LOWAT` at 16 KB: the app writes only when the unsent backlog is low and stays "just
  one frame ahead". For 60 fps screen sharing the draft suggests ~20 ms of backlog (35 ms with
  pipelined capture and compression); 16 KB is already too much below 250 kbit/s.
  ([draft-cheshire-sbm, sections 3–7](https://www.ietf.org/archive/id/draft-cheshire-sbm-04.txt),
  [WWDC22: Reduce networking delays](https://developer.apple.com/videos/play/wwdc2022/10078/))
- **High Performance Screen Sharing**: UDP 5900–5902, 4:4:4, 75 Mbit/s for one 4K display, Apple
  silicon on both sides: a LAN-class design, not for a 10 Mbit/s uplink.
  ([Apple: High Performance screen sharing](https://support.apple.com/guide/remote-desktop/apdf8e09f5a9/mac))
- **VideoToolbox**: long-term references (`kVTCompressionPropertyKey_EnableLTR`, refresh frames on
  request) exist, scarcely documented
  ([forum](https://developer.apple.com/forums/thread/703292)); HEVC 4:4:4 encoding is only reachable
  through undocumented profiles ([forum](https://developer.apple.com/forums/thread/837412)).

### RustDesk
Studied from its source in [PERF_5K.md](PERF_5K.md) §6–7: physical pixels, CBR at a paced frame
rate (5–30 fps by delay), one frame in flight, "static refresh" re-sends of a still picture.

## 3. Patterns, and where remmacc already is

| Pattern | Who | remmacc |
|---|---|---|
| Send only what changed | everyone | yes: tile hashes, frames only on change |
| Coarse first, then refine, cancelled by a change | RDP progressive, NX, PCoIP, CRD | yes: refinements after 150 ms still and 300 ms without input, until they converge |
| Rate from delay, not from a bandwidth estimate | Parsec, RustDesk | yes: queueing delay cuts the target |
| Frame acknowledgements as flow control | RDP (`queueDepth`), RustDesk | yes: in flight by frames and bytes |
| Fewer pixels for a Retina display | Screen Sharing "Auto" | yes: at most the display's points |
| Cursor drawn locally | all | yes |
| UDP with own reliability / FEC / congestion control | RDP, Moonlight, Parsec, NX, PCoIP, AskLink | **no**: TCP inside Tailscale (which is UDP underneath) |
| Little unsent data in the sender's kernel | Apple Screen Sharing | **no**: default send buffer |
| 4:4:4 for text | RDP AVC444, RGS HP3, Apple HP | no: HEVC 4:2:0 (text 48–54 dB, step 0b) |
| Text codec / lossless layer | RDP mixed mode, PCoIP, NX | dropped in step 0b (cost more than the video) |
| Picture caches across time | RDP bitmap cache | no |
| Loss recovery without a keyframe (RFI, LTR) | Moonlight | not needed on TCP |
| Encoder reconfigured only on large changes | Chrome Remote Desktop | no: every ±10–40 % step |

Most of what makes the others good on a WAN is already in place. The real differences left are
the **transport** (UDP everywhere else), the **sender-side backlog**, and the **tail latency** our
own pacing adds; and we cannot yet measure the one thing the user feels.

## 4. Candidates, with pros and cons for our case

Effect columns: what a 10 Mbit/s uplink with 40–90 ms of round trip should gain. "Proto" = a
protocol change (the client validates the video flags strictly: a new flag must be announced by
the client first, or an older client would reject every frame).

### A. Measure first

| # | Candidate | Expected effect | Pros | Cons / risks |
|---|---|---|---|---|
| A1 | **Frame flag "first change after input"** (open proposal 1), with the changed tiles that were already animating in the last ~0.5 s ignored, and the input's sequence number | exact input → picture on the PC, and the Mac's real reaction on the server, also with an animated wallpaper | the one number that decides everything else; costs nothing at run time | Proto (flag + client announces it); two-side build |
| A2 | **TCP statistics in the server's 5 s line** (`TCP_CONNECTION_INFO`: smoothed RTT and variance, retransmitted packets, congestion window, bytes unsent and unacknowledged) | tells whether the radio uplink loses packets, and whether bytes wait in the Mac's kernel | decides D1 and B3 on data; server only, a few lines | none (read-only statistics) |
| A3 | **Glass-to-glass test**: a phone's slow-motion video (240 fps) of the PC keyboard and screen, remmacc then RustDesk, same Mac, same apps | the real difference the user feels, independent of our own clocks | no code; fair comparison | the user's time; 10–20 key presses per tool |

### B. The first picture after an input

| # | Candidate | Expected effect | Pros | Cons / risks |
|---|---|---|---|---|
| B1 | **The first frame after an input skips the bytes-in-flight rule** (open proposal 3), once per input, still within `MAX_IN_FLIGHT` | removes "wait" for that frame: p90 50–300 ms → ~0 when a big frame or a refinement is in flight; the frame still queues behind those bytes in TCP, so the gain is up to one ack round trip (45–80 ms) | small, server only; targets exactly the p90 | a burst of typing could add queueing: one bypass per input, none while a bypassed frame is in flight |
| B2 | **Smaller refinement passes while the user is active**: a pass sent within ~1 s of an input gets 1–2 budgets instead of 4 | a refinement in flight costs ≤ 15–30 KB (12–25 ms on the uplink) instead of up to 60 KB (50 ms) when the next input comes | small, server only | sharpening after an action takes a few more passes (the user asked for sharp pictures sooner: a trade-off for the user) |
| B3 | **`TCP_NOTSENT_LOWAT`** on the server's socket (Apple's own Screen Sharing fix), ~16–32 KB or ~20 ms at the target | audio, cursor and clipboard records no longer wait behind a whole big frame in the kernel; "room" could use the kernel's real unsent bytes | the API is Apple's, made for this case | our video is already limited by acknowledgements, and an encoded P-frame cannot be dropped once encoded (later frames reference it): the gain is small unless A2 shows bytes waiting in the kernel; the sending thread must handle "not writable now" |
| B4 | A send queue apart from the encoder's thread (earlier candidate) | none measurable: write is 0/0 ms | — | complexity for nothing: **not proposed** |
| B5 | Present without waiting for vsync (tearing allowed) | −0–17 ms, ~8 on average | client only | tearing during scrolls; the user would see it: not proposed unless A3 shows the PC side matters |

### C. Frame size

| # | Candidate | Expected effect | Pros | Cons / risks |
|---|---|---|---|---|
| C1 | **Keyframes exempt from the size limit** (open proposal 2) | no drop-and-encode-again at every stream start, display switch, resize: −12–30 ms to the first picture, and no dropped refinements of it | tiny, server only | the keyframe is as big as it needs (60–80 KB, 50–65 ms on the uplink); it is so today anyway after the drop |
| C2 | **Look at the drops of ordinary frames**: 1–7 drops per 5 s outside starts mean the encoder drops rather than compresses harder; try a softer limit (e.g. 6 budgets) or the limit only over half a second | fewer +12 ms re-encodes; the p90 sizes show the hard limit is not honoured anyway | server only; measurable in the same log | the cap's purpose (no 150 KB frame) must still hold: check the p90 sizes after |
| C3 | **Discard unchanged frames earlier** (open proposal 4), and **YUV capture** (`420v`) with luma-only hashing (earlier candidate) | CPU on the Mac: hashing half the bytes; ~40 unchanged frames/s captured with the animated wallpaper | lower CPU; VideoToolbox then gets the YUV it wants | no latency gain (capture is 1–16 ms, hashing is part of it); YUV capture needs the hashing rewritten and a colour check: **later, for CPU only** |
| C4 | **Capture below the points when even *Veloce* queues** (×0.8 / ×0.67 with hysteresis) | 35–55 % smaller frames in heavy moments | proven idea (Screen Sharing "Auto", RDP's coarser first pass) | blur on text, a keyframe at each switch; the data shows no sustained queueing (target at the ceiling): **not now** |
| C5 | CBR (as RustDesk) | — | — | every frame padded to the budget: typing frames 15 KB instead of 2 KB: **not proposed** |

### D. Transport

| # | Candidate | Expected effect | Pros | Cons / risks |
|---|---|---|---|---|
| D1 | **Video over UDP** with our own reliability, FEC and congestion control (RDP, Moonlight, Parsec, NX, PCoIP, AskLink) | removes TCP's head-of-line stalls and cwnd drops **when the uplink loses packets**; nothing otherwise | the one structural advantage the others have | very large: reliability, FEC, rate control, Noise over datagrams (explicit nonces, replay window), a second port through the firewall, a new audit surface; Tailscale already puts us on UDP underneath. **Only if A2 shows real retransmissions** |
| D2 | Video and control on two TCP connections | none: input goes the other way and is never behind the video | — | **not proposed** |

### E. Quality per bit

| # | Candidate | Expected effect | Pros | Cons / risks |
|---|---|---|---|---|
| E1 | **Bitrate changes with hysteresis** (Chrome Remote Desktop: reconfigure only on ≥ 30 % changes; or at most once every few seconds) | fewer encoder reconfigurations; whether VideoToolbox loses quality on each is unverified | small, server only | slower reaction to a congested uplink; must keep the fast cuts (> 300 ms of queue) |
| E2 | 4:4:4 (AVC444 two-stream, or HEVC 4:4:4) | sharper coloured thin text | — | step 0b: black text already indistinguishable, coloured text "hardly visible at 1:1"; more bits on a 10 Mbit/s uplink; VideoToolbox 4:4:4 undocumented; Windows HEVC 4:4:4 decode depends on the GPU: **not proposed** |
| E3 | Text codec / lossless layer | — | — | measured in step 0b: costs more than the video: **not proposed** |
| E4 | Picture cache / long-term references (RDP bitmap cache, VideoToolbox LTR) | smaller frames when switching back and forth between two windows | — | LTR scarcely documented, needs acknowledged tokens; uncertain gain: **not now**, maybe a study later |
| E5 | Repeated frames at a minimum rate (Moonlight, RustDesk) | — | — | bytes for nothing on a still screen; we refine instead: **not proposed** |

### F. Not about speed

| # | Candidate | Note |
|---|---|---|
| F1 | **Idle auto-stop** (client side, after 15 min without input or change) | saves the Mac's capture and the uplink when a session is forgotten; a user-experience decision, separate from this study |

## 5. Recommended order

1. **Measure** (A1, A2, and A3 if the user has the time): without an exact input → picture we
   cannot tell an improvement from noise, nor compare with RustDesk fairly. One build on both
   sides (A1 needs the client), then one test on the same link: typing, clicks, a scroll, a
   window switch, on display 2 *and* on display 3.
2. **Small server-side changes aimed at the tail**: C1 (keyframes exempt), B1 (input frame skips
   the bytes rule), C2 (softer limit if the drops persist), and B2 if the user accepts slightly
   slower sharpening after an action. Each one is visible in the same 5 s line; test together or one
   at a time, as the user prefers.
3. **Decide on the measurements of step 1**:
   - retransmissions on the uplink → D1 (UDP) becomes worth a dedicated analysis; none → D1 is
     closed;
   - bytes waiting in the Mac's kernel → B3 (`TCP_NOTSENT_LOWAT`);
   - the Mac's own reaction dominating → nothing in our pipeline can help further; say so.
4. **Later, for CPU and housekeeping**: C3 (earlier discard, YUV capture), E1, F1.

Not proposed, with the reason in the tables: B4, B5, C4 (for now), C5, D2, E2, E3, E4 (for now),
E5.

**Update, 2026-12-03 (user):** no long measurement campaign; study UDP (D1) in depth now. A
prototype (UDP video with NACK resends and a fallback to TCP) was built and tried live.

**Closed, 2026-12-08 (user):** UDP is dropped and its code removed from the history. After
independent field tests it brings no real performance gain for us: its value is reaching Macs
behind firewalls and NAT, which Tailscale (or another VPN) already does, and we keep the
stability of one TCP connection. In the same decision, **Screen Sharing (Apple's protocol)
becomes the main way to reach and work on the Mac**, to be optimised as far as the protocol allows
and tested back to macOS 12 Monterey; the remmacc server stays, for file transfer above all
([APPLE_PATH.md](APPLE_PATH.md)).

## 6. Decisions for the user

1. Order: measure first (A1 + A2), or measure and the small changes of step 2 in one build.
2. A3: willing to film both tools in slow motion for a fair comparison?
3. B2: smaller refinements while the user is active (sharpening a little later after an action):
   yes or no.
4. "AskLink" in the brief: AskLink (连连控) or AnyDesk?
5. D1 (UDP) only on evidence from A2: agreed?
