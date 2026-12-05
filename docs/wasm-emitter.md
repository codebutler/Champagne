# The WebAssembly tier above the interpreter

**Warm TextEdit's first document takes 16.8 CPU s (15.2 s of wall time) with the tier, against 39.6 s on the interpreter alone, pixel-identical to native. The target is 15 CPU s (3× native).** The tier by itself reached 20–21 s; compiling each piece of guest code once for all of an app's processes, instead of once per process and per retranslation, took off another 4.6 s ([below](#one-function-per-piece-of-guest-code)).

| Warm TextEdit first document | CPU s | × native |
| --- | --- | --- |
| Interpreter, 32-bit TCG registers (`e571e17`) | 53.7 | 11.0 |
| Interpreter, 64-bit registers (`314b898`) | 41.68 [41.28–41.76] | 8.5 |
| The same with the tier | 22.86 [22.80–24.29] | 4.7 |
| Interpreter, `main` at `3304383` (pinned libraries, growable buffer) | 39.55 [39.43–39.92] | 8.1 |
| The same with the tier, block threshold 50 | 20.23 [19.67–20.25] | 4.1 |
| `main` at `737d14c`, the same tier | 21.39 [19.40–21.42] | 4.4 |
| One function per piece of guest code | **16.83 [16.58–17.24]** | **3.4** |
| Native | 4.88 | 1 |

All figures are from one Apple M1 Pro under Node 26.13.1, `nice 10`, trials interleaved within a session; CPU seconds are median [range] of process CPU at the first-document mark (`tools/attribution/run.py`, warm overlay, block budget). CPU seconds are the gate; wall time is the elapsed time of the same runs, reported beside it from here on. The machine was shared, and repeated cells differ by up to ±1.5 s. The sections from "What each part contributes" to "What would get under 15" were measured on the tier before functions were shared, against `314b898`.

## How it works

[tci-wasm.inc.c](../third_party/wasm-tier/tci-wasm.inc.c) is included in the interpreter in the Emscripten build. It is on by default under wasm; `CHAMPAGNE_WASM_TIER=0` turns it off and `CHAMPAGNE_WASM_TIER=N` sets the threshold.

- **Tiering.** Each `TranslationBlock` carries an entry counter and a function slot. A block entered 50 times is queued; 32 queued blocks, or 256 further entries of queued blocks, make a batch.
- **Translation.** A batch is translated from the blocks' *interpreter bytecode* into one wasm module, a function per block, instantiated synchronously. The module's element segment writes its functions into slots the main function table is grown by.
- **A function** is `f(env, sp, base) -> i64` with the semantics of interpreting that bytecode. The 16 TCG registers are wasm locals; no TCG temporary lives across blocks, so nothing is loaded on entry or stored on exit. `base` is the address of the block's bytecode, and generated code refers to the bytecode only relative to it.
- **Chaining.** Every `goto_tb` reads its jump slot when it runs, as the interpreter does, so Unicorn's chaining and unchaining need no invalidation. A jump to the block's own start is a wasm loop. A jump to a block that has a function is a tail call of it, found through that block's header. Anything else returns to the C dispatcher.
- **Sharing.** A function holds nothing of the engine or the block it was compiled from, and a table keyed on the guest code gives every block of the same code the same function ([below](#one-function-per-piece-of-guest-code)).
- **Inlined, with the helper as slow path:** the exit-request test and the block budget at the head of every block, and the softmmu TLB fast path of every guest load and store.
- **Faults.** Before a helper call the code stores the bytecode address the interpreter would have had. Guest state reaches `env` through the same stores in the same order as when interpreted. A helper's `longjmp` is a wasm exception that unwinds through the function, and `cpu_restore_state` finds the guest instruction as it does for interpreted code.

In a warm TextEdit launch 85,000 blocks get hot. The tier compiles 28,100 functions for them, in 1,150 modules and 17.5 MB of wasm (620 bytes a function); the other 56,900 blocks reuse one. No block was rejected. Translating takes 0.05 s in total and instantiating 0.16 s.

## One function per piece of guest code

TextEdit's launch runs 11 processes, each with its own Unicorn engine, and most of what they execute is the same library code at the same addresses ([#3](https://github.com/codebutler/Champagne/pull/3) pins them). An engine also translates a block again after every invalidation and flush. Before this change each of those blocks was compiled separately: 66,000 functions and 41 MB of wasm for 28,000 distinct pieces of guest code.

| Interleaved, three runs each (cold: one) | `main` at `737d14c` CPU s | Wall s | Shared functions CPU s | Wall s |
| --- | --- | --- | --- | --- |
| Warm TextEdit | 21.39 [19.40–21.42] | 18.8 | **16.83 [16.58–17.24]** | 15.2 |
| Warm Calculator | 22.60 [20.89–22.63] | 19.8 | 18.43 [17.75–18.45] | 16.7 |
| Cold TextEdit | 30.69 | 27.3 | 25.66 | 23.4 |

Peak RSS falls from 3.46 to 3.28 GiB warm and from 3.64 to 3.41 GiB cold. With sharing switched off in the same build (`CHAMPAGNE_WASM_TIER=50:7`, one earlier session of three runs) TextEdit was back at 21.6 s, so the gain is the sharing and not the changes that made it possible.

**What makes a function shareable.** The bytecode of a block holds three things that belong to one engine: the engine pointer that the exit-check and hook helpers take, the address of the engine's block budget counter, and the block's own addresses. The third was already relative to the function's `base` parameter. The engine pointer is now read from `env` before those helper calls, and the constant the bytecode loads for it is left out of the function; the budget counter is reached through a field of the CPU state. Direct calls between the functions of a module are gone, since they tied a function to its batch; they had not moved TextEdit. A function that calls a helper with some other host pointer (an instruction hook's) is marked private and not shared.

**The key** is the guest address, `cs_base`, the CPU flags and translation flags of the block, a hash of the engine's configuration (its hook counts, whether it has a block budget, the tier's options), and the guest bytes themselves, compared in full. It is taken when the block is entered: a block being entered is valid, so the bytes in guest memory are the ones it was translated from. A block looks for a function at its third entry and again when it becomes hot; only if there is none is it queued for compilation.

**The key determines the code.** With option 16 every reuse translates the reusing block again and compares the result with the function it is about to take. Over a warm TextEdit, a cold TextEdit and a Calculator launch, 177,522 reuses were checked and none differed. The first version of the check found 88% different: the dead engine-pointer constant, since removed.

**What is still per engine: Unicorn's own translation.** Every engine still translates every block to bytecode, hot or not; a profile of the shared build puts that at 1.6 s of the 14.8 s of main-thread time. Sharing translations between engines was studied in [shared-translations.md](shared-translations.md): engines would have to share a code buffer or copy and relocate each other's blocks. It was not built here: what it could save is the repeated part of that 1.6 s, and the cheaper of the study's two routes was estimated at 3–6 days.



## Memory

The tier keeps at most 32 MB of generated wasm (`CHAMPAGNE_WASM_TIER_MB`, 0 for no limit). Past that it drops every function it has compiled: their table slots are emptied, so the modules become garbage, the share table is cleared, and blocks go back to the interpreter and count again. That happens only at a safe point, before a CPU runs and when no CPU is running, so no compiled function is on the stack; each engine forgets its blocks' functions when it next runs. TextEdit and Calculator stay under the default and never drop.

**What a drop gives back.** Under Node's `--expose-gc` the tier collects right after a drop and prints the process RSS on both sides: 36–39 MiB per drop with an 8 MB budget, 17–20 MiB with 4 MB. That is 4.4 MiB of RSS per MiB of live wasm (V8's baseline and optimized code, its copy of the module, metadata), so the default bounds the code the tier keeps alive at about 140 MiB.

**What it costs**, warm TextEdit, two interleaved runs each:

| Budget | Drops | Functions compiled | Wasm compiled | CPU s | Wall s | Peak RSS |
| --- | --- | --- | --- | --- | --- | --- |
| `main` (no budget) | – | 28,100 | 17.5 MB | 16.49 [16.39–16.59] | 14.9 | 3,358 MiB |
| 32 MB (default) | 0 | 28,100 | 17.5 MB | 16.39 [16.33–16.45] | 14.9 | 3,360 MiB |
| 16 MB | 1 | 29,400 | 18.3 MB | 17.01 [16.73–17.29] | 15.5 | 3,364 MiB |
| 8 MB | 4 | 56,800 | 35.4 MB | 19.26 [19.15–19.37] | 17.1 | 3,310 MiB |
| 4 MB | 13 | 93,100 | 58.1 MB | 21.56 [21.41–21.70] | 18.9 | 3,329 MiB |
| 2 MB | 50 | 171,100 | 106.7 MB | 24.52 [24.10–24.95] | 21.9 | 3,403 MiB |
| Tier off (one run) | | | | 39.51 | 39.3 | 3,105 MiB |

With the default budget against `main` at `0993ed3`, three interleaved runs each on a machine at load 11: TextEdit 20.83 [20.56–20.86] against 20.31 [20.19–21.64] CPU s (wall 19.4 against 18.6), Calculator 21.49 [20.14–22.20] against 22.25 [21.89–22.77], a cold TextEdit 29.50 against 30.19. The same pair at load 3 was 16.05 and 17.11 against 15.99 and 16.63: CPU seconds on this machine rise with its load, which is why trials are interleaved.

A drop late in the launch costs about 0.6 CPU s; dropping while most of the code is still in use costs what it takes to compile it again. TextEdit is pixel-identical to native at every budget, 50 drops included.

**Peak RSS is a poor measure of this.** The process's 3.1 GiB is guest memory, most of it touched in the last seconds of the launch, and the tier adds about 250 MiB at the peak. Capping live wasm at half (8 MB) lowered the peak by 40–65 MiB, and a 2 MB budget raised it: the garbage of 50 drops outran the collector. So about 75 MiB of the tier's 250 is live code that a drop returns, and the rest is not: by elimination the compilers' working memory and what the allocator keeps after them, which only compiling less would reduce. That part was not measured directly.

**Module size** matters little. With 128 blocks to a module (`CHAMPAGNE_WASM_TIER_BATCH`, default 32) the launch has 458 modules instead of 1,150 and peaks 20 MiB lower; with 512, 220 modules and 36 MiB lower. CPU is unchanged within the noise (16.05–17.11 s at 32, 16.29–17.01 at 128, 16.27–16.53 at 512).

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
| Direct tail calls inside a module | No measurable change on TextEdit (two pairs of runs); 5% on the replay control. Removed when functions became shared: a direct call ties a function to its batch. |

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
| One translation per guest block | In the published block data the 95 K hot block instances are 56 K distinct (engine, address) pairs and 47 K distinct addresses: most duplicates are blocks translated again within one engine after an invalidation, the rest the same library code in another of TextEdit's 11 engines. | Up to a third less wasm: that share of term 1 and part of term 2. **Done for compiled code, above: 58% less wasm, 4.6 CPU s.** |
| Less wasm per block | Slow paths (helper calls, the TLB miss, the transfer sequence) are about half of the 600 bytes and could be functions shared by a module | 30–40% of term 1 |

The first two are the ground of the persistent cache studied on the `code-cache` branch. This tier is built to fit them:

- **Block base passed in.** Functions take the bytecode address as a parameter and use it for jump slots, `GETPC` values and `exit_tb`'s block pointer. The same wasm serves a block wherever its bytecode sits.
- **Still absolute, to change for a cache:** helper table indices and the address of `tci_tb_ptr`, which are constants of one build.
- **The bytecode is not position-independent** (helper addresses, the engine pointer, hook user data), so a cache cannot be validated against it. With library addresses pinned, the guest PC plus CPU flags is the key, checked against the guest bytes.

## Correctness

- **CPU unit tests** under wasm: 18 of 18. Seven are the existing tests, `cpu_fault_mid_block_resumes_exactly` and the two write-fault tests of [#5](https://github.com/codebutler/Champagne/pull/5); seven run them again with every block compiled at its first entry and fail unless compiled code ran and no block was rejected.
- **Reuse between CPUs**: four tests run a test twice, on two CPUs one after the other with their memory at different host addresses. The second must compile nothing, take every function from the first, pass the reuse check on each, and raise its read fault, write fault and budget stop exactly as the first.
- **A fault inside compiled code**: a read fault raised on iteration 513 of a compiled loop stops with `rip` at the faulting load, the instructions before it applied and those after it not, and resumes at the same instruction after the page is made readable. The check that the fault came from compiled code is made right after the fault, before any other block has run.
- **Ten guest programs** (`sw_vers`, `ls`, `plutil`, `defaults`, `cksum`, `openssl md5` and `sha1`, `bc -l`, `awk` with floating point, `echo`) print identical output with the tier off, at its default, with every block compiled eagerly, and eagerly with the reuse check.
- **TextEdit**: 0 of 786,432 pixels differ from native in every run with the tier that was compared, warm and cold (more than twenty). Calculator's first window is pixel-identical between `main` and the shared build in all four runs.
- **A cold launch** (empty overlay, one run each): 34.5 CPU s with the tier against 75.8 s without; 80,102 blocks compiled, none rejected.
- **Native ctest** with a guest root: 9 of 9. The tier is not in native builds.

**Write faults** were not precise when the tier was written; [#5](https://github.com/codebutler/Champagne/pull/5) fixed the store path, and its tests run through compiled code as well: a store that faults leaves through the softmmu helper with the address after its op, as a load does.

## Limits

- **Memory.** Peak RSS of a warm TextEdit launch is 3.28 GiB against 3.03 GiB without the tier. The budget bounds the compiled code, about a third of that difference ([Memory](#memory)).
- **Short programs.** Unchanged within the noise: `echo` 0.455 against 0.472 CPU s with the tier, `sw_vers` 0.819 against 0.795 (three interleaved runs each).
- **Dropping is all or nothing.** There is no eviction of cold functions: past the budget everything goes, and what is still hot compiles again.
- **Tail calls.** Chaining needs the WebAssembly tail-call extension. Without it the first module should fail to compile and the tier continue without chaining; that fallback has not been exercised.
- **Synchronous compilation.** `new WebAssembly.Module` on the calling thread; in a browser the emulator has to run in a worker.
- **The tier's block queue is global**, not per engine; any engine's flush empties it.
- **Self-modifying code.** A block's function is shared under the bytes it was translated from, so code rewritten in place gets another function and the old one stays, unused, with its table entry.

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
node build-wasm/tests/champagne_unit_tests.js cpu          # 18 tests

CHAMPAGNE_ROOT=/path/to/root CHAMPAGNE_METRICS=1 node build-wasm/launcher/champagne.js \
    --root /guest --overlay /overlay /usr/bin/sw_vers       # prints a TIER report at exit
CHAMPAGNE_WASM_TIER=0 ...                                   # interpreter only
CHAMPAGNE_WASM_TIER=50:5 ...                                # threshold 50, options 1 + 4
CHAMPAGNE_WASM_TIER_MB=8 ...                                # keep at most 8 MB of generated wasm

mkdir fixtures && cd fixtures                               # macOS host
../docs/wasm-emitter/build-fixtures.sh ../build-wasm head tier
CJS=./replay-head.cjs TIER=50 node ../docs/wasm-emitter/fixture.mjs replay
```

Options are a bit mask: 1 chaining, 2 inline exit and budget checks, 4 inline TLB, 8 sharing (the default is these four), 16 the reuse check. TextEdit trials use `tools/attribution/run.py` with `--seed`, `--budget block` and builds made with `CHAMPAGNE_ATTRIBUTION=ON`; `docs/wasm-emitter/pixcmp.py A.png B.png` counts differing pixels. Raw results: [fixtures](wasm-emitter/results/fixtures.jsonl), [TextEdit](wasm-emitter/results/textedit.tsv).
