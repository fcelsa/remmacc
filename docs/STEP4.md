# Step 4: screenshots and screen recording on the client (analysis, 2026-11-29)

Status: **decided 2026-11-29** (the user confirmed every recommendation, section 8); **4a
(screenshots) tested OK by the user**; **4b (Catture, image preview, F8) implemented**, awaiting the
user's live test and a Mac rebuild. 4c–4d to do.

Goal (user, 2026-11-28/29): take screenshots and record the Mac's screen **on the PC**, and manage
them from the drawn file panel (filexfer.c), which was built with this in mind.

## 1. What the client already has

| Piece | Where | Useful for |
|---|---|---|
| Server video: H.264/HEVC access units, decoded on the GPU to an NV12 texture (never on the CPU) | srv_session.c, vdec_mf.c | the picture |
| Capture size = the client's picture area (at most the display's pixels), so the picture is what is shown, not always the Mac's native resolution | rmcp_start | quality ceiling |
| Still screens are re-encoded sharper up to 3 times (RMCP_VF_REFINE), so a still picture is close to lossless (44–54 dB) | video.m | screenshots |
| No cursor in the stream: the server sends the cursor image apart, the client shows it as the Windows cursor | video.m, input.m | must be drawn in for a recording |
| Screen Sharing path (lock screen, fallback): a BGRX framebuffer on the CPU and a BGRA texture | rfb_fb_acquire, render_d3d11.c | the picture at the lock screen |
| Mac audio: raw AAC-LC access units, 48 kHz stereo, numbered (seq) | RMCP_AUDIO_DATA, audio.c | the sound track, as is |
| PNG encoding (WIC), clipboard writing | img.c, clip.c | screenshots |
| The drawn panel with PC roots (Pictures, Videos…), preview, copy to the Mac | filexfer.c | managing the captures |

The frame header carries no capture time: the client numbers frames (pts = n × 1/30 s). A
recording uses the PC's clock at arrival instead (jitter of a few ms, invisible).

## 2. Screenshots

**Proposal: from the picture the client has, on the GPU.**

1. A new renderer pass, `render_capture`, draws the current source (NV12 from the server, or the
   Screen Sharing BGRA texture) at 1:1 into an offscreen BGRA texture, **without** the UI layers
   (bar, panels, menu). The pointer can be added (off by default for screenshots).
2. Copy to a staging texture, map, encode to PNG with WIC (img_encode_png) on a worker thread (a 5K
   PNG takes ~0.1–0.3 s), and write the file.
3. At the same time the picture can go to the Windows clipboard (CF_DIB + PNG), ready to paste.

Quality: the stream's own pixels at the picture's size. In full screen on a large monitor that is
the Mac's resolution or close to it; a still screen after refinement is visually lossless. In a
small window the screenshot is as small as the window's picture.

Alternative kept for later (not "client side"): a **native screenshot from the Mac**
(SCScreenshotManager, macOS 14+): native resolution, lossless, but a server change, a protocol
level, a 10–20 MB transfer for a 5K PNG (~15 s on Tailscale at 8 Mbit/s).

Optional: **cut out an area** (drag a rectangle over the picture, Esc cancels), like Win+Shift+S.
Cheap on top of the full screenshot (the cut is done on the readback).

## 3. Screen recording

Two ways were weighed.

### A. Pass-through (remux the stream as it arrives)

The H.264/HEVC access units and the AAC units go into an MP4 file as they are.

- Pros: no encoding, ~zero CPU/GPU, the exact quality that was seen, small files (the stream's
  bitrate).
- Cons:
  - **no pointer** (the stream has none): a recording without a mouse is of little use for most purposes;
  - a size change (window resized, other display) or the HEVC→H.264 fallback breaks the
    file: a new file (part 2, 3…) every time;
  - at the lock screen there is no server stream (Screen Sharing frames are not video): a gap;
  - it must start on a keyframe (one is asked for; up to ~1 s);
  - it works only with the server, not on Screen Sharing.

### B. Re-encode on the PC's GPU (proposal)

What the client draws (the picture plus the pointer, without the UI) goes to the Windows hardware
video encoder.

- One pass per frame of the same `render_capture` as screenshots, into an NV12 or BGRA texture of a
  **size fixed at the start** (the picture's size then); later changes of size or display are
  scaled into it, letterboxed. One continuous file whatever happens.
- Pointer drawn in from the cursor image and position the client already has.
- Works in every state: server video, Screen Sharing, lock screen.
- Encoder: Media Foundation **IMFSinkWriter** with the renderer's D3D11 device (DXGI device
  manager, hardware transforms on): the texture never leaves the GPU. The vendor's encoder
  (Intel QSV, NVIDIA NVENC, AMD AMF behind the same MFT interface); if none, Microsoft's software
  encoder, and the bar says "codifica sul processore" (it costs 1–2 cores at 1440p30).
- **Frames only on change** (plus one per second when still): a still screen costs almost nothing;
  MP4 handles a variable frame rate.
- Container **fragmented MP4** (MF_TRANSCODE_CONTAINERTYPE = FMPEG4, Windows 10+): if remmacc or
  the PC stops mid-recording, what was recorded still plays. To be verified on the dev PC.
- Codec of the file: **H.264** (plays everywhere: browsers, phones, chat apps); HEVC as an option
  (half the size, not everywhere).
- Bitrate: quality-based VBR where the encoder supports it, else VBR from the size (about 8 Mbit/s
  at 1080p30, 12 at 1440p, 20 at 4K/5K at most). Typical desktop work: ~0.5–3 GB per hour.
- Cost: a second lossy generation, made at a high local bitrate, so invisible in practice; the
  GPU encoder (a few % on a modern GPU).

**Recommendation: B.** The pointer and a file that never breaks matter more than the encoding cost.
A (pass-through) can come later as a "light" mode if it turns out useful.

### Sound

The Mac's AAC units go into the file **as they are** (no re-encoding): the sink writer takes AAC in
and out (pass-through), with the AudioSpecificConfig of 48 kHz stereo. Timestamps from seq (1024
samples each), aligned to the video clock at the first unit.

- There is a sound track when the Mac's audio is on (to the PC or PC+Mac) at the start; an MP4
  track cannot be added later, so audio turned on mid-recording is not recorded (the bar says so).
- The PC's microphone (a voice-over) is not part of this proposal; possible later.

### Behaviour

- Start/stop from the bar or a hotkey. While recording: the button is red with the elapsed time,
  and a small red mark stays at the top centre in full screen even when the bar is hidden (never
  recorded: the recording has no UI).
- **Lock screen: the recording pauses** (proposal) and goes on after the unlock, without a gap in
  the file. Alternative: record the lock screen too.
- Disconnect, quit or reconnect: the recording stops and the file is closed properly.
- Disk space: checked at the start and every 10 s; stops with a note below 2 GB free.
- The Mac is not told it is being recorded (both Macs are the user's own); the red mark is the
  reminder on the PC.

## 4. Where the files go, and the panel

- Screenshots in **Pictures\remmacc**, recordings in **Videos\remmacc** (both inside the PC roots
  the panel already shows), named `remmacc-<Mac>-2026-11-29-153012.png` / `.mp4` with the saved
  Mac's name.
- In the file panel, a new PC root **Catture** listing both folders together, newest first:
  - F3 preview: a **picture drawn in the panel** for screenshots (WIC decode, bounded by
    IMG_MAX_PIXELS); for recordings duration, size, resolution, codec (IMFSourceReader; a first
    frame thumbnail later);
  - Enter opens the file in its Windows app;
  - F5 copies it to the Mac, as for any file;
  - delete: **open question**. The panel deletes nothing (user, 2026-11-28); captures are files
    remmacc made itself, so an F8 to the Recycle Bin limited to the Catture root could make sense.
- After a screenshot or a recording the bar shows a short note; a click opens the panel on Catture.

## 5. Commands

- Bar: a camera button (screenshot) and a record button, next to the file panel button.
- Local hotkeys, not sent to the Mac, like Ctrl+Alt+Enter and Ctrl+Alt+Home:
  **Ctrl+Alt+S** screenshot, **Ctrl+Alt+R** record start/stop (Ctrl+Alt+A for an area, if wanted).
  On the Mac these would be Control+Option+S/R, rarely used.
- ⋯ menu: the screenshot options (pointer in screenshots, copy to the clipboard too) and the
  recording codec.

## 6. Modules

| Module | Change |
|---|---|
| render_d3d11.c | `render_capture`: source at a given size into an offscreen texture, optional cursor sprite, staging readback |
| shot.c (new) | screenshot: readback → PNG (worker thread) → file + clipboard; area cut |
| rec.c (new) | recording: sink writer (D3D manager, FMPEG4), video frames on change, AAC pass-through, pause, disk checks |
| srv_session.c | a tap for the AAC units toward rec.c (besides aout_push) |
| filexfer.c | the Catture root, image preview, video details, Enter opens |
| main.c | bar buttons, hotkeys, red mark, lock-screen pause, stop on disconnect |

Client only: **no Mac rebuild, no protocol change**. Screenshots and recordings work on Screen
Sharing too (without sound).

## 7. Order proposed

1. **4a** screenshots (render_capture, PNG, clipboard) + bar button and hotkey.
2. **4b** the Catture root in the panel with image preview.
3. **4c** recording (video, then AAC sound, pause at the lock screen, disk checks).
4. **4d** polish after the user's tests (area cut, video thumbnails, options).

## 8. Decisions (user, 2026-11-29: "Sì, confermo" to the recommendations)

1. Recording: **B**, re-encode on the PC's GPU with the pointer.
2. File codec: **H.264**.
3. Lock screen during a recording: **pause**.
4. Screenshot: **file + clipboard together**, pointer off.
5. Area cut-out (Ctrl+Alt+A): **in 4d**.
6. Folders **Pictures\remmacc + Videos\remmacc**, and the **Catture** root in the panel.
7. Delete (user, 2026-11-29, after 4a): **F8 "Elimina" in every folder the panel may use, on
   both sides**, always with an explicit question on screen. Implemented as a move to the Recycle
   Bin / the Mac's Trash (recoverable), never a deletion for good.
8. Hotkeys **Ctrl+Alt+S / Ctrl+Alt+R**.

## 9. 4a as implemented (2026-11-29)

- `render_snapshot` (render_d3d11.c): the source drawing of render_present moved into
  `draw_source`; the snapshot draws it at 1:1 (point sampling, so the pixels as they are) into an
  offscreen BGRA target, without the layers, copies it to a staging texture and reads it back.
  For the server's video only the picture's w x h is kept (the decoder's padding is cut by the
  scissor).
- `shot.c`: CF_DIB on the clipboard at once (owner = the main window, so clipsync never sends it
  back to the Mac); the PNG (24-bit, `img_encode_png_opaque` with a WIC factory of its own) is
  encoded and written on a thread of its own, CREATE_NEW with -2, -3… when the name exists. At most
  2 saves at the same time; the bar tells the result (file name, or the Windows error). The log
  has size and KB only, never the path.
- main.c: camera button (E722) after the file panel button on both bars, "Screenshot del Mac
  (Ctrl+Alt+S)" in the ⋯ menu, local Ctrl+Alt+S (not sent to the Mac, auto-repeat ignored),
  disabled while the file panel is open; the file name uses the Mac's name from Screen Sharing
  (else the host).
- Offline check (scratchpad harness): BGRA source read back identical, padded NV12 source
  converted exactly (white/black, padding cut), opaque PNG round trip identical, NULL without a
  picture.

## 10. 4b as implemented (2026-11-29)

**Catture.** A last PC root, "Catture": the files of Pictures\remmacc and Videos\remmacc listed
together, newest first (a folder not made yet is simply empty). Each item remembers its folder
(`fx_item.src`), so preview, Enter, F8 and F5 work on the right file.
- Enter opens a capture (.png, .jpg, .mp4) in its Windows app (ShellExecute "open"); other files
  get the preview. Only in Catture: elsewhere Enter never starts anything.
- F5 to the Mac: one copy per folder; with both kinds selected the second copy starts by itself
  when the first ends (not after a stop or a lost connection).
- F7 and copies from the Mac into Catture are refused with a note (no single folder to write to).

**Image preview (F3).** For an image of this PC (png, jpg, bmp, gif, tif, webp; files up to 64 MB,
pixels bounded by IMG_MAX_PIXELS in img_decode) the preview draws the picture scaled to fit (area
average, at most 16 × 16 samples per pixel, cached per size) with its size in pixels. Images on
the Mac still show details only (the preview reads 64 KB there).

**F8 Elimina.** On both panes, in every folder the panel can show.
- The question (`M_DELETE`): how many files and folders ("con tutto il contenuto"), up to five
  names, the folder they are in, and where they can be got back. The focus starts on
  **Annulla**: Enter alone never deletes; Esc, the Annulla button or hiding the panel
  cancel it.
- This PC: `SHFileOperation(FO_DELETE)` with `FOF_ALLOWUNDO` (Recycle Bin) on a thread of its own
  (single-threaded apartment), without Windows' own questions, except `FOF_WANTNUKEWARNING`: an
  item the Recycle Bin cannot take is not deleted for good without Windows asking.
- The Mac: `F_TRASH` per item (protocol level 3, see SERVER_STEP3.md). `files.c` resolves the
  folder and keeps the last name unresolved, refuses the roots, and calls `trash.m`
  (`NSFileManager trashItemAtURL`, the volume's own Trash, "Put Back" works). A volume without a
  Trash answers `F_NO_TRASH`: nothing happens there. An older server (level 2): F8 on the Mac pane
  says the Mac must be rebuilt.
- tests/fx_test.c: trash a folder and a file (they land in the sandbox's trash), a missing file,
  roots and volumes refused, outside and bad paths refused.

**Mac rebuild needed** (files.c, trash.m, sysinfo.m level 3, build.sh): `git pull`, then
`sh build.sh` in the Mac's Terminal. The client works with the old server too, without F8 there.

## 11. 4c as implemented (2026-12-13)

Changes against sections 3 and 8, decided by the user on 2026-12-13:

- **Sound from the PC**, not the Mac's AAC units. Screen Sharing (RFB 3.889) carries no sound; only
  High Performance mode does, on an undocumented channel. The recording takes what the PC plays
  (WASAPI loopback of the default output, so the Mac's sound too when the remmacc server sends it)
  and, as an option in the ⋯ menu, the microphone. One mix, AAC LC 48 kHz stereo, 192 kbit/s.
- **Widest compatibility** (user): plain MP4, not fragmented; H.264 High profile, 4:2:0, at a
  **constant 30 frames per second** (a still screen repeats the last frame, which costs almost
  nothing in H.264). The file is complete once the recording stops: stop, disconnect or quit.
  A crash of remmacc or of the PC mid-recording loses that file.

How it works:

- `render_capture` (render_d3d11.c): the picture fitted into the recording's size (fixed at the
  start: the picture's size, even, 3840x2160 at most; later changes letterboxed) on the GPU, read
  back one frame late through two staging textures, so the GPU is never waited for.
- main.c: every 15 ms while recording, a frame when one is due (30 per second); the Mac's pointer
  is drawn in on the CPU from the cursor image the client already has, where the local pointer was
  last seen over the picture.
- rec.c: a writer thread owns the Media Foundation sink writer (hardware transforms allowed:
  the GPU's encoder when there is one; RGB32 in, the sink writer converts); an audio thread
  captures, places each packet on the recording's timeline by its QPC time (silence where nothing
  played), mixes 200 ms behind real time and, at the stop, up to the stop.
- Disk: 2 GB free needed to start; checked every 10 s, the recording stops below 1 GB.
- Bar: the record button next to the screenshot (red while recording), the label starts with
  `● REC h:mm:ss`; `Ctrl+Alt+R`; ⋯ menu: start/stop and "Registra anche il microfono".
- tests/rec_test.c (in `build.ps1 -Test`): 4 s of synthetic frames and the PC's sound, read back
  with the source reader (H.264 at the size, 30 fps, AAC, duration). `--tone` plays a quiet
  440 Hz tone from 1 to 2 s; on the dev PC it is found in the file at 1.0–2.1 s (ffmpeg band-pass).
  At 2560x1440 the dev PC uses the GPU's encoder.

Not done yet (from sections 3 and 8):

- the pause at the lock screen: the lock is not reliably known on Screen Sharing (cursor hidden
  also comes while typing); the lock screen is recorded as it is;
- the red mark at the top centre in full screen while the bar is hidden;
- a recording goes on through an automatic reconnection only until `disconnect()`, which stops it.
