#!/bin/sh
# Fill a store of the WebAssembly tier ahead of time (docs/wasm-emitter.md):
# launch guest programs under the Node launcher with the store on, each on a
# copy of a prepared overlay, and report what the store then holds.
#
#   CHAMPAGNE_ROOT=/path/to/root tools/build-tier-packs.sh BUILD_DIR STORE_DIR OVERLAY PROGRAM...
#
# BUILD_DIR is a tools/build-node-wasm.sh build; PROGRAM is a guest path, run
# until it exits or, for an application, until it has been idle for 3 s.
# The packs are STORE_DIR/BUILD/*.wasm with their .idx files: what a page
# would serve as static resources.
set -eu
build=$(cd "${1:?usage: build-tier-packs.sh BUILD_DIR STORE_DIR OVERLAY PROGRAM...}" && pwd)
mkdir -p "${2:?}"; store=$(cd "$2" && pwd)
overlay=$(cd "${3:?}" && pwd)
shift 3
: "${CHAMPAGNE_ROOT:?set CHAMPAGNE_ROOT to the host directory holding the 10.6 system}"
for program; do
  work=$(mktemp -d "${TMPDIR:-/tmp}/tier-packs.XXXXXX")
  cp -R "$overlay/." "$work/"
  CHAMPAGNE_OVERLAY=$work CHAMPAGNE_WASM_TIER_STORE=$store CHAMPAGNE_METRICS=1 \
    node "$build/launcher/champagne.js" --root /guest --overlay /overlay --idle-exit 3 --watchdog 1800 "$program" \
    2>&1 >/dev/null | grep '^TIER store' || true
  rm -rf "$work"
done
for dir in "$store"/*/; do
  [ -d "$dir" ] || continue
  set -- "$dir"*.wasm
  [ -f "$1" ] || continue
  echo "$(basename "$dir"): $# packs"
  echo "  modules: $(cat "$dir"*.wasm | wc -c | tr -d ' ') bytes, $(cat "$dir"*.wasm | gzip -9 | wc -c | tr -d ' ') gzip"
  echo "  indexes: $(cat "$dir"*.idx | wc -c | tr -d ' ') bytes, $(cat "$dir"*.idx | gzip -9 | wc -c | tr -d ' ') gzip"
done
