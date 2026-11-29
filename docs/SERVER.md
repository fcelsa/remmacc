# A remmacc server on the Mac: analysis (2026-11-25)

Status: **analysis, no code yet.** The user is leaning towards building it. As of 2026-11-25 the "nothing installed on the Mac" rule no longer binds the project. Apple Screen Sharing stays, as the mode that needs no installation and as the path through the login window and the unlock (see "Lock screen").

## Why

The client side is close to what Apple's server allows. These figures come from the M4 at 2560x1440 over Tailscale, 4–12 Mbit/s (PROTOCOL 1h):

- Since request mode and the 512 KB receive window, nothing queues in front of the user's input: `ahead` is 0, and no update waits behind another.
- Echo latencies: keystrokes p50 124 ms, clicks p50 91–243 ms, wheel p50 40–116 ms.
- Rendering never adds more than one vsync.
- **The limit is the codec.** Apple's 1011 is intra-only: 8x8 DCT tiles, copy from the left or above, a coefficient cache, no motion vectors.
  - A scroll or a window move re-sends the whole region, 100–230 KB per frame at 2560 wide (about 73 KB with the ×0.8 remote floor).
  - The Mac never used CopyRect, even when offered.
- RustDesk and AnyDesk run their own process on the Mac with inter-frame video codecs, so a scroll costs them a few KB. That is the gap the user feels.

A server of our own removes that limit. It also brings the features RFB cannot carry: audio, file transfer, and later virtual displays.

## Proposed architecture

### Mac side: `remmaccd`

- **Language:** C, with a few Objective-C files for the Apple frameworks, built with clang. It needs the Xcode Command Line Tools on a Mac; check with `xcode-select -p`. No Swift.
- **Process model:**
  - A **LaunchAgent** in the user's GUI session (Aqua). It listens and does nothing else until a client authenticates. It should sit at a few MB resident and 0% CPU while idle.
  - Capture and encoding start only for a session and stop when it ends.
- **Capture: ScreenCaptureKit** (macOS 12.3+).
  - Frames arrive as IOSurfaces on the GPU, with the dirty rectangles of each frame, a configurable minimum frame interval, and the cursor left out (we draw it locally, as today).
  - It can also capture system audio (macOS 13+).
- **Encoding: VideoToolbox**, in hardware on the Apple-silicon media engine.
  - H.264 first, because Windows decodes it with no extras. HEVC is optional.
  - Low-latency rate control, no B-frames, and the bitrate driven by our flow control.
  - Expected cost: a few % CPU, with the GPU media engine doing the work. Step 0 measures it.
- **Hybrid "wow" layer**, which is the analysis document's "compressione ibrida a regioni".
  - While a region moves, it travels as video.
  - Once it has been still for a short time (to be tuned, ~150–300 ms), its tiles are sent **losslessly**, compressed with libcompression (built into macOS: zlib, LZ4, LZFSE), and drawn over the video by the client.
  - The result is video smoothness while scrolling, and pixel-exact text at rest, with no 4:2:0 colour fringes. Neither RustDesk nor AnyDesk does this.
- **Input:** `CGEventPost`, which needs the Accessibility permission. Keys, pointer, precise scrolling.
- **Clipboard:** NSPasteboard, with the same rules and limits as today, and no 90 KB/s pace imposed by the Mac.
- **File transfer:** the server writes to the user's Desktop, which is the design the user wanted (PROTOCOL roadmap item 6). The 512 MB limit becomes realistic.
- **Audio:** ScreenCaptureKit audio, encoded with AudioToolbox. The codec is still to be chosen, among those Windows Media Foundation decodes (AAC-LC, or PCM/ADPCM on a fast link).

### Windows side: remmacc, new protocol module

- **Decoding:** the Media Foundation H.264 decoder, built into Windows, accelerated through DXVA with our D3D11 device.
  - Frames stay on the GPU as NV12 textures. One shader converts them to RGB inside the existing renderer, and the lossless tiles are drawn on top.
  - HEVC goes through Media Foundation only with the Store's HEVC extension, so it stays optional.
- **Reused as they are:** the drawn UI and bars, the local cursor, pointer coalescing, flow control (one frame in flight, bitrate from the link estimate), the `--log` measurements, the reconnect logic and the Auto scaling ideas.
- **Session choice:** try the server first; if it does not answer or reports no GUI session, use Apple Screen Sharing (3.889, as today).

### Transport and security

- **Transport:** TCP first, over Tailscale, with our own framing and flow control: one video frame in flight, acknowledged, and the bitrate adapted continuously. UDP or QUIC only if the measurements show head-of-line blocking hurting.
- **The server is attack surface**, so security comes from the first version:
  - Listen only on the Tailscale interface or loopback, never 0.0.0.0.
  - **Pairing with pinned keys**: X25519/Ed25519, with a Noise-style handshake or TLS 1.3 with pinned certificates. No password on the wire. CNG on Windows; CommonCrypto, Security.framework or CryptoKit on the Mac.
  - Authenticated encryption for every message, and every length validated, as remmacc does today.
  - No root component in the base design (see "Lock screen").
  - A security audit before regular use, together with the one already planned for the client.

## Lock screen and login window

ScreenCaptureKit does not run in the login window. Developers on Apple's forums report capture or input failing there.

### How RustDesk does it

From its source: `src/platform/privileges_scripts/agent.plist` and `daemon.plist`, and the `libs/scrap/src/quartz` capturer.

- It installs a **LaunchDaemon** (`com.carriez.RustDesk_service`), a root service that keeps the network side.
- It installs a **LaunchAgent** (`com.carriez.RustDesk_server`) with `LimitLoadToSessionType` = **LoginWindow** and **Aqua**, which runs `RustDesk --server`. So it runs its own server in the login window too, where that agent runs as root, and again in the user session.
- It captures with **CGDisplayStream**, the older Quartz API that Apple deprecated in macOS 14 in favour of ScreenCaptureKit.

So it is not the technique proposed here: **RustDesk puts its own agent into the login window.**

### Options for remmacc

| | A. Hybrid with Apple (recommended) | B. Own agent in the login window (RustDesk's way) |
|---|---|---|
| Login window and unlock | Apple Screen Sharing, as today: unlock, then switch to our server | our agent, root at the login window |
| Root components | none | a LaunchDaemon and a root agent at the login window |
| APIs | ScreenCaptureKit only | also CGDisplayStream (deprecated), and input at the login window is reported as unreliable |
| Install | one LaunchAgent, user permissions | admin install, more to audit |
| Known issues | the unlock stall with scaling < 1 (PROTOCOL 1g) must be solved or avoided, e.g. scaling 1.0 at the lock screen | Apple may remove the deprecated APIs |

Option A also keeps a working path when the server is not installed, or not yet authorised after a macOS update.

## Permissions, signing, distribution

- **Permissions:** Screen Recording, plus System Audio Recording for audio, and Accessibility for input. The user grants them once.
  - Recent macOS versions ask again periodically for screen recording by apps that capture the screen. To verify on the user's macOS 26.
- **Signing:** macOS ties those permissions to the code signature.
  - An ad-hoc signature works for personal use, but every rebuild changes the identity and the permissions must be granted again.
  - A Developer ID certificate, from the Apple Developer Program, keeps a stable identity. This is a user decision.
- A binary built on the Mac itself is not quarantined, so Gatekeeper and notarisation do not apply to self-built use.

## Plan

0. **Measurement prototype** (Mac, command line, no network).
   - Capture the main display with ScreenCaptureKit and encode it with VideoToolbox H.264 in low-latency mode.
   - Log bytes per frame, encode time, CPU, GPU and memory while the user scrolls, types and moves windows. Compare with the 1011 figures in PROTOCOL 1h.
   - Also try the lossless tiles for still regions, and measure their size.
1. **Minimal server and client path**: authenticated session, video, input, local cursor, fallback to Apple Screen Sharing at the lock screen and the return to the server after the unlock (1a-1d, SERVER_STEP1.md).
2. ~~Hybrid lossless layer for still regions~~: dropped on 2026-11-28. Step 0b showed it is not worth it, and encoder refinement covers still text.
3. **Clipboard (refined, through the server), audio, file transfer** (in this order): implemented 2026-11-28, see [SERVER_STEP3.md](SERVER_STEP3.md).
4. **Screenshots and screen recording on the client** (user, 2026-11-28).
5. **Installation and signing**: a fixed install location and an installer; local certificate or Developer ID (user decision).
6. **Security hardening and the full audit**, reserved for the end (user, 2026-11-26).

Timeline updated with the user on 2026-11-28 (twice: step 3's order and scope, and screenshots / recording as step 4).

Each step goes analysis first, then implementation, with the user's tests and `--log`, as today.

## Step 0: `mac/probe/sckprobe` (written 2026-11-25, to be run)

The user confirmed that the Xcode Command Line Tools are installed on the Mac.

What `sckprobe.m` does, in one Objective-C file:
- **Capture**: the main display, with ScreenCaptureKit, BGRA at native size (`--scale` reduces it), `--fps` maximum (30 by default), no cursor. A still screen delivers no frames.
- **Encode**: VideoToolbox in hardware, H.264 Constrained High with low-latency rate control (HEVC with `--hevc`), `--kbps` target (4000 by default), no frame reordering, a keyframe every 20 s at most. It logs whether low-latency mode was accepted.
- **Hybrid layer**: 64×64 tiles marked by the dirty rectangles. A tile still for `--still` ms (250 by default) gets one lossless copy, as RGB with a left-difference filter, compressed with zlib and, for comparison, LZ4 (libcompression).
- **One line per second**:
  - frames captured and idle, average share of the screen changed;
  - frames encoded, video Mbit/s, encode latency p50/p95, keyframes, drops;
  - lossless KB (raw KB);
  - this process's CPU % of one core and memory footprint;
  - GPU utilisation of the whole machine.
- **Then a summary.** A guided scenario is printed while it runs: 10 s idle, 20 s typing, 25 s scrolling, 20 s moving windows, then idle.

How to run it:
1. Copy it to the Mac, from the remmacc folder on Windows:
   `scp -r mac\probe <user>@192.168.1.10:remmacc-probe`
2. On the Mac, in **Terminal.app**, not over SSH: macOS grants the Screen Recording permission to the terminal app.
   `cd ~/remmacc-probe && sh build.sh && ./sckprobe --seconds 90 --log probe.log`
3. The first run asks for Screen Recording. Allow Terminal in System Settings > Privacy & Security, quit Terminal, reopen it, and run again.
4. Suggested runs: the default (H.264, 4 Mbit/s, 30 fps, native size), then `--kbps 2000`, and optionally `--hevc`. Each gets its own `--log`.
5. Copy the logs back next to the client's:
   `scp <user>@192.168.1.10:remmacc-probe/probe*.log build\`

While it runs, Screen Sharing (if remmacc is driving the Mac) also uses the Mac. The per-process figures are sckprobe's only; the GPU figure covers the whole machine.

### Step 0 results (2026-11-25, M4, 2560x1440, three 94 s runs)

The probe compiled and ran on the first try. **Low-latency rate control was accepted for both H.264 and HEVC**, in hardware.

| Run | Video, average | Per encoded frame | Encode latency p50 / p95 | Drops | CPU (whole probe) | Footprint |
|---|---|---|---|---|---|---|
| H.264, 4 Mbit/s | 1.03 Mbit/s | 19.6 KB | 10.3 / 11.3 ms | 4 | 7.7% of a core | 1.8 MB before capture, 18–35 MB capturing |
| H.264, 2 Mbit/s | 0.81 Mbit/s | 11.6 KB | 10.5 / 11.2 ms | 68 | 8.5% | 18 MB |
| HEVC, 4 Mbit/s | 0.85 Mbit/s | 13.6 KB | 11.1 / 12.2 ms | 5 | 8.6% | 19 MB |

- **Per phase**: 0.2–2.4 Mbit/s, scrolling 0.6–1.6 Mbit/s, moving windows 0.9–1.5 Mbit/s.
  - In the final "idle" of the first run, something on the Mac repainted 80% of the screen at ~20 fps. That cost 3–4 Mbit/s, about **20 KB per near-full-screen frame**.
  - The 1011 codec sends 100–230 KB per such frame, so H.264 is **5–10× smaller**. At 4 Mbit/s, 1011 manages about 4 such frames per second; H.264 managed 20–30.
- **Cost on the Mac.** Encoding takes ~10 ms per frame.
  - Capture plus encode is about 2–3% of one core. Of the 7.7–8.6%, about 6% is the lossless experiment below, done in plain C.
  - The GPU figure covers the whole machine: 0–40%.
  - **Idle server: about 2 MB.**
- **The lossless layer as designed is too expensive, and its measurement is polluted.**
  - The probe's own one-line-per-second output redraws Terminal, and ScreenCaptureKit reports the **whole window as dirty** (28% of the screen) for that one line.
  - So "still" tiles were re-sent every second: ~270 KB/s on an idle screen.
  - Even on real content, RGB + left-difference + zlib came to 8–9% of raw. A full screen of still text would be ~1 MB, which is too much on a slow link.
- **Lessons.**
  - Dirty rectangles are coarse: real change detection needs content hashes per tile.
  - Exact text at rest needs either a much cheaper lossless coding (palette + RLE for text tiles, which typically have few colours), or letting the video encoder refine still frames: re-submitting the same frame makes later P-frames sharpen it within the bitrate.
  - Visual quality has not been checked yet: 4:2:0 colour fringes on text, and the sharpness of P-frame refinement.

### Step 0b: sckprobe v2 (written 2026-11-25, to be run)

- **Terminal and iTerm windows are excluded** from the capture (`--show-terminal` keeps them), and `--quiet` sends the table to the log only.
- **Real changes**: a 64-bit content hash per 64x64 tile. The dirty rectangles only say where to look. Frames with no real change are not encoded. The summary gives real changes as a share of the "dirty" pixels.
- **Quality.** Every encoded frame is decoded again (VTDecompressionSession, BGRA) and compared with its source: PSNR on the whole screen and on text-like tiles (2–8 distinct colours), sampled every 2 px.
- **Refinement.** After `--still` ms (250) with no change, the last frame is re-submitted `--refine` times (3), and each pass's bytes and PSNR are logged.
- **Lossless tiles**: palette coding (up to 16 colours: count, palette, 1/2/4-bit indices), otherwise left-difference RGB, both through zlib.
- **Dumps.** For the first `--dumps` (2) still moments it writes `dump-N-src.png` (source), `dump-N-pass0.png` (decoded as first sent) and `dump-N-pass3.png` (decoded after refinement), to compare by eye on Windows.

Runs, each in its own folder because the dumps have fixed names:

```sh
cd ~/remmacc-probe && sh build.sh
mkdir -p h264 && cd h264 && ../sckprobe --quiet --seconds 90 --log probe.log && cd ..
mkdir -p hevc && cd hevc && ../sckprobe --quiet --hevc --seconds 90 --log probe.log && cd ..
```

Copy back: `scp -r <user>@192.168.1.10:remmacc-probe/h264 <user>@192.168.1.10:remmacc-probe/hevc build\probe\` (on Windows, `mkdir build\probe` first).

**Step 1 analysis and decisions: [SERVER_STEP1.md](SERVER_STEP1.md)** (Noise, pairing string, local signing certificate, security first).

### Step 0b results (2026-11-25, M4, 2560x1440, 94 s each, 4 Mbit/s target)

| | H.264 | HEVC |
|---|---|---|
| Video, average | 0.48 Mbit/s | 0.62 Mbit/s |
| Per encoded frame | 13.1 KB | 19.4 KB |
| Encode latency p50 / p95 | 10.6 / 11.3 ms | 11.4 / 12.4 ms |
| **Decoded quality, whole screen** | **44.0 dB** | **47.3 dB** |
| **Decoded quality, text-like tiles** | **48.2 dB** | **54.1 dB** |
| Frames encoded / captured | 422 / 1089 | 370 / 732 |
| Probe CPU, decode and comparison included | 10.0% of a core | 10.6% |
| Footprint idle / capturing | 1.8 / 13.3 MB | 1.8 / 12.9 MB |

- **Dirty rectangles are very coarse**: only 6–7% of the pixels they mark really change. The per-tile hash is essential, and it also skips more than half of the captured frames.
- **Quality, by eye.** The PNG dumps (`build\probe\*\dump-*.png`; crops `build\probe\cmp-*.png`) were compared at 2–3× zoom.
  - Black text, including Gmail's dense list, cannot be told apart from the source, in H.264 and in HEVC.
  - Thin coloured text and outlines (eBay's blue buttons) show a slight 4:2:0 colour shift at 3×. It is hardly visible at 1:1.
- **Refinement**, re-submitting the still frame:
  - After big changes it helps: 37–42 dB rose to 44–48 dB, at 20–30 KB per pass.
  - On a steady screen it adds nothing (+0.0 dB) and still costs 1.4–2.4 KB per pass.
  - Server rule: refine only after a large frame or a burst, and stop as soon as a pass comes out small.
- **The lossless layer is not worth it.**
  - It cost 7.5–9.6 MB over 94 s (0.65–0.8 Mbit/s), more than the video itself, with only 23–30% of the tiles palette-friendly.
  - Text already arrives at 48–54 dB, so it is dropped. Coloured fine detail could later get a cheap chroma-only fix if it proves visible in use.
- **Codec.**
  - HEVC gives +3 dB overall and +6 dB on text for a similar bitrate.
  - Windows decodes H.264 with nothing extra. HEVC through Media Foundation needs the Store's HEVC Video Extensions.
  - Proposal: negotiate HEVC when the client has a decoder (MFTEnumEx tells), otherwise H.264.
- **Verdict: go.** The video path costs ~10 ms and a few % of a core on the Mac, ~2 MB at rest. It sends 5–10× fewer bytes than 1011 for big changes, and text is visually exact.

### Step 0b, the original proposal

The probe gains:
- **`--quiet`**, so it no longer disturbs the screen;
- **per-tile content hashes**;
- **re-submission of still frames** (the encoder's own refinement), with the bytes measured;
- **palette coding** of the lossless tiles;
- **decode and compare**: a VTDecompressionSession, PSNR on still text, and PNG dumps of source and decoded frames, to look at them on Windows.

## Open questions for the user

- Go or no-go after step 0.
- Is the Xcode Command Line Tools package installed on the build Mac?
- Developer ID signing, or ad-hoc for now.
- Option A or B for the lock screen. A is recommended.
- Audio codec, once step 0 shows the budget.

## Sources

- RustDesk launchd plists: <https://github.com/rustdesk/rustdesk/tree/master/src/platform/privileges_scripts>
- RustDesk macOS capturer (CGDisplayStream): <https://github.com/rustdesk/rustdesk/tree/master/libs/scrap/src/quartz>
- Apple Developer Forums threads on LoginWindow agents, which describe the daemon plus LoginWindow/Aqua agent pattern and the problems with capture and input there:
  - <https://developer.apple.com/forums/thread/713396>
  - "Keyboard and Mouse simulation are not working in macOS pre-login window": <https://developer.apple.com/forums/thread/62687>
  - "Capturing screen buffer at macOS Login Window with ScreenCaptureKit and PrivilegedHelper": <https://developer.apple.com/forums/thread/814152>
