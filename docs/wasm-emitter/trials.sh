#!/bin/sh
# Interleaved trials of the fixtures: docs/wasm-emitter/trials.sh N NAME... [NAME+tier ...]
# NAME is a build given to build-fixtures.sh; NAME+tier also runs it with the tier at 50 entries.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
n=$1; shift
i=0; while [ $i -lt "$n" ]; do i=$((i + 1))
  for b in "$@"; do
    name=${b%+tier}
    for t in replay loop pingpong; do
      cjs=./loop-$name.cjs
      [ $t = replay ] && cjs=./replay-$name.cjs
      CJS=$cjs node "$here/fixture.mjs" $t | sed "s/^{/{\"build\":\"$name\",/"
      if [ "$b" != "$name" ]; then
        CJS=$cjs TIER=50 node "$here/fixture.mjs" $t | sed "s/^{/{\"build\":\"$name, tier 50\",/"
      fi
    done
  done
done
