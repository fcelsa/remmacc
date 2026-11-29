#!/bin/sh
# Removes remmacc Server from this Mac. It works even if the app is missing or broken.
#
#   sh uninstall.sh           stops the server, removes its login agent and the app; the keychain
#                             items (server key, paired clients) and the log stay, so a reinstall
#                             keeps the pairing
#   sh uninstall.sh --purge   also deletes the keychain items of service it.remmacc.remmaccd, the
#                             log and the app's permissions (tccutil): the server gets a new identity
#                             at its next start and every client must pair again
#
# Never touched: the code-signing identity "remmacc local" (keep it, it is what makes rebuilds
# recognisable), this folder.
# Run it in a Terminal of the Mac's own session: over SSH the login keychain is locked.
LABEL="it.remmacc.remmaccd"          # keychain service
AGENT="it.remmacc.server"           # the login agent
APP="/Applications/remmacc Server.app"
EXE="$APP/Contents/MacOS/remmaccd"
OLD_PLIST="$HOME/Library/LaunchAgents/$LABEL.plist"
LOG="$HOME/Library/Logs/remmaccd.log"
UIDN="$(id -u)"

PURGE=0
case "$1" in
    "") ;;
    --purge) PURGE=1 ;;
    *) echo "usage: sh uninstall.sh [--purge]" >&2; exit 2 ;;
esac

if [ "$PURGE" = 1 ] && [ -n "$SSH_CONNECTION" ]; then
    echo "ERROR: --purge over SSH: the login keychain is locked here and macOS cannot ask." >&2
    echo "  Run it in a Terminal of the Mac's own session (for example through remmacc)." >&2
    exit 1
fi

if [ "$PURGE" = 1 ]; then
    echo "This deletes the server key and every paired client of remmacc Server from the login keychain,"
    echo "the log $LOG and the app's permissions."
    echo "Every remmacc client will have to pair again. Type yes to go on:"
    read -r answer
    [ "$answer" = "yes" ] || { echo "Nothing done."; exit 1; }
fi

# 1. The login agent (registered by the app with SMAppService), then the app itself.
if [ -x "$EXE" ]; then
    "$EXE" unregister || true
fi
launchctl bootout "gui/$UIDN/$AGENT" 2>/dev/null && echo "server stopped" || true
launchctl bootout "gui/$UIDN/$LABEL" 2>/dev/null || true          # the label used before the app
pkill -TERM -x -u "$UIDN" remmaccd 2>/dev/null || true
# The LaunchAgent of the bare binary used before the app (build.sh removes it too).
if [ -f "$OLD_PLIST" ]; then
    rm -f "$OLD_PLIST" && echo "removed $OLD_PLIST"
fi
if [ "$PURGE" = 1 ]; then
    # The app's permissions, service by service and before the app goes: tccutil finds the
    # identifier through LaunchServices and answers "No such bundle identifier" (-10814) once the
    # app is gone (seen 2026-11-29, "tccutil reset All" after the removal did nothing).
    for s in ScreenCapture Accessibility PostEvent ListenEvent AudioCapture SystemPolicyDesktopFolder \
             SystemPolicyDocumentsFolder SystemPolicyDownloadsFolder SystemPolicyRemovableVolumes \
             SystemPolicyNetworkVolumes SystemPolicyAllFiles AppleEvents; do
        tccutil reset "$s" remmaccd >/dev/null 2>&1 && echo "permission $s of remmaccd reset"
    done
fi
if [ -d "$APP" ]; then
    /System/Library/Frameworks/CoreServices.framework/Frameworks/LaunchServices.framework/Support/lsregister -u "$APP" >/dev/null 2>&1 || true
    rm -rf "$APP" && echo "removed $APP"
fi
rm -f "$(dirname "$0")/remmaccd"

if [ "$PURGE" = 1 ]; then
    # 2. Keychain: delete-generic-password removes one matching item per call.
    n=0
    while [ $n -lt 100 ] && security delete-generic-password -s "$LABEL" >/dev/null 2>&1; do
        n=$((n + 1))
    done
    echo "keychain: $n item(s) of service $LABEL deleted"
    if security find-generic-password -s "$LABEL" >/dev/null 2>&1; then
        echo "WARNING: some items are still there (a refused prompt?). Delete them in Keychain Access:"
        echo "  search \"$LABEL\", select the items, Delete."
    fi
    # 3. The log (the permissions were reset above, while the app was still there).
    rm -f "$LOG" && echo "removed $LOG"
fi

echo
echo "Left to do by hand, if you want a completely clean Mac:"
echo "  - System Settings > Privacy & Security: any leftover \"remmaccd\" or \"server\" entry, '-'"
echo "  - this repository folder, if you no longer need it"
if [ "$PURGE" = 1 ]; then
    echo "  - in remmacc on Windows: menu ... > \"Dimentica il server remmacc\" (or simply pair again)"
fi
