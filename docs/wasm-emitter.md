# The WebAssembly tier above the interpreter

**Warm TextEdit's first document takes 20.2 CPU s with the tier, against 39.6 s on the interpreter alone, pixel-identical to native. The target of 15 s (3× native) is not reached, and by the measurements below this design is not expected to reach it by itself:** what remains is mostly V8 compiling the 42 MB of WebAssembly the tier generates, plus about 7 s that is not guest code at all. Getting under 15 needs the compiled code to survive between launches, or far less of it to be compiled.

| Warm TextEdit first document | CPU s | × native |
| --- | --- | --- |
| Interpreter, 32-bit TCG registers (`e571e17`) | 53.7 | 11.0 |
| Interpreter, 64-bit registers (`314b898`) | 41.68 [41.28–41.76] | 8.5 |
| The same with the tier | 22.86 [22.80–24.29] | 4.7 |
| Interpreter, `main` at `3304383` (pinned libraries, growable buffer) | 39.55 [39.43–39.92] | 8.1 |
| The same with the tier, block threshold 50 | **20.23 [19.67–20.25]** | **4.1** |
| Native | 4.88 | 1 |

All figures are from one Apple M1 Pro under Node 26.13.1, `nice 10`, trials interleaved within a session; CPU seconds are median [range] of process CPU at the first-document mark (`tools/attribution/run.py`, warm overlay, block budget). The machine was shared, and repeated cells differ by up to ±1.5 s. Everything below the first table was measured before `main` moved to `3304383`, against `314b898`; the first table's last two rows are the merged tree.

## How it works

[tci-wasm.inc.c](../third_party/wasm-tier/tci-wasm.inc.c) is included in the interpreter in the Emscripten build. It is on by default under wasm; `CHAMPAGNE_WASM_TIER=0` turns it off and `CHAMPAGNE_WASM_TIER=N` sets the threshold.

- **Tiering.** Each `TranslationBlock` carries an entry counter and a function slot. A block entered 50 times is queued; 32 queued blocks, or 256 further entries of queued blocks, make a batch.
- **Translation.** A batch is translated from the blocks' *interpreter bytecode* into one wasm module, a function per block, instantiated synchronously. The module's element segment writes its functions into slots the main function table is grown by.
- **A function** is `f(env, sp, base) -> i64` with the semantics of interpreting that bytecode. The 16 TCG registers are wasm locals; no TCG temporary lives across blocks, so nothing is loaded on entry or stored on exit. `base` is the address of the block's bytecode, and generated code refers to the bytecode only relative to it.
- **Chaining.** Every `goto_tb` reads its jump slot when it runs, as the interpreter does, so Unicorn's chaining and unchaining need no invalidation. A jump to the block's own start is a wasm loop. A jump to a block that has a function is a tail call of it, found through that block's header; when the target is in the same module and the slot still holds what it held at translation, the tail call is direct. Anything else returns to the C dispatcher.
- **Inlined, with the helper as slow path:** the exit-request test and the block budget at the head of every block, and the softmmu TLB fast path of every guest load and store.
- **Faults.** Before a helper call the code stores the bytecode address the interpreter would have had. Guest state reaches `env` through the same stores in the same order as when interpreted. A helper's `longjmp` is a wasm exception that unwinds through the function, and `cpu_restore_state` finds the guest instruction as it does for interpreted code.

In a warm TextEdit launch the tier compiles 69,066 blocks into 2,900 modules, 42.2 MB of wasm (610 bytes a block). No block was rejected. Translating them takes 0.13 s in total and instantiating 0.5 s.

## What each part contributes

Three interleaved trials each at load 4–5, on the build before direct calls were added:

| Tier configuration (`CHAMPAGNE_WASM_TIER=50:OPTIONS`) | CPU s |
| --- | --- |
| Tier off (`main`) | 41.33 [40.36–41.34] |
| Compiled blocks, every transfer through the dispatcher, helpers for checks and memory (`:0`) | 39.08 [37.14–39.34] |
| + chaining by tail call (`:1`) | 37.40 [32.45–39.39] |
| + exit and budget checks inline (`:3`) | 33.95 [29.93–36.44] |
| Chaining + inline TLB, checks through helpers (`:5`) | 25.83 [23.21–29.35] |
| All three (`:7`) | 23.50 [23.01–25.13] |

The inline TLB path is worth about 10 s and the inline checks 2–3 s. Chaining's 1.7 s is inside the spread of its two rows. Compiling blocks without any of them barely beats the interpreter.

Items tried that did not move TextEdit beyond the noise:

| Item | Result |
| --- | --- |
| Threshold | Flat from 16 to 300 entries (22.3–23.8 s, single runs); 27.7 s at 1,000 |
| `goto_ptr` in the interpreter back end, so indirect jumps stay in compiled code | Exits to the main loop fell from 61.6 M to 1.5 M, CPU did not: 24.05 [22.06–24.12] against 23.21 [20.92–23.65] without. Each indirect jump still called the lookup helper. Not kept. |
| `env` and the spill frame addressed through the function's parameters | 3.4 MB less wasm, no measurable change |
| Direct tail calls inside a module | No measurable change on TextEdit (two pairs of runs); 5% on the replay control. Kept. |

A block transfer was priced with a two-block loop ([loop.c](wasm-emitter/loop.c), variant 1), in optimized code: 11.8 ns through the dispatcher, 5.8 ns by tail call into another module, 3.6 ns into the same module, 0.7 ns direct. TextEdit makes about 270 M transfers, so no more than a second or two is left there.

## The design choice: bytecode at tier-up, not wasm at translation

ktock's backend writes a wasm module beside the bytecode of every block when it is translated. This tier translates the bytecode of the blocks that turn out hot. The evidence for staying with it:

- **Only a seventh of the code gets hot.** TextEdit translates about 490 K blocks and 69 K reach 50 entries. In the published block data, 97% of instructions are executed by blocks after their 50th entry (99.4% are in blocks entered at least 100 times, counting their first entries too). Emitting wasm for every block would write seven times the wasm, into a code buffer of 32 MiB per engine.
- **Translating at tier-up is cheap.** 0.13 s for all 69 K blocks, under 2 µs each. The cost that matters is the engine's, and it is per byte and per module (below), which batching addresses and one module per block does not.
- **Coverage is already complete.** 0 of 69,066 blocks rejected, and ten guest programs give identical output with every block compiled.
- **The backport was estimated at 5–7 weeks** and would still need its dispatcher, its instance limit and its Asyncify dependence replaced ([kwemu-route.md](https://github.com/codebutler/Champagne/blob/kwemu-route/docs/kwemu-route.md)).

## Why it stops at about 23 CPU s

**Where the time goes** (one profiled launch with the tier, 25 s of main-thread samples plus workers, under load):

| | CPU s |
| --- | --- |
| Compiled blocks | 11.8 |
| Interpreter and dispatcher (timed separately: about 2 s of real interpreting, of blocks below the threshold) | 4.6 |
| Rest of the main module: translation 1.3–1.9, memory setup, kernel | 5.8 |
| JavaScript: file system calls 2.0, `new WebAssembly.Module` and `Instance` 0.6–1.3 | 2.6 |
| V8 worker threads (optimizing compiler) | 5.3 |

**It is V8's compile cost, not the quality of the code.** Three runs with V8's tiers forced, and a sweep of its tiering budget (the bytes a function executes in baseline code before it is optimized; default 13 M):

| V8 setting | Process CPU s | Wall s |
| --- | --- | --- |
| Default | 20.6–25.8 | 17.7–22.0 |
| Baseline compiler only (`--liftoff-only`) | 31.7 | 31.9 |
| Optimizing compiler only (`--no-liftoff`) | 39.5 | 39.3 |
| Optimize 10× earlier (`--wasm-tiering-budget=1300000`) | 24.1–24.5 | 15.8–16.1 |
| Optimize 100× earlier | 25.4–29.7 | **12.2–14.2** |
| Optimize 10× later | 21.5–22.0 | 20.6–21.0 |

Each cell is one to three runs at load 4–8, and the wall column is elapsed time, not main-thread CPU. What it shows is the trade: when V8 optimizes nearly everything early, the launch finishes in 12–14 s of wall time, but the optimizing compiler's work moves to worker threads and process CPU stays at 21–25 s wherever the line is drawn. A page cannot set that budget. A block is about 600 bytes, so by default it runs in baseline code for its first 20,000 entries; most blocks never get that far.

That leaves three terms, none of which the remaining items on the list reduce in CPU seconds:

1. **V8 compiling 42 MB of wasm**: validation and baseline compilation on the main thread, optimization on workers (3–5 s by default; forcing everything through the optimizing compiler, `--no-liftoff`, costs 8 s more than baseline code only).
2. **About 7 s that is not guest execution**: TCG translation, the kernel, file system calls, engine set-up.
3. **Guest execution**, the rest: about 12 s of compiled blocks in the default profile, less when more of it runs optimized, and 2 s of interpreting below the threshold.

Region compilation would pool the heat of related blocks, so more of them are optimized sooner. The budget sweep is the upper bound of what that buys: wall time, not CPU. Guest registers in wasm locals and cheaper helper calls improve term 3 only where code is optimized; helpers other than the ones already inlined are 0.2 s of the profile. They were not built.

## What would get under 15

| Lever | Why | Expected |
| --- | --- | --- |
| Compiled code that persists between launches | A cached module skips TCG translation, wasm generation and both V8 compilers. | Towards the 12–14 s of the early-optimizing runs, if what is cached is optimized code; an estimate |
| One translation per guest block | In the published block data the 95 K hot block instances are 56 K distinct (engine, address) pairs and 47 K distinct addresses: most duplicates are blocks translated again within one engine after an invalidation, the rest the same library code in another of TextEdit's 11 engines. | Up to a third less wasm: that share of term 1 and part of term 2 |
| Less wasm per block | Slow paths (helper calls, the TLB miss, the transfer sequence) are about half of the 600 bytes and could be functions shared by a module | 30–40% of term 1 |

The first two are the ground of the persistent cache studied on the `code-cache` branch. This tier is built to fit them:

- **Block base passed in.** Functions take the bytecode address as a parameter and use it for jump slots, `GETPC` values and `exit_tb`'s block pointer. The same wasm serves a block wherever its bytecode sits.
- **Still absolute, to change for a cache:** helper table indices, the address of `tci_tb_ptr`, and the budget counter's address, which is per engine. Helpers need a stable numbering; the counter needs to move behind `env`.
- **The bytecode is not position-independent** (helper addresses, the engine pointer, hook user data), so a cache cannot be validated against it. With library addresses pinned, the guest PC plus CPU flags is the key, checked against the guest bytes.
- **Each engine translates its own copy** with its own constants. Sharing compiled code between engines needs those constants behind `env` too.

## Correctness

- **CPU unit tests** under wasm: 10 of 10. Five are the existing tests and `cpu_fault_mid_block_resumes_exactly`; five run them again with every block compiled at its first entry and fail unless compiled code ran and no block was rejected.
- **A fault inside compiled code**: a read fault raised on iteration 513 of a compiled loop stops with `rip` at the faulting load, the instructions before it applied and those after it not, and resumes at the same instruction after the page is made readable. The check that the fault came from compiled code is made right after the fault, before any other block has run.
- **Ten guest programs** (`sw_vers`, `ls`, `plutil`, `defaults`, `cksum`, `openssl md5` and `sha1`, `bc -l`, `awk` with floating point, `echo`) print identical output with the tier off, at its default, and with every block compiled eagerly.
- **TextEdit**: 0 of 786,432 pixels differ from native in every run with the tier that was compared (9 warm documents and one cold).
- **A cold launch** (empty overlay, one run each): 34.5 CPU s with the tier against 75.8 s without; 80,102 blocks compiled, none rejected.
- **Native ctest** with a guest root: 9 of 9. The tier is not in native builds.

**Write faults are not precise on `main`**, on any engine, native included: after a write to a read-only page the store is dropped, the block runs to its end, and after the page is made writable the store is not redone. Unicorn's store path sets the exit request and returns where the load path leaves through `cpu_loop_exit_restore`, and [patch 0001](../third_party/patches/unicorn/0001-exit-checks-only-for-memory-hooks.patch) removes the exit check stock Unicorn relies on after a store. The tier reproduces the interpreter's behaviour exactly, so it is neither better nor worse. It is not changed here.

## Limits

- **Memory.** Peak RSS of a warm TextEdit launch rises from 3.00 GiB to 3.45 GiB, of a cold one from 2.87 GiB to 3.63 GiB. Nothing the tier compiles is ever freed.
- **Short programs.** Unchanged within the noise: `echo` 0.455 against 0.472 CPU s with the tier, `sw_vers` 0.819 against 0.795 (three interleaved runs each).
- **Table slots are never reused.** Compiled code of a flushed code buffer stays in the function table until the instance dies.
- **Tail calls.** Chaining needs the WebAssembly tail-call extension. Without it the first module should fail to compile and the tier continue without chaining; that fallback has not been exercised.
- **Synchronous compilation.** `new WebAssembly.Module` on the calling thread; in a browser the emulator has to run in a worker.
- **The tier's block queue is global**, not per engine; any engine's flush empties it.

## Fixtures

Three programs through Unicorn's public API, no Champagne ([wasm-emitter/](wasm-emitter)): `replay` retires 34.6 M x86 instructions of hashing, list walking and sorting; `loop` is the kill gate's three-instruction loop, 6.0 M instructions; `pingpong` is the same loop split into two blocks. Five interleaved trials, CPU s:

| | `main` | Tier off | Tier, threshold 50 |
| --- | --- | --- | --- |
| Replay | 0.680 [0.676–0.704] | 0.675 [0.675–0.681] | 0.249 [0.245–0.253] |
| Loop | 0.128 [0.128–0.130] | 0.136 [0.135–0.138] | 0.018 [0.018–0.019] |
| Two-block loop | 0.170 [0.168–0.195] | 0.192 [0.191–0.193] | 0.024 [0.023–0.025] |

With the tier off the two loops cost 6–13% more CPU than on `main` at equal or lower wall time: the interpreter is compiled twice, once with the tier's checks, and the likely cause is V8 optimizing the larger module on a worker thread. Native Unicorn takes about 0.16 s on the replay and 0.005 s on the loop. In the replay fixture every page is executable, so every store still takes the softmmu slow path.

## History

- **64-bit TCG registers** ([#2](https://github.com/codebutler/Champagne/pull/2)): the interpreter ran x86-64 guests with every 64-bit value as a pair of 32-bit registers. Warm TextEdit went from 53.7 to 45.4 CPU s.
- **Kill gate**: a first emitter, one block per module with 256 fixed slots, ran the three-instruction loop in 0.021 CPU s against a gate of 0.060 and the interpreter's 0.13, and passed the fault test above. TextEdit was 4% slower with it; it only showed that hot code could be fast and faults exact.

## Reproduce

```sh
CHAMPAGNE_TESTS=ON tools/build-node-wasm.sh build-wasm
node build-wasm/tests/champagne_unit_tests.js cpu          # 10 tests

CHAMPAGNE_ROOT=/path/to/root CHAMPAGNE_METRICS=1 node build-wasm/launcher/champagne.js \
    --root /guest --overlay /overlay /usr/bin/sw_vers       # prints a TIER report at exit
CHAMPAGNE_WASM_TIER=0 ...                                   # interpreter only
CHAMPAGNE_WASM_TIER=50:5 ...                                # threshold 50, options 1 + 4

mkdir fixtures && cd fixtures                               # macOS host
../docs/wasm-emitter/build-fixtures.sh ../build-wasm head tier
CJS=./replay-head.cjs TIER=50 node ../docs/wasm-emitter/fixture.mjs replay
```

Options are a bit mask: 1 chaining, 2 inline exit and budget checks, 4 inline TLB, 8 direct calls inside a module; the default is all. TextEdit trials use `tools/attribution/run.py` with `--seed`, `--budget block` and builds made with `CHAMPAGNE_ATTRIBUTION=ON`; `docs/wasm-emitter/pixcmp.py A.png B.png` counts differing pixels. Raw results: [fixtures](wasm-emitter/results/fixtures.jsonl), [TextEdit](wasm-emitter/results/textedit.tsv).
