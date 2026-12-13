# macOS Screen Sharing: protocol notes

These are working notes for remmacc. Each item is marked by how sure we are of it:

- **[verified]**: observed against the test Mac (192.168.1.10).
- **[sources]**: taken from public reverse-engineering work and not yet verified here.
- **[todo]**: still to investigate.

## 1. What the Mac exposes (observed 2026-11-21)

| Item | Value | |
|---|---|---|
| Port | TCP 5900 | [verified] |
| ProtocolVersion | `RFB 003.889\n` (Apple variant) | [verified] |
| Security types | `30 33 36 35` (the same whether the client replies 3.889 or 3.8) | [verified] |
| Type 30 parameters | generator = 5, key length = 512 bytes (RFC 3526/5054 MODP 4096-bit prime) | [verified] |
| Types 33/35/36 | the server sends nothing after the selection: the client speaks first | [verified] |
| SecurityResult (when replying 3.8) | u32 big-endian + reason string (`"Authentication or authorization failure"`) | [verified] |

## 1b. Measurements (2026-11-21, mac-m4)

- **Successful login** with type 30 in about 0.3 s. Decoding is correct (BGRX colours, verified screenshot).
- **Desktop**: two displays in one framebuffer of **4480x1440**. The 2560x1440 display sits at 0,0. The 1920x1200 display sits at 2560,154.
  - Sometimes ServerInit says 1920x1080 and a DesktopSize to 4480x1440 follows about 1-2 s later.
- **Network path**: 192.168.1.10 is reached through a **Tailscale subnet route** advertised by `mac-m1`, a direct peer at a public IP.
  - RTT is 48-323 ms (about 85 ms average), with some ICMP loss.
  - The PC's local LAN is also 192.168.1.0/24, so the route overlaps it.
- **Effective throughput about 1.5-2.5 Mbit/s.** This is the real bottleneck.
  - ZRLE: the 2560x1440 rect was 3.0 MB, with about 0.8 s server wait (encode plus RTT) and **10.2 s of transfer**.
  - ZRLE: the 1920x1200 rect was 1.3 MB with 6.7 s of transfer.
  - Raw: no rect completed within 20 s (about 26 MB of data at that throughput).
- **Conclusion**: the Mac's ZRLE encoder is fast enough. Lossless standard encodings are too heavy for this link. What is needed is fewer bytes (server-side scaling, lossy codec, single display, lower colour depth), not more client speed.

## 1c. Phase 2: Apple dialect implemented in remmacc (default; `--proto 38` for standard VNC)

Sequence in `src/rfb_apple.c` and `src/rfb.c`, byte layouts from §3.

1. **Handshake**
   - Reply `RFB 003.889` and authenticate with type 30, keeping MD5(DH secret) as the **wrap key**.
   - On 3.889 the SecurityResult is the word alone, with no reason string.
   - ClientInit is `0x81`. Extended ServerInit: `u16 0 | u32 flags | 16-byte bitmap | name` (no length prefix).
2. **Prelude** in clear, in a single write:
   - ViewerInfo, 66 bytes
   - SetMode control `0a 00 00 01`
   - AutoPasteboard `15 00 00 01 00 00 00 00`
   - SetEncryption `12 00 00 01 00 01 00 01 00 00 00 01` and `12 00 00 02 00 01 00 00`
3. **Rekey**
   - The Mac sends an FBU with one 1103 rect. Its body is `u32 generation | ECB(key) | ECB(iv)` under the wrap key.
   - Only Bell and MiscStatus may precede it.
4. **Record layer** (`src/net.c`)
   - Wire: `u16be ct_len | AES-128-CBC( u16be body_len | body | zero filler | SHA1(u32be seq | preceding plaintext) )`.
   - Each direction has its own CBC chain and its own counter starting at 0. Both directions start from the same key and IV.
   - The trailer is checked in constant time before the data is used.
5. **Encodings, in records**
   - SetPixelFormat (BGRX).
   - SetEncodings: `16, 6, 0, -239, 1100, -223, 1101, 1105, 1107, 1109, 1110, 1103, -224`.
     - Requesting 1011/1002 is left for the codec phase.
     - 1104 is not requested.
   - Optional SetServerScaling `08 00 | f64be`, then FBUR.
6. **Displays**
   - Encoding 1105 carries the layout:
     - header 0x14: [6] fb w, [8] fb h, [10] current display (0xFFFFFFFF = all), [18] count
     - per-display record 0x38: [0] f64 density, [8] f64 scale, [16] id, [28] pixel rect top/left/bottom/right, [36] flags with bit0 = main
   - remmacc picks the **main display** and sends `SetDisplay 0d 00 00 00 | u32 id` (once per target).
   - Until the Mac switches, or if it ignores the message, the client **crops** to that display's region inside the combined framebuffer. FBUR and pushes are limited to that region.
7. **Push updates**: `09 00 00 01 | u32 µs | x | y | w | h`, armed after every layout. The interval adapts to the receive + decode cost (≥ 33 ms, ≤ 1 s).
8. **Input**
   - Pointer: coordinates relative to the visible area, plus the crop offset, divided by the display's `scale` factor.
   - Buttons on 3.889: right = 0x02, middle = 0x04.
   - Option = Meta_L (0xFFE7). On macOS, Alt/Super mean Command.
9. **Apple server messages**: 0x14 MiscStatus (`u8, u16 len, body`) and 0x1F pasteboard (15-byte header + compressed data, skipped for now).

**Verified on the real Mac (2026-11-21, Mac16,10 = Mac mini M4, macOS lock screen):**
- **Record layer** [verified]: the session key arrives about 0.5 s after the prelude. Dozens of encrypted records were decrypted without integrity errors.
- **Extended ServerInit** [verified]: flags `0x52`, client-message bitmap `bf f6 e7 2f ec 00…`.
- **Layout** [verified]: two displays, id=2 [main] 0,0-2560,1440 and id=1 2560,154-4480,1354, current display = ALL.
- **SetDisplay honoured** [verified]: about 160 ms later a new layout arrives with `framebuffer 2560x1440, current display 2`. From then on the Mac sends only the main display.
- **SetServerScaling 0.5** [verified]: the layout comes back with scale 0.5 and pixel rects halved, and the framebuffer is 1280x720.
- **ZRLE on the animated lock-screen wallpaper**: the Mac resends the whole screen at every frame.
  - 1.4–1.8 MB per frame at 2560x1440.
  - 0.6–1.1 MB per frame at 1280x720, so only about 1.5x smaller: gradients with dithering compress poorly when lossless.
  - Effective link throughput 2–10 Mbit/s.
- **Still to verify**: pointer coordinates with a selected display (needs the GUI with control).

## 1d. Apple codecs implemented (2026-11-21)

- **1011 adaptive (MVS)**, in `src/mvs.c`, ported from Vesper (MIT):
  - Body: u32 length, then kind (0 base pass, 1 refinement, 2 quantisation tables of 129 bytes).
  - Base pass: two MSB-first bit streams (commands; operands from the offset given by the u24 at bytes 3–5). Each closes with `0x6d`.
    - 3-bit commands with repeat counts: white fill, left/above copy, bilevel, solid colour, Rice-coded DCT, cached tile.
  - Refinement: 2-bit selector per tile, closing with `mvs`.
    - Luma is coded as differences from the base-pass baseline.
    - Chroma DC is one step; chroma AC uses JPEG Huffman coding.
  - Cache of 64,999 coefficient entries, written FIFO.
  - libjpeg `islow` IDCT and full-range YCbCr.
- **1002 thousands**: a session-wide zlib stream of big-endian RGB555, rows unpadded.
- Requested lists:
  - Adaptive: `1011, 1002, 16, 6, 0` + pseudo-encodings.
  - Thousands: `1002, 16, 6, 0`.
  - Full: `16, 6, 0`.
- A quality change during the session sends a new SetEncodings and a full FBUR.
- **Verified on the real Mac (2026-11-21, 17-minute session)**:
  - The Mac sends **only 1011** (3,482 rects, no ZRLE) and the decoder never lost sync.
  - The first full 2560x1440 frame took **46 KB** for the base pass plus **129 KB** of refinement, against 1.4–1.8 MB with ZRLE.
  - The Mac then refines in 2560x200 strips (6–26 KB each).
  - SetServerScaling during the session (0.5, 0.33, 0.75) produced layouts of 1280x720, 845x475 and 1920x1080.
  - MiscStatus command 4 seen; meaning unknown.

## 1e. Precise scrolling and High Performance mode

- **0x17 precise scroll**, offered by the Mac:
  - In the client-message bitmap of the extended ServerInit (`bf f6 e7 …`), byte 2 bit 0 is set.
  - Layout: `17 00 | u16 54 | u16 1 | u16 11 | 3×i16 lines | 3×i32 lines 16.16 | 3×i32 points | 12 zero | u32 2 | u16 x | u16 y`, axes x, y, z.
  - On the wire up/left are positive (from Vesper).
  - remmacc sends `points = delta/120 × speed`, keeping the fractional remainder, with the pointer as last sent.
  - Fallback: classic buttons 8/16/32/64, one press per 40 points.
- **High Performance** (from the rootshell README, not verified):
  - The top Mac-to-Mac mode uses **HEVC over UDP**, adaptive 0.3–60 Mbit/s, up to 4K60.
  - Video and audio use **AES-256 SRTP**, and remote audio comes with it.
  - "Match Client Sizing" creates a virtual display on the Mac at the client's exact resolution.
  - rootshell's protocol engine is not public. Negotiation, ports and keys are unknown.
  - The "virtual display at the client's resolution" idea is the subject of the virtual display investigation (see `docs/HANDOFF.md`).

## 1f. Early closes and diagnostics (step 1, 2026-11-22)

- **Observed**: 4 of 10 sessions dropped. Each was the first connection after a pause, on both the M4 and the M1.
  - The Mac closes the TCP connection 0.07–2 s after the record layer is active, before sending the layout.
  - The next attempt always succeeds.
  - Likely cause (the user's hypothesis, consistent with the logs): **the Mac is in standby**. Displays and WindowServer are asleep, and the Mac accepts the session only once it is really awake.
    - On the M4 the failed ServerInits show the 1920x1080 placeholder.
    - ~~MiscStatus 5/6 = displays asleep/awake~~ — **disproved** (2026-11-22 log): `00 01 00 05` … `00 01 00 06` arrive in bursts mid-session, mixed with `0b`/`0c`, and one burst came 150 ms before a new layout. They look more like "display reconfiguration begin/end"; 0x0b/0x0c are still unknown.
    - Test of 2026-11-22 (M4 after sleep): no drop. The ServerInit was still the 1920x1080 placeholder and arrived 1.1 s after the SecurityResult (normally ~0.1 s), so the Mac was waking up, but it did not close. The retry has **not been seen live yet**.
- **Scaling anomaly (2026-11-22)**: SetServerScaling 0.8 / 0.75 sent mid-session was applied only after **110 s and 76 s**, together with a 5/0c/06 burst. In earlier sessions the Mac applied it within 50 ms. Cause unknown. Planned mitigation: if no layout at the new scale arrives within ~1 s, resend the message and a full FBUR.
- **Remedy in remmacc**: up to 2 automatic retries, about 2 s apart (time to wake up), **only** when all of these hold:
  - authentication succeeded;
  - nothing has arrived yet (no layout, no pixels);
  - the socket was closed.
  - The password is kept only for that window, encrypted with `CryptProtectMemory` (DPAPI, current process). It is wiped as soon as the session is up, or at the end.
- **Log**:
  - each update now shows `network` and `decode` (CPU) separately;
  - every 5 s a `summary` line gives updates/s, KB/s, Mbit/s, Mpx/s and decode CPU (% of one core);
  - every MiscStatus is logged in hex.

## 1g. Flow control and focus mode (step 2, 2026-11-22)

- **What the 2026-11-22 log showed** (13 min on the M4, 16.8k updates):
  - Decode used 5% of one core on average, 31% at peak. The limit is the link, not the CPU.
  - 731 updates were above 100 KB, 148 KB on average. Each took 207 ms on the wire and came back-to-back, with server wait ≈ 0.
  - There were runs of up to 88 consecutive full-screen frames.
  - The client used to send a new incremental request as soon as each update header arrived, and pushes were armed on top. So the link stayed full of frames that were already stale.
- **Now** (`src/rfb_flow.c`, own thread):
  - **Requests.** One incremental request is in flight. It is sent once an update has arrived and the pacing interval has passed. RFB servers coalesce the changes, so skipped animation frames are never encoded.
  - **Interval.** It is the largest of 1/30 s (fixed since 2026-12-02; before, a menu choice), 1.25 × avg_update_bytes / link estimate, and 1.2 × the average decode time, clamped to 16.7 ms–1 s.
    - The link estimate is an EWMA of bytes/ms over updates of 16 KB or more.
    - Apple pushes (0x09) are re-armed with this interval when it moves by more than 25%, checked every 500 ms.
  - **Stall guard.** If no update has arrived for 2 s, an incremental request is resent.
- **Focus mode** (the user's idea for the animated login screen, generalised):
  - We cannot know for sure that the Mac is on the login window. No known message says so; 0x0b and 0x0c are still unknown. Detection therefore looks at the picture itself.
  - Once a second, 16×9 cells × 8×8 sampled pixels are compared with the previous snapshot.
    - A cell counts as changed when at least 25% of its samples differ by |ΔB|+|ΔG|+|ΔR| > 60.
    - If 70% of the cells change for 3 windows in a row, with no scroll or drag in the last 2 s, the push region and the paced requests shrink to a rectangle around the pointer. The rectangle is max(800×480, 40% of each side), or the view centre if no pointer event was sent yet. It re-centres when the pointer leaves the middle half.
    - The whole view is requested every 1.5 s.
    - Focus mode ends when under 50% of the cells change in 2 background windows, on scroll or drag, or on a new layout.
  - The first version used rect geometry instead. Replaying the 2026-11-22 log, that would have entered focus mode 23 times in 13 minutes: the 1011 codec often re-sends 2560x1440 rects for small changes (21 KB). Rejected.
- **Scaling watchdog.** If the layout does not show the requested SetServerScaling factor within 1.5 s, the message is resent with a full request, at most 3 times. Everything is logged as `flow:`.
- **Gate.** Input, requests and options from the UI and pacer threads are written only while the encrypted session is up.
  - Before this, a pointer move between ServerInit and the record layer could reach the Mac in plaintext in the middle of the Apple prelude.
  - It may have contributed to the early closes in 1f. Not verified.
- **Live test 2026-11-22, 12:20–12:27, M4 at 75%**:
  - Pacing works:
    - the interval adapted to the link (33–144 ms);
    - decode averaged 2.5% of one core and 20.8 updates/s;
    - the link estimate was 4–22 Mbit/s.
  - **The Mac honours a sub-rectangle in 0x09**: in focus mode all rects stayed inside the 800×480 area (e.g. 448x352 at 536,592), and the area followed the pointer.
  - **The detector fired too late**:
    - The animated lock screen ran for ~33 s (12:26:24–12:26:57, 300–700 KB/s, full 1920x1080 frames), but focus mode started only at 12:26:57, just before the unlock. It ended 3 s later ("background calm"), which was correct.
    - The lock-screen motion is slow, so the thresholds were lowered: 60% of cells, 10% of samples, diff 24; exit below 30%.
    - Every second with ≥ 10 changed cells is now logged (`flow: N/144 cells changed`) for further tuning.
  - Still open:
    - whether the background still refreshes every 1.5 s during a long focus phase;
    - whether the resent scaling helps (no scaling change in this test).
- **Live test 2026-11-22, 12:32–12:35 (two sessions, lower thresholds)**:
  - **Detection now works.** Focus mode started 3 s after the lock-screen animation began, twice. A Spaces switch (one second at 143/144) correctly did not trigger it.
  - **Duplicates.** With the paced request sent while pushes were also armed, **16% of updates ≥ 5 KB were sent twice**: same rect, same size, back-to-back. Before step 2 the rate was 1%. In focus mode every update arrived twice. The Mac answers the push and the request separately.
  - **Two silences.** The Mac stopped sending anything:
    - 12:33:16 → it closed the connection at 12:33:59;
    - 12:34:55 → the user closed the client.
    - Both times this happened right after a 0x09 re-arm: an interval change on the focus sub-rect, then a switch from the sub-rect back to the full view. Around them were rapid re-arms that followed the pointer every 250 ms.
    - In the first session the Mac also **ignored** the push sub-rect and kept sending full 1920x1080 frames. In the second it honoured it.
  - **Changes after this test:**
    - **Apple normal mode is push-driven**: no paced request on top. If nothing arrives for max(3 × interval, 150 ms), one request is left waiting at the Mac, so the screen keeps updating even if pushes alone turn out not to work; every 2 s as a last resort.
    - **Pushes always cover the whole view.** They are re-armed only on a layout change, on focus enter/exit, or when the interval moves by more than 35% (checked every 1 s).
    - **Focus mode**: whole-view pushes are slowed to 1.5 s and act as the background refresh. One paced request at a time feeds the focus area. Pointer moves only change the rectangle of the next request; nothing is sent to the Mac for them.
    - **Logging**: 8 s without any update logged `flow: no update for 8 s`. This was replaced by the liveness probe below.
- **Live test 2026-11-22, 12:49–12:52 (push-driven build)**:
  - **Duplicates fell from 16% to 2.7%.** 27.9 updates/s, 1.26 Mbit/s average, decode 2.1% of one core.
  - Scaling 1.0 and 0.8 were applied by the Mac within 60 ms and 31 ms.
  - Focus mode came and went correctly six times.
  - **One more silence**, at 12:49:20, and **no 0x09 re-arm before it**, so re-arms are not the cause. The pattern common to all three silences:
    1. the client connected while the Mac was **locked**;
    2. the Mac sent the animated lock screen, then its last full frames and refinement strips;
    3. after a 0c/0c MiscStatus, nothing more ever arrived, not even replies to incremental requests or 0x09.
    - It looks like the unlock: the Screen Sharing server seems to drop a viewer that joined at the lock screen once the user session takes over.
    - Locking and unlocking during a session that started unlocked (12:26) did not do it.
    - The user's manual reconnect worked; its first attempt was closed by the Mac during the handshake.
- **Remedy: automatic reconnection** (approved by the user; the password is kept encrypted with `CryptProtectMemory` for the session; to be reviewed in the security audit):
  - **Liveness probe** (pacer): after 4 s without any update, a non-incremental 64×64 request at the view origin, which the Mac must answer even when nothing changed. No answer within 3 s → `stalled`, `net_abort`, reconnect.
  - **Reconnect** once a session has been established, on a closed socket, a stall or a failed connect: up to 5 consecutive failures, waiting 0.5 s, then 2, 4, 8, 8 s. The last image stays on screen meanwhile; input is dropped by the gate.
  - **No reconnect** on authentication or protocol errors, or after MiscStatus 1 (the Mac ended the session).
- **Live test 2026-11-22, 14:19–14:30 (reconnect build)**: the client recovered on its own 5 times out of 5, with no user action.
  - 14:19:37: the Mac reset the socket (10054) at the lock screen. Reconnected in 1.3 s.
  - 14:20:10, 14:27:26, 14:28:43: the probe fired ("the Mac is stuck"). **Each followed an unlock** (3 of 3 unlocks in this test, including one in a session that had started unlocked): a 0x0b and/or 0x0c MiscStatus, often a new layout, the last frames, then silence.
  - **The Mac then needs time before it serves a new connection.** TCP connects at once, but the `RFB 003.889` greeting came after:
    - 11.7 s (14:20);
    - two 20 s handshake timeouts, then 0.1 s (14:27–14:28);
    - one 20 s timeout, then 7.2 s (14:28–14:29).
  - Screen frozen for 20 s, 56 s and 38 s in total. Most of it is the Mac; our detection took 7 s each time.
  - Probe answers on a still screen arrived within 110 ms (14 samples), so the probe can be much tighter.
  - Repeated identical updates: 3.1% of bytes (1.6% before), in line with the previous build.
  - CPU stays low: decode 0–6% of one core, 13% peak during the unlock animation.
- **Change after this test**: for 15 s after a 0x0b/0x0c MiscStatus or a new layout, the probe goes out after 1.5 s of silence (not 4 s) and waits 2 s (not 3 s). Detection drops from 7 s to 3.5 s. During the reconnect the status bar says "Il Mac sta cambiando sessione (sblocco o login)".
- **Apple's Screen Sharing.app never drops across unlocks**, according to the user, who controls Macs from a Mac. RustDesk does break when it connects to a locked Mac and the Mac is then unlocked.
- **Online research** (2026-11-22). The sources are reverse-engineering notes, not Apple documentation.
  - Apple DTS: the login window and each user's GUI session are separate sessions. Screen capture has to come from an agent in the active session, so an unlock or login hands capture over to another agent. https://developer.apple.com/forums/thread/763453
  - iShareScreen's protocol notes, sections 8.3, 8.4 and 8.11, say a login, lock or fast-user-switch handoff **drops the AutoFrameBufferUpdate (0x09) arming**. The server then sends a display layout, sometimes with the same geometry, and **nothing more until the viewer arms again**. Screen Sharing.app sends 0x09 plus a non-incremental request at start and again on every layout. https://github.com/Chapoly1305/iShareScreen/blob/myMain/docs/apple_vnc_rfc.md
  - noVNC-ARD re-arms on every display-info message and on the server's periodic "tickle". https://github.com/peetinc/noVNC-ARD
  - The two sources disagree on what MiscStatus 0x14 means:
    - noVNC-ARD: 1 LocalUserClosed, 2 PasteboardChanged, 3 PasteboardDataNeeded, 4 Tickle, 5 Sleep, 6 Wake, 11 CursorHidden, 12 CursorVisible.
    - iShareScreen: 11 UserSessionChanged, 12 a heartbeat.
    - Neither says the viewer must reply to 11 or 12.
  - RustDesk: users trace the break to the server process staying bound to its original console session. There is no fix, only watchdogs that restart it, after which a reconnect is still needed.
  - The 7–45 s before the greeting on reconnect is unexplained. Socket activation plus teardown of the old session is a guess. screensharingd exits about 15 s after the last viewer leaves.
- **Changes after the research**:
  - On every MiscStatus 0x0b or 0x0c, the pushes are re-armed with an incremental request (`flow: session change hint, pushes re-armed`).
  - When the liveness probe goes unanswered, the client re-arms the pushes and asks for the whole view non-incrementally, with one more timeout (`re-arming pushes`). Only if that goes unanswered too does it reconnect. `flow: the Mac answered again after the re-arm` in the log means the re-arm alone saved the session.
  - On a layout change the client already re-armed and sent a non-incremental request, as Screen Sharing.app does.
- **Live test 2026-11-22, 15:01–15:11 (two Macs)**:
  - **M4 (.80):**
    - Connected at the lock screen. The Mac reset the socket (10054) 10 s later, still at the lock screen. Reconnected in 1.6 s.
    - Unlock at 15:02:28: new layout plus 0x0c, re-armed, a few updates, then silence. **The re-arm did not help**: the non-incremental request after the re-arm went unanswered as well. The client reconnected after 5.5 s.
    - The first reconnect waited its full 20 s for the greeting. The next one was greeted in 1.5 s. Screen frozen 30 s.
    - The next session started unlocked. It survived another unlock at 15:09:09 (new layout, the unlock animation, then normal updates).
    - So far the stall at unlock hits **sessions that started at the lock screen** (or right at it), as RustDesk does.
  - **M1 (.91, Macmini9,1):** a 0x0b, then a new layout 3.4 s later, and no stall.
  - **0x0b/0x0c are cursor hidden / visible.** 0x0c arrived dozens of times a minute during normal use, in line with the noVNC-ARD names, so the "session change" reading was wrong. Re-arming on each one raised repeated updates from 6.8% to 11.8% (5.3% of bytes), so that re-arm was **removed**. They still shorten the liveness probe for 15 s, which costs nothing.
  - **Reconnect after a lost session**: wait at most 6 s for the greeting, then open a fresh connection right away (the wait does not count as a failure), within a 2-minute budget. The four slow reconnects so far all fit "the early connection is never greeted, a later one is served at once".
  - **Performance**:
    - M4: 21.7 updates/s, 1.16 Mbit/s on average (peak 7.8), decode 2.3% of one core, pacing 33–147 ms.
    - M1 at 1728x1080: 39.4 updates/s, 1.55 Mbit/s, decode 2.9%, repeated updates 3.2%.
- **Live test 2026-11-22, 16:46–16:52 (drawn UI, display picker)**:
  - **Switching displays works.**
    - The user's SetDisplay `0d 00 00 00 | u32 id` (display id 1, the M4's second display) got a new layout with "current display 1" and a 1728x1080 framebuffer in 35–41 ms.
    - Switching back to id 2 was just as fast. Four switches, all clean.
    - The choice is kept across reconnects; the protocol thread re-applies it from every layout.
  - A first connection at 16:46:00 was never greeted. It sat with TCP open until the user retried by hand 24 s later. The retry was greeted in 90 ms.
  - **The 6 s greeting limit now applies to the first connection too.** The client then tries a fresh connection by itself, up to 4 times ("Il Mac non risponde ancora, nuovo tentativo").
  - The usual lock-screen reset (10054) 12 s after connecting was followed by a reconnect in 1.6 s.
  - M4 + M1: 27.2 updates/s, 0.68 Mbit/s on average.
- **Live test 2026-11-22, 16:57–17:15 (reconnect card build)**:
  - **No reconnection was needed, so the card did not appear.** No socket reset at the lock screen, no stall.
  - **M4, connected while locked, unlocked at 17:14:35 → no stall.** After 0x0b (password typed) and the unlock layout, the session went on normally: 46 → 39 → 18 updates/s, 11 → 3 Mbit/s, until the user closed it 22 s later.
  - **That session ran at 100% (no SetServerScaling).** Every M4 unlock stall so far ran with Mac-side scaling below 1, and had started at the lock screen:
    - 12:49 and 14:20 / 14:27 / 14:28 at 0.8;
    - 15:02 at 0.9.
  - Unlocks that did not stall at 0.9:
    - the M4 at 15:09, in a session that had started unlocked;
    - the M1 several times.
  - **Hypothesis: the agent that takes over at the unlock does not cope with a session whose server-side scaling was set at the lock screen.** One sample only, so it needs repeating: lock → connect → unlock at 100% and at 90%.
  - If confirmed, a cheap fix could be one of:
    - apply SetServerScaling only once the user session is up;
    - send it again after the unlock layout;
    - reconnect right away when a scaled session meets the unlock.
  - M1 (16:57, 17:04): two unlocks (0x0b, then a new layout), no stall. 39.7 updates/s and 1.28 Mbit/s on average over all sessions.
- **Live test 2026-11-22, 17:27–17:30 (scaling at the lock screen)**:
  - Two first connections (17:27:34, 17:27:49) ended with nothing in the log. These were probably TCP connect failures while the M4 woke up, which were not logged. **They are logged now** (`connect failed after … ms`).
  - **17:28 at 100%**: connected while locked, then unlocked at 17:28:29.7 (0x0b ×2, then a layout). **No stall.** That makes 2 of 2 at 100%.
  - The user then chose 90% (applied in 46 ms). Locking reset the socket as usual (10054). The reconnect at the lock screen ran with 0.9.
  - **17:29:24, unlock at 0.9 → stall.** The probe fired, then the re-arm got no answer either. After that:
    - 4 fresh connections were never greeted (6 s each);
    - the user pressed **Annulla** on the reconnect card at about 17:29:55;
    - a new connection at 17:29:58 was greeted on its second try, at 17:30:07.
  - Screen frozen 43 s. **Scaling below 1 set at the lock screen → stall at unlock: 6 of 6. At 100%: 0 of 2.**
  - The reconnect card and its Annulla button worked; the user went back to the connection screen and connected again.
- **Experiment after this test**: when a layout arrives within 15 s of a 0x0b (the unlock) and Mac-side scaling is below 1, the client sends SetServerScaling again, once (`apple: layout right after a hidden cursor (unlock?): scaling sent again`).
  - If the stall persists, the fallback is to leave the session at 100% until the first unlock-like layout, and only then apply the user's scaling. A Mac that is already unlocked would see that layout only at the next display change, so this needs a better "already unlocked" signal first.
- **Live test 2026-11-22, 17:48–17:50 (scaling re-sent at unlock)**:
  - 17:48:21: **TCP connect timed out** after 8 s (10060); the Mac was asleep. The user's retry worked.
  - 17:48:37 at 0.9, at the lock screen. While the password was being typed (0x0b at 17:48:46), the Mac **reset the socket** at 17:48:50, 12.6 s after connecting.
    - That is the reset seen at the lock screen every time so far, always 10–12.5 s after connecting: 14:19, 15:02, 16:29, 16:46 and now.
    - Here it fell in the middle of the unlock. The Mac then greeted no connection for 57 s (10 fresh tries of 6 s each); the 11th was served at 17:49:53.
  - 17:49:53, still at 0.9: 0x0b at 17:49:59.8, then the unlock layout at 17:50:06.18.
    - The client **sent the scaling again** (logged) and the Mac answered with a second layout 100 ms later.
    - **The session went on normally**: 12.7 → 54 → 78 updates/s, up to 46 Mpx/s, until the user closed it.
  - **First sample of the fix: 1 of 1 unlocks at 0.9 without a stall**, against 6 of 6 before. It needs a few more samples.
  - Also: a failed TCP connect on the first connection is now **retried twice**, 1 s apart ("Il Mac non risponde (forse è in stop)"), because a sleeping Mac takes a few seconds to answer on the network.
- **Live test 2026-11-22, 18:17–18:21 (Auto scaling)**:
  - **Unlock at 0.9 after connecting at the lock screen**: at 18:18:20 the scaling was sent again on the unlock layout, and the session went on. **2 of 2 for the fix.**
  - **Auto fits the picture area.** Mac-side size against picture area:

    | Factor | Picture area | Mac sent |
    |---|---|---|
    | 0.493 | 1264x741 | 1262x710 |
    | 0.794 | 2035x1240 | 2033x1143 |
    | 0.857 | 2194x1236 | 2194x1234 (1:1 in width) |

    - On the M4's 1920x1200 second display it chose 1.000: native fits.
  - SetServerScaling was applied in 30–90 ms. Two cases needed the watchdog's resends:
    - right after the unlock: 3.5 s;
    - just after a display switch: 1.5 s.
  - **Bug, fixed**: in full screen on a 2560x1440 monitor it chose 0.999 (2557x1439), so the GPU stretched the picture a little. The native size was estimated as encoded / scale = 2560.4. It is now rounded to whole pixels, and any factor ≥ 0.99 snaps to 1.0 (exact 1:1, nothing for the Mac to scale).
- **Incident 2026-11-22, 18:59–19:04 (M4 Screen Sharing silent for over 5 minutes)**:
  - 18:58:59: connected at the lock screen with Auto (0.86, then 0.493). The password was typed (0x0b at 18:59:07), and the Mac reset the socket at 18:59:13 (10054), 13.6 s after connecting. That is the usual lock-screen reset, here in the middle of the unlock.
  - From then on the M4 accepted TCP but **greeted no connection at all**:
    - the client opened a fresh one every 6.3 s for 3 minutes;
    - then the user's manual tries: 5 + 3 + 5 + 3 more;
    - about 50 connections in all, until the log ends at 19:04:34, still silent.
  - Meanwhile the M1 worked normally (19:01–19:03). Its first case of **the re-arm alone saving a stalled session**: probe unanswered after a session change → re-arm → `the Mac answered again after the re-arm` 0.6 s later.
  - Earlier waits on the M4 grew with the number of connections we opened:
    - with 20 s waits: 10–45 s;
    - with 6 s fresh connections: 57 s (17:48), then this.
  - Not proven, but plausible: each accepted-then-abandoned connection queues work in a busy screensharingd. Either way, hammering cannot help.
- **Changes after the incident**:
  - **One connection waits up to 20 s for the greeting.** The next comes after 3, 6, 9, then 10 s, within a 3-minute budget. The first connection tries 3 times, 3 s apart.
  - If the session was lost within 20 s of a 0x0b (the password being typed, so an unlock under way), the first reconnect waits **5 s** instead of 0.5 s.
  - When the Mac never greets, the final error is now explicit: the Mac accepts the connection but Screen Sharing does not answer; turn it off and on again on the Mac.
  - To revive a wedged Mac without its screen, `sudo launchctl kickstart -k system/com.apple.screensharing` over SSH is the known remedy.
- **Follow-up 2026-11-22, 19:09–19:26**:
  - 19:09:40, before the restart: the patient client waited 20 s, paused 3 s, tried again. Two connections instead of a stream.
  - **The user restarted Screen Sharing on the M4 over SSH.** At 19:18:39 the connection was greeted at once; the session was up in 0.7 s.
  - **8 minutes without a single stall or reconnect.** 19.5 updates/s, 0.58 Mbit/s on average.
  - Auto scaling followed every change, each applied in 40–160 ms:
    - window: 0.493 → 0.782 → 0.519;
    - full screen on the 2560x1440 monitor: **1.000** (the 0.999 fix works);
    - full screen on the 2048x1536 monitor: 0.800 → 2048x1152.
  - Switching displays 2 → 1 → 2 worked: 47 ms and 71 ms.

## 1h. WAN optimisation: measurements and input first (2026-11-22, awaiting live test)

The user's analysis (`docs/ANALISI OTTIMIZZAZIONE.md`) asked which modern low-bandwidth techniques a client can get from the stock Mac server. In short:
- **Already in use**: a lossy adaptive codec (1011), Mac-side scaling (Auto), client-side cursor (1104), one paced request plus Apple pushes against bufferbloat, and the Mac honouring a push sub-rectangle.
- **Impossible without software on the Mac**: UDP or FEC for the RFB stream, choosing the codec, bitrate or chroma subsampling, server-side text/video classification, the Mac's TCP congestion control.
- **High Performance (HEVC over UDP)**, according to Apple's documentation:
  - Apple silicon on both sides, UDP 5900–5902, about 75 Mbps recommended for a 4K display;
  - one session per Mac, and the Mac's own displays are blanked;
  - it is also the only known source of a virtual display ("Match Client Sizing");
  - its negotiation is undocumented. It is a separate study, worth it only if the measurements below show that 1011 is not enough.
- **Client-side ideas, in the order agreed with the user**:
  - A: measure;
  - B: input first;
  - C: bandwidth-adaptive scaling with GPU reconstruction;
  - D: locally predicted scrolling;
  - E: two TCP lanes, if the Mac accepts two sessions;
  - F: reach the M4 through Tailscale directly instead of through the M1 subnet route.

**A. Measurements** (`src/rfb_attn.c`, log only):
- **Change map.**
  - After each decoded rect, 32x32 tiles are compared with a sampled copy of the framebuffer: one sample every 4 px, odd rows shifted by 2, so a feature 2 px wide is never missed.
  - A sample that moved by more than |ΔB|+|ΔG|+|ΔR| = 24 is new content; a smaller move is a refinement.
  - A full 2560x1440 rect costs ~230k sample reads, well under a millisecond.
- **Input latency.** For the first unanswered key (not modifiers), button press or wheel event:
  - `first pixels`: time to the first update with new content;
  - `ahead`: the KB and updates that arrived before that update, i.e. the traffic queued in front of the answer;
  - `settled`: time until 0.5 s pass with no change at all, refinements included.
  - Inputs on a screen that was already changing by itself (≥ 4 tiles in the last 0.5 s) are marked `[busy]` and kept out of the percentiles.
  - No new content within 3 s counts as "no answer".
  - Every 30 s and at the end of a session, an `attn so far` / `attn session` line gives counts and p50/p90 per kind.
- **Byte classes.** The 5-second `summary` line now splits 1011 bytes into base pass and refinement.

**B. Input first** (⋯ menu *Priorità a ciò che scrivi (sperimentale)*, off by default; `--input-first`):
- The answer to a keystroke shows where the text caret is, which the Mac never reports. remmacc keeps that area (the answer's tiles + 64 px) as the **key zone**.
  - Typing along a line grows the zone while it stays under 1/6 of the screen.
  - A click outside it forgets it.
  - It expires after 10 s without a keystroke answer.
- While the user types (a key in the last 0.7 s) and the zone is under 30% of the view:
  - the whole-view pushes slow down to one every 1.5 s, as in focus mode;
  - paced incremental requests cover only the zone. The first request goes out right after the key, so it waits at the Mac for the echo.
- 0.7 s after the last key, the pushes go back to the normal interval and the rest of the screen catches up.
- Logged as `flow: input first: WxH at x,y` and `flow: input first off after N ms (k requests)`.
- **Expected gain**: only when other traffic would queue ahead of the echo (refinements, animations, video elsewhere). The `ahead` figure from A says how much that is. On a still screen there is nothing to gain.
- **Risk**: changes outside the zone, such as an autocomplete list below the caret or a word counter, lag by up to 1.5 s while typing.

**First live test, 2026-11-22, 23:32–23:39 (LAN; input first not turned on)**:
- **M4**:
  - The session was started at the lock screen.
  - The Mac closed it 11 s later, right after the unlock (0x0b/0x0c, then error 10053). This matches the known reset of sessions started at the lock screen.
  - The M4 then greeted nobody for over 2.5 minutes, the same wedge as on 19:00 (fix: `kickstart` over SSH).
  - Nothing in A/B touches the handshake.
- **M1, 1920x1200, 3.7 minutes, 433 keystrokes measured**:
  - **Keystroke echo: first pixels p50 85 ms, p90 126 ms; settled p50 171 ms, p90 585 ms.**
    - 240 of the 433 were 60–100 ms.
    - The 91 under 40 ms are fast typing: the echo of the previous key was already on its way.
  - **Ahead: p50 0.1 KB, p90 0.2 KB.** On the LAN nothing queues in front of the echo. So input first cannot gain anything here, and the ~85 ms are the Mac's own pipeline:
    - the push interval, 33 ms at 30 fps, about 16 ms on average;
    - the app, WindowServer and Screen Sharing's capture, about 60 ms.
  - Wheel: first pixels p50 108 ms.
  - Clicks: first pixels p50 24 ms, but that figure is not reliable. The hover highlight from the movement just before the click is taken as the answer, and pointer moves are not timed. Keystrokes are the clean metric.
  - **1011 bytes while the screen is active: refinement is 40–60% of the total** (for example base 1547 KB / refinement 1537 KB; base 832 / refinement 1127). On a slow link this is the traffic that can queue in front of an echo, so `ahead` must be measured over the WAN.
  - Typing alone costs 4–13 KB/s.
  - The M1 sometimes splits a frame into many one-rect updates: 262 updates/s for 5 s after the unlock, decode 11% of one core.
- **Fixed after this test**: a slow animation (the M4 lock screen) moves samples by less than the content threshold, so the screen was not marked busy. Now 16 or more "refined" tiles while idle also mark it busy.

**User's LAN test, 2026-11-23** (no log): works well on 1 Gbit. **Decision**: no more optimisation for fast links (virtual displays dropped for now). Focus on slow links.

**Round 2, 2026-11-23 (user's decisions, implemented, awaiting a WAN test)**:
- **Code review for slow links.**
  - Decode stays on the CPU, at 1–12% of a core; the link is the bottleneck, so GPU decoding is not worth it.
  - With Auto the GPU only copies 1:1, so it can help text only when the picture is enlarged.
  - The 1011 base pass gives antialiased text as bilevel tiles (aliased) or as truncated DCT with one chroma value per 8×8 tile. Refinements fix that later.
- **Rejected or postponed by the user**:
  - G1, a GPU clean-up of base-pass tiles;
  - a built-in slow-link emulator (the user will test over real Tailscale);
  - FSR 1 (the user preferred our own filter).
- **G2, slow-link reduction** (`main.c`, `slow_link_tick`):
  - With Auto and the option on (default), 5 s of amber/red quality asks for ×0.8 of the Auto size, then ×0.6, the user's floor for non-Retina Macs.
  - 30 s of green steps back up. A step that turns slow again within 20 s blocks stepping up for 5 minutes.
  - Decisions wait 5 s after any change, so the full repaint is not counted.
  - Logged as `ui: slow link: …`.
- **"Nitido" filter** (`render_d3d11.c`, `ps_bicubic`): Catmull-Rom, plus 0.6 × (Catmull-Rom − bilinear), clamped to the min/max of the 4 surrounding source texels.
  - Offline check: text drawn with GDI, reduced to 0.6 with HALFTONE, enlarged back on the GPU.
  - Mean absolute error against the original: bilinear 9.05, old Catmull-Rom 8.36, **new 8.08**.
  - Visibly crisper than the old bicubic, with no halos. A sharpening of 1.0 was slightly crisper but blockier.
- **Pointer coalescing** (`rfb.c`): moves with no button change and no button held go out at most once per pacing interval, clamped to 33–60 ms.
  - The pacer thread flushes the last held move when it is due.
  - Button changes, drags and wheel events send at once.
  - Lock order: flow gate, then `ptr_cs`, in both the UI thread and the pacer.
  - The `summary` line now has `out KB/s, msg/s, pointer sent + held back`.

**Test 2026-11-23, 23:20–23:23 (M4, 3.5 minutes)**:
- **The link was fast**: the 337 updates of 16 KB or more arrived at about 44 Mbit/s. The session used 0.2–2.9 Mbit/s.
  - So the pacing never slowed, the dot stayed green, and the slow-link reduction rightly never triggered. **G2 is not validated yet.**
  - Note: the session was started at the lock screen and survived the unlock this time.
- **Pointer coalescing works**: typically 5–16 moves/s sent against 50–260/s held back, i.e. 85–95% fewer messages. Outgoing traffic is 0.1–1.4 KB/s of record bytes.
  - Without coalescing, ~170 moves/s would be about 22 KB/s on the wire with Tailscale overhead, each with its ACK.
  - Up to 42/s were sent while dragging, as intended.
- **Clicks**: first pixels p50 108 ms, p90 308 ms. **Ahead p50 0.0 / p90 0.1 KB**, so again nothing queued in front of the answer.
- The 6 keystrokes were the password at the animated lock screen, so they do not count.
- 1011 refinement was again 40–60% of the bytes.

**"Late blocks" session, 2026-11-23, 23:48–23:55 (M4, clean log, intense use)**:
- **Rendering is not the problem.** The new `render` line shows decoded → on screen at p50 ~1 ms, p90 ≤ 10 ms, max ~20 ms, i.e. at most one vsync. Uploads are 2–4 MB per frame, since the 1011 codec often re-sends full-screen rects, and take 0.1–0.8 ms of UI time.
- **The link was 2–7 Mbit/s** according to flow control's estimate. 33 of the 142 updates of 50 KB or more took ≥ 200 ms on the wire, and 10 took ≥ 500 ms (up to 1.3 s). Full-screen M4 frames at 2560x1440 1:1 are ~100 KB.
- **Cause: Apple pushes keep producing frames whether or not the previous ones were delivered.**
  - With our 4 MB receive window, the frames queue in the path or at the Mac, so later blocks arrive late.
  - The clearest proof: the slow-link reduction fired at 23:53:39 (×0.8). The SetServerScaling reached the Mac, but its new layout arrived only at 23:53:47, **7.7 s later**, behind the queued frames. The watchdog had given up at 6 s.
- The M1 (1920x1200) feels better because its frames are ~1.6× smaller.
- Nothing in the 2026-11-22/23 changes acts on the downstream path. Yesterday's 44 Mbit/s link explains the better feel.

**Fixes approved by the user, 2026-11-24 (awaiting a test)**:
- **A. Request mode** (`rfb_flow.c`).
  - Entered when the pacing interval stays above 1.5 frame times for 2 s.
  - Pushes are re-armed at 1.5 s (`push_interval()`). Incremental whole-view requests go out one at a time, the next one when an update has arrived. Their pacing is `req_iv`, which has no link term because the single request is its own pacing.
  - Left after 20 s within 1.2 frame times.
  - Focus mode and input first keep working on top of it.
  - Logged as `flow: slow link …: request mode` / `flow: link good again`, and shown on the bar as "a richiesta".
- **B. Receive window** (`net.c`): SO_RCVBUF 512 KB, set before `connect` (it was 4 MB, set after).
- **C. Smaller changes.**
  - The slow-link reduction fires after 3 s of amber or red instead of 5.
  - The scaling watchdog waits `max(1.5 s, 8 × interval)` before resending.
  - In request mode a resend no longer adds a full-repaint request, which would have cost a whole frame on a congested link.

**Test of A+B+C, 2026-11-24, 00:09–00:17 (M4, link 2–7 Mbit/s)**:
- **Main session, 00:11:37–00:17:36, 6 minutes, no interruption.**
  - **Big updates no longer queue.** Of 119 updates of 50 KB or more, 8 took ≥ 200 ms and none ≥ 500 ms, the slowest 426 ms. On 2026-11-23 it was 33 ≥ 200 ms and 10 ≥ 500 ms, up to 1.3 s.
  - **Request mode** entered once, at 00:15:01 (interval 222 ms, 4.7 Mbit/s), and left at 00:15:23 after 20 s of good link.
  - **The slow-link reduction ×0.8 was applied in 1.4 s**, against 7.7 s the day before. It stepped back up at 00:15:36, 30 s green as designed. A scaling change on leaving full screen was applied in 70 ms.
  - **Keystrokes (311): echo p50 96 / p90 127 ms, settled p50 108 / p90 273 ms.** On 2026-11-23 the settled p90 was 3.5 s.
  - Clicks: first pixels p50 89 / p90 177 ms (was 141 / 352).
  - Wheel: p50 89 ms; one outlier at 1.1 s, a scroll with no visible change.
  - Rendering is unchanged: decoded → on screen p50 ≤ 1.4 ms, max 21 ms.
- **Two more unlock stalls at the start (00:10:22, 00:10:59)**, both with Mac-side scaling 0.638 (< 1) across a lock-screen session change, exactly the pattern of 1g.
  - The scaling re-send on the unlock layout ran both times and did not help, so that fix now stands at 2 of 4.
  - Request mode was not active at the second stall, so it is not the cause.
  - The first session (lock screen) was reset by the Mac after 14 s, the known behaviour.
  - After the second stall the Mac did not greet for 20 s. The user's own reconnect then worked.

**Long realistic session, 2026-11-24, 21:27–22:46 (M4 2560x1440, input first turned on around 21:38)**:
- **Sessions.**
  - 21:27, started at the lock screen. The Mac ignored every scaling change until the unlock (0.754 → 1.0 → 0.8 → 0.6, each "giving up"). It then stalled after the unlock layout and reconnected: the known pattern.
  - 21:29–21:43.
  - 21:44–22:45, **61 minutes** without interruption, ended by another session-change stall.
  - 22:45–22:46.
- **"Crash" at 21:43:21.** The process ended with no log line and no Windows error report. At 21:43:22 the Claude desktop app updated itself (its service was reinstalled). remmacc was most likely started from Claude's integrated terminal, which closes its children. Start it from a normal PowerShell window or from Explorer.
- **61-minute session.**
  - Keystrokes (713): first pixels p50 124 / p90 271 ms, settled p50 222 / p90 1154 ms.
  - Clicks (460): first pixels p50 243 / p90 435 ms.
  - Wheel (89): first pixels p50 116 / p90 179 ms.
  - `ahead` was always 0: nothing is queued in front of an answer any more.
- **Link and flow control.** Flow control's estimate was p10 4.5 / p50 7.6 / p90 12.4 Mbit/s; the session used 0.55 Mbit/s on average.
  - Request mode came on 9 times, 306 s in total (~7% of the time). The slow-link reduction stepped 14 times.
  - Of 2346 updates of 50 KB or more, 289 took ≥ 200 ms and 29 took ≥ 500 ms, the slowest 2.18 s. These are now single full frames of 100–230 KB during link dips, not a queue.
- **Rendering**: over 859 windows of 5 s, p90 never above 20 ms, worst 25 ms.
- **1011 refinement**: 28% of the bytes.
- **Input first**: no measurable gain. Key echo was ~124 ms either way, and with nothing queued ahead there is nothing for it to win.
- **Structural limit.** Apple's 1011 is intra-only: tile copy from left/above, a coefficient cache, no motion vectors. A scroll or a window move re-sends the whole region, 100–230 KB per frame at 2560 wide. RustDesk and AnyDesk run their own agent with inter-frame video codecs, so scrolling costs them a fraction of that. A client cannot change the Mac's encoder.
- **Not yet tried**: CopyRect (encoding 1) has never been requested in Apple mode. If the Mac uses it for scrolls and window moves, those become a few bytes.

**Round 4, 2026-11-24 (user's go-ahead, awaiting a test)**:
- **CopyRect offered in Apple mode** (`apple_send_encodings`). Encoding 1 now follows the preferred pixel encoding (1011, CopyRect, 1002, …).
  - Our decoder already handles it, and bounds are checked.
  - CopyRect rects are counted rather than logged as "encoding in use". The first one logs `the Mac sends CopyRect`, then each 5 s `summary: CopyRect N rects, X Mpx moved without pixels`.
  - **Open question**: the 1011 decoder keeps per-tile state (baseline coefficients for refinements, generations for refinement copies). CopyRect moves pixels but not that state. If the Mac's encoder assumes otherwise, refinements after a copy may draw wrong tiles.
  - Watch for artefacts after scrolling. The ⋯ menu toggle or `--no-copyrect` turns it off; a change sends a new SetEncodings and a full repaint.
- **Remote-link floor ×0.8** (`main.c`, `slow_link_tick`).
  - Remote = minimum TCP RTT > 15 ms (from `SIO_TCP_INFO`, Windows 10 1703+; `net_rtt()`) and link estimate < 15 Mbit/s, for 5 s. The floor is lifted after 30 s with RTT ≤ 15 ms or ≥ 20 Mbit/s.
  - A loopback test read 0.12 ms.
  - Logged as `ui: remote link (RTT …)` and `ui: link fast again`.
- Advice from the long session: turn *input first* off, since it showed no gain.

**Test of round 4, 2026-11-24, 23:42–23:47 (M4, remote, RTT 24 ms)**:
- **CopyRect: the Mac never used it.** It was offered in every SetEncodings (16 encodings), and the user scrolled 50 times, yet no CopyRect rect arrived. Apple's 3.889/1011 server does not use it.
- **The ×0.8 remote floor works.**
  - The RTT read 24–25 ms, and the floor came on within 5–10 s of each connection.
  - Main session, 23:43:40–23:47:18: 108 updates of 50 KB or more averaged 73 KB (100–230 KB the day before). 9 took ≥ 200 ms, none ≥ 500 ms, the slowest 385 ms.
  - Clicks: first pixels p50 91 / p90 230 ms (243 / 435 before). Wheel: p50 40 / p90 132 ms (116 / 179 before). Small samples.
- **But the floor flapped.** The link estimate swung between 10 and 26 Mbit/s, so it went on and off four times in four minutes, each time with a full repaint. One step down landed 5 s after a step up and triggered the 5-minute block.
- **Disconnections.**
  - Three sessions started at the lock screen ended after 10–13 s: two resets and one stall. That is the known lock-screen behaviour.
  - In those 13 s the client asked for 0.493 → 1.0 → 0.8 → 0.6, because the animated wallpaper eats bandwidth. Scaling < 1 at the lock screen is the pattern linked to unlock stalls (1g).
  - At 23:47:08 the Mac went silent right after a full-screen animation. The user's display switch (23:47:11) came after the silence, so it was not the cause. Reconnection took 5 s.

**Round 5, 2026-11-24 (user's decisions)**:
- **The remote floor is sticky.** It is lifted only after 120 s in a row at ≥ 25 Mbit/s (it was 30 s at ≥ 20). The floor coming back no longer counts as a failed step up, so it no longer triggers the 5-minute block.
- **CopyRect is no longer offered to the Mac**, and its menu toggle is gone. The decoder and counters stay, for standard VNC and a possible server of our own; `--copyrect` offers it again for experiments.
- **No dark flash on a change of size.** `rfb_resize_fb` resamples the old visible picture (nearest, same aspect ratio within 2%) into the new framebuffer, so the screen keeps the old image until the Mac's first frame at the new size arrives. The user had seen the screen go dark for a fraction of a second at scale changes.

**Live test plan**:
- Sessions on the LAN and over Tailscale from outside, with the option off and then on.
- Typing in a text editor, with and without a video playing elsewhere on the Mac.
- Clicks and wheel scrolls.
- Then compare the `attn session` lines.

## 2. Phase 1: what remmacc implements

The client replies **`RFB 003.008`**. That gives standard plaintext RFB, but authentication uses the macOS account.

**Type 30, "Mac OS X authentication" (Diffie-Hellman)** [verified up to the result]

```
S -> C : u16 g | u16 L | prime[L] | server_pub[L]
C -> S : AES128-ECB( MD5(shared_secret[L]) , creds[128] ) | client_pub[L]
creds  : [0..63]  username UTF-8 + NUL, then random bytes
         [64..127] password UTF-8 + NUL, then random bytes
S -> C : SecurityResult
```

- DH, MD5, AES and RNG come from Windows CNG (`bcrypt.dll`). The CNG raw secret is little-endian and gets reversed to big-endian.
- The server public value is checked to lie in [2, p-2]. The password is cleared from memory right after use.

**After authentication:**
- ClientInit is shared.
- SetPixelFormat is 32bpp BGRX little-endian, the same layout as `DXGI_FORMAT_B8G8R8A8`, so pixels need no conversion.
- Encodings requested: ZRLE, Hextile, Zlib, RRE, CopyRect, Raw, Cursor, DesktopSize and LastRect. Override them with `--enc`.
- The next incremental FramebufferUpdateRequest goes out as soon as an update header arrives (pipelining). This hides the latency of Tailscale.

## 3. The "optimised" Apple protocol (Mac to Mac)

Apple's Screen Sharing app does not use a separate protocol: it is **RFB 3.889 plus private extensions**. It turns them on when the client also replies `RFB 003.889`. Everything below is **[sources]** and to be verified.

### 3.1 Security
- **Type 33 (RSA1)**: the client sends the type byte and the key request in a **single write**: `00 00 00 0a 01 00 'R' 'S' 'A' '1' 00 00 00 00`. The Mac replies with an RSA-2048 public key (DER SPKI). The client sends the credentials (same 128-byte layout, AES-128-ECB under a random key), plus that key encrypted with RSA PKCS#1 v1.5. The sources disagree on the exact lengths (394 vs 654 bytes).
- **Type 36**: SRP (RFC 5054 4096-bit, g=5), salt of 32 bytes, B of 512 bytes, PBKDF2 with 10k–250k iterations. The hash is probably SHA-512 (M2 is 64 bytes). The layout is not documented.
- **Type 35**: unclear (Kerberos? an RSA-AES variant?).

### 3.2 Encrypted session ("record layer")
After the handshake the client sends a clear prelude: ViewerInfo (0x21), SetMode control `0a 00 00 01`, AutoPasteboard `15 00 00 01 00 00 00 00` and SetEncryption (0x12, two commands). The Mac replies with an encoding **0x44f** rectangle carrying the session key and IV. Both are AES-ECB encrypted under the auth key (MD5 of the DH secret for type 30).

Records are `u16 len | AES-128-CBC( u16 body_len | body | padding | SHA1(seq | ...) )`. There is one CBC chain per direction and a sequence counter. **This is the "encryption" phase of the roadmap.**

### 3.3 Apple encodings
| Code | Meaning |
|---|---|
| 1001 (0x3e9) | 4-bit greyscale |
| 1002 (0x3ea) | "thousands of colours", RGB555 with its own deflate stream |
| **1011 (0x3f3)** | **adaptive codec**: 8x8 DCT tiles (libjpeg `islow` IDCT), refinement passes, 64,999-entry tile cache, quantisation tables sent by the server. **This is the key to Mac-to-Mac performance.** |
| 1100 (0x44c) | CursorPos |
| 1101 / 1105 | Display info / layout (multi-monitor) |
| 1103 (0x44f) | session key (record layer) |
| 1104 (0x450) | cursor cache (id, then zlib BGRx + alpha) |
| 1107, 1109, 1110 | vendor keysyms, keyboard source, DeviceInfo (Mac model) |
| 0 (Raw), 0x0 at 0,0 | **Monterey only**: an all-zero rect header, then `u32 len` and `len` bytes (9 each time: `00 00 00 00 00 08 36 80 6d`), after a layout or a cursor. Meaning unknown. Read as a bodyless Raw rect, it put the stream out of step: three sessions on 2026-12-08 and 12-11 ended on the same bad header (`0,0 8x13952, enc 0x6d000000`). Since 2026-12-11 it is skipped by its length; macOS 15 and 26 never sent Raw. |

**Monterey repeats its layout (1105)** every ~1.6 s, unchanged, while Mac-side scaling is below 1 (login window and desktop, 2026-12-10/11). Each one used to re-arm the pushes and ask for the whole screen (~114 KB at 1536x960), so at the login window keys showed up after 0.4–1.4 s. Since 2026-12-11 a layout identical to the one in use (picture size, current display, every display's density, scale, id, rect and flags, the display the user picked) does not count as a new layout, except within 15 s of a hidden cursor (0x0b), where an unlock may bring the same layout from a new agent. Ignoring it altogether froze the picture at the login window for 20–30 s (22:48 test): after each repeat Monterey waits for the pushes to be armed again. So a repeat re-arms the pushes and asks for the changes only (incremental), without the full repaint.

**Monterey's Mac-side scaling is broken** (22:55 test, scale 0.8): within 40–100 ms of each repeated layout the Mac sends an all-black full-screen 1011 frame, then repaints. These are the black flashes. The whole-screen churn also put the flow controller in focus mode, so the password field at the lock screen updated every 1.5 s and typing seemed dead. At 1.0 Monterey sends no repeated layouts, no black frames and no empty Raw rects. Since 2026-12-11 the client falls back to 1.0 (`apple_scaling_broken`) after an empty Raw rect or the third repeated layout while scaled, and the PC scales the picture; the fallback holds across reconnects of the same session. Monterey is also recognised from the start: its extended ServerInit has flags `0x02` (macOS 26: `0x52`), and without bits `0x50` the client asks for 1.0 from the prelude on, so even the first seconds do not flash. Provisional until macOS 13 and 14 are checked; macOS 15 (M1, 2026-12-13) has flags `0x52` like macOS 26. On that macOS 15 session the repeat rule fired by mistake: over a remote link the Mac took 3–20 s to apply a new scale, the watchdog sent SetServerScaling again every 1.5 s, and the Mac answered each one with a layout, all at once when it caught up. Since then only unprompted repeats count (≥ 1 s after the previous layout and ≥ 2 s after any SetServerScaling), as Monterey's are.

### 3.4 Apple client messages
| Code | Purpose |
|---|---|
| 0x08 | SetServerScaling (f64): the Mac scales Retina down before encoding, which cuts bandwidth sharply |
| 0x09 | AutoFrameBufferUpdate (interval, region): continuous push without requests |
| 0x0a | SetMode (control / observe) |
| 0x0b | pasteboard fetch |
| 0x15 | AutoPasteboard |
| 0x1f | pasteboard data (zlib archive of UTI flavours, e.g. `public.utf8-plain-text`) |
| 0x17 | precise scroll (trackpad) |
| 0x21 | ViewerInfo |

On 3.889 the right and middle buttons are swapped compared with standard RFB (0x02 = right).

## 4. Roadmap

1. **Phase 1 (done, tested):** RFB 3.8 plus type 30 auth, ZRLE/Hextile/…, D3D11, input.
2. **Phase 2, the Apple protocol (done, tested):**
   - 3.889 with ViewerInfo, SetMode, SetServerScaling (0x08) and AutoFrameBufferUpdate (0x09);
   - encoding 1011 (adaptive), display layout and selection (0x0d);
   - flow control, focus mode, liveness probe and automatic reconnection.
3. **Encryption (done, tested):** the 0x12 record layer (AES-128-CBC + SHA-1).
4. **Clipboard (done, tested 2026-11-22):** 0x15/0x0b/0x1f (the Mac ignores the standard RFB clipboard). Text, RTF and small images both ways; limits after the pace measurement below.
   - **Wire format** (from iShareScreen, Vesper and noVNC-ARD, which agree except on names; big-endian):
     - `15 00 00 01 00 00 00 00` AutoPasteboard start, client → server, sent in the cleartext prelude.
     - MiscStatus `14 00 00 04 00 01 | u16 cmd`, server → client: cmd 2 = pasteboard changed; 3 = the server wants ours (noVNC-ARD name, value unverified).
     - `0b 00 00 00 | u32 id`, client → server: fetch the pasteboard.
     - `1f | u8 format 0 | u8 flag ("promise"?) | u8 0 | u32 id | u32 uncompressed | u32 compressed | zlib`, both ways.
   - **One zlib stream per message.** Its content is an archive:
     - `u32 count`;
     - then, per flavour: `u32 uti_len, uti, u32 reserved, u32 alias_count, (u32 len, key, u32 len, value) × alias_count, u32 data_len, data`.
   - Text is `public.utf8-plain-text`. The Mac may add `public.utf16-plain-text` (big-endian) and `com.apple.traditional-mac-plain-text`.
   - **Monterey (macOS 12) and aliases, 2026-12-08 / 12-10:**
     - Monterey never answered our archives with cmd 2: three sends (text 336 bytes, image 135 KB twice), no acknowledgement and no change on the Mac. macOS 26 acknowledges within ~0.25 s.
     - Monterey and macOS 26 send the same archive structure. `reserved` is always 0, and every standard flavour carries aliases, in this order:
       - `public.utf8-plain-text`: `com.apple.ostype`, `com.apple.nspboard-type` (18 bytes), `public.mime-type` (24);
       - `public.rtf`: ostype, mime-type (8), nspboard-type (42), `public.filename-extension` (3);
       - `public.png`: ostype, mime-type (9), nspboard-type (25), filename-extension (3);
       - `public.html`: ostype, mime-type (9), nspboard-type (26), filename-extension (4);
       - `public.utf16-plain-text`: ostype, mime-type (25); `com.apple.traditional-mac-plain-text`: ostype only.
     - The lengths match Apple's names: `NSStringPboardType`, `text/plain;charset=utf-8`, `text/rtf`, `NeXT Rich Text Format v1.0 pasteboard type`, `image/png`, `Apple PNG pasteboard type`, `text/html`, `Apple HTML pasteboard type`.
     - **Since 2026-12-10 our archives carry the same aliases** (`clip.c`, `ALIASES`). The OSTypes (`utf8`, `RTF `, `PNGf`, `HTML`) come from Apple's type declarations; the log now prints the Mac's own alias values (type names only, never content) to confirm them.
     - **2026-12-11: aliases confirmed, not enough.** The Mac's alias values are exactly ours (`utf8`, `TEXT`, `utxt`, `ut16`, `RTF `, the names above). macOS 26 still acknowledges our archive with aliases; Monterey still acknowledged none of four.
     - Other clients, read 2026-12-11:
       - noVNC-ARD (`ard/ard-patch.js`): one `public.utf8-plain-text` flavour, no aliases; bytes 4–7 echo the id of the Mac's last 0x1f (0 before any); ViewerInfo claims app 6.1.0 on macOS 15.0.0.
       - zDesk's `docs/apple-vnc-889.md` (measured on macOS 26 only): Apple's viewer compresses at level 9 with **one sync flush**; "the Mac ignores bytes 4–7" of the viewer's 0x1f; MiscStatus needs ViewerInfo bit 20.
     - **Since 2026-12-11 our 0x1f copies Apple's viewer**: level-9 zlib header, stored blocks never final, ending in a sync flush (no final block, no Adler-32), and bytes 4–7 echo the Mac's last id. The log prints how the Mac frames its own stream (zlib header, final block or sync flush) to confirm.
     - **Verified 2026-12-11, 22:09–22:14: Monterey now takes our pasteboards** (text 197–212 bytes, a 1 MB image), acknowledged in 0.2–2.3 s; copy and paste work both ways. Monterey frames its own streams the same way: header `78 da`, no final block, ending in a sync flush. The id echo changed at the same time, so either change may have been the one Monterey needed; both copy Apple's viewer and stay.
   - **Images are not described by any source.** `public.png` (and `public.tiff` from some apps) are expected and need checking live.
   - **File transfer is not documented** for Screen Sharing's RFB stream. Known traces:
     - server message 0x20 (drag event: `u32 id, u32 extra_len, extra`), which nobody has decoded;
     - the "promise" flag in 0x1f.
     - The user set file transfer aside for a later analysis (2026-11-22).
   - **Live test 2026-11-22, 19:58–20:01 (M4)**: text works both ways.
     - **MiscStatus cmd 2 confirmed** as "pasteboard changed", sent within ~5 ms of a copy on the Mac.
     - The fetch (0x0b) was answered by 0x1f with flag 0: 559 bytes (275 compressed), 4559 (1886), 212406 (30703). Each was **one complete zlib stream**, decoded by our inflater.
     - Flavours seen:
       - plain text: `public.utf8-plain-text`, `com.apple.traditional-mac-plain-text`, `public.utf16-plain-text`;
       - from Notes: `com.apple.notes.richtext`, `public.rtf`, `public.utf16-external-plain-text`;
       - from Chrome: `public.html` (197 KB), `org.chromium.source-url`, `org.chromium.internal.source-rfh-token`.
     - The fetch returns **every flavour at once**; there is no per-flavour request. A copied image will come with all its flavours too, which is why images are fetched only on paste.
     - **Our archive was accepted**: one `public.utf8-plain-text` flavour, no aliases, stored zlib. The Mac announced the change 200 ms later (cmd 2), and the echo guard ignored it.
     - cmd 3 ("data needed") never came. Our first send at connect failed: it went out before the encrypted session was up. **Fixed**: a send that cannot go yet is retried every second.
     - Possible extra later: `public.rtf` maps directly to the Windows "Rich Text Format" clipboard format.
   - **Live test 2026-11-22, 20:15–20:28 (RTF and images)**:
     - **A Mac screenshot comes as `public.tiff` only**: 9.7 MB, 551 KB compressed, converted with WIC. An image copied from an app came as `public.png` only (34 KB).
     - **Our `public.png` was accepted by the Mac.** A 3.4 MB PNG from Windows took 4.2 s on the LAN; the Mac announced the change 0.7 s later.
     - **RTF**: Notes always offers `public.rtf` along with its own rich text and plain text. Text from Windows went fine.
     - **Bug 1.** A 6.4 MB compressed pasteboard (8.4 MB) took more than 5 s to stream. With no screen updates in that time, the liveness probe declared the Mac stuck and cut the transfer. **Fixed**: while a pasteboard is read or sent, the probe counts the stream as alive (`bulk_rx`), and the end of the transfer counts as an update.
     - **Bug 2.** The paste waiting for that pasteboard then sat out its full 60 s timeout, with the window frozen. **Fixed**: when a session ends, any waiting paste gets "failed" at once.
     - **Throughput**: about 0.8 MB/s for pasteboards both ways on the LAN, far below the link. The records are 64 KB, so per-record overhead is not the cause. Worth measuring: Mac-side pacing, or our blocking reads.
   - **Retest 2026-11-22, 20:45 (after the fixes)**:
     - The same 8.4 MB TIFF (6.4 MB compressed) arrived whole, with no false stall: the `bulk_rx` fix works. Text + RTF went to the Mac at connect after a 1 s retry.
     - **But the body took 39 s: about 164 KB/s on the LAN.** Our socket has a 4 MB receive buffer and reads in 64 KB records.
     - The pasteboard is now read in 1 MB steps, logging the pace (`apple: pasteboard N of M bytes in T s`) and the request time (`apple: pasteboard requested`). That should show whether the Mac trickles the data, sends it in bursts, or waits before starting.
   - **Measured 2026-11-22, 20:57: the Mac paces pasteboards.**
     - 8.2 s passed between our 0x0b and the 0x1f header (the Mac preparing or compressing).
     - Then a steady trickle: 105, 120, 96, 87, 86, 89 KB/s per MB; 6.4 MB took 69 s.
     - Screen updates stop meanwhile, since one message cannot be interleaved. The paste's 60 s timeout ran out before the end.
     - Nothing on our side can speed it up.
   - **Decision (user)**: limit the clipboard to small images; big screenshots will go through the file transfer, later.
     - From the Mac: a pasteboard announced over **1 MB compressed** (`RFB_CLIP_MAX_COMP_IN`) is cut off by dropping the connection. The normal reconnect follows ("Appunti del Mac troppo grandi…", 1–2 s), and the paste gets "too big", with a note on the bar.
       - A message cannot be stopped halfway, and skipping it would freeze the screen just as long.
       - The pasteboard is not fetched again until the Mac's clipboard changes.
     - To the Mac: PNG over **4 MB** is refused before sending (the Mac read ours at ~0.8 MB/s).
   - Decisions (user, 2026-11-22):
     - clipboard on by default, both ways, with a bar toggle;
     - big images only on demand;
     - limits: text 1 MB, images 48 MB at first (a 5K PNG must fit); files 512 MB when they come.
     - **Revised** after measuring the Mac's ~90 KB/s pasteboard pace: images 1 MB compressed from the Mac and 4 MB PNG to the Mac. Big screenshots will go through the file transfer.
5. **WAN optimisation:** [in progress] see 1h.
   - A (measurements) and B (input first): implemented, awaiting live test.
   - C, D, E, F: to be decided on A's numbers.
   - High Performance / HEVC, together with virtual displays: a separate study, only if 1011 proves not enough. The brief is in `docs/HANDOFF.md`.
6. **File transfer:** [todo, analysis postponed by the user]
   - Wanted: drag & drop on and out of the window, destination always the Desktop, a 512 MB limit. Copying files through the clipboard is ruled out as too risky.
   - Nothing is documented in Screen Sharing's RFB stream (see the clipboard notes: 0x20 drag event, "promise" flag).
   - Candidate channel: SFTP over the Mac's built-in Remote Login (SSH), with the Mac's host key pinned on first use.
7. **Audio:** [todo] not in RFB. macOS 14+ High Performance mode carries it on another channel. With the planned server it comes from ScreenCaptureKit (docs/SERVER.md).
8. **Security phase:** [todo]
   - stronger security types (33/36);
   - a Mac identity check (pinning), and Bonjour discovery only after it;
   - an audit, including the in-memory password kept for reconnects.
9. **remmacc server on the Mac:** [analysis done 2026-11-25, step 0 awaiting the user] ScreenCaptureKit + VideoToolbox H.264 + lossless tiles for still regions. Screen Sharing stays as the fallback and for the login window and unlock. The "nothing installed" rule was lifted by the user. See `docs/SERVER.md`.

## 5. Public sources
- Vesper, `docs/PROTOCOL.md`: https://github.com/Totaie/Vesper
- okou, notes on RSA/SRP type 33: https://github.com/okou-ai/okou/issues/36706
- openvncviewer (Python, type 30): https://github.com/riazhassan-za/openvncviewer
- IANA RFB registry: https://www.iana.org/assignments/rfb/rfb.xhtml
- RFC 6143 (RFB 3.8): https://www.rfc-editor.org/rfc/rfc6143
