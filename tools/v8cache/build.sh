#!/bin/sh
# Build the v8cache addon for the Node on the PATH (macOS or Linux, clang++ or c++).
#
#   tools/v8cache/build.sh OUT_DIR      -> OUT_DIR/v8cache.node
#
# It needs Node's own headers (include/node beside the node binary's prefix).
# Use it with CHAMPAGNE_WASM_TIER_V8CACHE (src/host/wasm/nodefs.js).
set -eu
here=$(cd "$(dirname "$0")" && pwd)
mkdir -p "${1:?usage: build.sh OUT_DIR}"
out=$(cd "$1" && pwd)
include=$(node -p "require('path').resolve(process.execPath, '..', '..', 'include', 'node')")
[ -f "$include/v8-wasm.h" ] || { echo "no Node headers in $include" >&2; exit 1; }
case $(uname) in Darwin) link="-undefined dynamic_lookup" ;; *) link="" ;; esac
${CXX:-c++} -std=c++20 -shared -fPIC -O2 $link -I"$include" -DBUILDING_NODE_EXTENSION \
  "$here/addon.cc" -o "$out/v8cache.node"
echo "$out/v8cache.node"
