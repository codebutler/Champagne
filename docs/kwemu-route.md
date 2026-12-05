# CPU route for the wasm build: the AArch64 chain, measured

**Do not build the AArch64 chain. Put a wasm emitter inside Unicorn's TCG instead (route c), and start by giving the wasm32 interpreter 64-bit TCG registers.**

The chain works: kwemu builds as a freestanding module and ran real Unicorn-generated AArch64 to the correct result with no Linux. On a realistic guest workload it used **1.13 CPU s against 0.88 s for the existing interpreter**, because Unicorn's code calls a helper at every block entry and at every guest store. With both of those removed from the emitter the chain reaches 0.48 s on a first run and 0.28 s once warm. Applied to TextEdit's first document that is about **45–55 CPU s on the main thread** against 63.4 s of process CPU today and the 24 s ceiling, before V8's background compiles are counted, for six to ten weeks of work in three codebases. A direct emitter lands in the same range for less work, with cheaper helper calls and no second translator.

## Sources and notation

| Prefix | Tree |
| --- | --- |
| `uk:` | [codebutler/unkernel](https://github.com/codebutler/unkernel/tree/f16000f0e259ff31a7f08c4126c7c2b042dbfbbb) at `f16000f` (kwemu is `src/`, `include/kw_emu.h`, `js/core/jit.ts`) |
| `U:` | `third_party/unicorn/qemu/` at Unicorn `8028ec43` with this repository's patches |
| `T:` | the TCI tree `tools/build-node-wasm.sh` materialises (same Unicorn plus the interpreter port) |
| `Q:` | [ktock/qemu-wasm](https://github.com/ktock/qemu-wasm/tree/0ef7b4e2814b231705d8371dd7997f5b72e70baf) at `0ef7b4e` |

Baselines come from [wasm-attribution.md](wasm-attribution.md): TextEdit warm first document 63.41 [62.23–65.19] CPU s, interpreter loop 61.81%, about 268–313 M block entries of five instructions each, 489–547 K translated blocks.

## What was measured

A 1,086-byte x86-64 program ([work.c](kwemu-route/work.c): hash table, list walk, quicksort, byte loops, calls and returns; clang `-Os`, frame pointers, no SSE) ran on native Unicorn. [capture.c](kwemu-route/capture.c) then dumped the warm state at its native addresses: the CPU object, the softmmu TLB, guest RAM and the code buffer with every `goto_tb` already patched. [replay.mjs](kwemu-route/replay.mjs) maps those pages into a standalone kwemu and runs the AArch64 from the first block to the guest's final return. It checks `rax` against the native result on every run. The workload retires 34,648,306 x86 instructions in 7,467,549 block entries (4.6 per entry, TextEdit has 5.0) across 69 blocks.

Helpers are stand-ins written as guest AArch64: `ret` for the exit check, a table lookup for `helper_lookup_tb_ptr`, one store for the softmmu store helpers. They cost the chain almost nothing, while the interpreter control runs Unicorn's real helpers, so the comparison favours the chain.

| Engine (Node 26.13.1, M1 Pro, 5 interleaved trials, load 23) | CPU s, median [range] | Wall s | ns per x86 instruction | AArch64 per x86 |
| --- | --- | --- | --- | --- |
| Chain, code as Unicorn generates it | 1.130 [1.103–1.143] | 0.846 | 32.6 | 9.3 |
| Chain, exit-check call removed | 0.848 [0.830–0.872] | 0.588 | 24.5 | 9.1 |
| Chain, stores inline | 0.853 [0.842–0.926] | 0.647 | 24.6 | 8.0 |
| Chain, both | 0.478 [0.470–0.504] | 0.324 | 13.8 | 7.8 |
| Chain, both, kwemu's TLB check emitted twice | 0.518 [0.513–0.541] | 0.349 | 14.9 | 7.8 |
| Chain, both, kwemu lowered to memory32 | 0.438 [0.431–0.453] | 0.303 | 12.6 | 7.8 |
| kwemu decoded tier only, as generated | 1.379 [1.372–1.403] | 1.411 | 39.8 | 9.3 |
| kwemu decoded tier only, both | 0.847 [0.840–0.854] | 0.832 | 24.4 | 7.8 |
| Unicorn TCI, wasm32 ([control.c](kwemu-route/control.c)) | 0.883 [0.876–0.901] | 0.942 | 25.5 | — |
| Unicorn native, AArch64 | 0.160 [0.151–0.163] | 0.160 | 4.6 | — |

A cohort at load 5 gave the same ordering (chain 1.046 and 0.450, TCI 0.853). Once kwemu has compiled its regions, later passes in the same process take 0.639 s as generated and **0.283 s** with both changes (8.2 ns per x86 instruction, 3.1× the interpreter, 1.8× slower than native). The gap between CPU and wall is V8 optimising the modules on worker threads. [Trial files](kwemu-route/results)

The two variants edit the captured buffer, not Unicorn. "Exit-check call removed" turns the `bl helper_check_exit_request` at the head of each block into a `nop`. "Stores inline" clears `TLB_NOTDIRTY` on data pages so the emitted fast path is taken. Differencing gives the cost of one helper transition inside kwemu: 34 ns per exit check and about 52 ns per store on a first run, 17 ns per exit check when warm. The store count (about 4.5 M) is inferred from the drop in executed AArch64 instructions.

## 1. Can kwemu stand alone?

Yes, and it already does. `uk:include/kw_emu.h:5-8` describes "a freestanding library with no allocator and no global mutable state". From the pinned source, Zig 0.16.0 built the JIT object in 35 CPU s and `wasm-ld` linked it alone into a 600 KB module whose only imports are the three JIT host functions. An earlier register-only probe (a three-instruction loop) reproduced on that rebuild.

| Dependency | What kwemu expects | Where |
| --- | --- | --- |
| Address translation | Walks the embedder's page tables itself: RISC-V Sv48 layout, 4 KiB pages, never writes PTEs. Three TLBs live in `kw_cpu`. | `uk:include/kw_emu.h:18-32`, `uk:src/emu/kwemu.zig:435-478` |
| Faults, exceptions, SVC | Returned as events from `kw_run`; it "never blocks, never re-enters the kernel". `SVC` is `KW_EV_SYSCALL` with pc past it. | `kw_emu.h:106-136,165-177`, `uk:src/a64/tier.zig:248-250` |
| Signals | None. State is in `kw_regs` whenever `kw_run` returns; the kernel builds frames. | `kw_emu.h:54-55` |
| Register and thread state | Caller-owned `struct kw_regs` (x0–x30, sp, pc, nzcv, fpcr, fpsr, tpidr_el0, v0–v31). One `kw_cpu` per host thread. | `kw_emu.h:93-104,57-61` |
| Interrupts, preemption | A pointer polled at block ends, and an instruction budget. | `kw_emu.h:151-153` |
| Code cache | Fixed arrays inside the 9 MiB `kw_cpu`: 32 K block-table entries, 448 K decoded ops of which 128 K can hold compiled blocks, 1,024 module slots, 16 blocks per module, 32 KiB emit buffer. | `kwemu.zig:107-121`, `uk:src/emu/jitcore.zig:70-72,105` |
| Wasm creation | Three imports: `kw_host_jit_caps`, `kw_host_jit_compile`, `kw_host_jit_free`. The JS host does `new WebAssembly.Module`, `new Instance` and `table.set` synchronously. No JSPI, no Asyncify, no table growth: the slots are 1,024 stub functions linked into the module. | `jitcore.zig:125-130,220-241`, `uk:js/core/jit.ts:333-340` |
| Granularity and tiers | A block is up to 64 instructions inside one page. A module is a region of up to 16 blocks on any pages. Blocks run in a decoded-op interpreter until they have retired 2^17 instructions, then compile. | `tier.zig:34`, `jitcore.zig:105,256-261`, `uk:build.zig:43` |
| Pointer width | wasm64 only. unkernel ships a memory32 build by lowering the linked module with Binaryen, and the JIT then emits memory32 modules. | `kwemu.zig:918`, `jitcore.zig:67,1064-1066`, `uk:.agents/kernel.md:427-447` |

The lowering was reproduced here: `wasm-opt --memory64-lowering --table64-lowering` on the standalone module, then the replay with a memory32 JIT, gave the correct result and the fastest row above. That is how kwemu would sit beside a wasm32 Champagne: a second module importing the same memory.

Library API, against what exists:

| Wanted | Status |
| --- | --- |
| Register file | `struct kw_regs` |
| Memory base | `cpu->phys_base` plus page tables. An identity table works unchanged; a flat mode is a patch (section 3). |
| translate(pc), run | `kw_run(cpu, regs)`; lookup and decode are implicit in it (`kwemu.zig:855-906`) |
| invalidate(range) | `kw_flush_tlb_range(cpu, start, end)` (section 4); `kw_flush_tlb_all` for `tb_flush` |
| Call-out hook | Missing. Today a helper can only be reached by `SVC` (return from `kw_run`, re-enter) or as guest code. Compiled code already calls kwemu's own interpreter through the table for untranslated instructions (`uk:src/a64/jit/emit.zig:207-214`), which is the mechanism to extend. |

Extraction is zero work. Embedding is not: a call-out op (decoder, interpreter, JIT family and tests, per `uk:.agents/a64/tier.md` "Adding an op"), flat memory, larger caches, the lowered build, and surviving a helper's `longjmp` through `kw_run`. Two to three weeks.

## 2. Unicorn's `tcg/aarch64` emitter on a wasm host

**It can be built into wasm32.** The backend is chosen by a CMake host-macro switch with no Emscripten case (`third_party/unicorn/CMakeLists.txt:206-283`), and nothing under `U:tcg/aarch64` uses host assembly. `TCG_TARGET_REG_BITS` follows pointer width only when the backend header leaves it undefined (`U:include/tcg/tcg.h:57-66`), while `TCG_TYPE_PTR` follows `UINTPTR_MAX` on its own (`tcg.h:311-315`). Defining 64 in the AArch64 header gives 64-bit registers with 32-bit pointers, the shape generic TCG already supports for x32 (`U:tcg/i386/tcg-target.h:31-36`).

Six places in the emitter assume 8-byte pointers, each a few lines:

| Place | Problem on ILP32 |
| --- | --- |
| `U:tcg/aarch64/tcg-target.inc.c:1650-1677` | The TLB fast path loads `mask` and `table` with one 64-bit `LDP` and asserts their offsets |
| `:1692` | A 32-bit addend is added to a 64-bit guest address, leaving garbage above bit 31. kwemu's memory32 mode wraps addresses, which absorbs it. |
| `:1083,1085` | `0xffffUL << s` with shifts up to 48 |
| `:2813,2846` | Spill frame sized with `sizeof(long)` |
| `:1371` | `atomic_set` of a 64-bit instruction pair in the jump patch |
| `U:accel/tcg/translate-all.c:778` | 1 GiB default code buffer; cap it at 128 MiB so every `B` and `BL` stays in range |

**memory64 removes those six and nothing else.** Chrome 133 and Firefox 134 ship it. Safari has it in Technology Preview 251 and the 27.3 beta notes of 2026-11-16, with no stable release found ([caniuse](https://caniuse.com/wf-wasm-memory64), [Safari 27.3 notes](https://developer.apple.com/documentation/safari-release-notes/safari-27_3-release-notes)). It costs a bounds check per access: unkernel measured its JIT 8–27% faster on memory32 (`uk:.agents/a64/performance.md:124-127`), and SpiderMonkey's team advises it only above 4 GiB ([post](https://spidermonkey.dev/blog/2025/01/15/is-memory64-actually-worth-using.html)). Champagne peaks at 2.84 GiB. Stay on wasm32.

The structural changes are the same at either width:

| Assumption | Change |
| --- | --- |
| Generated code is a host function (`tcg_qemu_tb_exec`, `tcg.h:1355-1360`) | Override it, as TCI does (`T:tcg/tci/tcg-target.h:192`): set x0, x1, sp and a sentinel lr, run kwemu from the prologue until the sentinel |
| Helpers are host function pointers (`tcg_out_call`, `tcg-target.inc.c:1338-1347`: `BL` within ±128 MiB, else `BLR`) | A wasm table index is not a 4-aligned address. Reserve one 4-byte slot per helper inside the code buffer and register that as the helper's address, so every call is a static `BL` kwemu can bind. There are 554 `DEF_HELPER` lines (both arms of every `#if`) in 30 wasm signatures; the TCI port's uniform adapters (`T:include/exec/helper-adapter.h`) become six `uint64_t` arguments from x0–x5. |
| `GETPC()` is the C return address (`U:include/exec/exec-all.h:399-400`) | A global set from emulated x30 at the call-out, as TCI does with `tci_tb_ptr`. `cpu_restore_state` only does arithmetic on code-buffer addresses and needs no change. |
| `flush_icache_range` | Becomes `kw_flush_tlb_range`. Call sites: `U:tcg/tcg.c:3860` for every new block and `tcg-target.inc.c:1372` for every patch. `tb_flush` calls none (`translate-all.c:1347-1384`) and needs its own notification. |
| Helper `longjmp` (`U:accel/tcg/cpu-exec-common.c:45` to `cpu-exec.c:577`) | A wasm exception under the build's flags. It unwinds through the JIT module and `kw_run`, which was never designed to be abandoned mid-run. Untested. |

Prologue and epilogue run once per unchained transition and need nothing. `goto_tb` is emitted as `ADRP`/`ADD`/`BR x30` and patched to `B target; NOP` (`tcg-target.inc.c:1349-1373`, `1896-1917`). `exit_tb` jumps to the epilogue with `BL` (`:1326`), which kwemu would treat as a call; make it `B`. env stays in x19 with the TLB at negative offsets.

Two properties of this Unicorn decide the result more than any of the above:

- **Every block starts with a helper call.** `gen_tb_start` emits `gen_helper_check_exit_request` where upstream QEMU has an inline load and branch (`U:include/exec/gen-icount.h:33-46`). The block budget adds a second call (`src/cpu/unicorn/attribution.cpp:92-96`).
- **Every guest store calls a helper.** `cpu_physical_memory_is_clean` always returns true (`U:include/exec/ram_addr.h:70-73`), so every RAM page carries `TLB_NOTDIRTY` and the emitted fast path never matches. The captured TLB shows the flag on all 41 pages.

## 3. Memory model

kwemu translates every access. The decoded tier's `load` and `storeChk` index a direct-mapped TLB of 1,024 entries, compare a tag and add an offset (`kwemu.zig:761-791`). Compiled code inlines the same check, about 22 wasm instructions and 55 module bytes per access, and hands the instruction back to the interpreter on a miss (`jitcore.zig:1131-1159`). Unicorn's softmmu fast path is 8–9 AArch64 instructions with three loads before the access itself (`tcg-target.inc.c:1658-1721`), so one x86 access pays four kwemu checks.

Plain base+offset access is available two ways:

- **No change to kwemu:** hand it an identity page table (4 GiB is 1 M entries, 8 MiB, built once). The replay works this way with per-page tables.
- **Flat mode:** have `tlbCheck` emit only the address and make `load`, `storeChk` and `translate` add `phys_base`. Four sites, about 50 lines. It gives up kwemu's tracking of guest stores into code, which this design does not need because only Unicorn's C code writes the buffer.

Emitting the check twice cost 8% (0.478 to 0.518 s), so flat mode is worth about that. Memory is not where the chain loses.

## 4. Invalidation

`kw_flush_tlb_range` is already an explicit invalidate(range) (`uk:src/a64/run.zig:181-183`, `kwemu.zig:322-341`). It drops the exec-TLB entries of the pages. Each block on them is then compared word for word with memory before it next runs: an unchanged block keeps its decoded ops and its compiled code, a changed one is decoded again and its code freed (`kwemu.zig:870-905`). A block that was not yet compiled keeps its progress toward the threshold; a compiled one starts over (`kwemu.zig:896`).

[invalidate.mjs](kwemu-route/invalidate.mjs) measured it on the replay:

| Step | Result |
| --- | --- |
| Flush the 44 KiB code range, nothing changed | 0.06 ms; the next pass recompiled 4 modules, as an undisturbed pass does |
| Patch all 69 blocks in place, flush | 0.008 ms; correct result; 26 modules recompiled |
| Cost of retranslation | That pass took 0.43 CPU s against 0.29 s warm: about 2 ms per patched hot block, mostly the 2^17 instructions it must retire in the decoded tier again |

Unicorn patches each block's jumps when it is created and again the first time each edge is taken, so most invalidations hit blocks kwemu has only just decoded and cost one more decode. Two things were not measured: the exec TLB covers 512 pages while TextEdit's code buffer spans about 30,000 (estimated from block sizes), and a `tb_flush` empties kwemu's caches as well as Unicorn's.

## 5. Code quality and expected speed

kwemu translates decoded blocks, not raw instructions (`uk:.agents/kwemu.md:139-144`).

- **Units:** superblocks of up to 64 instructions in one page with side exits, grouped into regions of up to 16 blocks compiled as one wasm function: a `loop` over a `br_table` (`kwemu.md:182-190`).
- **Registers:** wasm locals, loaded in a prologue and written back at a single exit (`uk:src/a64/jit/emit.zig:363-377`, `uk:src/a64/jit/common.zig:113-121`).
- **Flags:** NZCV is lazy. A flag-setting instruction leaves its operands in locals and a later condition becomes one compare; the packed word is built only on paths that leave (`uk:src/a64/jit/alu.zig:232,394`, `uk:.agents/a64/jit.md:200-215`).
- **Chaining:** inside a region, a branch to another member goes through that member's checked entry (`jitcore.zig:1810`). Indirect branches compare against every member (`uk:src/a64/jit/branch.zig:207-218`). Everything else returns to the `run` loop, about 30 ns per round trip (`kwemu.md:225-226`). Calling the next module directly was tried and rejected (`kwemu.md:509`).
- **Cold code:** a `switch` interpreter over 16-byte ops, 25–30 cycles per instruction (`performance.md:364-366`). A decode costs about 300 host instructions per guest instruction (`performance.md:372-373`).

Hot code is good: 8.2 ns per x86 instruction warm, within 1.8× of native Unicorn. The chain loses elsewhere:

- **Helper transitions.** A `bl` to another page ends a kwemu block. Unicorn's code makes one at every block entry and every store, at 17–52 ns each. TextEdit has about 300 M of the first alone.
- **The cold tier is no faster than TCI.** 24.4 against 25.5 ns with both fixes, 39.8 as generated. A block spends its first 2^17 AArch64 instructions there, about 3,000 entries.
- **Double translation.** Every block is translated by Unicorn, decoded by kwemu, decoded again after each jump patch, and compiled a third time if hot.
- **Cache sizes.** [heat.py](kwemu-route/heat.py) over the published block files puts 11–12 K TextEdit blocks past the 2^17 threshold, holding about 0.8 M AArch64 instructions. kwemu can keep 128 K compiled ops and 16 K region members. unkernel found larger caches no faster on its own workloads (`performance.md:463`); at this scale they have not been tried. The replay's 69 blocks never touch these limits.

unkernel's own figures point the same way. `qemu-x86_64` 10 running inside its guest is the same kind of chain, on another machine: it takes 5.4–60 times as long as native AArch64 under kwemu on programs and 475 times on process spawning, and kwemu "compiles and frees 5–30 times as often" for emulator output (`uk:.agents/x64.md:108-131`).

**TextEdit estimate.** Guest execution (interpreter loop, softmmu helpers, hook dispatch) is about 50 of the 63.4 s; the other 13 s is translation, kernel and services. At the 2^17 threshold 73% of retired instructions come after a block compiles. That is optimistic, since it counts one kwemu block per Unicorn block and each helper call splits one.

| Case | Guest execution | First document, main thread |
| --- | --- | --- |
| Code as generated | 50 × (0.73 × 0.73 + 0.27 × 1.56) = 48 s | 65–72 CPU s: slower than today |
| Exit check and stores inline, flat memory, call-out op, caches enlarged | 50 × (0.73 × 0.32 + 0.27 × 0.96) = 25 s | 45–55 CPU s |

The ratios are the replay's warm and decoded-tier times over TCI's. The totals add the 13 s, 5–10 s of kwemu decoding and module compiles, and 2–5 s for helpers that stay calls. These are main-thread figures, while the 63.4 s baseline is process CPU. V8 optimises each module again on worker threads: in the replay that was about 0.15 CPU s for 185 KiB of modules, a third of process CPU, and unkernel reports 36% on its own workload (`performance.md:377-380`). If it scales with module bytes, TextEdit's hot blocks add on the order of 20 CPU s off the main thread. That is an extrapolation, and it applies to the modules of routes (b) and (c) as well. Both inline fixes would also speed up the interpreter by an unmeasured amount, which narrows the gap further.

## 6. Alternatives

| | (a) AArch64 chain | (b) kwemu's wasm backend on TCG IR | (c) ktock's `tcg/wasm32` backported |
| --- | --- | --- | --- |
| What exists | Both translators, and a probe that runs | The region, slot and host machinery only | A complete backend for QEMU 8.2 |
| New work | ILP32 fixes and executor hooks in the AArch64 emitter; inline exit check and dirty tracking in Unicorn; call-out op, flat memory, cache sizes and unwind tolerance in kwemu | A new TCG backend in Zig or C; kwemu's block cache replaced by one keyed on Unicorn blocks | About 2,240 lines of `tcg_wasm_out_*` and a dispatcher grafted onto the existing 5.0 interpreter; constraint tables and helper typing rewritten for 5.0 |
| Effort | 6–10 weeks | 7–10 weeks | 5–7 weeks |
| Speed, TextEdit first document, main thread | 45–55 CPU s (measured ratios, modelled tiers) | Unmeasured; the highest ceiling | 43–50 CPU s (modelled, nothing measured) |
| Main risk | Three codebases; kwemu's caches at 490 K blocks; `longjmp` through `kw_run` | Most new code, no tests to inherit | Its dispatcher and instance limit need redesign for this workload |

**(b)** kwemu's JIT core is generic over an ISA (`jitcore.zig:927`), but every hook is defined on kwemu blocks: `emitModule` walks `I.ops(cpu, b)` (`jitcore.zig:1549-1556`), and the cache contract is decode and validate of guest instructions at a guest pc (`kwemu.zig:840-853`). TCG ops are not in guest memory and have no raw words to revalidate. The A64 emitter families translate A64 op kinds and do not apply. What transfers is the design: regions, the stub-slot pool, the synchronous compile with a warm call, and the MIT-licensed JS host. That makes (b) a from-scratch backend with a good blueprint.

**(c)** Read at `Q:` `0ef7b4e`:

- Every `tcg_out_*` writes TCI bytecode and wasm side by side (`Q:tcg/wasm32/tcg-target.c.inc:3459-3500`). One module per block. TCG registers are wasm globals (`:252-269`), 64-bit on a 32-bit-pointer host (`Q:tcg/wasm32/tcg-target-reg-bits.h`).
- Softmmu fast path inline, helper import on a miss (`:2150-2240`). Helpers are direct imports with their real signatures (`:1980-2054`), so a helper call is an ordinary wasm call.
- `GETPC()` is the interpreter's pointer, stored before each helper call (`:2107-2111`), so faults restore state exactly as TCI does. The fault-unwind proof the attribution report asked for shrinks to a check.
- A block is interpreted for 1,500 entries, then instantiated synchronously (`Q:tcg/wasm32.h:40`, `Q:tcg/wasm32.c:41-79`). On TextEdit 19.2 K blocks qualify and 78.5% of instructions come after the threshold.
- Known redesign items: nothing chains except a self-loop, so every block transfer returns to a C dispatcher (`tcg-target.c.inc:1833-1862`, `2144-2148`); at most 15,000 live instances (`wasm32.c:107`), fewer than qualify; and instance accounting depends on finalizers that only run because the fork yields under Asyncify (`wasm32.c:147-205`). kwemu's host shows how to do the last without Asyncify (`uk:js/core/jit.ts:188-239`).
- The interpreter Champagne runs today uses 32-bit TCG registers on wasm32 (`T:tcg/tci/tcg-target.h:47-50`), so every 64-bit guest operation is a pair. ktock's emitters assume 64.

The (c) figure is 50 × (0.785 × h + 0.215 × 1.0) + 13 + 6 s, where 6 s is 19 K instantiations at 0.25 ms plus wasm emission at translation, and h is the hot-code ratio to TCI. h is an assumption: 0.35–0.5, the chain's measured 0.32 plus 5–8 s of dispatcher round trips at 20–30 ns each.

Speed does not separate (a) from (c): both are modelled at 43–55 s. Three things do. Under (c) a helper call costs a wasm call, where the chain measured 17–52 ns. The cold tier is Champagne's own interpreter, which can be improved, where the chain's is kwemu's. And each block is translated once.

## 7. Licences

| Component | Licence |
| --- | --- |
| Champagne | LGPL-2.1-or-later (`LICENSE`) |
| Unicorn | GPL-2.0 (`third_party/unicorn/COPYING`) |
| kwemu | GPL-2.0-or-later on all 53 files under `uk:src/` and on `kw_emu.h`; `uk:js/core/jit.ts` is MIT |
| ktock backend | `tcg-target.c.inc` and `tcg-target.h` carry MIT notices; `Q:tcg/wasm32.c` is GPL-2.0-or-later |

A built Champagne is already distributed as a whole under GPL-2.0 because it links Unicorn (`README.md:83-86`). "Or later" code may be combined under version 2, and LGPL-2.1 section 3 permits Champagne's own files in a GPL work, so adding kwemu or ktock's backend changes nothing: the combined binary stays GPL-2.0, Champagne's sources keep their LGPL headers, and each added file keeps its notice. Loading kwemu as a second wasm module on the same memory should be treated as one combined work. The practical duty is unchanged: offer complete corresponding source for whatever wasm is served, including any patched kwemu and its build recipe. This is a reading of the texts, not legal advice.

## Reproduce

[build.sh](kwemu-route/build.sh) builds the guest workload, the capture tool against the native build's Unicorn, the TCI control against the Emscripten build, and three standalone kwemu modules (default, doubled TLB check, memory32-lowered). [run.sh](kwemu-route/run.sh) captures once and runs the interleaved trials and the invalidation probe. The two `.patch` files carry context lines of kwemu source, GPL-2.0-or-later. Both scripts take their inputs from the environment: `ZIG` (0.16.0), `UNKERNEL` (a checkout at `f16000f`), `NATIVE_BUILD`, `WASM_BUILD` and `WASM_OPT`. The capture tool executes native JIT code and needs a shell that permits it.

```sh
OUT=/tmp/kwemu-route docs/kwemu-route/build.sh
cd /tmp/kwemu-route && TRIALS=5 nice -n 10 /path/to/docs/kwemu-route/run.sh
python3 docs/kwemu-route/heat.py docs/wasm-attribution/blocks/wasm-textedit-block-exact-warm-time-1796174914241576000.csv.gz 8 7
```

Not reproduced here: nothing ran in a browser, kwemu was never linked into Champagne, the AArch64 emitter was not compiled for wasm32, and no part of ktock's backend was built. The estimates for (b) and (c) are models.

## Recommendation

**Route (c): backport ktock's `tcg/wasm32` emitter into Unicorn's TCG, on top of the existing interpreter, with its instance accounting redone the way kwemu's host does it.** Chaining hot blocks inside wasm, as kwemu's regions do, is the follow-on that would lift the result; it is not in the estimate below.

**Estimate.** Five to seven engineer-weeks to a tested prototype that passes the two CPU tests and renders the TextEdit document, aiming at 43–50 main-thread CPU s for the warm first document against 63.4 s of process CPU today. Background compilation by V8 comes on top and is unmeasured. The 24 s ceiling is not reachable at ktock's or kwemu's thresholds, which leave 21–27% of instructions in the interpreter. A 100-entry threshold would leave 4–5%, at the price of compiling 74 K blocks instead of 11–19 K.

**First step: 64-bit TCG registers in the wasm32 interpreter** (`TCG_TARGET_REG_BITS` 64 with 32-bit pointers, helper adapters taking 64-bit arguments). Three to five days. The emitter requires it, and it is the only step that also speeds up cold code. Whether it does is a hypothesis, not a measurement.

Pass, all three, each measured against the current build in the same session with trials interleaved (absolute times on this host move 5–8% with load):

1. `cpu_rep_movs_with_protections` and `cpu_protection_faults` pass, and the TextEdit document is pixel-identical to the native reference.
2. The replay control ([control.c](kwemu-route/control.c)): median CPU seconds over five trials no higher than the current build's. Today that is 0.853 [0.846–0.862] s at load 5 and 0.883 [0.876–0.901] s at load 23.
3. TextEdit warm first document: median process CPU over three trials no higher than the current build's (63.41 [62.23–65.19] s when published).

Fail on any regression. Record the gain; it sets the cold-tier term in every estimate above.

**Kill gate, second step.** Compile one self-looping block to wasm and run it under the interpreter's dispatcher. The fixture is the three-instruction loop of the earlier probe (`48 83 c0 03 48 83 e9 01 75 f6` with `rcx` = 2,000,003: 6,000,009 instructions, one block). The interpreter takes 0.171–0.183 CPU s on it (about 29 ns per instruction), the chain 0.072–0.080 s, native about 0.005 s. Continue only if the whole run comes in under 0.060 CPU s, 10 ns per instruction, and a guest fault raised inside the compiled block resumes with the same register and memory state as the interpreter.
