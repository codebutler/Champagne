#!/bin/sh
# Prepare a pre-warmed overlay: run TextEdit once with a native build so the
# guest builds its caches, and keep the overlay it leaves behind.
#
#   tools/make-warm-overlay.sh CHAMPAGNE ROOT OUT
#
#   CHAMPAGNE  a native launcher (build/launcher/champagne)
#   ROOT       the 10.6 system (directory or root image); never written to
#   OUT        the overlay to create: must not exist, or be an empty directory
#
# The overlay then holds what a first launch otherwise spends most of its
# time building: the ATS font database and annex (Users/alpine/Library/
# Caches/TemporaryItems/ATS-501), the font registry, and the LaunchServices
# database (private/var/folders/.../com.apple.LaunchServices-*.csstore),
# along with the metadata store (.champagne-meta) that describes them. It
# matches this ROOT and the default user (--uid 501).
#
# A run writes into its overlay, so give each run its own copy, and keep the
# files' times: ATS compares them with what it recorded. On APFS clone it:
#
#   cp -cR OUT/. RUN_OVERLAY        (Linux: cp -a --reflink=auto OUT/. RUN_OVERLAY)
#
# Under Node, mount the copy with CHAMPAGNE_OVERLAY=RUN_OVERLAY and pass
# --overlay /overlay (docs/development.md).
set -eu
champagne=${1:?usage: make-warm-overlay.sh CHAMPAGNE ROOT OUT}
root=${2:?usage: make-warm-overlay.sh CHAMPAGNE ROOT OUT}
out=${3:?usage: make-warm-overlay.sh CHAMPAGNE ROOT OUT}

if [ -e "$out" ] && [ -n "$(ls -A "$out")" ]; then
  echo "make-warm-overlay: $out is not empty" >&2
  exit 1
fi
mkdir -p "$out"
log=$(mktemp "${TMPDIR:-/tmp}/warm-overlay.XXXXXX")

# TextEdit draws its document, then fontd and genatsdb build the font
# database in the background; --idle-exit waits for them to finish.
status=0
"$champagne" --root "$root" --overlay "$out" --idle-exit 3 --watchdog 600 \
  /Applications/TextEdit.app/Contents/MacOS/TextEdit >/dev/null 2>"$log" || status=$?

fail() {
  echo "make-warm-overlay: $1 (log: $log); $out is not usable" >&2
  exit 1
}
[ "$status" -eq 0 ] || fail "TextEdit exited with status $status"
fonts=$(sed -n 's/.*FontObjects generated = \([0-9][0-9]*\).*/\1/p' "$log" | tail -n 1)
[ -n "$fonts" ] && [ "$fonts" -gt 0 ] || fail "the font database was not generated"
[ -s "$out/Users/alpine/Library/Caches/TemporaryItems/ATS-501/annex_aux" ] || fail "no ATS annex"
ls "$out"/private/var/folders/*/*/-Caches-/com.apple.LaunchServices-*.csstore >/dev/null 2>&1 ||
  fail "no LaunchServices database"
rm -f "$log"
echo "$out: $fonts font objects, LaunchServices database"
