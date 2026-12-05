#!/bin/sh
# Builds the two fixtures against a build directory of tools/build-node-wasm.sh:
#   docs/wasm-emitter/build-fixtures.sh WASM_BUILD NAME [tier]
# writes loop-NAME.cjs and replay-NAME.cjs (and their .wasm) to the current directory.
# "tier" also exports the tier's switch and counters (branches that have the tier).
# The replay workload is compiled for x86-64 with the host's clang (macOS).
set -eu
here=$(cd "$(dirname "$0")" && pwd)
build=$(cd "${1:?usage: build-fixtures.sh WASM_BUILD NAME [tier]}" && pwd)
name=${2:?usage: build-fixtures.sh WASM_BUILD NAME [tier]}
extra=
[ "${3:-}" = tier ] && extra=,_uc_tci_wasm_tier,_uc_tci_wasm_options,_uc_tci_wasm_stat

if [ ! -e work_text.h ]; then
  clang -target x86_64-apple-macos10.6 -Os -fno-stack-protector -fno-vectorize -fno-slp-vectorize -fno-jump-tables \
    -fno-builtin -mno-sse3 -fno-omit-frame-pointer -fno-unwind-tables -fno-asynchronous-unwind-tables -c "$here/work.c" -o work.o
  clang -target x86_64-apple-macos10.6 -nostdlib -static -Wl,-e,_work work.o -o work.macho
  python3 -I - <<'PY'
import re, subprocess
load = subprocess.run(['otool', '-l', 'work.macho'], capture_output=True, text=True, check=True).stdout
m = re.search(r'sectname __text.*?size (0x[0-9a-f]+).*?offset (\d+)', load, re.S)
data = open('work.macho', 'rb').read()
open('work.text', 'wb').write(data[int(m.group(2)):int(m.group(2)) + int(m.group(1), 16)])
PY
  xxd -i work.text > work_text.h
fi
include=$(ls -d "$build"/unicorn-tci-*/include | head -1); libs=$build/third_party/unicorn
for t in loop replay; do
  exports=_prepare,_runloop,_verify
  [ $t = replay ] && exports=_prepare,_runloop,_result_lo,_result_hi
  emcc -O3 -sSUPPORT_LONGJMP=wasm -I"$include" -I. "$here/$t.c" "$libs/libunicorn.a" "$libs/libx86_64-softmmu.a" \
    "$libs/libunicorn-common.a" -sMODULARIZE=1 -sEXPORTED_FUNCTIONS=$exports$extra -sALLOW_MEMORY_GROWTH=1 -sALLOW_TABLE_GROWTH=1 \
    -sENVIRONMENT=node -sSTACK_SIZE=8MB -o "$t-$name.cjs"
done
