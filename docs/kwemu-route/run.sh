#!/bin/sh
# Captures once, then runs interleaved trials in the build directory (the current one).
# The capture tool runs native JIT code, so it needs a shell that allows it.
set -eu
: "${UNKERNEL:?}"; export UNKERNEL
N=${TRIALS:-5}; ROUNDS=20
count=$(./capture $ROUNDS count); echo "$count"
X=$(echo "$count" | sed 's/.*"x86":\([0-9]*\).*/\1/'); R=$(echo "$count" | sed 's/.*"result":"\([0-9]*\)".*/\1/')
./capture $ROUNDS > /dev/null
python3 -I sym.py names helper_cc_compute_c helper_cc_compute_all > extra.json
mkdir -p nat; cp work.text nat/
i=0; while [ $i -lt "$N" ]; do i=$((i + 1))
  for f in "" nocheck dirty nocheck,dirty; do node replay.mjs probe-default.wasm jit "$X" $f; done
  node replay.mjs probe-tlb2x.wasm jit "$X" nocheck,dirty
  MEM32=1 node replay.mjs probe-lowered.wasm jit "$X" nocheck,dirty
  node replay.mjs probe-default.wasm decoded "$X"
  node replay.mjs probe-default.wasm decoded "$X" nocheck,dirty
  node control.mjs $ROUNDS "$X" "$R"
  (cd nat && ../capture $ROUNDS)
done > trials.jsonl
python3 -I summarize.py trials.jsonl "$X" "$(echo "$count" | sed 's/.*"blocks":\([0-9]*\).*/\1/')"
node invalidate.mjs probe-default.wasm jit
