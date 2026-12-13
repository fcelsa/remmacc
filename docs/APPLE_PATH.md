# Screen Sharing as the main path (2026-12-08)

Status: **first round implemented on the client, awaiting the test on macOS 12, 15 and 26.**

## 1. The decision

User, 2026-12-08, after independent field tests:
- **UDP is dropped** and its code removed from the history. It brings no real performance gain for
  us: its value is reaching Macs behind firewalls and NAT, which Tailscale (or another VPN) already
  does, and we keep the stability of one TCP connection
  ([WAN_OPTIMISATION.md](WAN_OPTIMISATION.md), end of section 5).
- **Screen Sharing (Apple's RFB 3.889 dialect) becomes the main way to reach and work on the Mac**:
  picture, input and clipboard (text, formatted text, small images). Everything the protocol allows
  for performance is to be done, and it must work back to **macOS 12 Monterey**.
- **The remmacc server stays**, above all for the file transfer. Its picture, input and audio
  remain available as an option, off by default.

## 2. What the protocol lets a client do, and where we stand

From [PROTOCOL.md](PROTOCOL.md) and the public reverse engineering (Vesper, noVNC-ARD). The Mac's
encoder, codec parameters, bitrate and transport cannot be chosen by a client.

| Lever | State |
|---|---|
| Lossy adaptive codec 1011 (and 1002, 1001) | in use since 2026-11-21; *Qualità colore* chips |
| Mac-side scaling (0x08) fitted to the picture area (Auto) | in use; slow-link ×0.8/×0.6 and the remote floor |
| **Mac-side scaling capped to the display's points (Retina)** | **new, 2026-12-08** (section 3) |
| One display encoded (0x0d SetDisplay), crop until the Mac switches | in use |
| Apple pushes (0x09) on the view or a sub-area, paced by flow control | in use; request mode on slow links; focus mode during animations |
| Client-side cursor (pseudo-encoding -239) | in use |
| Pointer coalescing, precise scrolling (0x17, only when the ServerInit bitmap lists it) | in use |
| Clipboard 0x15 / 0x0b / 0x1f: text, RTF, HTML, PNG/TIFF | in use; fetched on paste only (the Mac sends every flavour at once, at ~90 KB/s, and the screen waits meanwhile) |
| CopyRect | offered once (2026-11-24): the Mac never uses it; removed |
| Input first (key zone) | removed 2026-12-08: no gain in two tests |
| Push interval below 33 ms (60/s, as Vesper starts) | not done: see 4.1 |

## 3. Changes of this round (client only; no Mac rebuild)

1. **Screen Sharing is the main path.** ⋯ *Usa il server remmacc (immagine e input)* is off by
   default; its setting has a new name (`UseServerVideo`) so the old "on" (`ServerVideo`, deleted)
   does not carry over. The server is still verified at each connection, so the file transfer
   works as before; the clipboard goes through Screen Sharing whenever the server's picture is off.
2. **Retina cap.** The Mac is never asked for more than the shown display's points: scale ≤
   1/density (0.5 on the 5K). Auto, the manual chips and the slow-link steps all go through it; a
   manual chip is sent again when a layout shows a different cap (first layout, display switch).
   The logs of 2026-12-02 show Screen Sharing sessions at 5120x2880, scale 1.000: those are gone.
3. **Input first removed** (menu toggle, `--input-first`, registry `InputFirst` deleted, the key
   zone in `rfb_attn.c`, the zone requests in `rfb_flow.c`). Latency measurements stay.
4. **Older macOS:** the old display description (pseudo-encoding 1101) is now logged in hex
   instead of skipped silently, so the Monterey test shows what an older Mac sends.

Already in place for older Macs (checked in the code): the DH key of type 30 is accepted from 64 to
512 bytes (older Macs use smaller groups), precise scrolling is used only when the Mac lists it,
every MiscStatus and the client-message bitmap are logged.

## 4. Open choices (pros and cons, for the user)

### 4.1 Pushes up to 60 per second
- For: on a fast link a change waits 8 ms on average instead of 16; smoother scrolling.
- Against: the connection dot, the slow-link reduction and request mode measure against the frame
  time, so they would need a new reference, or the link would look "slow" at 33 ms; more work for
  the Mac's encoder; on the 10 Mbit/s path pacing is bound by the link and gains nothing.
- Proposal: not now; try it on the LAN after this round, with the thresholds kept at 30/s.

### 4.2 Images on the clipboard from the Mac
- Today: up to 1 MB compressed. At the Mac's ~90 KB/s that is up to ~11 s with the screen still.
- Option: 256 KB (~3 s), bigger images through the file panel.
- Against: fewer screenshots fit; the limit was chosen on 2026-11-22.

### 4.3 The clipboard through the server when it is paired
- For: no Mac-side pacing, the screen never waits, images up to 1 MB in a second.
- Against: the user asked for the clipboard on Screen Sharing; the server does not run on macOS 12
  (4.4); two paths to keep.

### 4.4 The server on macOS 12
- Today it needs macOS 13 (`-mmacosx-version-min=13.0`; audio 14.2). On a Monterey Mac there is
  no file transfer.
- Options: lower it to 12.3 after a review of the ScreenCaptureKit calls (some settings are 13+),
  or a file channel without our server (SFTP over the Mac's Remote Login, PROTOCOL section 4, item 6), or none.

### 4.5 A Mac that sends no 1105 layout
- Auto needs the layout (native size and current scale). If an older Mac sends only 1101, Auto
  cannot fit and the chosen manual scale is used. The 1101 bytes in the Monterey log will say
  whether a fallback can be built from them.

## 5. Test plan (macOS 12, 15, 26)

Start remmacc from a normal PowerShell with `--log`, on each Mac:
1. Connect (Auto). In the log: the security types, `client message bitmap`, `apple: display …
   density`, `apple: layout …` or `apple: DisplayInfo (1101)`, `ui: auto scaling …`.
2. On a Retina Mac: the picture is at most the points size (for example 2560x1440 on a 5K); try a
   manual 100% chip and look for `capped to the display's points`.
3. Typing in a text editor, clicks, wheel scrolling, a window drag; then the `attn session` line.
4. Clipboard: text and formatted text both ways; a small image both ways.
5. Lock and unlock the Mac during the session; switch display if there are two.
6. The file panel (on 15 and 26, with the server paired).
