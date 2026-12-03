# Video over UDP: design analysis (2026-12-03)

Status: **U0 and U1 implemented (2026-12-03), not yet tested on the real link.** What was built,
and where it differs from the design below, is in [§14](#14-implementation-u0--u1-2026-12-03); the
user's answers to §13 are there too. The user, 2026-12-03, after
[WAN_OPTIMISATION.md](WAN_OPTIMISATION.md): not many more measurements; the base is good; study UDP
in depth, since every faster product uses it.

## 1. Why UDP, for our case

Our link: the Mac on a 10 Mbit/s radio uplink, Tailscale across the internet, 40–90 ms round trip.
The video is bursty: still for seconds, then one frame of 20–80 KB, then small frames while typing.
TCP is a poor fit for that pattern in three ways, even when nothing is lost:

1. **Restart after idle.** TCP resets its congestion window to the initial window after the
   connection has been idle (RFC 2861 style); XNU does it for CUBIC, its default, from
   `tcp_output.c` through the algorithm's `after_idle` hook, after an idle time of the RTO or a fixed
   timeout depending on the release ([tcp_cubic.c](https://opensource.apple.com/source/xnu/xnu-7195.81.3/bsd/netinet/tcp_cubic.c.auto.html),
   [tcp_output.c](https://opensource.apple.com/source/xnu/xnu-4570.41.2/bsd/netinet/tcp_output.c.auto.html),
   [FreeBSD D18954 on the same behaviour](https://reviews.freebsd.org/D18954)). With Tailscale's
   MTU of 1280 the initial window is ~12 KB: **a 60 KB frame after a pause takes about three round
   trips instead of one, ~80–160 ms more.** That is exactly "the first picture after a pause".
2. **A lost packet in a small frame waits for a timer.** Fast retransmit needs three duplicate
   acknowledgements, i.e. packets after the lost one. A typing frame is 1–3 packets: if its last
   packet is lost there are none, and TCP waits for a tail-loss probe or the RTO (≥ 200 ms), then
   halves its window. On a radio link this is the p90/max tail.
3. **Two controllers.** We pace by the queueing delay; underneath, CUBIC has its own window,
   which reacts to every loss as if it were congestion (radio losses are often not) and knows
   nothing of frames.

What UDP does **not** fix: an HEVC frame references the previous one, so a frame with a missing
packet cannot be shown, nor can the frames after it. Any loss still costs a recovery (a
retransmission, FEC, or a keyframe). UDP makes that recovery faster and local; it does not make it
free.

Expected effect on our link (estimates, to be confirmed by the logs of the first build):

| Case | TCP today | UDP as designed here |
|---|---|---|
| Big frame after a pause (60 KB) | slow start: ~3 RTT + transmission, ~150–250 ms | paced at the link's rate at once: ~1/2 RTT + 50–60 ms |
| Typing frame, nothing lost | ~1/2 RTT + 2 ms | the same |
| Typing frame, a packet lost | tail-loss probe / RTO: +100–300 ms, window halved | gap seen at the next packet or by a timer: +1 RTT (~50–90 ms); with FEC on small frames, +0 |
| Big frame, a packet lost | fast retransmit +1 RTT, window halved, the backlog behind it waits | +1 RTT for that packet only, the rest keeps flowing, the rate unchanged unless the delay rises |
| Steady screen | nothing | nothing (no keepalive video) |
| No loss, steady scroll | the same | the same, ~2–3 % more header bytes |

## 2. What the others do (summary; sources in WAN_OPTIMISATION.md §2)

- **RDP**: reliable and lossy UDP modes, FEC, DTLS/TLS, TCP alongside for the rest.
- **Moonlight/Sunshine**: RTP/UDP video, Reed-Solomon FEC (20 % by default), reference frame
  invalidation, encrypted input; LAN-first, fixed bitrate.
- **Parsec**: TCP-like reliability on UDP with DTLS, but its own rate control instead of TCP's
  congestion control.
- **NoMachine, AskLink**: UDP for the media, TCP as the fallback when UDP does not pass.
- **WireGuard** (what Tailscale runs): a 64-bit counter as the nonce of each packet and a sliding
  replay window, RFC 6479 style ([WireGuard paper](https://www.wireguard.com/papers/wireguard.pdf),
  [RFC 6479](https://www.rfc-editor.org/rfc/rfc6479)).

The common shape, which this design follows: **TCP for the session and the control, UDP for the
media, own rate control, fallback to TCP.**

## 3. Alternatives considered and not proposed

| Alternative | Why not |
|---|---|
| **QUIC** (Network.framework on the Mac, MsQuic on Windows) | MsQuic is not a public Windows API: a DLL to ship and update, against "Windows APIs only"; TLS 1.3 with certificates instead of our Noise pairing (or two layers of crypto); its congestion control is TCP-like, so the burst problem stays; streams still block within one frame |
| **WebRTC** (libwebrtc) | a very large C++ dependency; its own security and signalling model |
| **SCTP / DCCP** | not available on Windows |
| **Stay on TCP and tune it** (`TCP_NOTSENT_LOWAT`, small packets to keep the window "warm") | partial at best: a warm window needs traffic, and nothing fixes the tail-loss timer; it stays as the fallback path |

## 4. Architecture

```
            TCP 5960 (as today)                          UDP 5960 (new)
PC  ──── handshake, Hello, ServerInfo ────────▶ Mac
    ──── StartVideo, input, keyframe req ─────▶
    ──── clipboard, audio set, files ─────────▶
    ◀─── ServerInfo, InputState, clipboard ───
    ◀─── UDP_OFFER (session id) ──────────────
    ════ U_HELLO (authenticated) ═════════════▶      (repeated until answered)
    ◀═══ U_VIDEO fragments ═══════════════════       paced by the server
    ════ U_FEEDBACK (acks, gaps, times) ══════▶      every packet train / 20 ms
```

- **TCP stays** for everything that is small, rare or must be ordered: the handshake and pairing,
  Hello/ServerInfo, StartVideo/StopVideo, input, keyframe requests, clipboard, audio control, file
  transfer (its own connection, unchanged), Bye. Input stays on TCP: it goes PC → Mac, where the
  PC's side is on cable, and every key must arrive in order.
- **UDP carries the video** (phase 1), later the cursor shapes and the audio (phase 3).
- **The same port number, 5960/udp.** One socket on the Mac, bound like the TCP one.
- **Fallback.** If no authenticated UDP packet passes within 2 s of the offer, or the UDP path goes
  silent during a session (no feedback for 1.5 s while frames are sent), the video goes on over TCP
  exactly as today, from a keyframe. The client may try UDP again at the next StartVideo.
- **Negotiation.** A new level `RMCP_LEVEL_UDP` in ServerInfo.version; the client sends
  `UDP_WANT` only to such a server; the server sends `UDP_OFFER` only after it. Older clients and
  servers never see the new messages, and the strict flag check in `rmcp_get_video` is not touched.

## 5. Keys and packet protection

- **Keys bound to the session.** At the end of the Noise handshake both sides already compute the
  handshake hash (used today for the pairing PSK). From it, with `noise_hkdf` and the label
  `"remmacc rmcp/1 udp"`, both derive two fresh keys, one per direction, and a 64-bit session id. They are
  independent of the TCP transport keys, so the two counters never share a nonce space. The hash
  is wiped as today, the keys at the end of the session.
- **Packet layout** (header in clear, authenticated as associated data):

  | Field | Bytes | |
  |---|---|---|
  | type | 1 | U_HELLO, U_VIDEO, U_FEEDBACK, U_PING |
  | session id | 8 | which session; unknown → dropped without an answer |
  | counter | 8 | the nonce; strictly increasing per direction, never reused, also for retransmissions |
  | ciphertext + tag | n + 16 | AES-256-GCM, as the TCP records (`nc_aesgcm_seal` with the counter as nonce) |

  33 bytes of overhead per packet. **Maximum datagram 1200 bytes** (fits Tailscale's 1280 with IPv6
  and UDP headers, and plain LANs), so up to 1167 bytes of plaintext.
- **Replay window**: 2048 counters (RFC 6479 bitmap) per direction; a packet is checked against
  the window before decryption (cheap) and the window is updated only after the tag verifies.
- **Receive order of checks**, all before any work: source address allowed (the same rule as
  TCP: private, link-local, Tailscale) → length within limits → session id known → counter in the
  window → decrypt → then the message's own length checks (as `rmcp_get_*` do today).
- **No answer to anything unauthenticated**, so no amplification and no oracle. The server sends
  UDP only to the address and port of the last authenticated U_HELLO or U_FEEDBACK (WireGuard's
  roaming rule): a spoofed source cannot redirect the video.
- **Sealing** (as built): `rmcp_udp_seal` / `rmcp_udp_open` call the AES-GCM primitive directly
  (`nc_aesgcm_seal/open`) with the nonce 4 zero bytes + the counter big-endian and the 17-byte
  header as associated data; the Noise transport is not touched. Self-tests in `shared/rmcp.c`.

## 6. Video packets and reassembly

- **U_VIDEO** plaintext (as built, 21 bytes): frame u32, **prev u32** (the frame sent before it,
  the one it is decoded on; `RMCP_U_NO_PREV` for a stream's first frame), flags u8 (the same
  RMCP_VF_* as today), w u16, h u16, total u32, fragment index u16, fragment count u16, then up to
  1146 bytes of the access unit. A 2 KB typing frame is 2 packets, a 60 KB frame 53. `prev` is
  needed because frame numbers have gaps (frames the encoder dropped, stream restarts).
- **The client** keeps up to 8 frames being assembled (bounded, at most RMCP_MAX_FRAME each, as
  today). A frame goes to the decoder when complete, newer than the last one decoded, **and** either
  a keyframe or the successor (`prev`) of the last one decoded: a P-frame is never decoded on a
  missing predecessor. A complete keyframe passes over older incomplete frames. Duplicates are
  ignored.
- **The decoder side does not change**: `vdec_decode` gets whole frames in order, as now.

## 7. Loss recovery

1. **Retransmission on request (NACK)**, the default. U_FEEDBACK lists the highest packet received
   and a bitmap of the gaps. A gap is reported when a later packet arrives, or 1/4 RTT after the
   last packet of a frame that is incomplete (the tail-loss case). The server resends the missing
   fragments first, ahead of new data, with new counters. Cost: ~1 RTT for the frame concerned only.
2. **Keyframe as the last resort**: a frame still incomplete after max(3 RTT, 300 ms) → the
   client sends the existing KEYFRAME_REQ, drops the frames waiting behind it; the server drops
   pending retransmissions.
3. **FEC, phase 3 and only for small frames**: one XOR parity packet per frame of ≤ 8 packets
   (typing, clicks, the first frame after an input). +1 packet per small frame (~10–50 % of a tiny
   frame, < 1 % of the bitrate), and a single loss then costs nothing. Reed-Solomon for big frames
   (Moonlight's 20 %) is not proposed: on a 10 Mbit/s uplink it is 20 % of the picture's quality,
   always.
4. **No reference frame invalidation**: VideoToolbox offers long-term references only through
   scarcely documented keys; not needed with NACK.

## 8. Rate and pacing (replacing TCP's congestion control)

This is the part that decides whether UDP helps or hurts: a controller worse than CUBIC fills the
radio link's queues. It builds on what `video.m` already does (target from the queueing delay):

- **Pacing**: the packets of a frame leave spaced at the **pacing rate**, never as one burst. No
  slow start after a pause: the first frame after seconds of stillness goes at the pacing rate at
  once.
- **Delivery rate**: U_FEEDBACK carries the client's receive time of the first and last packet of
  each frame (its own clock; only differences are used). Bytes ÷ receive span of a frame is a
  sample of what the uplink delivers. The estimate is the **maximum of the last 10 s of samples**
  (BBR's idea, [BBR](https://queue.acm.org/detail.cfm?id=3022184)), never faded while the screen is
  still (the mistake of the first version, PERF_5K §3.1).
- **Pacing rate = 0.9 × delivery estimate** (×1.25 while probing, see below), at most 2 × the
  target; at the start of a session the uplink's last known estimate, else 4 Mbit/s.
- **Queueing delay** from the one-way delay of each packet (client receive time − server send time,
  minus its minimum over 10 s: clock offsets cancel). It replaces the ack-based delay of today:
  per packet instead of per frame, and without the client's decode time.
- **Target bitrate**: today's rule unchanged (cut on queueing > 120 / 300 ms, climb below 40 ms
  while the screen moves), on the new delay measure.
- **Loss without a delay rise** (radio): retransmit, do not cut. **Loss with a delay rise**:
  congestion, cut as above. CUBIC cannot tell them apart.
- **Bytes in flight** at most 2 × delivery estimate × base RTT + one frame; a frame after an input
  is never held back by this (WAN_OPTIMISATION B1).
- **Probing**: every ~10 s while the screen moves, pace one frame at 1.25 × to see whether the
  uplink delivers more.
- **Politeness**: a delay-based controller yields to other traffic on the user's uplink
  (LEDBAT-like). That is the right side to err on: our aim is low delay, not throughput.

## 9. Changes, by side

| Where | Change |
|---|---|
| `shared/noise.c/h` | (not needed after all: the UDP code calls the AES-GCM primitive itself, §5) |
| `shared/rmcp.c/h` (new part or `rmcp_udp.c`) | UDP keys (HKDF of the handshake hash), packet seal/open, replay window, U_* encoders/decoders with full length validation; self-tests |
| `mac/server/server.c` | the UDP socket on 5960; the address check; session id → connection; `UDP_WANT` / `UDP_OFFER`; keys kept for the session |
| `mac/server/video.m` | fragmenting, a paced sender (its own thread or dispatch timer), retransmission buffer for unacknowledged frames, the controller of §8 in place of the ack-based room/delay; the TCP path kept for the fallback; new log fields (loss %, retransmissions, delivery rate, one-way queueing) |
| `src/srv_link.c` | the UDP socket (Winsock), keys, seal/open |
| `src/srv_session.c` | a UDP receive thread: reassembly, ordered delivery to the existing decode path, U_FEEDBACK, the gap timer, fallback to TCP; the session's log line with loss and retransmissions |
| `src/main.c` | a setting *Trasporto video*: Automatico (UDP, TCP if it does not pass) / Solo TCP, for comparisons and for networks that block UDP |

Rough size: like step 1b. The client's decoder, renderer and the TCP code stay as they are.

## 10. Security review points (for the final audit)

- New pre-authentication surface: one datagram parser of 17 bytes of header; everything after it
  only after the tag verifies.
- Nonce uniqueness: separate keys per direction and per session; a 64-bit counter never reset,
  retransmissions included; the session ends long before 2^64.
- Replay: the window; the session id; keys derived from the handshake, so an old session's packets
  never verify.
- Redirection and amplification: no reply to unauthenticated packets; video only to the last
  authenticated address.
- Resource limits: at most 8 frames in reassembly per session, sizes bounded as today; a flood of
  bogus packets costs one table lookup each (the session id), no decryption for an unknown id.
- macOS application firewall: remmaccd already accepts TCP; whether a UDP socket asks again must be
  checked at the first build. Windows: the client sends first, the stateful firewall lets the
  replies in; no inbound rule.

## 11. Steps

| Step | Content | Test |
|---|---|---|
| **U0** | explicit-counter Noise, UDP keys, packet seal/open, replay window, all with self-tests on both sides | Windows `build.ps1 -Test`, the Mac's self-test; no behaviour change |
| **U1** | the UDP channel, offer and fallback, video fragments, reassembly, NACK retransmission, keyframe fallback; pacing at a fixed 2 × target and today's delay rule | the user's normal session; loss injected on the Mac with dummynet (`dnctl`/`pfctl`: delay and loss) to see recovery; the log gives loss and retransmissions on the real link |
| **U2** | the controller of §8: delivery rate, one-way queueing delay, probing | the same session; the first picture after a pause and the p90 in the logs, against U1 and *Solo TCP* |
| **U3** | cursor shapes and audio over UDP (audio unreliable: a lost AAC unit is a 21 ms gap); XOR parity for small frames if U1–U2 show losses | a session with audio playing; typing on the real link |

Each step: analysis of the logs with the user before the next; Mac builds in the GUI Terminal; the
user closes remmacc before the Windows build.

## 12. Risks

- **The controller** (§8) is the real risk: it is new code doing what CUBIC does today. Mitigation:
  U1 keeps today's rule and a fixed pacing; *Solo TCP* is one setting away; logs per step.
- **Networks that block UDP** (some offices, hotel Wi-Fi): Tailscale itself falls back to DERP
  over TCP/HTTPS there, and our fallback keeps the video on TCP.
- **Two paths to maintain**: the TCP video path stays and must keep working; the fallback is
  tested on purpose (block UDP 5960 on the Mac with pf, or *Solo TCP*).
- **Reassembly bugs** show as undecodable frames: the decoder already asks for a keyframe.

## 13. Decisions for the user

1. Go with this design (TCP for the session and control, UDP for the media, own rate control,
   fallback), or change its scope.
2. Phase 1 with the video only (recommended), audio and cursor in U3; or all together.
3. The *Trasporto video* setting (Automatico / Solo TCP): visible in the ⋯ menu, or hidden
   (command line only).
4. FEC: only XOR parity for small frames, and only in U3 if losses show (recommended); or never.
5. Start with U0 + U1 in one build, or U0 alone first.

## 14. Implementation (U0 + U1, 2026-12-03)

### The user's answers to §13

1. The design goes ahead as written.
2. The video only; cursor and audio stay on TCP for now.
3. *Trasporto video* is in the ⋯ menu: **Automatico** / **Solo TCP** (registry `VideoTransport`,
   0 / 1), under the image quality, shown when the server is paired.
4. FEC only if losses show in the logs: none in this build.
5. U0 and U1 in one build.

**Apple's server ("compatible" mode).** It stays on TCP, as the user asked to decide on real
compatibility: Apple's Screen Sharing speaks RFB on TCP 5900 only. Its "High Performance" mode
does use UDP, but its protocol is undocumented and it needs Apple silicon at both ends, a Mac as
the client and a fast link, so a Windows client cannot use it. The mode stays for the login window
and when the user turns off *Usa il server remmacc (immagine e input)*; the *Trasporto video*
setting applies to the remmacc server only.

### Wire, as built

| | Over | Message |
|---|---|---|
| 1 | TCP, C→S | `UDP_WANT 1`, only to a server whose ServerInfo.version ≥ `RMCP_LEVEL_UDP` (4), and only with *Automatico* |
| 2 | TCP, S→C | `UDP_OFFER port` (5960); the server's UDP socket is armed with this session's keys |
| 3 | UDP, C→S | `U_HELLO seq` every 200 ms, up to 3 s; the server answers `U_HELLO_ACK seq` (the only answer to a client datagram, and only once it verified) |
| 4 | TCP, C→S | `UDP_READY`: both directions work. No answer in 3 s: `UDP_WANT 0`, the video stays on TCP |
| 5 | TCP, S→C | `UDP_STATE on, frame`: sent by the encoder's thread just before the first frame over UDP (no keyframe needed: `prev` links it to the last TCP frame) |
| 6 | UDP, S→C | `U_VIDEO` fragments, paced; `U_PING` after 500 ms with nothing else sent |
| 7 | UDP, C→S | `U_FEEDBACK`: flags (DONE, DECODED), the last frame decoded (cumulative), its decode time, up to 32 missing ranges (frame, first fragment, count; `count = 0xFFFF`: the whole frame). After each decoded frame, and every 200 ms |
| 8 | TCP, S→C | `UDP_STATE off, frame`: back to TCP, from a keyframe (frames encoded before it are discarded) |

### Timers and limits

| Side | What | Value |
|---|---|---|
| Mac | pacing rate | 2 × target, at least 3 Mbit/s; bucket of 4 packets (no burst after a pause) |
| Mac | queue | 4 MB of fragments; retransmissions first |
| Mac | tail probe | the last fragment of the oldest unacknowledged frame again after max(300 ms, 3 × base RTT) |
| Mac | back to TCP | no feedback for 2 s, or a frame unacknowledged for 3 s |
| Mac | keyframe request over UDP | ignored while a keyframe is already on its way (NACKs recover it); otherwise what is in flight is given up and the queue emptied, so the keyframe does not wait behind it |
| PC | missing tail | NACKed once a later frame has started or 30 ms after the frame's last fragment |
| PC | NACK repeat | max(40 ms, 1.2 × ping RTT), at most 250 ms |
| PC | keyframe request | a frame not decodable for max(400 ms, 3 × RTT); again only after 3 s |
| PC | back to TCP | nothing from the server for 2.5 s → `UDP_WANT 0` |

Once back on TCP, the session stays there; the next connection tries UDP again. Rate control is
U1's: today's delay rule on the cumulative acknowledgements; §8's controller is U2.

### Differences from the design above

- No change to the Noise API (§5); feedback lists ranges, not a bitmap; the keyframe threshold is
  400 ms and a request is not repeated for 3 s (a big keyframe on a slow uplink takes longer than
  1 s, and a second request would throw it away).
- A complete keyframe is decoded even if older frames are still incomplete (§6).
- No FEC (user's answer 4).

### Files

`shared/rmcp.c/h` (keys, seal/open, replay window, U_VIDEO/U_FEEDBACK codecs, the four TCP
messages, self-tests); `mac/server/udp.c/h` (new: socket, receive thread, paced sender),
`server.c` (keys from the handshake, the messages, `video_mx` between the session and the
feedback), `video.m` (fragments, kept frames, cumulative acks, NACKs, probe, way back to TCP),
`sysinfo.m` (level 4), `build.sh`; `src/srv_link.c/h` (the Winsock UDP socket),
`src/srv_session.c/h` (the UDP thread, decoding shared under a lock with the TCP path),
`src/main.c` and `src/resource.h` (the setting).

### Logs to read

- Mac: `udp: listening on port 5960`; `udp: client at …` (after a verified packet only);
  `video: frames over UDP from frame N`; the 5 s video line ends with
  `UDP: x NACK(s), y fragment(s) resent, z probe(s), w discarded` and shows `queue` (time to
  queue a frame) instead of `write`; at the end `udp: N packet(s) sent (… KB, … error(s), …)`.
- PC: `srv: UDP passes (answered in N ms)` or `srv: UDP does not pass …`;
  `srv: the server sends the video over UDP from frame N`; the 5 s line ends with
  `UDP: x frame(s), y NACK(s) for z fragment(s), k keyframe request(s)`.

### Tests to run

1. The Mac build in its GUI Terminal (`sh build.sh` in `mac/server`), with its self-test; a session
   as usual: the logs above, then typing, scrolling, a pause and the first picture after it,
   against *Solo TCP*.
2. macOS firewall: if it is on, check that the first session does not show a new dialog for the
   UDP socket (System Settings › Network › Firewall › Options lists remmacc Server).
3. Losses on purpose, on the Mac (the user types sudo there), e.g. 2 % loss and 30 ms delay on the
   video's way out:
   ```
   sudo dnctl pipe 1 config plr 0.02 delay 30
   echo "dummynet out proto udp from any port 5960 to any pipe 1" | sudo pfctl -a com.apple/remmacc -f -
   sudo pfctl -E
   ```
   and afterwards `sudo pfctl -a com.apple/remmacc -F all`, `sudo dnctl -q flush`, and
   `sudo pfctl -X <token printed by -E>`. The logs should show NACKs and resent fragments, no
   keyframe requests at a few percent.
4. UDP blocked (the fallback): `echo "block drop in quick proto udp to any port 5960" | sudo pfctl
   -a com.apple/remmacc -f -` before connecting: `UDP does not pass`, video on TCP. During a session
   instead: the way back after 2–2.5 s, from a keyframe.
