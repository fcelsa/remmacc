# A virtual display for the remote session (analysis, 2026-12-03)

Status: **closed, dropped for good** (2026-12-03, section 9). Nothing was implemented. The analysis below is kept as a record only.

User, 2026-12-03: revive the virtual display. The animated wallpaper of the second display keeps
sending ~20 frames a second for nothing; a display made for the session (the size we want, a flat
background, no animations) would avoid that. Applications already open on the physical displays
should be brought to it on demand, and the physical displays could stay in standby, even "locked",
for privacy.

(The idea was first looked at on 2026-11-22 and dropped on 2026-11-23, when the work was about
Apple's Screen Sharing on a fast LAN. Now there is our own server, a narrow uplink and a 5K
Retina display: the case is different.)

## 1. Is there an orthodox way?

| Way | Public? | Notes |
|---|---|---|
| **CGVirtualDisplay** (CoreGraphics) | **private**, Objective-C, no entitlement, macOS 11+ | What DeskPad (open source) and BetterDisplay use. `CGVirtualDisplayDescriptor` (name, maxPixelsWide/High, sizeInMillimeters, vendor/product/serial ids, queue, terminationHandler), `CGVirtualDisplaySettings` (modes, `hiDPI`), `CGVirtualDisplayMode` (width, height, refresh rate); `initWithDescriptor:` then `applySettings:` gives a `displayID`. For macOS it is a monitor plugged in: windows, Dock, menu bar, Spaces, ScreenCaptureKit and CGDisplayStream all work on it. It lives as long as the object (our process): when the server ends, macOS unplugs it and moves its windows back to the physical displays by itself. |
| Apple's **High Performance** screen sharing (macOS 14+, Apple silicon on both Macs) | Apple's own, closed | Exactly this idea: a virtual display (4K at most), and "the hardware displays are blanked for privacy" when one logs in as the user already logged in. Only between two Macs with Apple's client; nothing we can drive. It proves the approach is sound for Apple too. |
| Apple Remote Desktop **Curtain** | ARD only | Covers the remote screen with a message while an administrator works. Not available to other clients. |
| A dummy HDMI plug | hardware | Orthodox, but fixed sizes, no flat background control, and no privacy. |
| DriverKit | — | No display driver class: not possible. |

So there is no documented API to create a display. **CGVirtualDisplay is private but de facto
stable** (unchanged since 2021, used by widely installed apps). Everything else the feature needs
is public.

## 2. The session on a virtual display

At the start of a session (if the option is on):
1. **Create** a virtual display at the **client's picture size, at 1x** (2560x1440 in full screen
   on the user's monitor; a window gets its own size). At 1x the Mac renders a quarter of the
   pixels of the 5K (2x) display, ScreenCaptureKit scales nothing, and the PC shows it pixel for
   pixel: the sharpest text for the fewest bits. HiDPI (2x) is possible but costs four times the
   rendering for no gain on the PC.
2. **Make it the main display** for the session (public: `CGBeginDisplayConfiguration`,
   `CGConfigureDisplayOrigin` at 0,0 with `kCGConfigureForSession`): the Dock and the main menu
   bar go there, new windows open there.
3. **A flat background** on it (public: `NSWorkspace setDesktopImageURL:forScreen:` with a solid
   colour image we generate): no animated wallpaper, no frames for nothing. The physical
   displays keep theirs.
4. **Capture it** instead of the physical display: the video pipeline does not change.
5. **Resize** it when the PC window changes (a new mode applied to the same display, or a new
   display; to be tried).

At the end (the client disconnects, or the server ends or crashes): the display disappears with
our process and macOS moves its windows back to the physical displays. No state is left behind.

## 3. Bringing windows to it on demand

- The server lists the windows of the physical displays (public: `CGWindowListCopyWindowInfo`,
  app name and title with the Screen Recording permission we already have).
- The client shows the list (a panel drawn like the file panel) with "Porta qui" per window and
  "Porta qui tutte".
- The server moves a window with the Accessibility API (public: `AXUIElement` position and size;
  the permission is already granted for the input), fitting it to the virtual display.
- At the end macOS brings them back.

## 4. The physical displays: standby and privacy

| Way | Public? | Effect | Risk |
|---|---|---|---|
| **Curtain**: a black window at the shielding level on every physical display, with a short message ("Mac in uso da remoto") | public (`NSWindow` at `CGShieldingWindowLevel`) | nobody sees what happens | our windows: if the server crashes they vanish and the displays show again (safe) |
| **Local input blocked** while the curtain is on: an event tap that drops the Mac's own keyboard and mouse, letting our injected events through (they carry our process id) | public (event tap, Accessibility) | nobody at the Mac can act | an escape is needed (for example the curtain ends with the session, or a key combination) |
| **Displays really off** (BetterDisplay's "disconnect") | private (SkyLight) | standby, power saved | if we crash with them off, the Mac has no local display until it restarts or is reconnected: not proposed |
| **Lock at the end** of a session that used the curtain | public enough (the same Ctrl+Cmd+Q we already send) | whoever comes to the Mac finds it locked | none |

The whole session cannot be "locked" while it is used remotely (macOS locks the session, not a
display): the curtain plus the lock at the end gives the same privacy, as ARD and Apple's High
Performance mode do.

## 5. What we expect

- No animated wallpaper: the 20 frames/s for nothing go away.
- The Mac renders at 1x the size the PC shows: less GPU work on the Mac, maybe a quicker reaction
  (to be measured: today 55 ms at best on the 5K), and frames 1:1, never scaled on either side.
- Privacy and a "headless" feel: the physical displays dark, the work on the virtual one.

## 6. Risks and unknowns

- **Private API**: a macOS update may change CGVirtualDisplay. Mitigation: if it is missing or
  fails, the session uses the physical display as today, and says so.
- **Spaces**: with "Displays have separate Spaces" (the default) the virtual display has its own
  Space and menu bar. Full-screen apps and Mission Control there need a test.
- **Lock screen**: when the Mac locks, the virtual display shows the lock screen too; our capture
  stops there and Screen Sharing takes over as today. Screen Sharing sees the displays it knows:
  to be tested whether the virtual one is among them.
- **Size changes**: re-applying a mode to a live virtual display, or replacing it, moves windows;
  to be tried.
- **Windows from the physical displays**: some apps remember their screen and come back there; the
  "Porta qui" list covers it.

## 7. Proposed steps and decisions

Steps:
1. **V1 prototype**: an option "Schermo virtuale" in the ⋯ menu (off by default); the server creates
   the display at the picture size, 1x, makes it main, flat background, captures it; removes it at
   the end. Measure: frames, input → change, CPU.
2. **V2 windows**: the list on the PC and "Porta qui".
3. **V3 curtain**: black shields with a message on the physical displays, local input blocked,
   lock at the end.

Decisions for the user:
1. Accept the private CGVirtualDisplay (with the fallback to the physical display): yes / no.
2. Resolution: the client's picture size at 1x (recommended) or HiDPI 2x.
3. The virtual display as the main display during the session (recommended) or as an extra one.
4. Privacy: curtain + local input blocked + lock at the end (recommended); real display power-off
   not proposed.
5. Start with V1 alone and measure (recommended), or V1–V3 together.

## 8. Second look (2026-12-03), after the user's warnings

User: (1) DeskPad's last release is two years old: check the state of the API on current macOS,
macOS 27 included, before writing code. (2) If the virtual display becomes main, will the real
one be main again at the end, and what about the desktop icons, the Dock and the windows' and
Finder's remembered positions?

### 8.1 CGVirtualDisplay on macOS 26 and 27 (projects active in 2026)

- **Still the only way.** An Apple DTS engineer (Developer Forums thread 853218, Oct 2026): the
  SDK does not declare CGVirtualDisplay and there is **no documented API or entitlement** to add a
  display to the login session; file an enhancement request.
- **It works on current releases**, with care. Projects active this year (OpenDisplay, BetterDisplay
  5, go-macos/virtualdisplay, the cua agent driver, Pinvou agent) create displays on 26.5–26.6 and
  27.3, and ScreenCaptureKit captures them (seen in SCShareableContent within ~40 ms).
- **What changed on 27.x** (Pinvou PR #914, merged Nov 2026, macOS 27.3): the descriptor no longer
  has `setSerialString:`, `setProductName:` and the descriptor's `setModes:` (already absent in a
  26.4 header dump); `initWithDescriptor:` returns nil with a zero vendor id; a duplicate
  (vendor, product, serial) is refused while the first display is alive.
- **Known macOS bugs on 27.x**: WindowServer aborted (session ended, no reboot) after an app
  re-created virtual displays 55 times in three minutes (BetterDisplay #5870, 27.0.1; the
  maintainer added a stability delay and back-off); with a virtual display as the **main** display,
  Apple's High Performance Screen Sharing got a 1x1 mode and menus ignored clicks (BetterDisplay
  #5860, 27.2 beta, not confirmed fixed).
- **Behaviour to respect** (go-macos/virtualdisplay, OpenDisplay #142): the display lives exactly
  as long as the object; removal is asynchronous (0.7–1.9 s); after a mode change, releasing the
  object no longer removes the display until the process exits; the descriptor's maximum size
  must match the mode or `applySettings:` fails; a process that dies leaves nothing behind.
  SCShareableContent misses the display when it never came online (apply failed, identity
  refused) or without the Screen Recording permission; one project falls back to CGDisplayStream.

**Rules for our code**, from the above:
1. Probe every class and selector at run time (`objc_getClass`, `respondsToSelector:`), never the
   macOS version; anything missing → the physical display, as today, and a note on the PC.
2. Non-zero vendor id; product and serial of our own; `setSerialNum:` only; a serial never reused
   while the server runs; the name through `setName:` (or `setProductName:` where it exists).
3. One mode, set at creation and never changed; the descriptor's maximum equal to it.
4. Never mirror; never make it main (8.2).
5. No creation loops: one display per session; a new size (the PC window resized) re-creates it
   only after the size has been stable for 2 s, at most a few times a minute, with back-off.
6. Keep the object for the whole session; wait for its removal at the end before anything else.
7. Capture with ScreenCaptureKit; if the display does not appear in SCShareableContent within a
   second, give up on it for this session (physical display) and log why.

### 8.2 Main display: not any more

The user's worry is founded:
- macOS keeps the desktop icons on the main display. Users report icons stacked, moved or pushed
  behind the Dock after a display that held them comes and goes; Finder's View > Clean Up is the
  usual fix. The Dock may also stay on the wrong display afterwards.
- When a display goes away its windows go to the main display, and macOS does not remember where
  they were.
- Whether the old main display is main again depends on macOS matching the stored arrangement to
  the displays it sees; users report arrangements forgotten after sleep or reconnection.
- On 27.2 a virtual main display broke menus with Apple's own Screen Sharing (8.1), and the Pinvou
  agent now refuses to make its virtual display main while the user's displays are active.

So the virtual display is **an extra display, never main**:
- desktop icons, the Dock's home and the main menu bar stay where they are, untouched;
- with "Displays have separate Spaces" (the macOS default) the virtual display has its own menu
  bar, and the Dock comes to it when the pointer touches its bottom edge (and goes back by itself);
- new windows of an app open where its key window is, so what is started remotely opens on the
  virtual display;
- windows brought there with "Porta qui" (V2) are put back where they were at the end of the
  session (the server remembers each window's frame before moving it); anything else on the
  virtual display goes to the main display, as macOS does.

### 8.3 Revised decisions

- Decision 3 becomes: **the virtual display as an extra display, never main** (above).
- New: the windows moved by "Porta qui" go back to their place at the end (V2).
- Unchanged: the private API with fallback, 1x at the picture's size, curtain + local input
  blocked + lock at the end (V3), V1 first.

## 9. Closed (2026-12-03)

After section 8 the user decided that a virtual display is not what remmacc needs, and closed
the question for good: no V1, V2 or V3, and no code was written. The analysis above stays as a
record (what the API can and cannot do on macOS 26–27, and why a virtual main display would
upset desktop icons, the Dock and remembered window positions).

The work moves to a broader study of optimisations for WAN links. It compares other remote
desktop protocols (Microsoft RDP, Sunshine/Moonlight, Parsec, NoMachine NX, HP Anyware/ZCentral
Remote Boost, and others). Each choice is weighed with the user for its pros and cons, aiming at
the best quality for the bandwidth. Nothing is adopted only because it works in another product.
