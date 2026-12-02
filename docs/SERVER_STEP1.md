# Server step 1: the minimal server and client path (analysis, 2026-11-25)

Status: **analysis, no code.** Decisions are recorded at the end. Background and step 0 measurements: [SERVER.md](SERVER.md).

> Since 2026-11-29 the server is installed as "remmacc Server.app" ([SERVER_APP.md](SERVER_APP.md)): the `remmaccd install` / `uninstall` commands and the file in `~/Library/LaunchAgents` described below belong to the history of steps 1–3.

## Scope

Step 1 delivers a working, secure remote session through our own server:

- **Pairing and an authenticated, encrypted session**, from the first line of code.
- **Video**: capture, H.264/HEVC encoding, decoding on the Windows GPU, display. The picture is captured at the client's size, so there is no Mac-side scaling and no unlock stall with scaling < 1.
- **Flow control**: a bounded number of frames in flight, and the bitrate adapted to the measured link.
- **Input** (keys, pointer, precise scrolling) and the **local cursor** (shape and position from the server).
- **Displays**: the list, and switching between them.
- **Fallback**: if the server does not answer, or reports no GUI session (login window, lock screen), remmacc uses Apple Screen Sharing as today.
- `--log` measurements on both sides.

Left for later steps:
- clipboard and file transfer to the Desktop (step 3);
- audio (step 3);
- automatic hand-over after an unlock (step 4);
- refinement after large frames, a simple encoder-side rule to tune.

## The Mac side: `remmaccd`

**Process.**
- One binary, run as a **LaunchAgent** in the user's GUI session (Aqua), with KeepAlive.
- At rest it holds a listening socket, measured at ~2 MB and 0% CPU. Capture and encoder exist only during a session.
- Subcommands:
  - `remmaccd install` and `remmaccd uninstall`: write and remove the plist, then `launchctl bootstrap`/`bootout` it;
  - `remmaccd pair`: prints a pairing string (see Security);
  - `remmaccd run`: the agent itself;
  - `remmaccd status`.
- Log: `~/Library/Logs/remmaccd.log`.

**Modules**, in C plus Objective-C where Apple's frameworks need it, under `mac/server/`:

| Module | Job |
|---|---|
| `main.m` | subcommands, launchd lifecycle, one session at a time |
| `net.c` | TCP listener (dispatch sources), accepting only private, Tailscale and loopback sources |
| `noise.c` + `crypto.swift` | handshake and transport encryption (see Security). The Swift file only wraps CryptoKit, behind a tiny C interface |
| `proto.c` | message framing, encoding and decoding, every length validated |
| `capture.m` | ScreenCaptureKit at the requested size and fps, content hashes per tile, frames skipped when nothing really changed |
| `encode.m` | VideoToolbox in low-latency mode, keyframes on demand, bitrate set by flow control |
| `input.m` | CGEvent injection (Accessibility permission), keysym → macOS key code |
| `cursor.m` | cursor image and hotspot (sent only when they change), cursor position when the Mac moves it |
| `session.m` | the GUI session state (active, screen locked) for the fallback decision |

## The Windows side

- **A session abstraction in `main.c`.** Today the UI talks to `rfb_client` directly. A small interface (connect, stop, input, displays, events, frame access) lets the UI drive either backend. The rest of the UI stays as it is: bars, menu, reconnect card, cursor, measurements.
- **New modules:**

  | Module | Job |
  |---|---|
  | `srv_noise.c` | handshake and transport with CNG: X25519 (`BCRYPT_ECC_CURVE_25519`), AES-256-GCM, SHA-256/HKDF |
  | `srv_proto.c` | messages; the same layout as `proto.c` on the Mac |
  | `srv_session.c` | session thread, frame acknowledgements, reconnection, measurements |
  | `vdec_mf.c` | Media Foundation H.264/HEVC decoder with DXVA on the renderer's own D3D11 device, producing NV12 textures. HEVC only when the system has the decoder (`MFTEnumEx`) |
  | `render_d3d11.c` | gains an NV12 source: two views (R8 + R8G8) and a BT.709 YUV→RGB shader, matched to the encoder's colour settings. The *Nitido* filter still applies when the picture is enlarged |

- **Connection order:** try the server (default port 5960, 1 s timeout). If there is no answer, or the server reports no GUI session, use Apple Screen Sharing on 5900 exactly as today.

## The wire protocol

One TCP connection. After the handshake, every message is a transport record: `u16 length | AES-256-GCM(ciphertext + tag)`, nonce = message counter. Plaintext messages start with `u8 type`.

| Direction | Message | Contents |
|---|---|---|
| C→S | Hello | protocol version, decodable codecs (H.264, HEVC), maximum size, maximum fps |
| S→C | ServerInfo | Mac name and model, displays (id, pixel size, main), session state (active/locked) |
| C→S | StartVideo | display, target size (the window or monitor, like Auto), fps, codec, initial bitrate ceiling |
| S→C | VideoFrame | frame number, keyframe flag, capture time, encoded data (length-prefixed NAL units; parameter sets on keyframes). Split over several records when large |
| C→S | FrameAck | frame number, arrival time, decode time |
| C→S | KeyframeRequest | after a decoder error or a size change |
| C→S | Pointer / Scroll / Key | position in capture coordinates and buttons; precise scroll in points; keysym and up/down (the existing keymap is reused) |
| S→C | CursorShape / CursorPos / CursorVisible | BGRA image (zlib), hotspot; position when the Mac moves the cursor itself |
| S→C | DisplaysChanged, SessionState | layout changed; locked, screen saver or user switched (the client may fall back) |
| both | Ping / Pong | RTT and liveness (replaces the RFB liveness probe) |
| both | Bye | reason |

**Flow control:**
- At most **2 frames in flight** without an acknowledgement. While the limit is reached, the server encodes nothing; ScreenCaptureKit keeps only the newest picture. This is today's request mode, built in. *(Superseded 2026-12-02: up to 3 frames while their bytes fit the bandwidth-delay product, see PERF_5K.md.)*
- The bitrate target follows the acknowledged throughput (AIMD).
- When acknowledgements come back late compared with the base RTT, the target drops. That catches a filling queue before it is felt.

## Security

**Threat model:** anyone on the LAN or the tailnet can reach the port. The server must reveal nothing to, and accept nothing from, a peer that has not proved it is a paired client.

**Two options:**

| | A. Noise (recommended) | B. TLS 1.3 with pinned certificates |
|---|---|---|
| What | `Noise_XX_25519_AESGCM_SHA256`, a standard Noise protocol name. Static X25519 keys on both sides are pinned at pairing; the pairing secret is mixed in as a PSK (`XXpsk3`) | mutual TLS 1.3, self-signed certificates pinned at pairing |
| Mac | CryptoKit (X25519, AES-GCM, SHA-256, HKDF) through a ~60-line Swift shim; the private key in the login keychain | Network.framework plus Security.framework; certificate creation has no public API (DER by hand, or `openssl`/`security` on the command line) |
| Windows | CNG, as remmacc already uses: X25519, AES-GCM, SHA-256. Private key protected with DPAPI under HKCU | SChannel (client certificate, then pinning after the handshake), several hundred lines of C |
| Size | ~400 lines per side, no X.509, no ASN.1 | larger: X.509 on both sides |
| Review | a short, fully specified pattern, easy to audit | widely deployed, but more moving parts in our glue code |

**Pairing:**
1. `remmaccd pair` prints a one-time string, `rmc1:<server key fingerprint>:<32-byte secret>`, valid for 10 minutes.
2. The user copies it to remmacc; the shared clipboard of the Apple session does this in one ⌘C.
3. The first handshake uses the secret. Each side then pins the other's static key.
4. Later connections need no secret. An unknown key is refused before any message is processed.

**Other measures:**
- One session at a time.
- At most two handshakes in progress.
- Only private, Tailscale and loopback sources (10/8, 172.16/12, 192.168/16, 100.64/10, fe80::/10, loopback).
- Every length validated; no root.
- The security audit before regular use.

## Permissions and signing

- **Screen Recording and Accessibility** are granted to the `remmaccd` binary.
- macOS ties them to the code signature, so the signing choice matters:
  - **ad hoc**: free, but every rebuild needs the permissions again;
  - **a local self-signed code-signing certificate**, created once in Keychain Access (Certificate Assistant → Code Signing): free, and the permissions survive rebuilds. **Recommended** for now;
  - **Developer ID** (Apple Developer Program, paid): needed only for distribution to others.

## Sub-steps, each tested before the next

1. **1a, foundations.**
   - Mac: `remmaccd` with install/pair/status, the listener and the Noise handshake.
   - Windows: pairing in the connection screen, the handshake, ServerInfo shown.
   - Test: pairing, refusal of an unknown client, fallback to Apple when the server is off.
2. **1b, video.**
   - Mac: capture, encoding, frames and flow control.
   - Windows: the Media Foundation decoder and the NV12 render path.
   - Test: logs on both sides, the same scenario as step 0, the LAN and Tailscale.
3. **1c, input and cursor.**
4. **1d, displays and size.** The picture follows the window, like Auto; display switching; SessionState and the fallback at the lock screen.

## Decisions (user, 2026-11-25)

- **Security: A, Noise** (`Noise_XX_25519_AESGCM_SHA256`, with `XXpsk3` for pairing). CryptoKit through a small Swift shim on the Mac, CNG on Windows.
- **Pairing: a one-time pairing string** from `remmaccd pair`, valid 10 minutes.
- **Signing: a local self-signed code-signing certificate**, created once in Keychain Access. `build.sh` signs with it, so the permissions survive rebuilds.
- **Order: security first.** 1a (foundations) → 1b (video) → 1c (input and cursor) → 1d (displays, size, fallback at the lock screen).

## 1a: implemented 2026-11-25, tested live the same day

**Shared C, in `shared/`, compiled on both sides:**
- **`noise.c` / `noise.h`**: `Noise_XXpsk3_25519_AESGCM_SHA256` following the spec's pseudocode, over a small crypto interface (`nc_*`).
  - Note: the protocol name is exactly 32 bytes, so it is used as is, zero-padded, not hashed.
- **`noise_test.c`**: RFC 7748 X25519. Then the cacophony vector for this exact protocol: the 3 handshake messages byte for byte, the handshake hash and the 3 transport messages. Then the negative cases: a wrong PSK, a refused initiator key, tampered handshake and transport messages.
- **`rmcp.c` / `rmcp.h`**: the message codec (Hello, ServerInfo, Ping/Pong, Bye), the pairing string `rmc1:<pub hex>:<secret hex>`, and the long-term PSK, `HKDF(handshake hash, "remmacc rmcp/1 long-term psk")`. It has its own self-test: round trips, every truncation, oversized names, bad hex.

**Windows:**
- **`src/noise_cng.c`**: the CNG backend. X25519 findings: keys in RFC byte order; the private scalar must be clamped before import; the raw secret comes back byte-reversed. All-zero DH results are refused.
- **`src/srv_link.c`**: pairing and a verified handshake.
  - The server's static key is pinned: from the pairing string first, then from the registry.
  - The client key and the long-term PSK are DPAPI-protected under HKCU.
  - `srvlink_check` sends Hello, reads ServerInfo and says Bye.
- **`main.c`**:
  - ⋯ menu *Abbina il server remmacc (dagli appunti)*, which reads the `rmc1:` string from the Windows clipboard;
  - *Dimentica il server remmacc*;
  - at each connection to a paired Mac, a background check whose result shows on the bar and in the log. The session itself still runs through Screen Sharing until 1b.
- **Tests:**
  - The self-tests run the shared Noise and rmcp tests: all pass.
  - A loopback test (scratchpad) ran a fake responder mirroring `server.c`. It covered pairing, reconnection with the stored PSK, a wrong server key, a wrong secret, a reused pairing string, and forget: all pass.

**Mac, `mac/server/`:**
- `crypto.swift`: the CryptoKit backend, `@_cdecl` exports only.
- `store.m`: the login keychain, generic passwords of service `it.remmacc.remmaccd`.
- `sysinfo.m`: name, model, displays in pixels, session state.
- `server.c`: dual-stack listener on 5960 with the address filter; at most 2 handshakes and 1 session; 5 s handshake timeout, 30 s idle timeout.
- `main.m`: `selftest`, `pair`, `install`, `uninstall`, `status`, `forget`, `run`.
- `build.sh`: clang for C/ObjC, then swiftc links. It signs with the identity "remmacc local" if present, otherwise ad hoc.

**First run on the Mac:**
1. **Signing certificate, once.** In Keychain Access: menu Keychain Access → Certificate Assistant → Create a Certificate…
   - Name: `remmacc local`; Identity Type: Self-Signed Root; Certificate Type: Code Signing.
   - It needs no trust setting: TCC and the keychain only care that the identity stays the same.
2. Copy and build. From the remmacc folder on Windows: `scp -r shared mac <user>@192.168.1.10:remmacc/`. On the Mac: `cd ~/remmacc/mac/server && sh build.sh`. `build.sh` expects `../../shared`.
3. `./remmaccd selftest` must print `ok`.
4. `./remmaccd install`, then `./remmaccd status`, which should show the port as listening. The first time, macOS may ask for permission for the keychain; if the application firewall is on, it may also ask to allow incoming connections.
5. `./remmaccd pair`, then copy the string with ⌘C (through remmacc's shared clipboard it reaches Windows). In remmacc: ⋯ → *Abbina il server remmacc (dagli appunti)*. The bar should say "Server remmacc abbinato: …".
6. Reconnect remmacc: the bar should say "Server remmacc verificato: …". `~/Library/Logs/remmaccd.log` shows the server side.

### 1a live test, 2026-11-25 (M4, remote, through the M1's Tailscale subnet route)

- **The Mac build worked on the first try** (`selftest` ok, `install`, `status`).
- **Pairing at 23:16:08**: "client paired (key c9cf890d...), the pairing string is used up". The first session got ServerInfo: "mac-m4", Mac16,10, 2 displays, session active.
- **Later connections were verified with the stored long-term PSK**: 23:16:41, and 23:48:50 with the client logging.
  - The check took 0.44 s, displays 2560x1440 (main) and 1920x1200.
  - Session state "locked" was correct: the Screen Sharing ServerInit was the 1920x1080 lock-screen placeholder, and the user typed the password about 20 s later.
- **Findings.**
  - The **first check (23:30) failed only because it ran while the Mac was still waking up**: port 5900 timed out at the same moment. The check now starts when the Screen Sharing session is ready (`RFB_EV_READY`).
  - At 23:16:41 the server reported **0 displays with the screen locked**: CGGetActiveDisplayList returns none while the displays sleep. This must be handled in 1d (fallback to Screen Sharing, or waking the display).
  - **The server sees the client as 192.168.1.11, the M1**, because Tailscale's subnet router translates the source address. The address filter is therefore only a first barrier; the authentication is what protects.
  - `remmaccd status` was logged as a "handshake failed" (its port probe closes at once). The server now ignores connections closed before sending anything; the next Mac build picks this up.

## 1b: implemented 2026-11-26, awaiting the first run on the Mac

**Protocol additions (`shared/rmcp.c`, self-tested):**
- StartVideo (C→S): display, capture size, fps, codec, bitrate ceiling. A new StartVideo restarts the capture: that is how a window resize or a display switch reaches the server.
- VideoData (S→C): one encoded frame in chunks, each with frame number, flags (key, refinement), size, total and offset.
- FrameAck (C→S): the frame number and the decode time. KeyframeReq (C→S).
- Bye reasons PERMISSION (no Screen Recording permission) and CAPTURE (capture or encoder failed).

**Mac (`mac/server/video.m`, integrated in `server.c`):**
- ScreenCaptureKit at the requested size, then VideoToolbox in low-latency mode: H.264 ConstrainedHigh or HEVC Main, no frame reordering, BT.709.
- 64x64 tile hashes: a captured frame that changes nothing is not encoded.
- Flow control: at most 2 frames in flight, released by the acks. *(Superseded 2026-12-02, PERF_5K.md.)*
- Bitrate by AIMD on the ack delay: the delay is measured against the base RTT (the minimum over a 10 s window). The target is cut by a quarter when the delay exceeds it by more than 80 ms, and grows by a tenth after 3 calm seconds. It starts at 4 Mbit/s and never exceeds the client's ceiling.
- Refinement: on a still screen after a large frame, the same picture is encoded again sharper.
- Frame numbers continue across StartVideo, so late acks of the old stream are ignored.

**Windows:**
- `src/vdec_mf.c`: the Media Foundation H.264/HEVC decoder (MFTEnumEx, synchronous, local). It uses DXVA through an IMFDXGIDeviceManager on the renderer's device, with MF_LOW_LATENCY, and outputs an NV12 texture.
  - `tests/vdec_test.c` makes a GPU round trip: 44.5 dB, one picture per access unit.
  - The HEVC decoder exists only with Microsoft's *HEVC Video Extensions*. Without them (as on the development PC) H.264 is asked for.
- `src/render_d3d11.c`: an NV12 path with two shaders (video range and full range) and R8/R8G8 views. The picture is drawn into the same rectangle as the RGB texture.
- `src/srv_session.c`: the session thread.
  - It connects with the stored pairing, sends StartVideo and reassembles each frame from its chunks.
  - It decodes the frame, acks it and tells the UI (one pending notification at a time).
  - It asks for a keyframe when a frame cannot be decoded, at most once per second.
  - Every 5 s it logs a `srv:` line with fps, Mbit/s, keyframes, refinements, decode time and RTT.
  - `srvs_stop` waits at most 0.5 s. A thread still connecting or in the handshake finishes on its own and frees itself, so the UI never blocks.
- `src/main.c`:
  - The ⋯ menu has *Video dal server remmacc (sperimentale)*, shown once the server is paired. The choice is saved as `ServerVideo`.
  - When the option is on and the connection's server check succeeds, the video starts by itself. Turning the option on during a session verifies the server first.
  - The capture size is the shown display fitted into the picture area, never larger than the display, so the picture arrives 1:1. It follows window resizes and display switches with a new StartVideo.
  - Screen Sharing stays connected for input, cursor, clipboard and the display layout. Once the first server picture is on screen, Screen Sharing's own picture drops to x0.25 to save bandwidth; it is restored when the video stops. The slow-link reduction is off meanwhile.
  - The pointer maps directly to the display's unscaled pixels (`rfb_send_pointer_native`), so the x0.25 Screen Sharing picture costs no precision.
  - A ping every 2 s keeps the session open: the server's idle timeout is 30 s and a still screen sends no frames.
  - If the session ends (error, Bye from the server, permission missing), the note says why and Screen Sharing's picture comes back.
  - A new renderer, after a lost device, restarts the video on the new device.
- **Known limits, for 1c/1d:**
  - Keyboard and pointer still travel over Screen Sharing.
  - The fps setting reaches the server only at the next StartVideo.
  - With the screen locked the server finds no display: the video ends with CAPTURE and Screen Sharing takes over (1d).

**First run of 1b on the Mac:**
1. Copy and build as for 1a. From the remmacc folder on Windows: `scp -r shared mac <user>@192.168.1.10:remmacc/`. On the Mac: `cd ~/remmacc/mac/server && sh build.sh`. This is the first compilation of `video.m`: if it fails, copy the error.
2. `./remmaccd selftest` must print `ok`; `./remmaccd install` restarts the agent with the new binary.
3. **Screen Recording permission**: System Settings → Privacy & Security → Screen & System Audio Recording.
   - Add `remmaccd` (the + button, then the file in `~/remmacc/mac/server`) and turn it on.
   - If macOS asks on the first capture, allow it. Then run `./remmaccd install` again, so the agent starts with the permission.
4. In remmacc, connected with logs: ⋯ → *Video dal server remmacc (sperimentale)*. The bar should show "video server remmacc H.264 · W × H".
5. Logs: `build\gui.log` on Windows (lines `srv:`); `~/Library/Logs/remmaccd.log` on the Mac (lines `video:`).

### The expected signature (M4, 2026-11-26)

`build.sh` on the M4 prints:

    requirement: identifier remmaccd and certificate leaf = H"87b6b4a30bf2dc3a748f9d3445cf3bf13ddf1d30"

Every later build must print exactly this line. A different hash means another certificate was used, and the keychain and Screen Recording would no longer recognise the server. The hash only changes if "remmacc local" is deleted or recreated.

### Removing or reinstalling the server: `mac/server/uninstall.sh`

`uninstall.sh` is a plain shell script that does not need the `remmaccd` binary, so it also works when the binary is missing or broken. Run it in a Terminal of the Mac's own session, not over SSH.
- `sh uninstall.sh`: stops the server and removes its LaunchAgent. The keychain items and the log stay, so a reinstall keeps the pairing.
- `sh uninstall.sh --purge`: also deletes, after typing `yes`, every keychain item of service `it.remmacc.remmaccd` (server key, paired clients, pending pairing) and the log. It refuses to run over SSH.
  - It leaves the "remmacc local" identity alone. That identity is what keeps rebuilds recognisable.
  - It also leaves the Screen Recording permission and the folder. It prints how to remove them by hand.
- After a purge, the next start makes a new server key, so every client must pair again. Pairing replaces the pinned key on Windows; *Dimentica il server remmacc* clears it first if wanted.
- Copying a new version needs no clean-up: `scp` overwrites the sources and `build.sh` recompiles everything.

### 1b first attempt, 2026-11-26 21:51: the server answered with another key

- **What happened.** Both server checks (21:51:18 at connect, 21:52:38 when the option was turned on) reached the server. The client refused it, correctly: its static key was no longer the one pinned at the 1a pairing. So the video never started.
- **The likely cause is in `store.m` (1a).**
  - `store_server_key` treated *any* failed keychain read as "no key yet", then made a new key and wrote it over the old one.
  - Reads can fail for reasons other than a missing key: a code signature that changed with the rebuild (an ad-hoc fallback in `build.sh`), a keychain prompt that was denied, a locked keychain.
  - In any of those cases the server silently became another server.
  - `remmaccd status` could do the same, since it called the same function.
  - **Confirmed by the Mac log**: at 21:46:28, the first start of the new build logged "server key: created a new X25519 key". Every check after that ended in "handshake failed" on the server side.
  - `remmaccd status` run over SSH at 22:28 (still the old binary) got OSStatus -25308, `errSecInteractionNotAllowed`. Over SSH the login keychain is locked, or macOS cannot show its access prompt. It tried to make a key again but could not store it, so nothing was lost that time.
  - Most likely the new build carried another code signature (the ad-hoc fallback), so the keychain no longer recognised the program that owned the old key.
  - **Rules from now on:**
    - `remmaccd` commands run in a Terminal of the Mac's own session (for example through remmacc), not over SSH.
    - `build.sh` stops without the "remmacc local" identity (ad hoc only with `REMMACC_ADHOC=1`). It also prints the designated requirement, which must not change from one build to the next.
- **Fix.**
  - A new key is made only on `errSecItemNotFound`, and only added, never written over. Any other keychain error is logged with its OSStatus, and the server does not start.
  - `status` only reads.
  - The server logs its key fingerprint at start, the same one `status` shows.
  - The client's refusal message now suggests checking `remmaccd status` and pairing again.
- **Re-pairing replaces the pinned key**: the key in a new pairing string is stored over the old one, with no need for *Dimentica* first.

### 1b live test, 2026-11-26/27 (M4, remote over Tailscale)

The video works end to end: pairing, capture, H.264, GPU decoding in 1–7 ms per frame. The user found it responsive, with problems of substance, all confirmed by the logs:
1. **The bitrate target sank to the 300 kbit/s floor** and stayed there for minutes. The controller read the transmission time of big frames as congestion (see the video.m header). Display 1, with small frames, climbed to the 20 Mbit/s ceiling without a single cut.
2. **Every resize restarted everything**: 8 restarts in 80 s, each back to 4 Mbit/s with a keyframe.
3. **Screen Sharing in parallel cost as much as the video**: about 50 updates/s and 430 kbit/s even at x0.25.
4. **The latency figures in the log described Screen Sharing's picture**, not the one on screen.
5. The ping RTT included the video queue, and the server's CPU was not logged.

## 1b fixes and 1c (input and cursor), implemented 2026-11-27, awaiting the Mac build

The user chose to bring 1c forward instead of pausing Screen Sharing with limits: frames from Screen Sharing are not needed during the video, it stays for the lock screen and as the fallback.

**Fixes:**
1. **Bitrate (`video.m`)**: link rate from the acks (bytes over the delay beyond the base RTT, best sample in 10 s). Only the queueing delay left after the expected transmission time is congestion. The target heads for 70% of the link rate. The 5 s log line now shows the link estimate and the server's CPU.
2. **Restarts**: the client asks for a new size only after the window has settled (1 s, and never while the frame is being dragged). The server carries bitrate, link rate and base RTT over to the next stream of the same session.
3. **Screen Sharing paused during the video** (`rfb_set_paused`): no requests and no frame pushes, only one push every 30 s and the small liveness probes. A Mac that stops answering is still noticed. Clipboard and the rest keep working. When the video stops, Screen Sharing asks for the whole view again.
4. **Latency on the server path**: time from a key press, click or wheel to the first new picture that started arriving after it. Logged every 5 s and for the whole session (`srv: session: input -> new picture`).
5. The ping is labelled "behind the video".

**1c, input and cursor through the server:**
- **Protocol** (`shared/rmcp.c`, self-tested):
  - Pointer: display, x and y as fractions of 65536, buttons.
  - Wheel: points.
  - Key: macOS virtual key code, down/up.
  - Cursor: up to 96x96 BGRA with straight alpha.
  - InputState: ok, or no Accessibility permission. The client sends input only after InputState OK.
- **Mac (`input.m`)**: CGEvent at the HID level.
  - Click counts for double clicks, drags while a button is held, modifier flags on every event.
  - Pixel scrolling.
  - Everything still held is released at the end of the session.
  - The cursor is `NSCursor.currentSystemCursor` at the display's pixel scale, sent when it changes, polled every 50 ms with the video.
  - The permission is checked at each StartVideo. If it is missing, macOS is asked once to show its request, and every ping checks again, so a permission granted meanwhile takes effect without a reconnect.
- **Windows**:
  - Keys are sent as physical positions (`kb_key_mac`, scan code → macOS key code): the Mac's own layout makes the characters. AltGr is Option, as on a Mac keyboard, and the Ctrl/Command swap still applies.
  - The ISO keys follow a Mac ISO keyboard: the key left of 1 is Section, the one right of left Shift is Grave.
  - Pointer moves are grouped to one every 16 ms; a button change goes out at once.
  - The menu shortcuts (Cmd+Tab, Force Quit…) go through the server too.
  - Without the permission, keyboard and pointer stay on Screen Sharing (now without frames), and the bar says so.
- **Limits**:
  - The lock screen and login window: CGEvent does not reach the secure input there. That is the 1d fallback to Screen Sharing.
  - The cursor's hidden state (for example while typing in some apps) is not detected yet.

**Mac build and test:**
1. Copy and build as before. The build now also compiles `input.m` and links AppKit. `requirement:` must print the same line as on 2026-11-26.
2. `./remmaccd install`.
3. **Accessibility permission**: System Settings → Privacy & Security → Accessibility. Add `remmaccd` from `~/remmacc/mac/server` and turn it on. macOS may already show its request at the first StartVideo.
4. In remmacc with `--log`: turn on *Video dal server remmacc (sperimentale)*. The bar should say "Tastiera e mouse passano dal server remmacc".
5. Try: typing (accents, @ # [ ] with AltGr), shortcuts (Cmd+C/V, Cmd+Tab), double click, drag, scroll both ways, right click, window resizing, and the second display. Then send both logs.

### Attempt of 2026-11-27 21:56: the Mac still ran the 1b binary

- **The server's log lines kept the old format** ("ack delay … base"): no link estimate, no CPU, no `server key` line at a start, no InputState. So keyboard and pointer stayed on Screen Sharing.
- **Client fix**: Screen Sharing's frames are now paused only once the server has sent InputState, which shows it is a 1c server and sends the cursor. A 1b server left the cursor shape frozen while paused.
- **After 21:59:34 the server did not start again** (22:03: port 5960 does not answer). The cause is unknown without the Mac's build output and launchd state.
- **Rule**: build and install in a Terminal of the Mac's graphical session (through remmacc, RustDesk or at the Mac). Over SSH `build.sh` stops, because the login keychain with the signing identity is locked there.

### Attempt of 2026-11-27 22:13: the right binary, but the check timed out

- **The new server started at 22:10:00**, with the same key as on 2026-11-26 (`102d6dc7-4aac7f41`): signature, keychain and pairing all held.
- **The connection check failed.** The client gave up 5.15 s after it started, saying "revoked". The server finished the same session about 8 s after the start.
  - The wait sat between the handshake and the answer, where the server read the client's PSK from the keychain.
  - Most likely macOS asked, for the new binary, to allow access to that item, and nobody answered the dialog in time.
  - So the video never started: the whole test ran on Screen Sharing.
- **Fixes:**
  - The server reads every paired client from the keychain once, at its start (`store_client_load`). Any keychain dialog therefore appears at install time, when the user is at the Mac, and a connection never waits on the keychain.
  - A new pairing replaces the client's entry in memory.
  - `remmaccd forget` restarts the server, so forgotten clients are refused at once.
  - The client tells a timeout ("non ha risposto entro 5 s… richiesta del portachiavi?") from a refusal.
- **After every rebuild**, macOS may ask once for each keychain item when the server starts. Answer **Allow always** at the Mac.

### 1b + 1c live test, 2026-11-27 23:25–23:30 (M4, remote): it works

- **Server**:
  - Started at 22:46:52 with the same key; "1 paired client(s) loaded".
  - "input through the server" from the first StartVideo, so the Accessibility permission was in place.
  - CPU 1.3–11.7% while sending.
- **Bitrate**: the target stayed between 1.7 and 12.6 Mbit/s, carried over across the 9 restarts (resizes and display switches). It no longer sinks to the floor. The link estimate swung between 2.4 and 18 Mbit/s.
- **Screen Sharing** was paused for the whole session. Keyboard and pointer went through the server.
- **Input → new picture**: p50 117 ms, p90 432 ms, max 2.2 s over 85 inputs, with a base RTT of 30–40 ms.
  - The tail includes inputs that changed nothing on screen: their sample is the next unrelated frame.
  - Screen Sharing's own figures earlier in the day were 61–108 ms p50.
- **Fixed after this test**:
  - The client asked display 1 at 480x300, a quarter of its size: Screen Sharing's layout, paused at x0.25, was stale. The display sizes now come from the server's ServerInfo.
  - Half windows of small frames read the link low and cut the target at once (8 → 1.7 Mbit/s). The estimate now fades by 30% per half window, and the target eases down by 10% per second unless a queue forms.

### Code cleanup, 2026-11-28 (before the next test)

The user asked for a full review against leftovers from earlier experiments, and for coherence between features, settings and interface. Decisions (user):
- **Plain VNC removed.** remmacc speaks only Apple's encrypted RFB 3.889 with type 30 authentication. Gone with it:
  - the "Protocollo Apple" toggle and `--proto`, `--enc`, `--copyrect`;
  - VNC DES and no-authentication, and DES in crypto.c;
  - the Hextile, RRE and CopyRect decoders. The client now decodes only the encodings it asks for; anything else ends the session.
- **Probe tools removed**: `tests/probe.c` (rfbprobe, with its `REMMACC_PASS` password variable) and `mac/probe/sckprobe.m`. Their results stay in PROTOCOL.md and SERVER.md.
- **`--log` keeps events and 5 s summaries**: the line per update and per rectangle, up to 50 a second, is gone.
- **The server is used by default once paired and verified** (`ServerVideo` defaults to 1). The menu item is *Usa il server remmacc (immagine e input)*.

Coherence fixes found in the review:
- While the server's picture is shown, the Screen Sharing picture options are disabled: reduction, colour quality, slow-link reduction, focus and input priority. They do nothing then, and a manual reduction is applied when Screen Sharing's picture comes back.
- *Updates per second* now reaches the server at once, with a new StartVideo.
- *Aggiorna schermo* asks the server for a keyframe.
- *Finestra a dimensione reale* uses the display's size, not Screen Sharing's x0.25.
- The bar's quality dot follows the server's ping while Screen Sharing is paused.
- Dead code removed: the old status bar parts in `status_text`, `menu_item_rect`, `render_has_source`, `ID_TOOLBAR`, `ID_STATUSBAR`, and `store_client_psk` on the Mac.
- `build.ps1 -Test` finds the perl of Git for Windows, and says so when it falls back to the existing zlib vectors.
- Comments and the README describe the current design.

## 1d: lock screen, fallback and return, displays, HEVC (implemented 2026-11-28, awaiting the Mac build)

**Timeline agreed with the user (2026-11-28).**
- 1d now includes the automatic return to the server after the unlock. It was step 4 in SERVER.md; without it the fallback was only half done.
- Step 2 (the lossless layer) is dropped: step 0b showed it is not worth it, and encoder refinement covers still text.
- The order after 1d: step 3 (clipboard through the server, file transfer to the Desktop, audio), then installation and signing, then step 4 (hardening and the security audit).

**Protocol.**
- **ServerInfo again during the session.** The server repeats ServerInfo whenever the session state (active, locked, another user at the console) or the displays change.
- **StopVideo** (C→S): the capture stops, the session and its pings stay.
- **VF_HEVC flag** on every frame: the frames say their codec.

**Mac.**
- **Session monitor.** A thread per session reads `sysinfo_fill` once a second and sends ServerInfo on a change. Input is ignored while the session is not active.
- **Waking the displays.** StartVideo declares user activity (`IOPMAssertionDeclareUserActivity`, IOKit), which wakes sleeping displays. They were missing from the shareable content before: 0 displays at 23:16 on 2026-11-25.
- **HEVC fallback.** If VideoToolbox cannot create an HEVC encoder at the requested size, the server encodes H.264 and flags the frames accordingly.
- **Install fix.** `remmaccd install` waits up to 10 s for an older agent to leave launchd before bootstrapping, and restarts it if it is still loaded. Bootstrapping too early failed with "5: Input/output error" on 2026-11-28.

**Windows.**
- **Lock screen or another user.**
  - The client suspends the server's video (StopVideo) and gives Screen Sharing its frames and input back, at x1.0: a reduced picture at the lock screen used to stall the unlock (PROTOCOL 1g). The bar says "Mac bloccato…".
  - After the unlock (the server reports active again), it asks for video again. With the first picture, Screen Sharing goes back to x0.25 and pauses.
  - A session started while the Mac is locked connects without video and waits for the unlock.
- **Display changes** reported by the server update the display sizes and, when needed, the capture size.
- **Retry.** A server session lost to the network, a busy server or a capture failure is tried again after 3 s, then 6, 12… up to 60 s, while Screen Sharing is connected. A missing permission or a version mismatch is not retried.
- **HEVC by default** when Windows has the decoder (HEVC Video Extensions), with two fallbacks:
  - the client follows the codec of the frames, so a server that falls back to H.264 is decoded as such;
  - if two HEVC keyframes in a row fail to decode, the client asks for H.264 itself.
- **The bar shows the method**: "server remmacc HEVC (Mac hw → GPU) · W × H", or "→ CPU" when decoding fell back to system memory. While waiting for the unlock it shows "server remmacc in attesa dello sblocco".
- **x87 fix.** The HEVC Video Extensions decoder returns with the x87 register stack left full (MMX without EMMS). SSE arithmetic stays right, but printf of a double read "nan": the HEVC PSNR in vdec_test showed "nan" until `vdec_mf.c` issued EMMS after every call into the decoder.
- **Tests.** vdec_test checks HEVC as well when an HEVC encoder and decoder are installed: 46.4 dB against 44.5 dB for H.264, both on the GPU.
- **Clipboard at connect.** It is sent 1 s after the connection instead of at once: the first send always failed before the encrypted session was up.

**Mac build and test of 1d:**
1. From Windows: `scp -r shared mac <user>@192.168.1.10:remmacc/`.
2. In a Terminal of the Mac's graphical session (RustDesk): `cd ~/remmacc/mac/server && sh build.sh`. It now also links IOKit, and `requirement:` must not change.
3. `./remmaccd install`. If it still says the bootstrap failed, run `launchctl kickstart -k gui/$(id -u)/it.remmacc.remmaccd`.
4. remmacc with `--log`. The bar should show "server remmacc HEVC (Mac hw → GPU)".
5. Lock the Mac (⌃⌘Q from the menu "Invia al Mac"). Screen Sharing should show the lock screen, and the password should go through it. After the unlock the server's picture should come back by itself.
6. Optional: unplug or turn off a display, and let the displays sleep, then move the mouse.

### 1d live test, 2026-11-28 17:52–18:19 (M4): works, except the lock

- HEVC by default, on the GPU. The server restarted in HEVC after the unlock too; no fallback was needed.
- **Lock: the picture froze on the last desktop frame.** The logs show that the switch itself worked:
  - the server reported "locked" within the second, and the client stopped the video;
  - Screen Sharing frames resumed at ×1.0 and arrived (25 updates/s).
  
  The fault was in the client. The decoder keeps its last picture, and `draw()` took it again on every repaint and put the server's picture back on screen. That hid Screen Sharing's: the log line "srv: picture 2560x1440" comes 3 ms after the suspend.
  - **Fix:** `srv_session.c` holds that picture from the suspend until the first frame decoded after the resume.
- A session started at the lock screen worked as designed. Screen Sharing showed the lock screen, and the server's picture came back by itself 0.4 s after the unlock.

### Lock fix retested, 2026-11-28 18:26–18:28 (M4, remote): works

- **Connected while locked.** Screen Sharing showed the lock screen. The server's picture came 0.5 s after the unlock (HEVC, GPU).
- **Locked mid-session (18:27:49).**
  - Screen Sharing took over at ×1.0, and no stale server picture followed.
  - The password was typed through Screen Sharing: key echo p50 84 ms.
  - The server's picture was back 0.29 s after the unlock, and Screen Sharing was paused again at ×0.25.
- HEVC throughout, and the server's encoder took 3–4% CPU. The rate controller followed a remote link of 3–16 Mbit/s with base RTT 28–40 ms.

## Before writing 1a: checks (done)

- **Windows CNG X25519.** `BCRYPT_ECC_CURVE_25519` through `BCryptSetProperty(BCRYPT_ECC_CURVE_NAME)`. Check the byte order of `BCRYPT_KDF_RAW_SECRET` against the RFC 7748 test vectors in the self-tests.
- **Noise.** Test vectors for `Noise_XX_25519_AESGCM_SHA256` (the cacophony / noise-c vector files) on both sides, before any live test.
- **The Mac Swift shim** builds with the Command Line Tools (`swiftc`). It is linked into the C/Objective-C binary through `@_cdecl` functions only.
