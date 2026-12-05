# A WebAssembly emitter for the interpreter: first step and kill gate

**Both pass.** With 64-bit TCG registers the wasm32 interpreter brings TextEdit's warm first document from 51.0 to 42.1 CPU s, pixel-identical to native. A first emitter then runs the gate's three-instruction loop in **0.021 CPU s** against the gate's 0.060 and the interpreter's 0.13–0.17, and a guest fault raised inside compiled code stops at the exact instruction with the right registers and resumes there.

TextEdit is still 8.6 times native (4.9 s), against a target of 3. The emitter here is the gate's, not the throughput design: one block per module, no chaining, a helper call for every guest memory access.

## Step 1: 64-bit TCG registers

The interpreter ran x86-64 guests with 32-bit TCG registers because its width followed the host pointer, so every 64-bit guest value was a pair of registers. [The patch](../third_party/patches/wasm/0002-64-bit-registers-on-wasm32.patch) fixes the width at 64 while host pointers stay 32 bits:

- helper adapters take six `uint64_t`, one per parameter, instead of twelve halves, and helper calls pass one register per argument;
- the spill frame is sized in registers rather than in `long`;
- the default code buffer stays at 32 MiB (it would have become 1 GiB per engine);
- 64-bit atomics are allowed on wasm, which has them.

All figures are from one Apple M1 Pro under Node 26.13.1, trials interleaved in one session, `nice 10`. CPU seconds are median [range].

| Measure | `main` (`e571e17`) | 64-bit registers (`1d9489a`) | Branch head, tier off |
| --- | --- | --- | --- |
| TextEdit warm first document, 3 trials, load 20–28 | 53.69 [51.72–54.91] | 45.36 [44.70–46.45] | |
| TextEdit warm first document, 3 trials, load 7–12 | 51.03 [50.21–51.46] | | 42.05 [41.68–42.10] |
| Replay control, 5 trials | 0.845 [0.843–0.849] | 0.679 [0.676–0.682] | 0.661 [0.659–0.677] |
| Three-instruction loop, 5 trials | 0.168 [0.167–0.175] | 0.128 [0.126–0.129] | 0.133 [0.131–0.135] |

TextEdit is CPU at the first-document mark from `tools/attribution/run.py` with the warm overlay and the block budget. Native took 4.88 s [4.75–5.01] in the first cohort. The replay control and the loop are in [wasm-emitter/](wasm-emitter): 34.6 M and 6.0 M x86 instructions through Unicorn's public API.

| Pass criterion | Result |
| --- | --- |
| The two CPU unit tests, under wasm | Pass, with the two budget tests and a new mid-block fault test (5 of 5) |
| Full native ctest with a guest root | 9 of 9 on the branch |
| Wasm TextEdit document pixel-identical to native | 0 of 786,432 pixels differ, in 9 of 9 documents from the branch (6 with the tier off, 3 with it on) |
| Replay control no slower than `main` | 20% less CPU |
| Warm TextEdit no slower than `main` | 15.5% less CPU at `1d9489a`, 17.6% less at the head |

Two notes on those rows. `gui_multitask` failed once on `main` itself while four builds were running (load above 20) and passed on the branch at load 8; the branch changes no native code path and only adds a unit test. And the unit tests had never been linked for wasm: `CHAMPAGNE_TESTS=ON tools/build-node-wasm.sh` now builds them. Seven tests of the root image and the host file layer fail under Node there, for want of a real filesystem; none touches the CPU.

At the branch head the loop costs 4% more CPU than at `1d9489a` with the tier off, while its wall time is lower. The interpreter is compiled twice (below); the likely cause is V8 optimising the larger module on a worker thread, which was not measured.

## Step 2: the kill gate

### The emitter

[tci-wasm.inc.c](../third_party/wasm-tier/tci-wasm.inc.c) is a minimal emitter written for the gate rather than a backport of ktock's: it was quicker, and it starts from a different place. It translates a block's **interpreter bytecode**, when the block becomes hot, instead of emitting wasm beside the bytecode for every block at translation time.

- A block entered `N` times is translated into one wasm function `f(env, sp) -> i64`, instantiated synchronously, and installed in a slot of the main module's function table. `CHAMPAGNE_WASM_TIER=N` turns it on; the default is off.
- The 16 TCG registers are wasm locals. No TCG temporary lives across blocks, so nothing is loaded on entry or written back on exit.
- Branches inside a block become nested wasm blocks. A `goto_tb` chained to the block's own start is a wasm `loop`. One chained elsewhere returns the target's bytecode address and the dispatcher continues there, in compiled code if that block has any.
- Every `goto_tb` reads its jump slot when it runs, as the interpreter does, so Unicorn's chaining and unchaining need no invalidation. Compiled code is dropped when the code buffer is flushed or an engine closes.
- Helpers are called through the table with the adapters' uniform signature; softmmu loads and stores call the softmmu helpers with theirs.
- A block with an op the emitter does not know, or a backward branch inside it, stays interpreted.

The interpreter is built twice from one body: `tcg_qemu_tb_exec` runs the copy with the tier's checks only when a threshold is set. With the checks in the single copy, the loop fixture was 19% slower with the tier off.

### Gate 1: the loop

`add rax,3; sub rcx,1; jnz`, 2,000,003 iterations, one block chained to itself ([loop.c](wasm-emitter/loop.c)). Five interleaved trials at load 8:

| Engine | CPU s | Per x86 instruction |
| --- | --- | --- |
| Interpreter, `main` | 0.168 [0.167–0.175] | 28 ns |
| Interpreter, 64-bit registers | 0.128 [0.126–0.129] | 21 ns |
| **Compiled, threshold 2** | **0.021 [0.021–0.026]** | **3.5 ns** |
| Compiled, threshold 64 | 0.022 [0.020–0.022] | 3.7 ns |
| Gate | 0.060 | |
| Native Unicorn (earlier measurement) | about 0.005 | 0.8 ns |

The time includes translating, instantiating and V8's own compilation of the module. One block was compiled and entered once; each iteration still calls the exit-check helper.

Through the launcher, the 10 M-iteration loop program of `run.py` took 1.13 CPU s [1.13–1.14] with the tier off and 0.60 [0.59–0.60] with `CHAMPAGNE_WASM_TIER=16`, three interleaved trials each. Starting Node and dyld is roughly half a second of both.

The replay control gives a wider view: 68 blocks compiled, none rejected, 9.2 M entries into compiled code, and the right result.

| Replay control, 5 trials | CPU s |
| --- | --- |
| Interpreter, `main` | 0.845 [0.843–0.849] |
| Interpreter, branch head | 0.661 [0.659–0.677] |
| Compiled, threshold 2 | 0.373 [0.372–0.377] |
| Compiled, threshold 64 | 0.372 [0.370–0.377] |
| Native Unicorn (earlier measurement) | 0.16 |

### Gate 2: a fault inside compiled code

`cpu_fault_mid_block_resumes_exactly` in [test_cpu.cpp](../tests/unit/test_cpu.cpp) runs a seven-instruction loop whose third instruction loads through a pointer that walks off a readable page into an unreadable one. On iteration 513 the run must stop with:

- `rip` at the load, not at the block's start;
- the two instructions before it done for that iteration (`rax` 513, `rsi` advanced);
- the three after it not done (`rbx`, `r8`, `rcx` as iteration 512 left them).

The page is then made readable, and the same instruction must resume and the loop finish with the right sums.

Under wasm the test runs twice, the second time as `wasm_tier_cpu_fault_mid_block_resumes_exactly` with every block compiled at its first entry. That variant checks, right after the fault and before any other block has run, that the loop's block was compiled, entered and not rejected. The four older CPU tests get the same second run, so a protection fault, a trap and two budget stops are also raised from compiled code. All ten pass on a build made from scratch by `tools/build-node-wasm.sh`, with its flags: `-sSUPPORT_LONGJMP=wasm` for Unicorn and `-fwasm-exceptions` for Champagne.

It works without any unwinding code in the emitter:

- Before a call through an adapter the generated code stores the op's bytecode address in `tci_tb_ptr`, which is what `GETPC()` reads. A softmmu helper gets the address after its op as its return-address argument. Both are the values the interpreter uses.
- Guest state reaches `env` through the same stores in the same order as when interpreted.
- The helper's `longjmp` is a wasm exception. The compiled function has no handler, so it unwinds to `cpu_exec`.
- `cpu_restore_state` then finds the guest instruction exactly as it does for interpreted code. The registers in wasm locals are dead at that point by construction.

### What the gate does not show

**End-to-end throughput.** Warm TextEdit with `CHAMPAGNE_WASM_TIER=64` renders the pixel-identical document in 42.83 CPU s [42.20–43.49] against 41.01 [41.00–41.91] with the tier off (three interleaved trials each, load 5): 4% slower. The likely reasons, none measured separately: only 256 blocks can be compiled, every block entry checks a table, and every block transfer returns to the C dispatcher. The gate shows hot-loop speed and fault correctness. It says nothing yet about a launch.

## A fault the tests found on `main`: write faults are not precise

The first version of the fault test used a store. It failed on every engine, native included, with the tier on or off: after a write to a read-only page the run reported the right fault address, but `rip` was the start of the block, the instructions after the store had run, and after the page was made writable the store was never redone.

Unicorn's store path calls the hook, sets the exit request and returns (`qemu/accel/tcg/cputlb.c`, `UC_ERR_WRITE_PROT` and `UC_ERR_WRITE_UNMAPPED`), where the load path leaves through `cpu_loop_exit_restore`. Stock Unicorn then stops at an exit check emitted after every memory access. Champagne's [patch 0001](../third_party/patches/unicorn/0001-exit-checks-only-for-memory-hooks.patch) removes those checks when no valid-access hook is installed, on the stated ground that faults raise an exception anyway. For writes they do not.

It is not changed here: it is in the native path and outside this step. The likely fix is to leave the store path through `cpu_loop_exit_restore(uc->cpu, retaddr)` as the load path does. The test in this branch uses a load, which is precise everywhere.

## The throughput design, and what these two steps decide for it

Nothing in steps 1 and 2 blocks an item below. Three choices made here will have to change, and they are marked.

| Item | Where it stands | What it needs |
| --- | --- | --- |
| Region compilation | The emitter reads bytecode that stays in the code buffer, so a region can be formed from any set of blocks when they are hot. Registers need no hand-over between blocks. | Several blocks in one function with a dispatch on entry; a second label space per member |
| Direct chaining | Targets are read from the jump slots at run time, one load and compare per `goto_tb` | Inside a region, bind the target at compile time and drop the code when `tb_set_jmp_target` changes that slot (one function) |
| Guest registers in locals | Done for TCG registers. Guest registers live in `env` and are loaded and stored by the bytecode's own ops. | Keeping guest registers in locals across a region means not translating those `ld`/`st` ops one for one, and writing back before anything that can fault. That is new analysis, not a change to what exists. |
| Inline TLB fast path | Not done: every guest access is a helper call. The bytecode's memory ops carry the access size and MMU index. | The softmmu TLB layout at emit time. Stores also need `main`'s patch 0003, without which every store takes the slow path. |
| Budget charged in generated code | The budget is a block hook and the exit request is a helper: two calls per block entry, compiled or not | Emit both as ordinary TCG ops at the head of the block in the front end, with the counter at a fixed offset from `env`. The emitter then needs nothing. Unicorn's comment there warns that a branch at the block head upsets liveness, so this is not a one-line change. |
| Low tiering threshold | Thresholds 2 and 64 cost the same on the replay control | **To change:** 256 static slots and a 4,096-entry direct-mapped block table are gate-sized. One module and instance per block will not scale to tens of thousands of blocks; regions cut the count. |
| Persistent ahead-of-time cache keyed by guest PC | Not compatible as generated | **To change:** generated code holds absolute addresses as constants: the bytecode address for `GETPC`, `exit_tb`'s block pointer, jump-slot addresses, helper table indices, `&tci_tb_ptr`. A cached module must take a block base as a parameter and express the first three relative to it, and bind helpers by a stable number. |
| | | The bytecode itself is not position-independent either (helper addresses, the engine pointer of the exit check, the budget hook's user data), so a cache cannot be validated by comparing bytecode. Its key has to be the guest bytes and CPU flags, plus the build. |
| | | Each engine translates its own copy of a block with its own constants. Sharing compiled code between the 11 engines of a TextEdit launch needs those constants moved behind `env`. |
| Helper calls | **To change for speed:** through the adapters, an extra call and six `i64` arguments each | Call helpers by their real signatures. The bytecode does not carry them, so the call op needs a type tag or the emitter a table by helper address. |

Two further constraints for whoever builds the next step:

- Compilation is synchronous `new WebAssembly.Module` and `Instance`. Browsers restrict that on the main thread, so the emulator has to run in a worker, as already planned.
- The tier's tables are global, not per engine. Any engine's flush or close drops all compiled code.

## Noticed in passing

The interpreter port's `qemu_anon_ram_alloc` returns memory without zeroing it under Emscripten. Champagne maps all guest memory from its own buffers with `uc_mem_map_ptr`, so guest RAM does not come from it; it is left as it is.

## Reproduce

```sh
tools/build-node-wasm.sh build-wasm                     # the launcher
CHAMPAGNE_TESTS=ON tools/build-node-wasm.sh build-wasm  # and the unit tests
node build-wasm/tests/champagne_unit_tests.js cpu       # 10 tests, 5 of them with the tier

mkdir fixtures && cd fixtures                           # the two fixtures, macOS host
../docs/wasm-emitter/build-fixtures.sh ../build-wasm head tier
../docs/wasm-emitter/trials.sh 5 head+tier > trials.jsonl
python3 ../docs/wasm-emitter/summarize.py trials.jsonl

CHAMPAGNE_WASM_TIER=64 node build-wasm/launcher/champagne.js --root /guest --overlay /overlay /usr/bin/sw_vers
```

To compare with another build, build it in its own directory, give `build-fixtures.sh` its name without `tier` if it lacks the tier, and list it in `trials.sh`. TextEdit trials use `tools/attribution/run.py` with `--seed`, `--budget block` and builds made with `CHAMPAGNE_ATTRIBUTION=ON`; `docs/wasm-emitter/pixcmp.py A.png B.png` counts differing pixels. Raw results: [fixtures](wasm-emitter/results/fixtures.jsonl), [TextEdit](wasm-emitter/results/textedit.tsv).
