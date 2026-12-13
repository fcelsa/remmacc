# remmacc

remmacc is a remote control client for **Windows 11**, built specifically for driving **macOS**. It works in two ways:
- **Screen Sharing**, the Mac's built-in service (Apple's encrypted RFB 3.889). Nothing needs to be installed on the Mac. remmacc also uses it at the lock screen and as the fallback.
- **The remmacc server** (optional, in `mac/server/`): hardware video, keyboard, pointer and cursor, clipboard, audio and file transfer, over an authenticated and encrypted channel (Noise). It is used automatically once paired. On the Mac it is **remmacc Server.app** in /Applications: an app of the menu bar only (no Dock icon), started at login, with its state, permissions, pairing and paired PCs in its menu; see [docs/SERVER_APP.md](docs/SERVER_APP.md) and [docs/SERVER_STEP1.md](docs/SERVER_STEP1.md).

Highlights:
- written in C, with no dependencies beyond the Windows APIs
- crypto comes from CNG (`bcrypt.dll`), rendering and video decoding from Direct3D 11 and Media Foundation
- the executable is static and about 420 KB (43 KB of it is the icon)

## Build

You need MSYS2 MinGW-w64 (`C:\msys64\mingw64\bin\gcc.exe`). The tests also need Perl with `Compress::Raw::Zlib`; the one bundled with Git for Windows works.

```powershell
.\build.ps1            # release -> build\remmacc.exe
.\build.ps1 -Debug     # debug with symbols
.\build.ps1 -Test      # also builds and runs the self-tests and the GPU decode test
.\build.ps1 -Icon      # regenerates res\remmacc.ico (tools\mkicon.c) before building
```

`build\remmacc.exe` cannot be rebuilt while it is running: close the app first.

## On the Mac

Enable **System Settings → General → Sharing → Screen Sharing** and allow your user. remmacc logs in with your normal macOS username and password; the server asks for no confirmation.

## Usage

```
remmacc.exe [host[:port]] [-u user] [--log file.log] [--scale 0.5] [--quality adaptive|thousands|full]
            [--no-focus] [--fullscreen] [--no-dialog]
```

- `--log` writes events and 5-second summaries. It never writes credentials or clipboard content.
- **Screen Sharing**: Apple's RFB 3.889, with an AES-128 encrypted session as between Macs. It is the only RFB dialect remmacc speaks: plain VNC (unencrypted, with DES or no authentication) was removed on 2026-11-28.
  - The Mac's **main display** is shown; the numbered display buttons on the bar switch to another one (never both at once).
  - *Reduce on the Mac* (100…33%) makes the Mac shrink the image before compressing it, which is the key setting on slow links.
  - **Auto** (first chip) fits the Mac-side scaling to the picture area: the window under the bar, or the monitor in full screen. It is re-fitted 0.5 s after a resize, a full-screen switch or a display switch. The image then arrives at exactly the size it is shown, 1:1: sharp text, no GPU resampling, and no more pixels than needed on the wire.
  - **Retina** (2026-12-08): the Mac is never asked for more than the shown display's points. A 5K display (density 2) comes as 2560x1440 at most, whatever the chip or the PC monitor: the doubled pixels add nothing on the PC and cost four times the bytes. A manual chip above the cap is capped (logged as `ui: scale … capped to the display's points`).
  - **On a slow link**, with Auto (⋯ *Reduce the picture on a slow link*, on by default):
    - When the connection dot stays amber or red for 5 s, the Mac is asked for a picture at ×0.8 of the Auto size; if it stays slow, at ×0.6, the floor chosen for non-Retina Macs. That is 36% and 64% fewer pixels to encode and send.
    - The GPU enlarges the picture with the *Nitido* filter, and the bar shows "immagine al 80%".
    - After 30 s of green it steps back up. If the link turns slow again within 20 s, it stays reduced for 5 minutes.
    - In the LAN nothing changes.
    - On any change of size, the old picture is resampled into the new framebuffer, so nothing goes dark while the Mac's first frame at the new size is on its way.
    - **Remote link**: when the minimum TCP round trip, read from Windows (`SIO_TCP_INFO`), is above 15 ms and the link estimate stays under 15 Mbit/s for 5 s, ×0.8 becomes the starting point and the floor. On the M4 that is 2048x1152, about the M1's 1920x1200. The floor is sticky, since every change of scale repaints the whole screen: it is lifted only after 2 minutes in a row at 25 Mbit/s or more. The LAN, under 1–2 ms, never counts as remote.
  - *Colour quality*: **Adaptive** (default, Apple's lossy codec as between Macs, much faster), **Thousands of colours** (RGB 5-5-5), **Full** (lossless ZRLE, slow on remote links). Also `--quality adaptive|thousands|full`.
- **The remmacc server**, once it is paired (⋯ *Abbina il server remmacc*). Since 2026-12-08 **Screen Sharing is the main path** (picture, input, clipboard); the server is verified at each connection and used for the **file transfer**, and for the picture, input and audio only when ⋯ *Usa il server remmacc (immagine e input)* is turned on (off by default; the setting is now `UseServerVideo`).
  - **Switching to the server** (option on). At each connection remmacc first logs in through Screen Sharing, then verifies the server: pinned key and long-term PSK. It then switches the picture to the server's H.264 video, decoded on the GPU. The picture arrives at the size of the window, at most the display's pixels.
  - **Input.** Keyboard, pointer, wheel and the system cursor go through the server too, once `remmaccd` has the Accessibility permission. Keys are sent as physical keys, so the Mac's own layout makes the characters. Without the permission, input stays on Screen Sharing and the bar says so.
  - **Screen Sharing in the background.** It stays connected without frames: one every 30 s, plus small liveness probes. It keeps the clipboard, the lock screen and the fallback. If the server's session ends, Screen Sharing's picture comes back at once.
  - **Menu.** The ⋯ options for Screen Sharing's picture are disabled meanwhile: reduction, colour quality, slow-link reduction and focus. *Qualità dell'immagine* sets the server's bitrate ceiling, and *Aggiorna schermo* asks it for a keyframe.
  - **Turning it off.** The same ⋯ option turns it off again. *Dimentica il server remmacc* removes the pairing.

**Interface.** There is no Windows menu, toolbar or status bar: everything is drawn in Direct3D in the same dark style (`canvas.c`), as layers over the remote picture.
- **The real size, never enlarged** (full screen 2026-12-02, window 2026-12-03): the Mac's display is shown at most 1:1, centred (a 1920x1200 display on a 2560x1440 monitor stays 1920x1200); a display bigger than the area is fitted. The windowed bar has a button (and the ⋯ menu an entry) that sizes the window to the Mac's display and centres it on its monitor, within the work area.
- **The bar.** In a window it is docked at the top, above the picture. In full screen the same full-width bar slides down from the top edge (below).
  - Left: a dot for the connection quality, then the host, updates/s and Mbit/s ("· area pointer" in focus mode), messages (connecting, connected again…) for 5 s, or the name of the hovered button.
    - The dot comes from flow control: **green** while the pacing interval stays within 1.5× the frame time at the chosen fps, **amber** up to 4× ("rete lenta"), **red** above that or while reconnecting ("rete molto lenta"). Auto or a stronger reduction usually brings it back to green.
  - Buttons:
    - **⋯** opens the menu;
    - **display buttons** (a small monitor with its number, 1 to 6): one per Mac display, the one shown highlighted; none when the Mac has a single display;
    - toggles: Ctrl as ⌘, capture system keys, view only, shared clipboard;
    - **file transfer** (the folder icon): opens or closes the file panel, with a server that has it;
    - **screenshot** (the camera icon, or `Ctrl+Alt+S`): the Mac's picture as shown, without the bar or the panels, copied to the clipboard and saved as a PNG in *Pictures\remmacc* (`remmacc-<Mac>-<date>-<time>.png`, never overwritten);
    - **record** (the round button, or `Ctrl+Alt+R`): the Mac's picture with its pointer into an MP4 (H.264 at 30 fps, AAC) in *Videos\remmacc*, at the picture's size when it starts; the sound is the PC's (what it plays, so the Mac's too with the remmacc server, and the microphone if chosen in the ⋯ menu): Screen Sharing carries none. The bar's label shows `● REC` and the time; the file is complete once the recording stops (stop, disconnect or quit);
    - full screen, disconnect.
- **The ⋯ menu** holds everything else. Choices are rows of chips rather than submenus:
  - connect / disconnect;
  - reduce on the Mac, colour quality, updates per second, scaling filter, wheel speed;
  - scaling filter: *Nitido* (default), *Morbido* (bilinear), *Pixel*. *Nitido* is Catmull-Rom bicubic plus sharpening, held within the 4 source pixels around each point so glyphs get no halos;
  - keys for the Mac: ⌘Tab, Spotlight, Mission Control; force quit, ⌘Q, lock screen; refresh the screen;
  - toggles: reduce the picture on a slow link, pointer first during animations, full-screen bar from the top edge, **full screen as soon as connected**;
  - **PC monitor for full screen** (when there is more than one): where the window is, or a given monitor (remembered by its device name);
  - send Force Quit, Command+Q, Lock screen;
  - window at the size of the Mac's display (centred), screenshot of the Mac;
  - the remmacc server: pair (string from the clipboard), use it for picture and input, forget it;
  - about, exit.
  - `Esc` or a click outside closes it.
- The window frame is always dark, with the Windows 11 Mica backdrop. The app icon (a monitor with ⌘) is generated by `tools/mkicon.c` from the same canvas (`build.ps1 -Icon`).
- If the window is too short for the ⋯ menu, it flows into a second column.

| Key | Action |
|---|---|
| `Ctrl+Alt+Enter` | full screen on/off (never sent to the Mac) |
| `Ctrl+Alt+Home` | full-screen bar on/off (never sent to the Mac) |
| `Ctrl+N` | connection screen (while not connected; otherwise it goes to the Mac) |
| Windows key | Command (⌘) |
| Alt | Option (⌥) |
| *Ctrl as ⌘* (bar) | swaps Ctrl and ⌘, so Ctrl+C copies on the Mac |
| *Capture system keys* (bar) | Win, Alt+Tab, Alt+Esc and Ctrl+Esc go to the Mac |
| *Wheel speed* (⋯) | 40/120/240/480 points per notch (Apple precise scrolling 0x17) |
| *Image quality* (⋯, with the server) | *Veloce* / *Bilanciata* (default) / *Migliore*: the bitrate ceiling for the picture (600 / 1000 / 1700 kbit/s per megapixel; 2.2 / 3.7 / 6.3 Mbit/s at 2560x1440). The frame rate is the server's: there is no choice any more (2026-12-02; Screen Sharing keeps 30 at most) |
| *Pointer first during animations* (⋯) | focus mode, see below; on by default, `--no-focus` turns it off |

**Full-screen bar** (`fsbar.c`). In full screen the bar is hidden and slides down from the top edge, across the whole width (user, 2026-11-29).
- It opens when the pointer rests for 0.3 s at the top edge, in its central part (1000 points wide at most). The Mac's menus at the left and its status icons at the right stay reachable.
- It also opens with `Ctrl+Alt+Home`. It closes 0.7 s after the pointer leaves it, unless pinned. It has pin and minimise buttons too.
- Status messages open it for 5 s.
- *Full-screen bar from the top edge* in the ⋯ menu turns the automatic opening off; `Ctrl+Alt+Home` still works.
- Nothing clicked, moved or scrolled on a bar or a menu reaches the Mac.
- Bars, menus and the connection screen are drawn into small images only when something on them changes. Direct3D blends them over the frame, so they cost nothing while nothing changes.

**Connection screen** (`connscreen.c`). This is the home screen. It appears at start-up, after a disconnect, and with *Connect…* in the ⋯ menu (`Ctrl+N` while not connected). It is a dark card drawn like the full-screen bar.
- **Saved Macs**: the Mac's name, user and address, most recent first, at most 8. Clicking a Mac fills the form and moves to the password. × forgets it.
  - A Mac is saved after a successful connection, if *Remember address and user* is on. The password is never saved.
  - They are stored in the registry, under HKCU, key `Software\remmacc\Macs`.
- **Form**: address, port, macOS user, password.
  - `Tab` / `Shift+Tab` move between fields, `Enter` connects, `Esc` cancels a connection in progress.
  - If a session is running, `Esc` goes back to it.
  - `Ctrl+A`, `Ctrl+V` and `Ctrl+C` work. The password can be pasted but never copied.
- Progress and errors (wrong password, Mac unreachable…) appear on the card, not in message boxes.
- **The fields are drawn by remmacc, not by Windows EDIT controls**: the password lives only in one buffer, which is wiped as soon as the connection starts and when the screen closes.
- **No automatic discovery (Bonjour) for now.** mDNS announcements are not authenticated, and with Apple authentication (type 30) the password reaches whoever answers. Any device on the LAN could announce a fake Mac under a familiar name. It will come together with Mac identity checks, in the security phase.

**Shared clipboard** (`clip.c`, `clipsync.c`, `img.c`; on the Mac `clip.m`): text, formatted when possible, and small images. A bar button turns sharing on or off (on by default).
- **Two ways, the same rules** (user, 2026-11-28):
  - **through the remmacc server**, when its session is up: plain text, RTF, HTML and PNG, at the link's speed;
  - **through Screen Sharing** otherwise (the lock screen, no server): plain text, RTF and PNG, at the ~90 KB/s the Mac allows there.
  - Images go **only up to 1 MB** (as PNG) in both directions. Bigger ones go by file transfer, and the bar says so.
- **Mac → Windows, on paste.**
  - When the Mac's clipboard changes, remmacc takes the Windows clipboard with delayed rendering: nothing is converted until a Windows application pastes. Through the server only the formats the Mac really has are offered.
  - Through the server the data is already on its way after the change (in 16 KB records, paced, so the video and the input interleave). A paste waits for the rest of it, at most 20 s.
  - Through Screen Sharing remmacc fetches the Mac's pasteboard (0x0b) at the first paste, waiting up to 60 s; a pasteboard over 1 MB compressed is cut off.
  - The Mac's own PNG is passed on untouched; TIFF is converted (WIC here, AppKit on the server); RTF is generated from plain text when the Mac had only text; HTML becomes Windows' "HTML Format" with its fragment marked.
  - Everything from the Mac is kept out of the Windows clipboard history and cloud sync.
  - On the Mac, the server skips pasteboards that password managers and clipboard tools mark private or transient (`org.nspasteboard.ConcealedType`, `TransientType`, `AutoGeneratedType`). For files copied in the Finder only their names go, not the icon.
- **Windows → Mac**, only while you are on the Mac: when the clipboard changes while the remmacc window is in front, or when you come back to the window.
  - Text, RTF, HTML (server only) and an image whose PNG is at most 1 MB. The PNG encoding and Screen Sharing's slow send run on a worker thread; through the server a paced thread of the session sends it.
- **Private content is never sent.** Clipboards marked private by their owner (password managers set `ExcludeClipboardContentFromMonitorProcessing`) stay on Windows.
- **Limits and safeguards.**
  - Text: 1 MB of UTF-8 each way. RTF and HTML: 2 MB. Images: 1 MB as PNG, at most 40 Mpx, checked before any buffer is allocated.
  - Every length is validated (Apple's pasteboard archive, the server's payload `rmcp_clip_parse`), and text must be valid UTF-8. Image decoding goes through WIC only.
  - Line ends are converted (`\n` ↔ `\r\n`). Content is never logged, only kinds and sizes.
  - Our own change is never sent back: the server remembers the pasteboard count it wrote; Screen Sharing's announcement of a change we just sent is ignored for 2 s.
  - While the server carries the clipboard, Screen Sharing's clipboard messages are ignored (they report the same changes).
  - On disconnect the sessions are stopped first, so a running send fails and is joined before the client is freed.

**Audio** (`audio.c`; on the Mac `audio.m`; step 3, with the server): what the Mac plays, on the PC.
- **⋯ menu → Audio del Mac**: *Sul PC* (default: the Mac stays silent meanwhile), *Sul PC e sul Mac*, *Spento* (nothing captured).
- The server captures the system audio with a Core Audio process tap (macOS 14.2 or later). In *Sul PC* the tap is "muted when tapped": the Mac's speakers are silent only while remmacc listens; nothing in the Mac's settings changes, and when the session ends (or remmaccd itself) the Mac plays again by itself.
- AAC-LC 48 kHz stereo at 128 kbit/s (AudioToolbox on the Mac, the Windows AAC decoder here), in the session's own connection. Digital silence is not sent.
- Playback on the default output device (WASAPI, shared mode), following it when it changes. A ~60 ms jitter buffer refills after a gap and drops the excess after a burst, so the delay stays short. After 3 s without sound the device is let go.
- macOS asks once for **System Audio Recording** for remmaccd (Privacy & Security). The bar shows "audio AAC" while sound arrives.

**File transfer** (`filexfer.c`, `fxeng.c`; on the Mac `files.c`; step 3, with the server): **⋯ menu → Trasferimento file…** opens a two-panel file manager drawn over the remote screen (also in full screen), this PC on the left and the Mac on the right, with a terminal look. `Esc` hides it; a copy goes on.
- **Copy both ways** (`F5` from the active panel, the clickable key bar, or drag files from Explorer onto the Mac panel) and **new folder** (`F7`). Nothing is renamed.
- **Elimina** (`F8`, both panels, every folder they can show): after a question on screen whose default is *Annulla*, the selection goes to the **Recycle Bin** of this PC or the **Trash** of the Mac, never deleted for good (Windows asks itself about an item its Recycle Bin cannot take; a Mac volume without a Trash, such as most network shares, is left alone). On the Mac it needs the server from step 4b (protocol level 3).
- **Preview** (`F3`, or `Enter` on a file): name, path, type, size, date, and the first 64 KB of a text file (UTF-8, UTF-16 or Windows-1252); an **image of this PC** is shown scaled to fit, with its size in pixels; other files show the details only.
- **Catture** (the last root of this PC): screenshots (*Pictures\remmacc*) and, later, recordings (*Videos\remmacc*) together, newest first. `Enter` opens one in its Windows app; `F5` copies it to the Mac; `F8` moves it to the Recycle Bin.
- **Only the user's space.** On the Mac: the home folder and the volumes mounted under /Volumes (external disks, shares). Every path is checked by syntax (absolute, no `.` or `..`) and, resolved with its links, against those roots; a link that leads outside is not shown and cannot be opened. On the PC: only the user's standard folders (Desktop, Documents, Downloads, Pictures, Music, Videos), never above them, and no links or junctions.
- Folders are copied whole and merged into an existing one. A file that exists is **replaced, kept alongside** ("name (2).ext") **or skipped**, as you answer (optionally for all). Each file is written under a hidden temporary name and gets its own only when complete: a cancelled or failed copy leaves nothing behind. Modification times are kept.
- The panels hide hidden names (`.` files, Windows hidden and system files); folder copies take hidden files too (`.git`…), but not Windows system files (`desktop.ini`, `Thumbs.db`), links, or the Mac's own clutter (`.DS_Store`, `._` files).
- Its own encrypted connection to the server (Noise, the same pairing), so a big copy never sits in front of the video or the input. Data flows in 60 KB requests (16 KB on a slow link) kept in flight up to a window that shrinks when the round trip grows by more than 100 ms. The progress bar shows files, bytes and speed; **Interrompi** stops at once.
- macOS asks once per protected folder (Desktop, Documents, Downloads, external volumes) whether remmaccd may access it: answer on the Mac.

**Flow control** (`rfb_flow.c`):
- Only one update request is in flight at a time. It goes out once the previous update has arrived and the pacing interval has passed.
- The pacing interval is the largest of three values: 1 / max fps, 1.25 × the time the link needs for an average update, and 1.2 × the decode time.
- In Apple mode the Mac's push updates, armed on the whole view with this interval, drive the updates. A request is added only when nothing arrives for a while: sending both makes the Mac send the same pixels twice.
- The Mac merges everything that changed in the meantime into one update. So intermediate animation frames are skipped at the source, and stale frames never queue up in front of what you just typed.
- **Request mode on a slow link.** Apple's pushes produce frames whether or not the previous ones have arrived, so on a slow link they queue up and later blocks arrive late.
  - When the pacing interval stays above 1.5 frame times for 2 s, the pushes slow to one every 1.5 s. Updates are then driven by one request in flight: the next request leaves only when an update has arrived.
  - The bar shows "a richiesta".
  - After 20 s within 1.2 frame times, the pushes return.
- **TCP receive window: 512 KB**, set before connect. It caps the data that can queue between the Mac and us; it was 4 MB.
- **Pointer moves are coalesced.**
  - The cursor is drawn locally, so the Mac needs positions only for hover effects.
  - Each move is a record and a TCP segment of its own (about 130 bytes on the wire over Tailscale).
  - So moves with no button held go out at most once per pacing interval, clamped to 33–60 ms.
  - Clicks, drags and wheel events send the latest position at once.
  - The 5-second `summary` log line shows the outgoing KB/s and messages/s, with pointer moves sent and held back.

**Focus mode.** It starts when the picture really changes almost everywhere for 3 seconds in a row: an animated login wallpaper, a screen saver, a full-screen video.
- It is detected by comparing sampled pixels once a second, because the Mac's codec often re-sends the whole screen for small changes.
- While it is on, updates are live only in an area around the pointer (40% of each side), which follows the mouse. The rest of the screen comes from the Mac's pushes, slowed to one every 1.5 s.
- It ends as soon as you scroll or drag, or when the background calms down.

**Input first** was removed on 2026-12-08: in two live tests it gained nothing, since nothing was ever queued in front of a keystroke's echo (PROTOCOL 1h).

**Latency measurements** (`rfb_attn.c`, in the `--log` file):
- For every key, click and wheel event, the log records how long the Mac took to show new pixels (`attn: … first pixels`) and how much data arrived ahead of them.
- Every 30 s it adds p50/p90 percentiles (`attn so far`, `attn session`).
- The 5-second `summary` line splits the 1011 bytes into base pass and refinement.

## Architecture

```
src/
  main.c          Win32 shell: window, bars and menus wiring, connection screen, mouse/keyboard, full screen
  render_d3d11.c  D3D11 + flip-model swap chain, one BGRA texture, partial uploads, scaled blit, overlay
  canvas.c        CPU canvas for the UI layers: antialiased shapes, GDI text masks, dark palette
  fsbar.c         full-screen bar: layout, hit testing, CPU rasterisation (GDI text + antialiased shapes)
  connscreen.c    connection screen: saved Macs, self-drawn text fields (the password is wiped on use)
  notice.c        card over the dimmed picture while the session reconnects
  clip.c          Apple pasteboard archive (parse/build), stored zlib, text, RTF and HTML (CF_HTML) conversions (self-tested)
  clipsync.c      Windows clipboard <-> Mac through the server or Screen Sharing: delayed rendering, guards, worker thread
  audio.c         the Mac's sound: AAC decoder (Media Foundation), WASAPI playback with a small jitter buffer
  fxeng.c         file-transfer engine: requests to files.c, Windows files, copies both ways with flow control
  filexfer.c      the file-transfer panel, drawn over the view: two panels, copy, new folder, preview, drag and drop
  img.c           WIC image conversions: decode, PNG encode, DIB <-> PNG, with size bounds
  rec.c           screen recording: MP4 (H.264 30 fps + AAC) through the Media Foundation sink writer, PC sound by WASAPI capture
  menu.c          drawn popup menus (the ⋯ menu): actions, toggles, rows of chips
  keymap.c        VK -> X11 keysym (Screen Sharing) or scan code -> macOS key code (server); AltGr, Ctrl/Cmd swap
  rfb.c           RFB session (own thread): handshake, message loop, dirty tracking
  rfb_auth.c      security type 30 (Apple Diffie-Hellman), the only one accepted
  rfb_decode.c    Raw, Zlib, ZRLE, Cursor, Apple 1002 (RGB555) and 1011 (adaptive): only what remmacc asks for
  rfb_apple.c     Apple 3.889 dialect: encryption, display layout/selection, scaling, push updates
  rfb_flow.c      flow control (own thread): paced requests and pushes, focus mode, request mode, scaling watchdog, pause
  rfb_attn.c      change map, input-to-pixels latency
  mvs.c           Apple adaptive codec (port of Vesper/ard-rs, MIT, see THIRD-PARTY-NOTICES.md)
  inflate.c       streaming zlib decompressor (RFB flushed chunks), table-driven
  crypto.c        CNG wrappers: RNG, MD5, AES-ECB, finite-field DH
  net.c           TCP with a buffered reader, cancellable connect, thread-safe writes
tests/
  selftest.c      crypto vectors (FIPS-197, MD5, DH-4096), inflate on zlib vectors + fuzzing, record layer,
                  clipboard archive / stored zlib / text / RTF, Noise (RFC 7748, cacophony vector), rmcp codec
  vdec_test.c     GPU decode round trip: Windows H.264 / HEVC encoder -> vdec_mf.c -> NV12 texture, PSNR
  audio_test.c    AAC round trip: Windows AAC encoder -> audio.c decoder (level, frequency, channels), playback path
  rec_test.c      recording round trip: synthetic frames and the PC's sound -> MP4, read back (H.264 size, 30 fps, AAC, duration)
  fx_test.c       fxeng.c against the server's own files.c in a sandbox folder: user space, copies, conflicts, cancel
  gen_vectors.pl  generates zlib vectors with Z_SYNC_FLUSH, as real servers do
tools/mkicon.c    generates res\remmacc.ico with the UI canvas (build.ps1 -Icon)
res/              icon, manifest, version info
docs/PROTOCOL.md  findings on Apple's protocol, every live test, the roadmap
docs/HANDOFF.md   where the project stands, how we work, the next investigation
docs/SERVER.md    analysis of a remmacc server on the Mac (ScreenCaptureKit + VideoToolbox)
mac/server/       remmaccd, the server (1a pairing and Noise handshake; 1b video.m: ScreenCaptureKit + VideoToolbox;
                  1c input.m: CGEvent input, system cursor; 3: clip.m pasteboard, audio.m system audio tap + AAC,
                  files.c file transfer in the user's space; app.m the menu bar app, main.m the Terminal commands,
                  AppIcon.icns (made once by mkicon.sh); build.sh builds, signs and installs "remmacc Server.app" in /Applications;
                  cleanup.sh lists, then removes, every trace of the server on the Mac;
                  agent.m its LaunchAgents in ~/Library/LaunchAgents (start at login, start times);
                  Info.plist, uninstall.sh [--purge])
shared/           C shared by client and server: noise.c (Noise_XXpsk3_25519_AESGCM_SHA256), rmcp.c (messages)
  src/noise_cng.c   Noise crypto backend on Windows (CNG: X25519, AES-GCM, SHA-256)
  src/srv_link.c    client side of the server: pairing, pinned key, verified handshake, encrypted records
  src/srv_session.c the server's session: video frames decoded and acknowledged (1b), input and cursor (1c),
                    clipboard and audio (3)
  src/vdec_mf.c     H.264/HEVC decoding on the GPU (Media Foundation, DXVA, NV12 texture)
```

**Threading.** The protocol thread decodes into the framebuffer, which is guarded by an SRW lock, and collects dirty rectangles. It posts at most one `FRAME` message at a time. The UI thread uploads only the dirty rectangles and presents. A third thread, the flow controller, schedules requests and pushes. Every write made outside the protocol thread (input, requests, options) passes a gate, so nothing reaches the socket before the encrypted session is up or after it has ended. Nothing renders while the screen is idle, so CPU use is zero at rest.

**Security.**
- Every network length is validated before use: rects inside the framebuffer, caps on chunks, cursors and names, and bounds on the decompressed output.
- The password is never saved to disk or logged. The plaintext copy is wiped as soon as authentication ends. For automatic reconnection, an encrypted copy (`CryptProtectMemory`, readable only by this process) is kept until the session is closed. This is to be reviewed in the security audit.
- **Automatic reconnection**: if the Mac closes the socket, or stops answering, the client reconnects on its own, up to 5 attempts.
  - "Stops answering" means no update for 4 s and then no reply within 3 s to a small full request, which the Mac must always answer.
  - For 15 s after an unlock or login, these times drop to 1.5 s and 2 s. That is when the Mac usually drops the viewer, and it then takes 10–45 s before it accepts a new connection.
  - Before reconnecting, the client arms the push updates again and asks for the whole screen, with one more timeout. Agent handoffs on the Mac (unlock, login) are reported to cancel the pushes.
  - One connection waits up to 20 s for the Mac's greeting. If none comes, the next one follows only after a pause (3, 6, 9, then 10 s), for up to 3 minutes; the first connection tries 3 times. Hammering the Mac with fresh connections every few seconds once coincided with its Screen Sharing staying silent for over 5 minutes. If the session was lost while the password was being typed (an unlock in progress), the first reconnect waits 5 s. If the Mac never greets, the error suggests turning Screen Sharing off and on again on the Mac.
  - It does not reconnect after a wrong password, a protocol error, or a session ended from the Mac.
  - Meanwhile the picture is dimmed and a card in the middle shows why (connection lost, Mac not answering, Mac switching session), the handshake step and the seconds elapsed. **Annulla** or `Esc` gives up and goes back to the connection screen. Nothing is sent to the Mac until the session is back; then the bar says "Di nuovo connesso al Mac" (`notice.c`).
- The executable is built with ASLR/DEP/high-entropy-VA, stack protector and FORTIFY_SOURCE.
- DLLs load only from System32.

## Status (2026-11-28)

Tested live on two Macs: a Mac mini M4 with two displays and a Mac mini M1. All dates and numbers are in [docs/PROTOCOL.md](docs/PROTOCOL.md).

- **Works**:
  - Apple protocol 3.889 with AES; adaptive codec;
  - flow control (about 20–40 updates/s at 0.5–1.5 Mbit/s, decode 1–3% of a core);
  - Auto scaling and display switching;
  - drawn UI (bar, menu, connection screen, reconnect card); full screen on any monitor;
  - automatic reconnection;
  - clipboard: text, RTF and small images both ways (through Screen Sharing; through the server from step 3).
- **Known limits**:
  - The Mac closes a session started at its lock screen about 10–12 s in. remmacc reconnects in 1–2 s, unless the unlock is under way.
  - With Mac-side scaling below 100%, a session started at the lock screen used to stall at the unlock (6 of 6). Re-sending the scaling on the unlock layout fixed it (2 of 2 so far); still under observation.
  - Right after an unlock or a wake, the M4 can take 10–45 s to greet a new connection. Once, it stayed silent until Screen Sharing was restarted over SSH. remmacc now reconnects patiently (20 s waits, growing pauses).
  - Through Screen Sharing the Mac streams clipboard data at about 90 KB/s, freezing its picture meanwhile; through the server the clipboard goes at the link's speed. Images: 1 MB either way.
- **The remmacc server** (2026-11-27): video, input and cursor work live over Tailscale; input -> new picture p50 117 ms. The code was audited and cleaned on 2026-11-28: plain VNC, CopyRect and the probe tools were removed.
- **Step 1d** (tested 2026-11-28): Screen Sharing at the lock screen and the server again after the unlock, display changes, retries of a lost server session, HEVC with an automatic fallback to H.264.
- **Step 3** (2026-11-28, awaiting the Mac build and its test): clipboard through the server (formatted text, images up to 1 MB), the Mac's audio on the PC (AAC, the Mac silent by default), file transfer in a two-panel window. See [docs/SERVER_STEP3.md](docs/SERVER_STEP3.md).
- **Next**: step 4, screenshots and screen recording on the client; then installation and signing, then the security audit ([docs/SERVER.md](docs/SERVER.md), Plan). Virtual displays are dropped for good (2026-12-03, [docs/VIRTUAL_DISPLAY.md](docs/VIRTUAL_DISPLAY.md)): the work moves to WAN optimisation.
