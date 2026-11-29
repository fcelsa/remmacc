# Server step 3: clipboard, audio, file transfer (implemented 2026-11-28, tested live 2026-11-28/29, one fix awaiting a retest)

The plan is in [SERVER.md](SERVER.md). Steps 1a–1d are in [SERVER_STEP1.md](SERVER_STEP1.md).

## Decisions (user, 2026-11-28)

- **Execution order**:
  1. refine and check the clipboard;
  2. audio;
  3. file transfer;
  4. later, a separate step: screenshots and screen recording on the client. Whole or partial screenshots are the most common image going from the Mac to the PC.
- **Clipboard**: text, formatted when possible. Images only up to 1 MB in both directions; they serve applications that copy pictures (LibreOffice, for example). Bigger images go by file transfer.
- **Audio**: as proposed. Sound on the client by default, not on the Mac; on the Mac too only when that option is chosen.
- **File transfer**: a small two-panel window, Midnight Commander style.
  - The Mac side: the home folder and the volumes the user has mounted.
  - The Windows side: the local drives (not network ones). Since 2026-11-29: only the user's standard folders (see "Drawn file panel").
  - Copy both ways and new folder only; no delete, no rename.
  - A preview: the details of a file, and the text of a text file.
- **Safety net**: a copy of the sources and of the previous client is in `..\remmacc_backup_20261128_pre_step3` (`remmacc_pre_step3.exe` included).

## What existed before (checked in the code)

The clipboard went through Screen Sharing only:
- text and RTF in both directions;
- Mac → Windows lazily, at paste time: images up to 1 MB compressed, at the ~90 KB/s the Mac allows;
- Windows → Mac: images only with a bar button, up to 4 MB.

No bugs were found. The limits were structural:
- the speed;
- a paste of a Mac image blocks remmacc for up to 60 s;
- text was offered even when the Mac had only an image.

## Protocol (shared/rmcp.h)

**Compatibility.**
- `ServerInfo.version` now carries the server's level. `RMCP_LEVEL_STEP3 = 2`; it was 1. Step 4b raised it to `RMCP_LEVEL_TRASH = 3` (F_TRASH); the client offers F8 on the Mac only to a level-3 server and asks for the Mac to be rebuilt otherwise.
- The client sends step-3 messages only to a level-2 server.
- The server sends its own only after the client asked for them (CLIP_ENABLE, AUDIO_SET).
- So the new client works with an old server, without the new features, and the old client works with the new server.

**Clipboard and audio messages** (on the session's connection):

| Type | Direction | Content |
|---|---|---|
| 16 CLIP_ENABLE | C→S | u8 on |
| 17 CLIP_OFFER | both | u32 seq, u8 kinds (1 << text/RTF/HTML/PNG), u32 total |
| 18 CLIP_DATA | both | u32 seq, u32 offset, chunk (16 KB records, paced at ~640 KB/s) |
| 19 AUDIO_SET | C→S | u8 mode: off, client only (the Mac silent), both |
| 20 AUDIO_STATE | S→C | running, stopped, unsupported (macOS < 14.2), failed |
| 21 AUDIO_DATA | S→C | u32 seq, one raw AAC-LC access unit (48 kHz stereo) |

The clipboard payload is a sequence of `u8 kind, u32 len, bytes`, each kind at most once:
- text: 1 MB, UTF-8 with `\n`;
- RTF: 2 MB;
- HTML: 2 MB, UTF-8;
- PNG: 1 MB.

**File transfer** (on a connection of its own):
- It starts with FILES_HELLO (22) instead of HELLO, after the same Noise handshake and pairing.
- The server accepts two of these connections at once, apart from the session.
- Requests carry an id and are answered in order:

| Request | Answer |
|---|---|
| F_ROOTS | the roots: home and volumes |
| F_LIST / F_LIST_ALL | entries in several records. LIST_ALL includes hidden names, for folder copies |
| F_STAT | one entry |
| F_MKDIR | a status |
| F_OPEN (read, write new, write replace) | a handle |
| F_READ | F_DATA: 60 KB at most per chunk |
| F_WRITE | a status for each chunk |
| F_CLOSE (commit or not) | a status |
| F_TRASH (step 4b, `RMCP_LEVEL_TRASH = 3`) | a status: moved to the Trash, never deleted for good. A root is refused (DENIED); the last name is not followed, so a link itself goes to the Trash; a volume without a Trash answers `F_NO_TRASH` |

- Paths are absolute UTF-8 strings: at most 4096 bytes, no `.` or `..` component, no empty components.

## Mac side

**`clip.m`.**
- A 300 ms timer looks at `NSPasteboard.changeCount`, which asks nothing of the user. When the count changes it reads text, RTF, HTML and the image (TIFF is converted to PNG) and drops whatever is over its limit.
- It skips pasteboards marked private or transient (nspasteboard.org markers). For files copied in the Finder it sends their names only.
- What arrives from the client goes onto the pasteboard. The new changeCount is remembered, so that change is not sent back.
- Everything runs on one serial queue.

**`audio.m`** (Core Audio process tap, macOS 14.2+).
- A global tap feeds a private aggregate device. Its IO block copies the samples into a ring buffer.
- An encoder thread turns them into AAC-LC 48 kHz stereo at 128 kbit/s (AudioToolbox) and sends them.
- Muting:
  - in *Sul PC* mode the tap is `CATapMutedWhenTapped`: the Mac's speakers are silent only while remmacc listens;
  - in *Sul PC e sul Mac* it is `CATapUnmuted`.
- No setting of the Mac is changed: when the tap goes, the Mac plays again by itself.
- Digital silence lasting over a second is not sent. If after 15 s there has been only silence, the log suggests checking the permission.

**`files.c`** (plain POSIX).
- The roots are the home folder (realpath) and the mounts under `/Volumes`, except the system one, those the Finder hides, and hidden names.
- Each request checks the path's syntax, resolves it with realpath (links followed) and checks it is under a root. For a new name, the parent is resolved instead.
- Writes:
  - a file is written under `.remmacc-XXXXXXXX.part` in its folder (`O_EXCL`, `O_NOFOLLOW`);
  - then `fsync`, the modification time is set, and it is renamed: `renamex_np(RENAME_EXCL)`, or `rename` only for an explicit replace;
  - never written through a link;
  - unfinished files are removed when the connection closes.
- Listings hide names starting with a dot. `F_LIST_ALL`, used by folder copies, includes them but never `.DS_Store`, `._` files, volume indexes or our own temporary files.

**`server.c`.**
- The first message chooses the kind of connection (HELLO or FILES_HELLO).
- The session's receive buffer grows from 1 KB to 64 KB, since clipboard chunks are 16 KB.
- At the end of a session the clipboard and the audio stop (the Mac's sound comes back), before the video.
- **The audio runs on its own thread per session** (2026-11-29).
  - Why: `audio_start` takes seconds, and the first time `AudioDeviceStart` waits until the user answers macOS's "System Audio Recording" request. On the session thread, the live test showed the request holding the whole session for 90 s (no picture change, no pongs) and an ordinary start for 3.5 s.
  - The session thread only records the latest AUDIO_SET; the audio thread applies it, coalescing quick changes, and sends AUDIO_STATE when it is done.
  - If the session ends meanwhile, it waits at most 5 s. Then the thread finishes by itself when macOS answers: it stops the audio and sends nothing, since every audio send goes through a gate closed at the session's end.
  - Tested on Windows with the block extracted from server.c and a fake `audio_start` that blocks: the session thread is free at once, one instance at a time with the last mode winning, nothing sent after the end, no audio left running.

**`build.sh`.**
- New sources; the CoreAudio and AudioToolbox frameworks.
- An `Info.plist` embedded in the binary (`__TEXT,__info_plist`), with the text macOS shows when it asks for audio recording.
- `codesign -i remmaccd`. The signing identifier stays "remmaccd", so the requirement printed by build.sh must not change.

## Windows side

**`clipsync.c`.**
- It uses the server when its session is up and at level 2, otherwise Screen Sharing. The rules are the same; the bar's image button is gone, because images up to 1 MB now go by themselves.
- PNG encoding and Screen Sharing's slow send run on a worker thread; through the server, a paced thread of the session sends.
- Mac → Windows through the server offers only the formats the Mac really has, and the data is already on its way. HTML becomes "HTML Format" (CF_HTML, `clip.c`).

**`srv_session.c`.** It handles the clipboard in both directions, the audio (`audio.c`) and the server's level.

**`audio.c`.**
- The Windows AAC decoder (Media Foundation), then WASAPI shared mode on the default output device. It follows the device if it changes or disappears.
- A 60 ms jitter buffer: it refills after a gap and drops back to 60 ms when it goes over 250 ms. After 3 s without sound the device is let go.

**`fxeng.c`** (the engine, without UI).
- The protocol requests, local files with long paths, copy plans (recursive, at most 200,000 elements).
- Conflicts: replace, keep both ("name (2).ext") or skip, optionally for all the rest.
- Temporary files on both sides; modification times kept.
- Flow control:
  - requests of 60 KB, or 16 KB when the base round trip is over 60 ms;
  - a window of 64 KB – 16 MB that shrinks by a quarter when the round trip grows by more than 100 ms over the lowest one seen, so the video and the input keep their share of the link.

**`filexfer.c`** (the panel). Until 2026-11-29 a separate window with standard Windows controls; since then drawn over the view (see "Drawn file panel" below).
- Keys: `F5` copy, `F7` new folder, `F3` preview, `Enter` open, `Backspace` up, `Tab` to the other panel, `Ins`/`Space` mark, `Ctrl+R` refresh, `Ctrl+A` mark all, `Esc` close.
- Files dragged from Explorer onto the Mac panel are copied there.
- The Mac side runs on a worker thread with its own connection: it pings every 10 s and reconnects by itself after a drop.

**`main.c`.**
- ⋯ menu: **Audio del Mac** (Sul PC, the default; Sul PC e sul Mac; Spento) and **Trasferimento file…**. Both appear when the server is paired; the file transfer is enabled with a level-2 server.
- The bar shows "audio AAC" while the sound runs.
- The file window closes on disconnect.

## Tests (build.ps1 -Test)

- **selftest**:
  - the new rmcp messages: round trips, truncations, limits (1 MB images, unknown kinds, NULs in paths, oversized chunks);
  - path checks: `..`, `.`, `//`, a trailing `/`, prefixes such as `/Users/userx` against `/Users/user`;
  - HTML ↔ CF_HTML, with the offsets verified by parsing them back.
- **audio_test**: a 1 kHz tone encoded by the Windows AAC encoder comes back through our decoder with RMS 0.353 (0.354 sent), 2000 zero crossings/s and the channels not swapped. Playback opens and closes the device.
- **fx_test**: the client's engine against the server's own `files.c`, built for Windows on a sandbox folder.
  - Roots; hidden names; folders and paths outside the roots refused; `..` refused.
  - mkdir; reading the start of a file.
  - Downloads and uploads of nested folders, checked byte by byte, with hidden files included and `.DS_Store` / `desktop.ini` left out.
  - Keep both, replace, skip; a cancellation with nothing left behind; invalid requests answered without breaking the connection.
  - It found three bugs before any live test:
    - every full 60 KB read was refused by the server (its reply buffer was 14 bytes short);
    - "keep both" on a download renamed the source on the Mac;
    - the cancellation test fired too late.
- **The window**, checked with a harness that drives only its own window, against `files.c` in a sandbox: layout, icons, sizes, dates, the preview (UTF-8 text) and the new-folder dialog.

The Mac code (`clip.m`, `audio.m`, `server.c`) cannot be compiled here. `files.c` runs in fx_test, and its POSIX part was syntax-checked with stub headers.

## Mac build and test

1. From Windows:
   ```
   scp -r shared mac <user>@192.168.1.10:remmacc/
   ```
2. On the Mac, in the Terminal of the graphical session (RustDesk):
   ```
   cd ~/remmacc/mac/server && cp remmaccd remmaccd.pre3 && sh build.sh && ./remmaccd install
   ```
   - The `requirement:` line must be the same as before.
   - If the build fails, `remmaccd.pre3` is the previous server: `cp remmaccd.pre3 remmaccd && ./remmaccd install`.
3. Start remmacc with `--log`. The log should say "srv: clipboard through the server".
4. **Clipboard**:
   - formatted text from LibreOffice or Word on the Mac to Windows and back;
   - a small image both ways (a part of a screenshot);
   - an image over 1 MB: the bar should say it was not sent;
   - a password from a password manager: it must not arrive.
   - At the first read, macOS may ask about pasting from other apps: allow remmaccd.
5. **Audio**:
   - play something on the Mac. macOS asks once for "System Audio Recording" for remmaccd: allow it (System Settings > Privacy & Security; if no dialog appears, look there).
   - The sound should come from the PC, the Mac should be silent, and the bar should show "audio AAC".
   - Try ⋯ → Audio del Mac → Sul PC e sul Mac, then Spento.
   - Disconnecting must give the Mac its sound back.
6. **File transfer** (⋯ → Trasferimento file…):
   - browse; copy a file and a folder both ways; create a folder;
   - a conflict (replace / keep both / skip);
   - a preview; dragging files from Explorer;
   - interrupting a big copy.
   - At the first access to Desktop, Documents, Downloads or an external volume, macOS asks whether remmaccd may access it: answer on the Mac.
7. Copy `~/Library/Logs/remmaccd.log` to `build\remmaccd.log`.

## Live tests

**2026-11-28 23:40 (first build).**
- The first Mac build failed: `fhandle` in files.c clashes with `struct fhandle` in macOS's `<sys/mount.h>`. Renamed to `fx_handle` (and `fsinfo` to `fx_info`).
- The new binary had lost the Screen Recording permission (and, as seen later, Accessibility). The likely cause is the embedded Info.plist, which changes how macOS identifies remmaccd. The requirement line did not change, so it could not show this. With no video, the client closed the whole server session, so the clipboard and the audio never ran; Screen Sharing carried on.
- File transfer worked both ways (one file of 0.7 MB to the PC, one of 0.1 MB to the Mac). The Mac listed 11 roots: to check.

**2026-11-28 23:52 and 2026-11-29 00:07 (permissions granted again).**
- Video HEVC from the server; audio on the PC (333 packets, 0 lost, the Mac silent); clipboard PC → Mac through the server.
- The first audio start waited for macOS's permission request and froze the session (fixed: the audio thread above).
- Still to check: Accessibility for remmaccd (input went through Screen Sharing), clipboard Mac → PC (nothing sent by the server), the list of volumes.

**2026-11-29 08:34–08:41 (rebuild with the audio fix).** Screen Recording was refused at every connection, and macOS asked again each time on behalf of "server", the binary's folder. The fix is the app bundle: see [SERVER_APP.md](SERVER_APP.md), which also replaces the build steps above (`remmaccd install` no longer exists).

## Drawn file panel (2026-11-29, first version awaiting the user's test)

**Why (user).** The window used standard Windows controls. In full screen the only way to reach it was to minimise the remote screen. The user also found the PC side too open: it showed every local drive. The panel will also hold step 4's screenshots and recordings.

**User decisions.**
- Drawn from scratch with the canvas and Direct3D, like the bars, with no Windows controls. The look: a terminal, but modern.
- This PC: only the user's standard folders for now. The Mac side stays as it is: home and the volumes under /Volumes, and macOS asks for each protected folder or volume.

**How it is made.**
- **Where:** a layer of its own (`LAYER_FILES`, under the connection screen, the bar and the menu) over the dimmed picture, in the window or in full screen.
- **Input:** keyboard and mouse stay on the PC while it is open. The low-level hook stops grabbing keys, so Alt+Tab and the Windows key work normally.
- **Look:**
  - Cascadia Mono (Consolas where it is missing) on a dark card;
  - each panel has a tag (PC / MAC), its root as a chip that opens the list of roots, and the folder as a prompt (`pc › Documenti\progetti`, `mac › ~/Documents`);
  - columns: name, size, date (`yyyy-mm-dd hh:mm`); folders in blue, as `name/`;
  - marked entries in yellow with a dot, as in Midnight Commander;
  - a status line with the progress bar and **Interrompi**, and a bar of function keys, which can also be clicked.
- **Dialogs, drawn too:** the list of roots, the new folder's name, the question about a file that already exists (with "the same for the others"), and the preview (details, then the text with line numbers, which scrolls).

**Keys and mouse.**

| Key or action | What it does |
|---|---|
| `Tab` | the other panel |
| `Enter` | opens a folder, previews a file |
| `Backspace` / `←` | up |
| `→` | into a folder |
| `Ins` / `Space`, right click, `Ctrl`+click, `Shift`+click or `Shift`+arrows | mark entries |
| `Ctrl+A` | mark all, or unmark all |
| a letter | jumps to the next name that starts with it |
| `F3` | preview |
| `F5` | copy the marked entries (or the one under the cursor) to the other side |
| `F7` | new folder |
| `Ctrl+R` | refresh, and retry the Mac when it is not connected |
| `Alt+F1` / `Alt+F2` | the roots of the PC / of the Mac |
| `Esc` / `F10` | close |
| wheel | scrolls |
| double click | opens |

**From the bar (user, 2026-11-29).** A folder button next to the clipboard one opens and closes the panel, and stays lit while the panel is open. The full-screen bar is now full width like the docked one. It still opens only from the middle of the top edge (1000 points at most), so the Mac's menus and status icons stay reachable.

**Closing only hides it.** The Mac connection and a copy go on. A question about an existing file reopens the panel. The result of a copy that ends meanwhile appears on the bar.

**This PC.**
- **The roots:** Desktop, Documents, Downloads, Pictures, Music, Videos (KNOWNFOLDERID, also when redirected to OneDrive). It is never possible to go above them.
- **No links:** links and junctions are no longer listed, nor taken in a folder copy, so they cannot lead out of these folders. OneDrive placeholders (also reparse points) stay, as ordinary files.
- **Dragging from Explorer** onto the Mac panel still copies whatever the user drags: an explicit choice.

**Checked here.** The client builds without warnings and every Windows test passes. The panel was rendered offline to images: both panels, marks, the root list, the name dialog, the question. **Not tried yet with the Mac.**

## Risks and open points

- **audio.m was written against the macOS 14.2 API** (CATapDescription, AudioHardwareCreateProcessTap, aggregate device with a tap). It has not been compiled. If the Command Line Tools are older than 14.2, build.sh compiles a version without audio (AUDIO_STATE "unsupported").
- **Pasteboard privacy** (macOS 15.4+ and later): reading the pasteboard from a background process may ask for permission. The server logs its "access behaviour" at the start. If macOS asks at every read, it needs a setting on the Mac.
- **TCC prompts**: each protected folder asks once. The prompt appears on the Mac, so through remmacc's own picture.
- **Hidden files**: the panels do not show them (on either side); folder copies take them. A "show hidden" option can come later.
