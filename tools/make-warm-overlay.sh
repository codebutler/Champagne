#!/bin/sh
# Prepare a pre-warmed overlay: run TextEdit once with a native build, long
# enough for the guest to build its caches and seed its LaunchServices
# database, and keep the overlay it leaves behind. Takes about five minutes.
#
#   tools/make-warm-overlay.sh CHAMPAGNE ROOT OUT
#
#   CHAMPAGNE  a native launcher (build/launcher/champagne)
#   ROOT       the 10.6 system (directory or root image); never written to
#   OUT        the overlay to create: must not exist, or be an empty directory
#
# The overlay then holds what a first launch otherwise spends most of its
# time building: the ATS font database and annex (Users/alpine/Library/
# Caches/TemporaryItems/ATS-501), the font registry, and the user's
# LaunchServices database (Library/Caches/com.apple.LaunchServices-*501.csstore:
# LaunchServices falls back there because the per-user cache directory under
# /var/folders needs Directory Services, which the guest does not run),
# along with the metadata store (.champagne-meta) that describes them. It
# matches this ROOT and the default user (--uid 501).
#
# The LaunchServices database has to be *seeded*, which is the guest's own
# work and takes two minutes to start: coreservicesd runs "lsregister -seed"
# for each new session, and on a system whose Setup Assistant has not run
# (no /var/db/.AppleSetupDone, as in an install image) lsregister sleeps
# 120 s before it scans the default locations and marks the database. A
# launch that ends sooner leaves it unseeded, and then every later launch
# finds it so: each first LaunchServices client registers CoreTypes.bundle
# again (TextEdit, both lsregisters, sometimes lssave): a fifth of a warm
# launch's CPU and nearly half of its block transfers. With the database seeded, lsregister exits at once and
# nobody registers anything (docs/wasm-emitter.md, "The two regimes").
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
# database in the background. The idle window is longer than lsregister's
# 120 s sleep, so the session lasts until the seeding is done and
# coreservicesd has had lssave write the database.
status=0
CHAMPAGNE_LOG=task "$champagne" --root "$root" --overlay "$out" --idle-exit 150 --watchdog 1200 \
  /Applications/TextEdit.app/Contents/MacOS/TextEdit >/dev/null 2>"$log" || status=$?

fail() {
  echo "make-warm-overlay: $1 (log: $log); $out is not usable" >&2
  exit 1
}
[ "$status" -eq 0 ] || fail "TextEdit exited with status $status"
fonts=$(sed -n 's/.*FontObjects generated = \([0-9][0-9]*\).*/\1/p' "$log" | tail -n 1)
[ -n "$fonts" ] && [ "$fonts" -gt 0 ] || fail "the font database was not generated"
[ -s "$out/Users/alpine/Library/Caches/TemporaryItems/ATS-501/annex_aux" ] || fail "no ATS annex"
ls "$out"/Library/Caches/com.apple.LaunchServices-*501.csstore >/dev/null 2>&1 ||
  fail "no LaunchServices database for user 501"
# Seeded and saved: an lsregister has exited, and an lssave after the last of them.
awk '/\[task\] lsregister pid [0-9]+ exits with 0/ { seeded = 1; saved = 0 }
     /\[task\] lssave pid [0-9]+ exits with 0/ { if (seeded) saved = 1 }
     END { exit !(seeded && saved) }' "$log" ||
  fail "LaunchServices did not finish seeding its database"
rm -f "$log"
echo "$out: $fonts font objects, seeded LaunchServices database"
