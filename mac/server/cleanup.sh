#!/bin/sh
# Every trace of remmacc Server (and of the bare remmaccd binary before it) on this Mac: listed, then,
# on request, removed. To go back to a clean state before a fresh install (2026-11-29: macOS kept
# pairing the permissions with the folder of the old binary).
#
#   sh cleanup.sh                     lists what there is; changes nothing
#   sh cleanup.sh --apply             removes it all, except the keychain items (server key and
#                                     paired clients: the PC reconnects without pairing again)
#   sh cleanup.sh --apply --keychain  removes the keychain items too (the PC must pair again)
#
# Never touched: the code-signing identity "remmacc local", the log (renamed to .old with --apply).
# The old working folder is $HOME/remmacc unless REMMACC_OLD_DIR says otherwise; only its build
# products (mac/server/remmaccd, remmaccd.pre3, mac/server/obj) are removed, never the sources.
# Run it in a Terminal of the Mac's own session (RustDesk): over SSH the keychain is locked.

APPLY=0
KEYCHAIN=0
for a in "$@"; do
    case "$a" in
        --apply) APPLY=1 ;;
        --keychain) KEYCHAIN=1 ;;
        *) echo "usage: sh cleanup.sh [--apply [--keychain]]" >&2; exit 2 ;;
    esac
done
if [ "$KEYCHAIN" = 1 ] && [ "$APPLY" = 0 ]; then
    echo "--keychain goes with --apply" >&2
    exit 2
fi

BID="remmaccd"                                    # the bundle identifier and signing identifier
KC_SERVICE="it.remmacc.remmaccd"                  # keychain service
LABELS="it.remmacc.remmaccd it.remmacc.server it.remmacc.server.agent it.remmacc.server.start"    # launchd labels, old and new
OLD_DIR="${REMMACC_OLD_DIR:-$HOME/remmacc}"
LOG="$HOME/Library/Logs/remmaccd.log"
UIDN="$(id -u)"
LSREGISTER=/System/Library/Frameworks/CoreServices.framework/Frameworks/LaunchServices.framework/Support/lsregister
TMP="$(mktemp -d "${TMPDIR:-/tmp}/remmacc-cleanup.XXXXXX")"
trap 'rm -rf "$TMP"' EXIT

section() { echo; echo "== $1"; }

# ---------- inventory ----------

section "App bundles with identifier $BID"
{
    mdfind "kMDItemCFBundleIdentifier == '$BID'" 2>/dev/null
    for d in /Applications "$HOME/Applications"; do
        for app in "$d"/remmacc*.app; do [ -d "$app" ] && echo "$app"; done
    done
} | sort -u > "$TMP/apps"
if [ -s "$TMP/apps" ]; then sed 's/^/  /' "$TMP/apps"; else echo "  none"; fi

section "LaunchServices registrations (identifier $BID, or a path with remmacc)"
"$LSREGISTER" -dump 2>/dev/null | awk -v bid="$BID" '
    /^path:/ { p = $0; sub(/^path:[ \t]*/, "", p); sub(/ \(0x[0-9a-f]+\)$/, "", p); if (p ~ /remmacc/) print p }
    /^identifier:/ { i = $0; sub(/^identifier:[ \t]*/, "", i); sub(/[ \t]+$/, "", i); if (i == bid && p != "") print p }
' | sort -u > "$TMP/ls"
for extra in "$OLD_DIR/mac/server" "$OLD_DIR/mac/server/obj/stage.noindex/remmacc Server.app"; do
    grep -qxF "$extra" "$TMP/ls" || echo "$extra" >> "$TMP/ls.extra"
done
if [ -s "$TMP/ls" ]; then sed 's/^/  /' "$TMP/ls"; else echo "  none found in the dump"; fi

section "launchd (this user's GUI session)"
for l in $LABELS; do
    if launchctl print "gui/$UIDN/$l" >/dev/null 2>&1; then echo "  $l: loaded"; else echo "  $l: not loaded"; fi
done
for f in "$HOME"/Library/LaunchAgents/it.remmacc.*.plist; do [ -f "$f" ] && echo "  file: $f"; done

section "Processes"
for p in $(pgrep -x remmaccd 2>/dev/null); do ps -o pid=,command= -p "$p" | sed "s/^/  /"; done
pgrep -x remmaccd >/dev/null 2>&1 || echo "  none"

section "Login items (Background Task Management)"
echo "  not readable without an administrator password. To see them:"
echo "    sudo sfltool dumpbtm | grep -i -B3 -A12 remmacc"
echo "  or System Settings > General > Login Items."

section "Privacy permissions (TCC)"
for db in "$HOME/Library/Application Support/com.apple.TCC/TCC.db" "/Library/Application Support/com.apple.TCC/TCC.db"; do
    out="$(sqlite3 "$db" "select service, client, client_type, auth_value from access where client like '%remmacc%' or client = '$BID' or client like '%/server' or client like '%/server/%';" 2>&1)"
    case "$out" in
        *"unable to open"*|*"authorization denied"*|*"Error"*) echo "  $db: not readable (give Terminal Full Disk Access to read it)";;
        "") echo "  $db: no entries";;
        *) echo "  $db:"; echo "$out" | sed 's/^/    /';;
    esac
done
echo "  (client_type 0 = an app by identifier, 1 = a program by path; auth_value 2 = allowed, 0 = denied)"

section "Preferences (defaults domain $BID)"
if defaults read "$BID" >/dev/null 2>&1; then defaults read "$BID" 2>/dev/null | sed 's/^/  /'; else echo "  none"; fi

section "Keychain items of service $KC_SERVICE (attributes only)"
n=$(security dump-keychain 2>/dev/null | grep -c "\"svce\"<blob>=\"$KC_SERVICE\"")
echo "  $n item(s)"

section "Old build products in $OLD_DIR/mac/server"
found=0
for f in "$OLD_DIR/mac/server/remmaccd" "$OLD_DIR/mac/server/remmaccd.pre3" "$OLD_DIR/mac/server/obj"; do
    if [ -e "$f" ]; then echo "  $f ($(file -b "$f" | cut -c1-60))"; found=1; fi
done
[ "$found" = 0 ] && echo "  none"

section "Kept"
if security find-identity -p codesigning 2>/dev/null | grep -q '"remmacc local"'; then
    echo "  code-signing identity \"remmacc local\": present"
else
    echo "  code-signing identity \"remmacc local\": MISSING (build.sh needs it)"
fi
[ -f "$LOG" ] && echo "  log: $LOG ($(wc -l < "$LOG" | tr -d ' ') lines)"

if [ "$APPLY" = 0 ]; then
    echo
    echo "Nothing changed. To remove it all (keychain kept): sh cleanup.sh --apply"
    exit 0
fi

# ---------- removal ----------

section "Removing"
# 1. The login agents and the processes. unregister only works from the app itself.
while read -r app; do
    [ -x "$app/Contents/MacOS/remmaccd" ] && "$app/Contents/MacOS/remmaccd" unregister 2>/dev/null | sed 's/^/  /'
done < "$TMP/apps"
for l in $LABELS; do
    launchctl bootout "gui/$UIDN/$l" 2>/dev/null && echo "  launchd: $l removed"
done
pkill -TERM -x remmaccd 2>/dev/null && sleep 2
pkill -KILL -x remmaccd 2>/dev/null
for f in "$HOME"/Library/LaunchAgents/it.remmacc.*.plist; do
    [ -f "$f" ] && rm -f "$f" && echo "  removed $f"
done

# 2. Permissions given to the identifier remmaccd, service by service and while the app still
# exists. tccutil looks the identifier up in LaunchServices: once the app is gone it answers
# "No such bundle identifier" (OSStatus -10814). "tccutil reset All" run after the removal left the
# user-level entries (System Audio Recording, Desktop) in place (2026-11-29). Entries by path (the
# old binary's folder, shown as "server") cannot be reset from here, and System Settings may refuse
# to remove them: see the end.
for s in ScreenCapture Accessibility PostEvent ListenEvent AudioCapture SystemPolicyDesktopFolder \
         SystemPolicyDocumentsFolder SystemPolicyDownloadsFolder SystemPolicyRemovableVolumes \
         SystemPolicyNetworkVolumes SystemPolicyAllFiles AppleEvents; do
    tccutil reset "$s" "$BID" >/dev/null 2>&1 && echo "  permission $s of $BID reset"
done

# 3. LaunchServices registrations, then the bundles.
cat "$TMP/ls" "$TMP/ls.extra" 2>/dev/null | sort -u | while read -r p; do
    "$LSREGISTER" -u "$p" >/dev/null 2>&1 && echo "  LaunchServices: unregistered $p"
done
while read -r app; do
    case "$app" in
        /Applications/*|"$HOME"/Applications/*|"$OLD_DIR"/*) rm -rf "$app" && echo "  removed $app" ;;
        *) echo "  left alone (outside the known places, remove it by hand if it is ours): $app" ;;
    esac
done < "$TMP/apps"

# 4. Preferences, old build products, the log.
defaults delete "$BID" >/dev/null 2>&1 && echo "  preferences of $BID removed"
for f in "$OLD_DIR/mac/server/remmaccd" "$OLD_DIR/mac/server/remmaccd.pre3" "$OLD_DIR/mac/server/obj"; do
    [ -e "$f" ] && rm -rf "$f" && echo "  removed $f"
done
[ -f "$LOG" ] && mv -f "$LOG" "$LOG.old" && echo "  log moved to $LOG.old"

# 5. The keychain, only when asked.
if [ "$KEYCHAIN" = 1 ]; then
    n=0
    while [ $n -lt 100 ] && security delete-generic-password -s "$KC_SERVICE" >/dev/null 2>&1; do n=$((n + 1)); done
    echo "  keychain: $n item(s) of service $KC_SERVICE deleted (the PC must pair again)"
fi

echo
echo "Left to do by hand:"
echo "  - System Settings > Privacy & Security > Screen & System Audio Recording, and > Accessibility:"
echo "    select any \"remmaccd\", \"server\" or \"remmacc Server\" entry and remove it with '-'."
echo "    An entry with a folder icon (\"server\": the old binary's folder) may refuse to go. It is denied"
echo "    and tied to that path only, so it does not affect the app: leave it. Never reset the whole"
echo "    service (tccutil reset ScreenCapture without an identifier): every app would lose it, RustDesk too."
echo "  - System Settings > General > Login Items: turn off any remmacc / remmaccd entry still listed."
echo "Then run this script again without options: everything above should say none / not loaded."
