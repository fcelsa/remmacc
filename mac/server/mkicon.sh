#!/bin/sh
# Makes AppIcon.icns, the icon of remmacc Server.app, from mkicon.m. Run it once, by hand, then
# commit AppIcon.icns: build.sh only copies it. Run it again only to change the icon.
set -e
cd "$(dirname "$0")"
mkdir -p obj
clang -O2 -Wall -fobjc-arc -mmacosx-version-min=13.0 mkicon.m -framework Cocoa -o obj/mkicon
rm -rf obj/AppIcon.iconset
obj/mkicon obj/AppIcon.iconset
iconutil -c icns obj/AppIcon.iconset -o AppIcon.icns
rm -rf obj/AppIcon.iconset obj/mkicon
echo "OK: AppIcon.icns ($(wc -c < AppIcon.icns | tr -d ' ') bytes). Commit it; preview: qlmanage -p AppIcon.icns"
