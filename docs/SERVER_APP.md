# remmacc Server.app: the server as a menu bar app (2026-11-29; first test 09:28, fixes awaiting a retest)

The server stops being a bare binary started by a file in `~/Library/LaunchAgents` and becomes a real macOS app, **remmacc Server.app**, installed in /Applications. Backup of the sources before this change: `..\remmacc_backup_20261129_pre_app`.

## Why

- Step 3 embedded an Info.plist in the bare binary (`__TEXT,__info_plist`), for the text of the System Audio Recording request.
- From then on macOS took the folder holding the binary for the app: the requests named "server" (the folder's name). The permission the user granted, "remmaccd", was not the one macOS then checked.
- Screen Recording was refused at every connection, the request came back every time, and every rebuild lost it again (live, 2026-11-28 23:40 and 2026-11-29 08:34–08:41).
- The designated requirement did not change, so `build.sh` could not reveal any of this.
- An app bundle is what macOS expects. It keeps the permissions by bundle identifier and signature, so they survive rebuilds signed with the same certificate.

## Decisions (user, 2026-11-29)

- **Location:** `/Applications/remmacc Server.app`, installed by `build.sh`.
- **Name:** "remmacc Server". The bundle identifier stays `remmaccd`: it is the signing identifier, so the designated requirement does not change, and the keychain keeps recognising the server key and the paired PC.
- **Start:** a login agent with restart, registered by the app itself (SMAppService), with an on/off switch in its menu.
  - It starts at login, and launchd restarts it after a crash but not after **Esci**.
  - Nothing goes into `~/Library/LaunchAgents` any more; macOS lists it in System Settings > General > Login Items.
- **Look:**
  - only an icon in the menu bar, never in the Dock (`LSUIElement`);
  - an app icon in the same design as the Windows client's (dark tile, monitor in the accent colour, white ⌘);
  - the menu bar glyph is the monitor with ⌘, filled while a PC uses the server.
- **Menu**, as proposed:
  - the state: listening, or "Collegato: PC (address)" with what is in use (video, keyboard and mouse, audio, clipboard) and any file transfer;
  - **Permessi**: Registrazione schermo ✓/✗ and Accessibilità ✓/✗ (each opens its page of System Settings), and Audio di sistema (macOS has no way to read that one, so it only opens the page);
  - **Abbina un nuovo PC…**: a window with the one-time string and **Copia e chiudi**;
  - **PC abbinati** ▸ name ▸ **Dimentica…**;
  - **Disconnetti il PC** (during a session);
  - **Avvia al login**, **Apri il log**, **Informazioni su remmacc Server** (version, port, server key fingerprint, paired PCs), **Esci**.

## First test (2026-11-29 09:28–09:40) and fixes

**What worked.** With the permissions granted: HEVC video, input through the server, the clipboard both ways (the first Mac → PC text through the server, 09:39) and the audio start.

**What did not.**
- **The login agent never started.** At the first opening, SMAppService already said "enabled" for the label `it.remmacc.remmaccd`, which the removed LaunchAgent file had used. launchd did not know the service ("Could not find service"). Every start was "opened by hand", and the menu's tick did not match reality.
- **Granting the permissions was laborious.** Four starts between 09:35 and 09:37 have neither "Esci" nor SIGTERM in the log: macOS's "Quit & Reopen" after each change in System Settings.
- **The app showed as a folder** in the permission lists. LaunchServices most likely still knew two other "apps" with the identifier `remmaccd`:
  - the source folder `mac/server`, taken for an app since step 3 embedded an Info.plist in the binary;
  - the staging copy, registered when `selftest` ran from inside it.

**Fixes (user's go-ahead, 2026-11-29).**
1. **The login agent:**
   - a new launchd label, `it.remmacc.server` (`RD_AGENT_LABEL`); the keychain service stays `it.remmacc.remmaccd`;
   - "on" now means registered **and** known to launchd (`launchctl print`). A stale registration is made again, and the app hands over only once launchd has the agent;
   - the menu shows the real state ("non attivo: clic per riattivarlo" otherwise).
2. **LaunchServices.** `build.sh` runs `selftest` on the bare `obj/remmaccd`, unregisters the source folder and the staging copy, registers only `/Applications/remmacc Server.app`, and lists any other copy Spotlight knows.
3. **The icon is made once, on the Mac** (user, 2026-11-29). `sh mkicon.sh` compiles `mkicon.m` (AppKit, the macOS icon grid), makes `AppIcon.icns` with `iconutil`, and the result is committed. `build.sh` only copies it, and stops with a message if it is missing. A first version drawn on Windows (`tools/mkicns.c`) was dropped at the user's request.
4. **Configura i permessi…**
   - A window that lists Screen Recording, Accessibility and System Audio, with their state read every second.
   - Each has a button. The first click makes macOS show its own request (CGRequestScreenCaptureAccess, AXIsProcessTrustedWithOptions); later clicks open the System Settings page.
   - For the audio, which cannot be read, the button starts the capture for two seconds (the Mac keeps playing), and that is what makes macOS ask.
   - The window opens by itself at start while Screen Recording or Accessibility is missing, so a "Quit & Reopen" brings it back.
- **Checked:** the "display 0" that the client asked for at 09:34 means "the main display" in the protocol (`rmcp.h`). It is not a bug.

## How it works

- **The bundle.** `build.sh` assembles it in `obj/stage.noindex`, signs it and moves it to /Applications, then registers that copy with LaunchServices. It contains:
  - `Contents/MacOS/remmaccd`;
  - `Info.plist` (the identifier, the name, the version, the audio request text);
  - `Resources/AppIcon.icns` (committed, made once by `mkicon.sh`);
  - `Library/LaunchAgents/it.remmacc.server.plist` (`agent.plist`).
- **Start-up** (`app.m`):
  - Started by the agent (`--agent`): it waits up to 8 s for an instance that is handing over, then runs.
  - Opened by hand (Finder, `open`):
    - if the agent is on, it starts the agent and quits;
    - the very first time, it turns the agent on (the default) and hands over to it;
    - if the user turned it off, it runs until **Esci**.
  - A second instance quits.
  - The server thread waits up to 15 s for the port, in case the previous instance is still closing.
- **Stopping.** SIGTERM is a clean exit (status 0), so launchd does not restart the agent. launchd sends it when the agent is turned off.
- **Updating (fix of 2026-11-29 22:46).** After a `build.sh` that stopped the agent with SIGTERM, replaced the app and kickstarted the agent, launchd kept the job but could no longer spawn it: `last exit code = 78: EX_CONFIG`, `job state = spawn failed`, a new attempt every 10 s, while SMAppService still said "enabled". The app opened by hand trusted `kickstart` and quit, so nothing ran. Now:
  - `build.sh` takes the agent out of launchd (`bootout`) **before** replacing the app, then opens the app and waits (20 s at most) for "remmacc Server started" in the log;
  - the app, opened by hand, waits up to 4 s for the agent's server to appear after `kickstart`; if it does not, it boots the job out, unregisters and registers the agent again, waits again, and otherwise runs the server itself. Opening the app always ends with a server running.
  - By hand, on a Mac in that state: `launchctl bootout gui/$(id -u)/it.remmacc.server`, then open the app.
- **The real cause (23:27, second rebuild).** Registering again right after the install failed too, while the same steps had worked at 23:19, half an hour after the install. `launchctl print` shows the job with `has LWCR | needs LWCR update` and `parent bundle version = 4`; launchd's importer saw a `SHA256` key. SMAppService ties the agent to a light-weight code requirement of the registered executable; without a Team ID (our local certificate) it pins the binary itself, and the system did not take the rebuilt app, with the same bundle version, for an update. So:
  - `build.sh` gives every build its own `CFBundleVersion` (date and time; the About box shows it), so a rebuilt app is an update for the system;
  - the app registers the agent again up to three times, 2 s apart, before running the server itself; `build.sh` waits up to 45 s for the start line.
  - Not verifiable on Windows: to be confirmed by the next rebuild (the log must say "started (login agent)").
  - **It was not enough** (23:45, the bundle version changed and three re-registrations: still `needs LWCR update`). The user chose to go back to a **classic LaunchAgent** (2026-11-30): see SERVER_SCHEDULE.md. The SMAppService agent, the plist in the bundle and the re-registration code are gone.
- **The log.** The app opens `~/Library/Logs/remmaccd.log` itself, because launchd paths inside a bundle cannot name the home folder.
- **The server's part** (`server.c`):
  - a status for the menu, updated by the session, the video, the input, the clipboard, the audio thread and the file transfers;
  - **Disconnetti il PC** closes the session and the file transfers, and refuses new connections for 60 s, since the client would otherwise reconnect within seconds;
  - **Dimentica** removes one client from memory and the keychain and closes its connections;
  - the client's name from its Hello is kept as the keychain item's comment, written on a separate thread because the keychain may ask.
- **Terminal commands**, through the `remmaccd` script that `build.sh` leaves in `mac/server`: `status`, `pair`, `forget`, `selftest` and `unregister`. `install` and `uninstall` are gone: `sh build.sh` installs and `sh uninstall.sh` removes.
- **The old installation.** `build.sh` removes the old LaunchAgent the first time (bootout, then the plist), and replaces the old bare binary with the script.

## What changes for the user

- Permissions have to be granted **once more**, to "remmacc Server": Screen & System Audio Recording, Accessibility, folders. Remove the old "remmaccd" and "server" entries first.
- The keychain should not ask, because the requirement is the same. If it does, answer **Consenti sempre**.
- Pairing can be done from the menu (or `./remmaccd pair` as before).
- **Disconnetti il PC** only cuts the remmacc server. Screen Sharing is Apple's service: it is stopped from the Mac's own Screen Sharing menu or settings.

## Clean state, then a fresh install (user, 2026-11-29)

After the build of the fixes, macOS still tied the permissions to the old binary's folder. The user's call: uninstall, remove every old trace surgically, start again from a clean state. Otherwise fixes risk being useless or regressive. The sources come from the GitHub repository from now on.

1. On the Mac, in the Terminal of the graphical session (RustDesk), get the sources next to the old folder:
   `cd ~ && git clone https://github.com/fcelsa/remmacc.git remmacc-new`
2. Inventory, which changes nothing: `sh ~/remmacc-new/mac/server/cleanup.sh`. Send the output: we look at it together before removing anything.
3. Removal (the keychain stays, so no new pairing): `sh ~/remmacc-new/mac/server/cleanup.sh --apply`. Then by hand, as it says:
   - remove any "remmaccd", "server" or "remmacc Server" entry from Screen & System Audio Recording and from Accessibility;
   - turn off any leftover in Login Items.
4. Inventory again: everything should say none / not loaded.
5. The repository gets its own place on the Mac (user, 2026-11-29): a folder on a data volume, written `<repo>` here. The old folders go:
   - `rm -rf ~/remmacc ~/remmacc-new`, then `git clone https://github.com/fcelsa/remmacc.git <repo>`;
   - the volume must be APFS or Mac OS Extended (`diskutil info <volume> | grep Personality`). On exFAT, macOS keeps `._` files beside every file, and codesign refuses a bundle that holds them.
6. The icon, once, made and committed on the Mac:
   - `cd <repo>/mac/server && sh mkicon.sh`, and look at it with `qlmanage -p AppIcon.icns`;
   - the author, in this repository only: `git config user.name fcelsa` and `git config user.email 4340190+fcelsa@users.noreply.github.com`;
   - `git add AppIcon.icns && git commit -m "Server app icon, made by mkicon.sh" && git push`. The GitHub sign-in on the Mac is the user's (`gh auth login`, or a token typed in the Terminal, never in chat);
   - the PC then pulls it.
7. `sh build.sh`:
   - the `requirement:` line must be the same as before, and `selftest` must print `ok`;
   - the log should say "app opened: login agent on, handing over to it", then "remmacc Server started (login agent)".
8. **Configura i permessi…** opens by itself. Grant the permissions one by one, and accept "Quit & Reopen" where macOS asks.
9. Check:
   - the permission lists show the app's icon;
   - **Avvia al login** is ticked;
   - several connections from Windows bring no new permission request;
   - a second `sh build.sh` keeps the permissions.
10. Copy `~/Library/Logs/remmaccd.log` to `build\remmaccd.log`.
- **Rollback:** the previous sources are in the backup folder. `sh uninstall.sh` removes the app (the keychain stays); the old installation needs the old `build.sh` and `remmaccd install`.

## Not verified here, and risks

- `app.m`, `main.m` and `store.m` are Objective-C and cannot be compiled on Windows. `server.c` was syntax-checked with stub POSIX headers, and its audio block was tested on Windows.
- **Not confirmed on the Mac:**
  - the folder icon: the cause above is the most likely, but it is still to be confirmed;
  - an old Login Items entry left by the first build, which only the user can turn off.
- **SMAppService with a self-signed certificate.** It should work for a local app, but if macOS refuses to register the agent, the app runs by itself (without restart after a crash) and says so in its log and its menu.
- **The keychain.** The requirement is the same, but the first read by the bundled app could still ask once.
- **The shape of the icons** was designed in code and has not been seen yet.
