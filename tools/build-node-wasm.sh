#!/bin/sh
# Single-threaded headless build. Keep the interpreter patches out of the native tree.
set -eu
src=$(cd "$(dirname "$0")/.." && pwd)
mkdir -p "${1:?usage: build-node-wasm.sh BUILD_DIR}"
out=$(cd "$1" && pwd)
port=$out/unicorn-js
if [ ! -e "$port/.git" ]; then
  git init -q "$port"
  git -C "$port" fetch -q --depth 1 https://github.com/AlexAltea/unicorn.js 1220477c7fb0f8fe4b500f4bd211de52f6dfe638
  git -C "$port" checkout -q --detach FETCH_HEAD
fi
# Materialize in a fresh directory so that patches with overlapping hunks
# also work on repeat builds. Keep partially patched trees out of CMake.
digest=$(cat "$src"/third_party/patches/wasm/*.patch | shasum | cut -d' ' -f1)
uc=$out/unicorn-tci-$digest
if [ ! -d "$uc" ]; then
  stage=$(mktemp -d "$out/unicorn-prep.XXXXXX")
  trap 'rm -rf "$stage"' EXIT
  git clone -q --no-checkout "$src/third_party/unicorn" "$stage"
  git -C "$stage" checkout -q --detach 8028ec436f2d9376525352dd38ed9ed6b9f6be10
  cp -R "$port/externals/qemu-5.0.1/tcg/." "$stage/qemu/tcg/"
  cp "$port/src/qemu/helper-adapter.h" "$stage/qemu/include/exec/"
  for patch in "$port/src/patches/unicorn-tci.patch" "$port/src/patches/unicorn-adapters.patch" "$src"/third_party/patches/wasm/*.patch; do
    git -C "$stage" apply "$patch"
  done
  (cd "$stage" && bash symbols.sh >/dev/null)
  mv "$stage" "$uc"
  trap - EXIT
fi
emcmake cmake -S "$src" -B "$out" -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCHAMPAGNE_UNICORN_SOURCE="$uc" -DCHAMPAGNE_ATTRIBUTION="${CHAMPAGNE_ATTRIBUTION:-OFF}" -DCHAMPAGNE_TESTS=OFF -DCMAKE_C_FLAGS=-sSUPPORT_LONGJMP=wasm -DCMAKE_CXX_FLAGS=-fwasm-exceptions
cmake --build "$out" --target champagne --parallel "${CMAKE_BUILD_PARALLEL_LEVEL:-4}"
