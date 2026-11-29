# remmacc Server: classic LaunchAgent, command line, schedule (analysis, 2026-11-29)

Status: **decided 2026-11-30** (section 7 overrides sections 4 and 6 where they differ); **implemented** (section 8), not compiled yet: awaiting the Mac build.

User, 2026-11-29: back to a **classic LaunchAgent** (confirmed), and a server "listening on
demand":
1. started at login by the LaunchAgent;
2. started, restarted and stopped by hand from the command line, also over SSH;
3. started and stopped at given times, so that it uses nothing during normal working hours.

## 1. Why the SMAppService agent goes

After every rebuild launchd refused to spawn it: `EX_CONFIG`, `needs LWCR update | has LWCR`
(SERVER_APP.md). SMAppService adds a light-weight code requirement to the job (the SHA256 that
smd hands to launchd); signed with our local certificate (no Team ID) it pins the binary itself,
and the system refreshes it only some time after an update (it worked 33 minutes later, never
within seconds), even with a new bundle version. A Developer ID would most likely avoid it, but
that belongs to the signing phase, and development rebuilds would still hit it.

A plist in `~/Library/LaunchAgents`, loaded with `launchctl bootstrap`, carries no such
requirement: launchd runs whatever binary is at the absolute path. **To be confirmed by the first
rebuild after the change.**

## 2. The classic LaunchAgent

`~/Library/LaunchAgents/it.remmacc.server.plist`, written by the app (never by hand):

| Key | Value | Why |
|---|---|---|
| Program | `/Applications/remmacc Server.app/Contents/MacOS/remmaccd` | absolute: no bundle resolution, no pinning |
| ProgramArguments | `remmaccd --agent` | as today |
| AssociatedBundleIdentifiers | `remmaccd` | Login Items shows "remmacc Server", not a bare binary |
| RunAtLoad | the "start at login" option | |
| KeepAlive | `SuccessfulExit = false` | restarted after a crash, not after a clean stop |
| StartCalendarInterval | the schedule's start times (section 4) | launchd starts it then |
| LimitLoadToSessionType / ProcessType | `Aqua` / `Interactive` | as today |

- **Permissions.** The program is still the app's main executable, so Screen Recording,
  Accessibility, audio and folders stay with "remmacc Server" (same identifier and signature).
  Small risk that macOS asks once more after the switch: to check on the first run.
- **Login Items.** macOS 13+ lists legacy agents too ("Allow in the Background") and notifies once
  ("Background Items Added"). If the user turns it off there, launchd will not load it: the app's
  menu says so.
- **Migration**, once, by the app: unregister the SMAppService agent, remove its plist from the
  bundle (build.sh), write and bootstrap the new one. `uninstall.sh` removes the file.
- **Rebuilds.** Nothing to register again: `build.sh` stops the job, replaces the app and
  `kickstart`s it. If this holds, the fallbacks added today (re-register, "opened by hand") stay
  only as a safety net.

## 3. Command line, also over SSH

The server needs the user's graphical session (ScreenCaptureKit, the input permission, the
windowserver). So the commands **never run the server themselves**: they ask launchd to act on
the job in that session (`gui/<uid>/it.remmacc.server`). Over SSH this works for the same user
while that user is logged in at the Mac; at the login window (after a restart, nobody logged in)
there is no session to run in, and Apple's Screen Sharing remains the way in.

| Command | What it does |
|---|---|
| `remmaccd start` | `launchctl kickstart gui/<uid>/it.remmacc.server`; loads the agent first if it is not loaded |
| `remmaccd stop` | `launchctl kill SIGTERM …`: a clean exit (status 0), so KeepAlive does not restart it; it stays off until the next start (by hand, at the next scheduled time, or at the next login if that option is on) |
| `remmaccd restart` | `launchctl kickstart -k …` |
| `remmaccd status` | as today, plus: running or not (pid), why it is off (stopped, outside its hours), the schedule and the next change |
| `remmaccd schedule …` | show, set, turn off the hours (section 4) |

These are the same `remmaccd` script build.sh leaves in `mac/server`, so over SSH:
`<repo>/mac/server/remmaccd stop`. A link in a folder on the PATH (`~/bin`, or `/usr/local/bin`
with an administrator) makes it `remmaccd stop` from anywhere: optional.

The app's menu gets the same as items: Avvia / Riavvia / Arresta are already partly there
(Esci = stop).

## 4. Hours

launchd can **start** a job at given times (`StartCalendarInterval`: minute, hour, weekday) but
has no key to **stop** one. So:

- **Start times** in the server's own agent (`StartCalendarInterval`).
- **Stop times** in a second, tiny agent, `it.remmacc.server.stop`, whose only job is
  `/bin/launchctl kill SIGTERM gui/<uid>/it.remmacc.server` at those times. No program of ours runs
  for it.
- **The server checks the hours itself when it starts.** At login (RunAtLoad) or after a crash
  (KeepAlive) inside an "off" window it exits at once, cleanly (status 0: launchd leaves it off).
  Without this, a login at 08:45 would start it in the middle of working hours.
- **Sleep.** A start or stop time missed while the Mac slept is carried out on wake (launchd does
  it once).
- **The schedule** is kept in the app's preferences (`~/Library/Preferences/remmaccd.plist`) as a
  list of "off" windows: days of the week and a time range, for example *Mon–Fri 08:30–18:00*.
  Changing it rewrites both agents and loads them again. From the command line:
  `remmaccd schedule off mon-fri 08:30-18:00`, `remmaccd schedule show`, `remmaccd schedule clear`.

**What it saves.** Idle, the server is one process with a menu icon: a few tens of MB of memory,
almost no CPU, one listening port. During its "off" hours there is no process and no open port:
less memory and, above all, nothing listening on the network.

**The client.** Outside the hours the remmacc server does not answer: the client connects through
Apple's Screen Sharing as it does today when the server is missing, and says so in the bar. From
there (or over SSH) `remmaccd start` brings it back.

## 5. Changes

| Where | What |
|---|---|
| app.m | the LaunchAgent written / loaded / removed (instead of SMAppService), the migration, the hours check at start, menu items, the status line ("spento fino alle 18:00") |
| main.m | `start`, `stop`, `restart`, `schedule`, a richer `status` |
| a new small module (agent.m) | writing the two plists, bootstrap / bootout, the schedule's arithmetic (next change, inside a window) |
| build.sh | no plist in the bundle; stop, replace, kickstart |
| uninstall.sh, cleanup.sh | the two plists |
| docs | SERVER_APP.md, README |

Client: no change, except perhaps a clearer note when the server is off by its hours (the server
cannot tell that it is off: a later option).

## 6. Decisions for the user

1. **A client connected at the stop time**: wait until it disconnects, then stop (recommended: a
   remote session is not cut at 08:30), or stop at once.
2. **A manual start inside the "off" hours** (`remmaccd start`, or opening the app): runs until the
   last client disconnects plus 15 minutes, then stops by itself (recommended: really "on
   demand"); or runs until stopped by hand or by the next stop time.
3. **Setting the hours**: command line and the app's preferences only, with the menu showing the
   state (recommended for now); or also a small window in the app to edit them.
4. **The `remmaccd` command on the PATH** (`~/bin` link made by build.sh): yes or no.

## 7. The user's decisions (2026-11-30)

- **No stop times.** The server is stopped by the user (menu bar: Esci, or `remmaccd stop`).
  So there are no "off" windows and the server does not check any hours when it starts.
- **Only start times**, set **in the app's menu**: at most **4** times, hour and minute, every
  day. At a start time, a server already running is left as it is.
- **The command line**: `remmaccd start | stop | restart | status` (the hours are set in the app).
- **`remmaccd` on the PATH** through **`~/.local/bin`** (the user: a common place, already on
  their PATH).
- "Client + 15 minutes" was chosen for a manual start inside an off window; with no off windows
  this no longer applies as asked: **open question** (an idle stop for a server started by a
  start time?).

### Design that follows

- **Two agents** in `~/Library/LaunchAgents`, both written by the app (or by `remmaccd`), never by
  hand. A new label, so that no stale record of the SMAppService agent (`it.remmacc.server`) can
  get in the way:
  - `it.remmacc.server.agent`: the server. `Program` = the app's executable (absolute path),
    `--agent`, `RunAtLoad` = "Avvia al login", `KeepAlive {SuccessfulExit = false}` (a crash is
    restarted, Esci / stop is not), Aqua, Interactive.
  - `it.remmacc.server.start`: present only with start times. `StartCalendarInterval` with the
    times; its program is `/bin/launchctl kickstart gui/<uid>/it.remmacc.server.agent`, which does
    nothing to a job already running. Changing the times reloads only this one: the running
    server and its sessions are not touched.
- Changing "Avvia al login" only rewrites the server agent's file: `RunAtLoad` matters at load
  (the next login), so nothing is reloaded and nothing restarts.
- **Opening the app by hand** hands over to the server agent (`kickstart`, then a check that the
  server appeared); if the agent is not loaded it is written and loaded first; if it still does
  not start, the app runs the server itself (as today).
- **Migration**: `build.sh` turns the SMAppService agent off with the old app's own
  `remmaccd unregister` before replacing it, and boots out the old label. The bundle no longer
  carries `Contents/Library/LaunchAgents`.
- `remmaccd stop` sends SIGTERM to every running server of the user (launchd's or one opened by
  hand); a clean exit, so nothing restarts it.

## 8. As implemented (2026-11-30)

- `agent.m`: the settings (`StartAtLogin`, default on; `StartTimes`, minutes after midnight) in
  the app's preferences; the two plists written only when their content changes; the start agent
  booted out and loaded again only when its times change; `rd_server_pids` finds the running
  servers (process name `remmaccd`, this user, and arguments none / `--agent` / `run` / `-psn…`,
  read with `KERN_PROCARGS2`), so a `remmaccd <command>` never counts as a server.
- `app.m`: opened by hand it boots out the old SMAppService label if launchd still has it, writes
  and loads the agent, `kickstart`s it and waits 4 s for its server, else runs the server itself.
  Menu: "Avvia al login" (a tick; only the file changes, nothing restarts), "Orari di avvio: …"
  with a submenu (each time with "Rimuovi", "Aggiungi un orario…" with an hour-and-minute picker,
  at most 4), and "Avvio automatico non attivo in macOS…" when launchd has not loaded the agent
  (it opens Login Items).
- `main.m`: `start` (loads the agent if needed, `kickstart`, waits for the server and the port),
  `stop` (SIGTERM to each running server, waits for them to end), `restart`, a fuller `status`,
  `forget` restarts through `stop` + `start`, `unregister` removes both agents (and the old one).
- `build.sh`: no plist in the bundle; once, the old SMAppService agent is turned off by the
  installed old app (`unregister`, which still has its plist) and booted out; the running server
  is stopped with SIGTERM (its agent stays loaded); the `remmaccd` script also goes to
  `~/.local/bin`; the app is opened and the start line awaited (20 s).
- `uninstall.sh`: both agents, `~/.local/bin/remmaccd`; with `--purge` also the settings.
  `cleanup.sh`: the new labels.

**To check on the first build:** the log says "agents: server agent loaded" and "remmacc Server
started (login agent)"; a second build right after it starts the agent again (no EX_CONFIG);
`remmaccd stop` / `start` over SSH; a start time two minutes ahead starts a stopped server; the
permissions are still granted. A stale "remmaccd" entry may remain in Login Items from the
SMAppService agent: it can be switched off there.
