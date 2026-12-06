#!/bin/sh
# Build the single-threaded wasm32 launcher for Node (headless).
#
#   tools/build-node-wasm.sh BUILD_DIR
#
# Needs Emscripten (emcmake), CMake, Ninja, git and network access on the
# first run. Output: BUILD_DIR/launcher/champagne.js (+ .wasm). See
# docs/development.md ("WebAssembly under Node").
#
# Unicorn's pinned tree has native TCG back ends only. This script builds a
# second copy of it with TCG's bytecode interpreter (TCI) restored:
#
#   * the QEMU 5.0.1 tcg/ directory (tci.c, tcg/tci/) and helper-adapter.h,
#     and the two patches that wire them into Unicorn, all from unicorn.js at
#     a fixed commit built on the same Unicorn commit (8028ec43);
#   * the adapters: WebAssembly checks the signature of every indirect call,
#     so TCI calls each helper through a generated adapter with one uniform
#     signature that rebuilds the helper's arguments from 32-bit pairs
#     (helper-gen.h / helper-tcg.h, then symbols.sh);
#   * Champagne's own changes to that port (third_party/patches/wasm/): its
#     fixes, 64-bit TCG registers, and the hooks of the WebAssembly tier,
#     whose source is third_party/wasm-tier/ (docs/wasm-emitter.md);
#   * Champagne's Unicorn patches (third_party/patches/unicorn/), applied by
#     CMake at configure time as for the native build.
#
# The native third_party/unicorn checkout is never modified.
set -eu
src=$(cd "$(dirname "$0")/.." && pwd)
mkdir -p "${1:?usage: build-node-wasm.sh BUILD_DIR}"
out=$(cd "$1" && pwd)

unicorn_commit=8028ec436f2d9376525352dd38ed9ed6b9f6be10
port_commit=1220477c7fb0f8fe4b500f4bd211de52f6dfe638   # AlexAltea/unicorn.js
port=$out/unicorn-js
if [ ! -e "$port/.git" ]; then
  git init -q "$port"
  git -C "$port" fetch -q --depth 1 https://github.com/AlexAltea/unicorn.js "$port_commit"
  git -C "$port" checkout -q --detach FETCH_HEAD
fi

# Materialize the patched tree in a fresh directory named after the patches
# and the pinned commits (CMake adds the Unicorn patches), so a changed patch
# gives a new tree and a failed run leaves nothing half patched behind for
# CMake. The same hash names the build in the tier's store of compiled code.
digest=$({ cat "$src"/third_party/patches/wasm/*.patch "$src"/third_party/wasm-tier/* \
  "$src"/third_party/patches/unicorn/*.patch; echo "$unicorn_commit $port_commit"; } |
  shasum | cut -d' ' -f1)
uc=$out/unicorn-tci-$digest
if [ ! -d "$uc" ]; then
  stage=$(mktemp -d "$out/unicorn-prep.XXXXXX")
  trap 'rm -rf "$stage"' EXIT
  git clone -q --no-checkout "$src/third_party/unicorn" "$stage"
  git -C "$stage" checkout -q --detach "$unicorn_commit"
  cp -R "$port/externals/qemu-5.0.1/tcg/." "$stage/qemu/tcg/"
  cp "$port/src/qemu/helper-adapter.h" "$stage/qemu/include/exec/"
  cp "$src"/third_party/wasm-tier/*.inc.c "$stage/qemu/tcg/"
  # What the tier's persistent store is keyed on: everything this tree is made from.
  printf '#define TCI_WASM_BUILD "%s"\n' "$digest" > "$stage/qemu/tcg/tci-wasm-build.h"
  for patch in "$port/src/patches/unicorn-tci.patch" "$port/src/patches/unicorn-adapters.patch" \
               "$src"/third_party/patches/wasm/*.patch; do
    git -C "$stage" apply "$patch"
  done
  (cd "$stage" && bash symbols.sh >/dev/null)
  mv "$stage" "$uc"
  trap - EXIT
fi

# Unicorn's C unwinds with longjmp and Champagne's C++ with exceptions; both
# must use the native Wasm mechanisms to unwind through each other.
emcmake cmake -S "$src" -B "$out" -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCHAMPAGNE_UNICORN_SOURCE="$uc" -DCHAMPAGNE_TESTS="${CHAMPAGNE_TESTS:-OFF}" \
  -DCHAMPAGNE_ATTRIBUTION="${CHAMPAGNE_ATTRIBUTION:-OFF}" \
  -DCMAKE_C_FLAGS=-sSUPPORT_LONGJMP=wasm -DCMAKE_CXX_FLAGS=-fwasm-exceptions
cmake --build "$out" --target champagne --parallel "${CMAKE_BUILD_PARALLEL_LEVEL:-4}"
# CHAMPAGNE_TESTS=ON also builds the unit tests: node BUILD_DIR/tests/champagne_unit_tests.js [filter]
# CHAMPAGNE_BROWSER=ON also links launcher/champagne-browser.mjs, the same launcher for a
# module worker in a browser: tools/browser, docs/browser.md.
if [ "${CHAMPAGNE_BROWSER:-OFF}" = ON ]; then
  cmake --build "$out" --target champagne_browser --parallel "${CMAKE_BUILD_PARALLEL_LEVEL:-4}"
fi
if [ "${CHAMPAGNE_TESTS:-OFF}" = ON ]; then
  cmake --build "$out" --target champagne_unit_tests --parallel "${CMAKE_BUILD_PARALLEL_LEVEL:-4}"
fi
