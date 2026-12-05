#!/bin/sh
# Interleaved trials of both fixtures: docs/wasm-emitter/trials.sh N NAME... [NAME+tier ...]
# NAME is a build given to build-fixtures.sh; NAME+tier also runs it with the tier at 2 and 64 entries.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
n=$1; shift
i=0; while [ $i -lt "$n" ]; do i=$((i + 1))
  for b in "$@"; do
    name=${b%+tier}
    for t in replay loop; do
      CJS=./$t-$name.cjs node "$here/fixture.mjs" $t | sed "s/^{/{\"build\":\"$name\",/"
      if [ "$b" != "$name" ]; then
        for tier in 2 64; do
          CJS=./$t-$name.cjs TIER=$tier node "$here/fixture.mjs" $t | sed "s/^{/{\"build\":\"$name tier $tier\",/"
        done
      fi
    done
  done
done
