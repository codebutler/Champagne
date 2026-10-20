#!/bin/sh
# Build a Mac OS X 10.6 root for Champagne from the install DVD image:
#   tools/make_root.sh 10.6.7-10J4139-ACDT-OSX.dmg OUT_DIR
#
# Extracts the payloads of the packages a minimal system needs (BaseSystem,
# Essentials, BSD, AdditionalEssentials: about 4.7 GB) into OUT_DIR. cpio's
# complaints about ownership are expected: files keep the current user.
# There is no dyld shared cache in the result; dyld loads each dylib itself.
set -eu

DMG=${1:?usage: make_root.sh DMG OUT_DIR}
OUT=${2:?usage: make_root.sh DMG OUT_DIR}
mkdir -p "$OUT"
OUT=$(cd "$OUT" && pwd)
WORK=$(mktemp -d)

# Reuse the image's mount if it is already attached (attaching again fails as busy).
MNT=$(hdiutil info -plist | python3 -c '
import os, plistlib, sys
img = os.path.realpath(sys.argv[1])
for i in plistlib.loads(sys.stdin.buffer.read()).get("images", []):
    if os.path.realpath(i.get("image-path", "")) == img:
        for e in i.get("system-entities", []):
            if e.get("mount-point"):
                print(e["mount-point"]); sys.exit()
' "$DMG")
if [ -n "$MNT" ]; then
    trap 'rm -rf "$WORK"' EXIT
else
    MNT="$WORK/mnt"
    mkdir "$MNT"
    trap 'hdiutil detach -quiet "$MNT" 2>/dev/null || true; rm -rf "$WORK"' EXIT
    hdiutil attach -readonly -nobrowse -noverify -mountpoint "$MNT" "$DMG" >/dev/null
fi
PKGS="$MNT/System/Installation/Packages"
test -d "$PKGS" || { echo "no installer packages in $DMG" >&2; exit 1; }

for p in BaseSystem Essentials BSD AdditionalEssentials; do
    echo "extracting $p"
    mkdir -p "$WORK/$p"
    (cd "$WORK/$p" && xar -xf "$PKGS/$p.pkg" Payload)
    (cd "$OUT" && gunzip -c "$WORK/$p/Payload" | cpio -id --quiet 2>/dev/null) || true
    rm -f "$WORK/$p/Payload"
done

test -x "$OUT/Applications/TextEdit.app/Contents/MacOS/TextEdit" || { echo "TextEdit missing: extraction failed" >&2; exit 1; }
du -sh "$OUT"
