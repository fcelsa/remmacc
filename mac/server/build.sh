#!/bin/sh
# Builds "remmacc Server.app", signs it with the local code-signing identity "remmacc local" (or
# $REMMACC_SIGN) and installs it in /Applications, then (re)starts it. Run it in a Terminal of the
# Mac's own session (RustDesk, or remmacc): over SSH the login keychain is locked.
#
# Why an app (2026-11-29): macOS gives its permissions (Screen Recording, Accessibility, System Audio
# Recording, folders) to an app by its bundle identifier and signature, and keeps them across
# rebuilds signed with the same certificate. A bare binary with an embedded Info.plist was seen as
# its folder ("server") and asked again at every connection.
#
# Only one copy of the app may exist on the Mac: it is assembled in obj/stage.noindex (Spotlight and
# LaunchServices skip it), moved to /Applications, and the staging copy is removed.
#
# An ad-hoc signature changes with every build: the keychain then refuses the server its own key and
# every permission must be granted again (2026-11-26). So without the identity the build stops,
# unless REMMACC_ADHOC=1 is set on purpose (a throwaway test build).
set -e
cd "$(dirname "$0")"
APP="remmacc Server"
DEST="/Applications/$APP.app"
LABEL="it.remmacc.server.agent"     # the server's LaunchAgent, written by the app (RD_AGENT_LABEL)
SMAPP_LABEL="it.remmacc.server"     # the SMAppService agent of 2026-11-29 (RD_OLD_AGENT_LABEL)
OLD_LABEL="it.remmacc.remmaccd"     # the LaunchAgent of the bare binary, before the app
STAGE="obj/stage.noindex"
BUNDLE="$STAGE/$APP.app"
IDENT="${REMMACC_SIGN:-remmacc local}"
UIDN="$(id -u)"
LSREGISTER=/System/Library/Frameworks/CoreServices.framework/Frameworks/LaunchServices.framework/Support/lsregister

if ! security find-identity -p codesigning | grep -q "\"$IDENT\""; then
    if [ "$REMMACC_ADHOC" != "1" ]; then
        echo "ERROR: code-signing identity \"$IDENT\" not found in the keychain." >&2
        echo "  Create it once (docs/SERVER_STEP1.md, first run, step 1), or run this script in a Terminal" >&2
        echo "  of the Mac's own session: over SSH the login keychain may be locked." >&2
        echo "  REMMACC_ADHOC=1 sh build.sh builds with an ad-hoc signature (the keychain key and the" >&2
        echo "  permissions will not be recognised by the next build)." >&2
        exit 1
    fi
    ADHOC=1
fi
if [ ! -w /Applications ]; then
    echo "ERROR: /Applications is not writable by this user (an administrator account is needed)." >&2
    exit 1
fi

# 1. Compile and link.
mkdir -p obj
CFLAGS="-O2 -Wall -Wextra -Wno-unused-parameter -mmacosx-version-min=13.0 -I../../shared -I."
clang $CFLAGS -c ../../shared/noise.c -o obj/noise.o
clang $CFLAGS -c ../../shared/noise_test.c -o obj/noise_test.o
clang $CFLAGS -c ../../shared/rmcp.c -o obj/rmcp.o
clang $CFLAGS -c server.c -o obj/server.o
clang $CFLAGS -fobjc-arc -c store.m -o obj/store.o
clang $CFLAGS -fobjc-arc -c sysinfo.m -o obj/sysinfo.o
clang $CFLAGS -fobjc-arc -c video.m -o obj/video.o
clang $CFLAGS -fobjc-arc -c input.m -o obj/input.o
clang $CFLAGS -c files.c -o obj/files.o
clang $CFLAGS -c udp.c -o obj/udp.o
clang $CFLAGS -fobjc-arc -c trash.m -o obj/trash.o
clang $CFLAGS -fobjc-arc -c agent.m -o obj/agent.o
clang $CFLAGS -fobjc-arc -c clip.m -o obj/clip.o
clang $CFLAGS -fobjc-arc -c audio.m -o obj/audio.o
clang $CFLAGS -fobjc-arc -c app.m -o obj/app.o
clang $CFLAGS -fobjc-arc -c main.m -o obj/main.o
swiftc -O -parse-as-library crypto.swift obj/noise.o obj/noise_test.o obj/rmcp.o obj/server.o obj/store.o \
    obj/sysinfo.o obj/video.o obj/input.o obj/files.o obj/udp.o obj/trash.o obj/agent.o obj/clip.o obj/audio.o obj/app.o obj/main.o -o obj/remmaccd \
    -framework Foundation -framework AppKit -framework Security -framework CoreGraphics -framework SystemConfiguration \
    -framework ScreenCaptureKit -framework VideoToolbox -framework CoreMedia -framework CoreVideo -framework IOKit \
    -framework CoreAudio -framework AudioToolbox -framework ServiceManagement -framework ApplicationServices

# Tested here, outside any bundle: running it from inside the staging copy would make LaunchServices
# register that copy, and System Settings then showed the app as a folder (2026-11-29).
obj/remmaccd selftest

# 2. The bundle. The icon is made once on the Mac (sh mkicon.sh) and committed.
if [ ! -f AppIcon.icns ]; then
    echo "ERROR: AppIcon.icns is missing: run sh mkicon.sh once, then commit AppIcon.icns." >&2
    exit 1
fi
rm -rf "$STAGE"
mkdir -p "$BUNDLE/Contents/MacOS" "$BUNDLE/Contents/Resources"
cp obj/remmaccd "$BUNDLE/Contents/MacOS/remmaccd"
cp Info.plist "$BUNDLE/Contents/Info.plist"
# Every build has its own bundle version (date and time; the About box shows it). No LaunchAgent in
# the bundle any more: the SMAppService agent was pinned to the binary it was registered with and
# could not be spawned after a rebuild (EX_CONFIG, "needs LWCR update", 2026-11-29). The app writes
# a classic one in ~/Library/LaunchAgents (agent.m, docs/SERVER_SCHEDULE.md).
plutil -replace CFBundleVersion -string "$(date +%Y%m%d%H%M%S)" "$BUNDLE/Contents/Info.plist"
cp AppIcon.icns "$BUNDLE/Contents/Resources/AppIcon.icns"
printf 'APPL????' > "$BUNDLE/Contents/PkgInfo"
plutil -lint "$BUNDLE/Contents/Info.plist" >/dev/null

if [ -n "$ADHOC" ]; then
    codesign -f -s - -i remmaccd "$BUNDLE"
    echo "OK: $APP.app (AD-HOC signature, on purpose: REMMACC_ADHOC=1)"
else
    codesign -f -s "$IDENT" -i remmaccd "$BUNDLE"
    echo "OK: $APP.app signed with \"$IDENT\""
fi
codesign --verify --strict "$BUNDLE"
# The designated requirement is what the keychain and the permissions recognise: it must stay the
# same from one build to the next.
codesign -d -r- "$BUNDLE" 2>&1 | sed -n 's/^designated => /requirement: /p'

# 3. The old label: the LaunchAgent file of the bare binary, and the agent of the first app build
# (2026-11-29 09:28), which used the same label and which macOS kept calling "enabled".
OLD_PLIST="$HOME/Library/LaunchAgents/$OLD_LABEL.plist"
MIGRATED=
if [ -f "$OLD_PLIST" ] || launchctl print "gui/$UIDN/$OLD_LABEL" >/dev/null 2>&1; then
    launchctl bootout "gui/$UIDN/$OLD_LABEL" 2>/dev/null || true
    for i in 1 2 3 4 5 6 7 8 9 10; do
        launchctl print "gui/$UIDN/$OLD_LABEL" >/dev/null 2>&1 || break
        sleep 1
    done
    if [ -f "$OLD_PLIST" ]; then
        rm -f "$OLD_PLIST"
        echo "removed the old LaunchAgent ($OLD_PLIST)"
        MIGRATED=1
    fi
fi

# 4. The SMAppService agent of 2026-11-29, once: turned off by the installed (old) app itself, which
# still has its plist (SMAppService needs it to unregister), then taken out of launchd.
if launchctl print "gui/$UIDN/$SMAPP_LABEL" >/dev/null 2>&1; then
    if [ -x "$DEST/Contents/MacOS/remmaccd" ]; then
        "$DEST/Contents/MacOS/remmaccd" unregister || true
    fi
    launchctl bootout "gui/$UIDN/$SMAPP_LABEL" 2>/dev/null || true
    for i in 1 2 3 4 5 6 7 8 9 10; do
        launchctl print "gui/$UIDN/$SMAPP_LABEL" >/dev/null 2>&1 || break
        sleep 1
    done
    echo "the old login agent ($SMAPP_LABEL) is off: the app now uses ~/Library/LaunchAgents/$LABEL.plist"
fi

# 5. Stop the running server. SIGTERM is a clean exit: launchd does not restart it. Its LaunchAgent
# stays loaded: it names the executable by its path, so the new app simply takes its place.
if pgrep -x -u "$UIDN" remmaccd >/dev/null 2>&1; then
    pkill -TERM -x -u "$UIDN" remmaccd || true
    for i in 1 2 3 4 5 6 7 8 9 10; do
        pgrep -x -u "$UIDN" remmaccd >/dev/null 2>&1 || break
        sleep 1
    done
    if pgrep -x -u "$UIDN" remmaccd >/dev/null 2>&1; then
        echo "ERROR: remmacc Server is still running: quit it from its menu (Esci) and run build.sh again." >&2
        exit 1
    fi
    echo "stopped the running server"
fi

# 6. Install: one copy only, in /Applications.
rm -rf "$DEST"
ditto "$BUNDLE" "$DEST"
rm -rf "$STAGE"
echo "installed: $DEST"

# 7. LaunchServices must know this copy only. Before the app, the binary with its embedded
# Info.plist made macOS take this source folder for an app with the same identifier; the staging
# copy of the first app build was registered too. System Settings then drew "remmacc Server" as a
# folder (2026-11-29). Unregister both, register the installed app.
"$LSREGISTER" -u "$PWD" >/dev/null 2>&1 || true
"$LSREGISTER" -u "$PWD/$BUNDLE" >/dev/null 2>&1 || true
"$LSREGISTER" -f -R "$DEST"
OTHERS=$(mdfind "kMDItemCFBundleIdentifier == 'remmaccd'" 2>/dev/null | grep -v "^$DEST\$" || true)
if [ -n "$OTHERS" ]; then
    echo "NOTE: other copies with the identifier remmaccd are known to Spotlight (remove them):"
    echo "$OTHERS" | sed 's/^/  /'
fi

# 8. A small script for the Terminal commands (start, stop, restart, status, pair, forget...), here
# and in ~/.local/bin (the user, 2026-11-30: a common place, already on their PATH), so that over
# SSH `remmaccd stop` works from anywhere.
rm -f remmaccd
cat > remmaccd <<EOF
#!/bin/sh
# Terminal commands of remmacc Server (written by build.sh):
#   remmaccd start | stop | restart | status | pair | forget | selftest
exec "$DEST/Contents/MacOS/remmaccd" "\$@"
EOF
chmod +x remmaccd
mkdir -p "$HOME/.local/bin"
cp remmaccd "$HOME/.local/bin/remmaccd"
case ":$PATH:" in
    *":$HOME/.local/bin:"*) echo "command: remmaccd (in ~/.local/bin)" ;;
    *) echo "command: ~/.local/bin/remmaccd (~/.local/bin is not on this shell's PATH)" ;;
esac

# 9. Start it by opening the app: it writes and loads its LaunchAgent when needed, hands the server
# over to it, checks that it really started, and otherwise runs it itself.
LOGF="$HOME/Library/Logs/remmaccd.log"
SEEN=$( [ -f "$LOGF" ] && wc -l < "$LOGF" || echo 0 )
open "$DEST"
STARTED=
for i in $(seq 1 20); do       # the app hands over to its agent (4 s at most), or runs the server itself
    sleep 1
    LINE=$( [ -f "$LOGF" ] && tail -n +"$((SEEN + 1))" "$LOGF" | grep "remmacc Server started (" | tail -1 )
    if [ -n "$LINE" ]; then STARTED="$LINE"; break; fi
done
if [ -n "$STARTED" ]; then
    echo "running: ${STARTED#* * }"
else
    echo "ERROR: the server did not start within 20 s: see $LOGF" >&2
fi
echo "The icon is in the menu bar. Log: ~/Library/Logs/remmaccd.log"
if [ -n "$MIGRATED" ]; then
    echo
    echo "First install as an app. In System Settings > Privacy & Security, remove the old entries"
    echo "\"remmaccd\" and \"server\" (select, '-') from Screen & System Audio Recording and Accessibility;"
    echo "macOS then asks again for \"remmacc Server\", once."
fi
