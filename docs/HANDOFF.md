# Handoff (2026-11-22)

Where remmacc stands, how the work is done, and the brief for the next step: the virtual display investigation. For the details of every live test, see [PROTOCOL.md](PROTOCOL.md). For the features and the code map, see the [README](../README.md).

## The project in one paragraph

remmacc is a Windows 11 client for macOS's built-in Screen Sharing: Apple RFB 3.889 with AES, nothing installed on the Mac.
- **2026-11-25: the "nothing installed on the Mac" rule is lifted.** The user is leaning towards a remmacc server on the Mac (ScreenCaptureKit + VideoToolbox, hybrid lossless text), with Screen Sharing kept as the no-install fallback and for the login window and unlock. See [SERVER.md](SERVER.md). The next step there is a measure-only prototype, once the user decides.
- It is written in C with Windows APIs only: CNG, Direct3D 11, WIC.
- It is minimal, optimised, memory-safe and security-conscious.
- It is modular: one module per concern, all listed in the README's Architecture section.
- It is used over the LAN or Tailscale; on Tailscale, responsiveness matters as much as against RustDesk or AnyDesk.

## How we work

- **Language**: the user writes in Italian; the code, comments and docs are in English.
- **Analysis first, then step by step**: before any significant change, present the analysis and ask about real decisions. The user decides scope and priorities.
- **Testing is done by the user on real Macs**:
  - The test Macs are a Mac mini M4 at 192.168.1.10 (two displays: id 2 main 2560x1440, id 1 1920x1200) and a Mac mini M1 at 192.168.1.11 (1920x1200).
  - The user runs `build\remmacc.exe --log build\gui.log …` and then says "Tested, read the log".
  - Read only the new part of `build\gui.log`: note its line count at the end of each analysis. At this handoff it has 246478 lines.
  - The user has SSH access to the M4. If its Screen Sharing ever wedges, they can run `sudo launchctl kickstart -k system/com.apple.screensharing`.
- **Credentials**:
  - Never ask for the Mac password in chat. Never store it on disk or log it.
  - The user tests with the GUI or `REMMACC_PASS`.
  - For automatic reconnection, the password is kept in memory encrypted with `CryptProtectMemory`. The user approved this on 2026-11-22; it must be reviewed in the security audit.
- **Repository** (from 2026-11-29): https://github.com/fcelsa/remmacc, public, MIT.
  - The Mac gets the sources with `git clone` / `git pull` instead of `scp`.
  - It is public, so names of machines, home IPs, user names and local paths never go into it. Use neutral placeholders (the M4 test Mac, 192.168.1.10, /Users/user, PC-TEST). Logs stay out (.gitignore).
- **Build**:
  - `.\build.ps1 -Test`, using MSYS2 gcc. Keep it warning-free and the self-tests green.
  - Close the running app first, or the link fails with "Permission denied". Never kill the user's instance: ask them to close it, or build a test copy elsewhere.
- **Visual checks without a Mac**:
  - Render a module into a BMP with a small harness in the scratchpad (done for the bar, the connection screen, the reconnect card and the icon).
  - Or start the app and drive **its own window only**: `PostMessage` of `WM_COMMAND` / `WM_CHAR` to its HWND, then capture with `PrintWindow(…, PW_RENDERFULLCONTENT)`.
  - **Never use SendKeys or other global input**: it once typed into the user's foreground app.
- **Editing pitfalls**:
  - `perl -0pi -e 'BEGIN { open … $ENV{X} … }'` with an unset variable opens an empty file and silently deletes the section being replaced. It happened twice.
  - Insert doc text with the Edit tool. For scripted edits, use index/substr scripts that `die` when the anchor is missing.
  - Perl `q{…}` with unbalanced braces in C snippets fails to parse.
- **Off-limits**: do not propose intercepting traffic between the user's Macs (a man-in-the-middle proxy). That direction was stopped in an earlier session.

## State (all tested live unless marked)

| Area | State |
|---|---|
| Apple 3.889, AES record layer, adaptive codec 1011 | done |
| Flow control (push-driven), focus mode, liveness probe | done; see PROTOCOL 1g |
| Auto reconnection (patient greeting waits, reconnect card) | done |
| Drawn UI: docked/full-screen bar, ⋯ menu, connection screen, saved Macs | done |
| Remote display picker, Auto Mac-side scaling, PC monitor choice | done |
| Clipboard: text, RTF, small images both ways | done; limits 1 MB compressed in, 4 MB PNG out |
| Unlock stall with scaling < 100% at the lock screen | fix in place (re-send SetServerScaling on the unlock layout): 2 of 2, keep observing |
| WAN optimisation (user's `ANALISI OTTIMIZZAZIONE.md`): A latency/byte measurements, B input first | A tested on the LAN (M1: key echo p50 85 ms, nothing queued ahead); B not tried yet; see PROTOCOL 1h |
| Slow links, round 2: slow-link reduction ×0.8/×0.6 with Auto, "Nitido" GPU filter, pointer coalescing | implemented 2026-11-23; coalescing verified (−85–95% messages), reduction fired on a 2–7 Mbit/s link; fast-link work (virtual displays) dropped for now |
| Slow links, round 3: request mode instead of pushes on a slow link, 512 KB receive window, faster reduction, patient scaling watchdog | implemented and tested 2026-11-24: no update ≥ 500 ms on the wire (was 10), scaling applied in 1.4 s (was 7.7 s), keystroke settled p90 273 ms (was 3.5 s) |
| Slow links, round 4: CopyRect offered in Apple mode (experimental, toggle), ×0.8 floor on remote links (TCP RTT > 15 ms and < 15 Mbit/s) | implemented 2026-11-24 after the 61-minute session (Apple's intra-only 1011 re-sends 100–230 KB per scroll frame); awaiting a test |
| Round 5: sticky remote floor (lifted after 2 min ≥ 25 Mbit/s), CopyRect off for Apple (code kept), old picture carried over on resize | implemented 2026-11-24; CopyRect code removed in the 2026-11-28 cleanup |
| remmacc server: pairing (1a), video (1b), input and cursor (1c) | tested live 2026-11-27: works; input → new picture p50 117 ms; Screen Sharing paused meanwhile |
| Code cleanup and coherence audit (user, 2026-11-28) | done: plain VNC (unencrypted, DES / no authentication) removed with its decoders (Hextile, RRE, CopyRect) and options (`--proto`, `--enc`, `--copyrect`); rfbprobe and sckprobe removed; `--log` keeps events and 5 s summaries only; the server is used by default once paired; Screen Sharing picture options disabled while the server's picture is shown |
| Unlock stall with scaling < 1 | the re-send fix is now 2 of 4 (two failures on 2026-11-24); open |
| File transfer, audio, clipboard through the server | step 3, implemented 2026-11-28, tested live 2026-11-28/29: video, audio, PC → Mac clipboard and file transfer work once the permissions were granted again; the audio start now runs off the session thread (awaiting a retest); Accessibility, Mac → PC clipboard and the volume list to check (SERVER_STEP3.md) |
| The server as "remmacc Server.app" (menu bar only, login agent via SMAppService, icon, menu with state, permissions, pairing, paired PCs) | implemented 2026-11-29 after macOS kept asking for "server" (SERVER_APP.md); first test 09:28 (server fine; login agent stale, folder icon, laborious permissions), fixes (new agent label, LaunchServices cleanup, permissions window, icon made once on the Mac by mkicon.sh). macOS still tied the permissions to the old folder: the user chose a clean state first (cleanup.sh: inventory, then removal), then a fresh install from the GitHub repository. Backup: `..\remmacc_backup_20261129_pre_app` |
| Security phase (types 33/36, pinning, audit) | later. **The security audit is reserved for the end** (user, 2026-11-26) |
| "Crash" when started from Claude's terminal | **closed** (2026-11-26): the user always starts remmacc from an independent PowerShell |

Open observations worth keeping in mind:
- The Mac paces pasteboards at about 90 KB/s and freezes the screen meanwhile.
- The Mac resets sessions started at its lock screen after 10–12 s.
- After an unlock or a wake, the M4 can take 10–45 s to greet a new connection.

## Next

- The server ([SERVER.md](SERVER.md), [SERVER_STEP1.md](SERVER_STEP1.md)):
  - step 0 (`sckprobe`) is done: go;
  - step 1a (pairing and the Noise handshake) is done and tested live on 2026-11-25;
  - step 1b (video from the server, decoded on the GPU) is implemented on 2026-11-26. The Windows side builds and passes its tests, including the decoder round trip. `video.m` is not yet compiled on the Mac: the first build, the Screen Recording permission and the test steps are in SERVER_STEP1.md.
  - 1b tested live on 2026-11-26/27: the video works; the bitrate control, the restarts and Screen Sharing in parallel needed fixing.
  - 2026-11-27: those fixes, and 1c brought forward (input and cursor through the server; Screen Sharing paused during the video, kept for the lock screen and the fallback). Windows builds and passes its tests; the Mac part awaits its build. See SERVER_STEP1.md.
  - 1b+1c tested live on 2026-11-27 23:25: works. Then the code cleanup of 2026-11-28 (see the state table).
  - The cleaned build tested live on 2026-11-28 00:17: works; Screen Sharing paused at ~0 KB/s.
  - 1d (lock screen fallback and return after the unlock, display changes, retries, HEVC with H.264 fallback) implemented on 2026-11-28 and tested live the same day. It works, HEVC on the GPU throughout. The frozen picture at the lock (a stale server picture redrawn) was fixed and retested. Next: step 3.
  - Step 3 implemented on 2026-11-28 ([SERVER_STEP3.md](SERVER_STEP3.md)): clipboard through the server (formatted text, images up to 1 MB both ways), the Mac's audio on the PC (process tap + AAC, the Mac silent by default), file transfer (two-panel window, copy both ways and new folder only, preview). Windows builds and passes its tests (including fx_test: the client engine against the server's files.c); the Mac part awaits its build and test. Backup of the previous sources and client: `..\remmacc_backup_20261128_pre_step3`.
  - Timeline (user, 2026-11-28): step 3 (clipboard, then audio, then file transfer), step 4 (screenshots and screen recording on the client), then installation and signing, then hardening and the security audit. The lossless layer (old step 2) is dropped.
- The security audit of the whole server path is reserved for the end (user, 2026-11-26).
- The unlock stall with scaling < 1, set aside by the user.

## Earlier: WAN measurements, then options C–F (PROTOCOL 1h)

- The user doubts that virtual displays help, and asked for client-side ideas that are new, not borrowed from Vesper.
- The order agreed: A (measure) and B (input first) first. Then decide C–F on A's numbers. High Performance/HEVC, with the virtual display brief below, comes last and only if needed.

## Later: the virtual display investigation (brief)

**Goal.** Find out whether the Mac can render a display that matches the Windows side, the client window or monitor, in size and aspect, and whether that is worth it compared with today's Auto scaling. Auto scaling already sends a 1:1 picture, but it is scaled down from the Mac's real display.
- Possible benefits: native-sized UI and text on the Mac, no letterboxing on a different aspect ratio, headless Macs.
- Deliver an **analysis and evaluation first**, with options, costs and risks. No code until the user chooses.

**What is known.**
- Apple's own High Performance mode (macOS 14+, Apple Silicon) has "Match Client Sizing", which creates a virtual display at the client's resolution. It runs HEVC over UDP with SRTP, and its negotiation is undocumented (PROTOCOL 1e). Nothing so far shows a 3.889 RFB message for it.
- What remmacc sees of displays:
  - the layout pseudo-encoding (`parse_layout` in `src/rfb_apple.c`): display ids, flags (bit 0 main, bit 1 mirror), pixel rects, scale;
  - SetDisplay 0x0d;
  - SetServerScaling 0x08;
  - the server's client-message bitmap `bf f6 e7 2f ec …`, logged at connect, which lists the client message types the Mac accepts. Some accepted types are still unidentified and are worth mapping against the public sources.
- ~~Constraint: nothing may be installed on the Mac.~~ Lifted on 2026-11-25. With our own server, a virtual display (`CGVirtualDisplay`) becomes reachable: see SERVER.md.

**Options to evaluate.**
1. **In-protocol**: is there a 3.889 client message, or a ViewerInfo capability, that asks the Mac for a virtual or "matched" display? Check the unidentified bits of the client-message bitmap and the ViewerInfo capability bytes against iShareScreen, Vesper and noVNC-ARD. Try harmless probes only after agreeing them with the user.
2. **macOS without extra software**: is there any built-in way, through settings or a command over the user's SSH, to create a virtual display? `CGVirtualDisplay` is private API, used by apps like BetterDisplay; running it needs code on the Mac, so it is an agent.
3. **A minimal Mac-side agent**: what it would take, how it would be authenticated and how secure it would be. This only matters if option 1 fails and the benefit is judged worth it.
4. **Hardware**: an HDMI or USB-C dummy plug (an EDID emulator) gives a headless Mac a display at a chosen resolution. Trivial, and needs no software.
5. **Do nothing more**: Auto scaling plus the display picker may already cover the need.

**Evaluation criteria.** Benefit over Auto scaling, the "nothing installed on the Mac" rule, security impact, effort and maintenance, and behaviour across lock, unlock and reconnect.
