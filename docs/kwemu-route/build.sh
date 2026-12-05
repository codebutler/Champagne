#!/bin/sh
# Builds the probes into $OUT (default: the current directory).
# Needs clang, emcc, node, python3, wasm-ld, Binaryen's wasm-opt ($WASM_OPT), a Zig 0.16 binary ($ZIG),
# a checkout of codebutler/unkernel at f16000f ($UNKERNEL), Champagne's native CMake build directory
# ($NATIVE_BUILD, with compile_commands.json) and its Emscripten one ($WASM_BUILD, tools/build-node-wasm.sh).
set -eu
here=$(cd "$(dirname "$0")" && pwd)
out=${OUT:-$PWD}; mkdir -p "$out"; cd "$out"
: "${ZIG:?}" "${UNKERNEL:?}" "${NATIVE_BUILD:?}" "${WASM_BUILD:?}"
WASM_OPT=${WASM_OPT:-wasm-opt}

# 1. Guest workload as flat x86-64 text, entry at offset 0.
clang -target x86_64-apple-macos10.6 -Os -fno-stack-protector -fno-vectorize -fno-slp-vectorize -fno-jump-tables \
  -fno-builtin -mno-sse3 -fno-omit-frame-pointer -fno-unwind-tables -fno-asynchronous-unwind-tables -c "$here/work.c" -o work.o
clang -target x86_64-apple-macos10.6 -nostdlib -static -Wl,-e,_work work.o -o work.macho
clang -target arm64-apple-macos13 -O2 -fno-stack-protector -fno-unwind-tables -fno-asynchronous-unwind-tables -c "$here/lookup.c" -o lookup.o
python3 -I - <<'PY'
import re, subprocess
for obj, out in (('work.macho', 'work.text'), ('lookup.o', 'lookup.text')):
    load = subprocess.run(['otool', '-l', obj], capture_output=True, text=True, check=True).stdout
    m = re.search(r'sectname __text.*?size (0x[0-9a-f]+).*?offset (\d+)', load, re.S)
    data = open(obj, 'rb').read()
    open(out, 'wb').write(data[int(m.group(2)):int(m.group(2)) + int(m.group(1), 16)])
PY
xxd -i work.text > work_text.h

# 2. Capture tool: native Unicorn internals, compiled with the flags of translate-all.c.
NATIVE_BUILD="$NATIVE_BUILD" HERE="$here" python3 -I - <<'PY'
import json, os, shlex, subprocess
from pathlib import Path
build = Path(os.environ['NATIVE_BUILD'])
entry = next(x for x in json.loads((build / 'compile_commands.json').read_text()) if x['file'].endswith('translate-all.c'))
cmd = shlex.split(entry['command']); cmd = cmd[:cmd.index('-o')]
i = cmd.index('x86_64'); del cmd[i - 1:i + 1]
a = build / 'third_party/unicorn'
subprocess.run(cmd + [os.environ['HERE'] + '/capture.c', '-o', os.getcwd() + '/capture', str(a / 'libunicorn.a'),
                      str(a / 'libx86_64-softmmu.a'), str(a / 'libunicorn-common.a')], check=True, cwd=entry['directory'])
PY

# 3. The same workload on the wasm32 TCI interpreter.
tci=$(ls -d "$WASM_BUILD"/unicorn-tci-*/include | head -1); libs="$WASM_BUILD/third_party/unicorn"
emcc -O3 -sSUPPORT_LONGJMP=wasm -I"$tci" -I. "$here/control.c" "$libs/libunicorn.a" "$libs/libx86_64-softmmu.a" "$libs/libunicorn-common.a" \
  -sMODULARIZE=1 -sEXPORTED_FUNCTIONS=_prepare,_runloop,_result_lo,_result_hi -sALLOW_MEMORY_GROWTH=1 -sENVIRONMENT=node -sSTACK_SIZE=8MB -o control.cjs
cp "$here/control.mjs" "$here/replay.mjs" "$here/invalidate.mjs" "$here/sym.py" "$here/summarize.py" .

# 4. kwemu as a freestanding wasm module: the JIT object from source, linked with nothing else.
kw() {  # name, patch or "", extra zig options
  rm -rf "kw-$1"; mkdir "kw-$1"; cp -R "$UNKERNEL/src" "$UNKERNEL/include" "$UNKERNEL/build.zig" "$UNKERNEL/build.zig.zon" "kw-$1/"
  (cd "kw-$1" && patch -s -p1 < "$here/unkernel-measure-object.patch" && { [ -z "$2" ] || patch -s -p1 < "$here/$2"; } &&
    ZIG_GLOBAL_CACHE_DIR="$out/zig-cache" ZIG_LOCAL_CACHE_DIR="$PWD/.zig-cache" "$ZIG" build measure-object -Dkwemu-jit $3)
  wasm-ld -m wasm64 --no-entry --export=kw_cpu_init --export=kw_run --export=kw_set_pgd --export=kw_flush_tlb_range \
    --export=kw_flush_tlb_all --export=kw_host_reset --export=__heap_base --export-table --import-undefined \
    -z stack-size=1048576 "kw-$1/zig-out/lib/kwemu-jit.o" -o "probe-$1.wasm"
}
kw default "" ""
kw tlb2x unkernel-tlb2x.patch ""
"$WASM_OPT" -g --enable-memory64 --enable-bulk-memory --enable-sign-ext --enable-nontrapping-float-to-int --enable-mutable-globals \
  --memory64-lowering --table64-lowering probe-default.wasm -o probe-lowered.wasm
