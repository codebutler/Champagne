# A persistent compiled-code cache: feasibility

**Go, staged.** TextEdit's translations are deterministic run to run, and
99.65–100 % of what each workload executes is in Apple's libraries plus dyld
and the commpage. A cache built from TextEdit already covers 95–99 % of what
Calculator and Stickies execute, and Calculator's covers 99.8 % of
TextEdit's. One condition: libraries must sit at the same address in
every process, which Champagne does not do today. Each app gets its own
layout, so absolute-address keys from TextEdit match **0 %** of Calculator's
library code. The kernel already chooses every library's address, so pinning
it is a small kernel change. The cache is worth building **as the delivery
mechanism for the wasm emitter's output**, not as a cache of today's TCI
bytecode: translation is only about 5 % of wasm CPU.

Sample sizes: 3 warm native TextEdit runs, 2 Calculator, 1 Stickies, 1
sw_vers, 1 cold native TextEdit, and 2 wasm TextEdit plus 1 wasm Calculator.
All figures come from December 2026 runs on the shared M1 Pro (one-minute
load 8–28) against Snow Leopard 10.6.7 (10J4139). Every run went to the
first document window (the attribution runner's document mark) from the warm
overlay made by `tools/make-warm-overlay.sh`, unless marked cold. Native runs
used the AArch64 TCG back end with the budget off. Wasm runs used the TCI
build under Node with the block budget and the progress clock.

## How it was measured

The attribution build (`-DCHAMPAGNE_ATTRIBUTION=ON`) gained:

* **A per-translation record.** Unicorn patch 0004 calls an optional
  observer at the end of `tb_gen_code`, once host code exists. It passes the
  TB's guest address, `cs_base`, `flags`, `cflags`, size, instruction count,
  the host code and the number of TCG ops. `blocks.csv` now has those
  columns plus an FNV-1a hash of the block's guest bytes.
* **A code dump.** `CHAMPAGNE_CODE_DUMP` writes every translation's guest
  bytes and host code: AArch64 natively, TCI bytecode under wasm.
* **An image map.** Each image registration prints an `IMAGE` line: the
  task, its `__TEXT` range, the slide and the guest path.
* **Runner and analysis.** `run.py --program app --app PATH` measures any
  application to its first document, and `--code-dump` passes the dump
  through. `tools/attribution/codecache.py` (determinism, regions, coverage,
  size, hot) produces every table below.

A **block** is one translation. Its **executed instructions** are entries ×
static instruction count. Blocks are **distinct** by their key; two keys are
used:

* **absolute:** guest address, guest-byte hash, `cs_base`, `flags`, `cflags`;
* **image-relative:** the image path and offset in place of the address
  (code outside any image keeps its address).

```sh
R="python3 tools/attribution/run.py --root $ROOT --native build-attr/launcher/champagne \
   --wasm build-wasm-attr/launcher/champagne.js --counts block --code-dump --seed $WARM"
$R --out T --engine native --budget off --program textedit --runs 3
$R --out T --engine native --budget off --program app --app /Applications/Calculator.app/Contents/MacOS/Calculator --runs 2
$R --out T --engine wasm --budget block --program textedit --runs 1
tools/attribution/codecache.py determinism T/native-textedit-*      # also: regions, coverage A B, size A [B], hot
```

## 1. Determinism

### Within one app, translations are identical run to run

| Comparison | TextEdit task: distinct keys found | Executed found | Whole run (all processes): distinct | Executed |
| --- | --- | --- | --- | --- |
| 3 warm native runs, every ordered pair | 99.995–100 % | 100.0 % | 99.964–99.999 % | 100.0 % |
| 2 warm native Calculator runs | 99.999 % | 100.0 % | 99.968–99.988 % | 100.0 % |
| warm run vs cold run (empty overlay) | 99.76–99.79 % | 100.0 % | 93.4 / 99.3 % | 96.8 / 99.7 % |
| 2 warm wasm TextEdit runs | 99.998–99.999 % | 100.0 % | 99.996 % | 100.0 % |
| native vs wasm, warm | 95.3 / 99.8 % | 98.4 / 99.8 % | 86.5 / 99.9 % | 87.1 / 99.9 % |

Every comparison gives the same answer:

* **Placement:** every image was at the same address in every process.
  That held for 276 task/image pairs across the TextEdit runs and the cold
  run, 290 across the Calculator runs, and 307 between the two wasm runs
  and between native and wasm.
* **TB flags:** one combination, `cs_base` 0, `flags` 0x40c2b0, `cflags`
  0xff000000. That held for every one of the 2.39 M translations that
  produced code, across all trials, native and wasm.
* **Code:** no address was translated with two different byte contents
  within a run.
* **The small differences are all "not translated in the other run".**
  Different background work happens to run before the document (font
  generation in the cold run; more daemon progress under the slower wasm
  build). None were moved code or changed flags.

Two differences depend on the back end, not on the guest:

* **Block boundaries.** At one libSystem address, AArch64 made a
  512-instruction block and TCI a 381-instruction one: the back ends stop
  long blocks at different op-buffer and code-size limits (0.5 % of wasm
  TextEdit's executed instructions). A cache must be built by the back end
  that uses it.
* **Host code is never byte-identical, even for identical guest blocks.**
  * Natively, all 234,462 matched blocks had host code of the same length
    but different bytes (161 of 208 bytes in one example).
  * Under wasm, all 362,423 matched blocks had TCI bytecode of the same
    length, but only 3.7 % of its 4-byte words differed. The differing word
    in the examples is the 32-bit operand of a `movi` (`0x0ed4a038` in one
    run, `0x16ba7228` in the other): a linear-memory pointer.
  * The code embeds host values that vary per run: the `uc` and TB
    pointers (checked for TCI), plus helper addresses and
    code-buffer-relative branches natively (not checked individually).

### Why it is deterministic, and what has to be pinned

* **No ASLR.** 10.6 has no per-launch library randomization outside the
  dyld shared cache, and Champagne has no shared cache
  (`shared_region_check_np` returns EINVAL), so dyld loads each dylib on
  its own.
* **The kernel already picks every library's address.** Of the 113
  libraries loaded in these runs, 109 have `__TEXT` vmaddr 0. The other
  four (PrintCore, Metadata, Kerberos, Print) prefer addresses below 4 GiB,
  inside `__PAGEZERO`, so they are placed the same way. dyld reserves each image with
  `vm_allocate(0, image size, VM_FLAGS_ANYWHERE)`, then maps its segments
  `MAP_FIXED` inside the reservation. Champagne answers the reservation
  first-fit from 0x100000000 (`AddressSpace::find_free`). The result is
  deterministic for a given program and sequence of allocations.
* **Already fixed:** the executable (10.6 binaries are not PIE:
  0x100000000), dyld (0x7fff5fc00000, not slid), the commpage
  (0x7fffffe00000) and the main stack.
* **Not pinned across programs.** TextEdit and Calculator share 95
  libraries; only one of them, dyld, sits at the same address in both. The
  executable's size and the library load order shift everything after it:
  libSystem is at 0x100029000 in TextEdit and 0x10055c000 in Calculator.
* **Guest bytes are slide-independent.** x86-64 `__TEXT` has no text
  relocations (dyld's rebasing and binding write only `__DATA`). So the
  image-relative key matches across apps wherever the absolute key fails
  (section 3).
* **Translated code is slide-dependent.** TCG turns RIP-relative operands
  and branch targets into absolute guest constants, and the TB records its
  own address.
* **Runtime-generated code exists but is small.** Calculator ran 26 blocks
  in heap memory (0.35 % of its executed instructions). They start with an
  MXCSR-setup prologue, typical of the graphics stack's code generators.
  TextEdit, Stickies and sw_vers ran none. They were at the same address
  with the same bytes in both Calculator runs, but nothing guarantees that.
  The byte hash in the key keeps them safe, and they are not worth
  shipping.

**To make keys identical across programs, pin library placement.** The
choice is between two ways:

* **A library address table** (recommended first): an address for every
  system dylib and bundle, fixed at build time from the root. The kernel
  uses it when a task asks for `vm_allocate(ANYWHERE)` with the size of
  the Mach-O it has just opened and read. All 548 dylibs (368 MiB of
  segments) and 1,213 bundles (174 MiB) in the root fit in the 1 GiB that
  10.6 reserves for its shared region (0x7fff80000000–0x7fffc0000000).
  Nothing else changes for dyld: it still rebases into `__DATA`.
* **A real dyld shared cache:** implement `shared_region_check_np` and
  `shared_region_map_np`, and generate the cache with
  `update_dyld_shared_cache` from the root. This pins libraries the way 10.6
  does, and also removes most of dyld's own work (8.4 % of TextEdit's
  executed instructions, 19 % of sw_vers'). It is a bigger kernel feature,
  and the root image would carry a cache of several hundred MB alongside or
  instead of the dylibs.

## 2. Where the work is

Executed-instruction share and distinct blocks (image-relative key) for the
program's own process. "Whole run" adds the daemons it started (fontd,
fontworker, coreservicesd, lsregister, lssave).

| Workload | Executed, millions | Distinct blocks | System libraries | dyld | Commpage | App binary | Runtime-generated |
| --- | --- | --- | --- | --- | --- | --- | --- |
| TextEdit | 397 | 106,155 | **90.39 %** · 103,449 blocks | 8.35 % · 2,166 | 1.26 % · 31 | 0.001 % · 509 | 0 |
| TextEdit, whole run | 1,096 | 129,205 | 91.73 % · 125,737 | 6.71 % · 2,183 | 1.54 % · 31 | 0.01 % · 1,254 | 0 |
| Calculator | 516 | 117,447 | 91.19 % · 113,883 | 7.28 % · 2,351 | 1.18 % · 32 | 0.005 % · 1,155 | 0.35 % · 26 |
| Stickies | 372 | 93,912 | 90.06 % · 91,131 | 8.73 % · 2,187 | 1.21 % · 31 | 0.002 % · 563 | 0 |
| sw_vers | 8.4 | 13,947 | 79.70 % · 11,886 | 19.04 % · 1,978 | 1.26 % · 28 | 0.002 % · 55 | 0 |

The app binaries themselves are almost nothing. Shippable fixed code
(libraries, dyld, commpage) is 99.65–100 % of execution in every workload.
Within the libraries, TextEdit's process spends 36.9 % in CoreFoundation,
26.5 % in libobjc, 13.4 % in libSystem, 6.8 % in CarbonCore, 2.3 % in
CoreGraphics and 1.9 % in LaunchServices.

**Execution is concentrated in few blocks.** TextEdit's whole run, with
blocks merged by image-relative key across processes:

| Blocks entered at least | Blocks | Share of blocks | Share of executed instructions | Share of host code |
| --- | --- | --- | --- | --- |
| 1 | 129,205 | 100 % | 100 % | 100 % |
| 10 | 52,881 | 40.9 % | 99.90 % | 40.9 % |
| 100 | 22,085 | 17.1 % | 99.43 % | 16.4 % |
| 1,000 | 8,138 | 6.3 % | 97.42 % | 6.1 % |
| 10,000 | 2,446 | 1.9 % | 88.97 % | 1.8 % |

The wasm run gives the same shape: at least 100 entries is 18.3 % of blocks
and 99.55 % of executed instructions.

**Processes duplicate translation.** Each guest process has its own Unicorn
instance, so a library block runs through the translator once per process.

* Native TextEdit's whole run: 234,465 translations for 129,205 distinct
  image-relative blocks.
* Absolute keys merge only to 203,446, because fontd, coreservicesd and
  TextEdit each place libraries differently.
* lsregister runs twice, and every key of its second process is a repeat.

**The wasm build also retranslates within a process.** Its code buffer is
32 MiB per process (Unicorn's default for 32-bit hosts), but TextEdit alone
produced 49.6 MB of TCI bytecode. The buffer filled, was flushed, and
52,635 of TextEdit's blocks were translated again.

* The wasm whole run made 362,434 translations for 136,000 distinct blocks.
  Process duplication and flushes like this explain why the attribution
  report counted about 490K translated instances.
* Translation is 4.9 % of wasm CPU, so a larger buffer
  (`uc_ctl_set_tcg_buffer_size`) would save part of that 5 %. It is
  independent of a persistent cache.

## 3. Coverage across apps

Each app's own process, looked up in the set from one whole run of
another app:

| Lookup | Key | Distinct library blocks found | Library execution found | All execution found |
| --- | --- | --- | --- | --- |
| Calculator in TextEdit | absolute | 0.0 % | 0.0 % | 8.3 % (dyld, commpage) |
| Calculator in TextEdit | image-relative | **77.0 %** | **94.8 %** | 94.8 % |
| Stickies in TextEdit | absolute | 2.7 % | 0.1 % | 10.1 % |
| Stickies in TextEdit | image-relative | **80.3 %** | **99.2 %** | 99.3 % |
| TextEdit in Calculator | absolute | 0.0 % | 0.0 % | 9.6 % (dyld, commpage) |
| TextEdit in Calculator | image-relative | **84.7 %** | **99.8 %** | 99.8 % |

**One cache serves many apps once placement is pinned.** The overlap holds in
both directions. TextEdit uses little that Calculator lacks; Calculator's
missing 5 % is mostly libraries TextEdit barely uses:

| Image | Share of Calculator's executed instructions |
| --- | --- |
| QuartzCore | 3.31 % |
| CoreGraphics | 0.56 % |
| runtime code | 0.35 % |
| ColorSync | 0.25 % |
| ImageIO | 0.16 % |

Training on a few apps of different kinds (text, layer-backed UI, document
browsers) should close most of that gap. Measuring how fast the union
saturates is the next experiment.

## 4. Cache key and invalidation

### The key

A cached block may be used only when everything that shaped its
translation is the same:

| Component | Why | Observed variety |
| --- | --- | --- |
| guest address | the code embeds absolute guest addresses | pinned libraries make it per-library constant |
| guest byte length and hash | identifies the code; also covers HLE patches, which rewrite guest bytes | — |
| `cs_base`, `flags`, `cflags` | QEMU's own TB identity: CPU mode, address size, `OSFXSR`, count limit | one combination in every run |
| CPU model and control registers | decoding depends on CPUID (Penryn: SSE4.1, no SSE4.2 or AVX) and on CR0/CR4 | fixed by `UnicornCpu` |
| translator build | front end, optimizer, back end and Champagne's Unicorn patches (patch 0001 changes memory-op exit checks) | a version stamp |
| hook configuration | hooks change the generated code: the block hook (`CHAMPAGNE_BUDGET=block`), breakpoints (`CHAMPAGNE_BREAK`), memory and code hooks (attribution `exact`) | use the cache only in the default configuration |
| back end | TCI and AArch64 split long blocks differently | part of the build stamp |

The byte hash must be checked against current guest memory before a cached
block is used. Skipping the check is safe only for a page known to come
unmodified from a pinned, read-only, file-backed mapping of a known image
UUID; that one check can be done when the image is mapped.

### Invalidation today, and why a content-keyed cache survives it

| Event | Path |
| --- | --- |
| Guest store to an executable page | Patch 0003 gives executable pages `TLB_NOTDIRTY`. The store takes `notdirty_write`, which calls `tb_invalidate_phys_page_fast` and drops the TBs on that page (`cputlb.c`, `translate-all.c`). |
| Kernel write into guest memory (`read` into a buffer, copy-on-write, exec) | `AddressSpace::wrote` calls `Cpu::code_written` for executable regions, which calls `uc_ctl_remove_cache` and then `tb_invalidate_phys_range`. |
| `mprotect`, `munmap` | `UnicornCpu::protect` drops the range's TBs (`uc_ctl_remove_cache`); unmapping removes them with the region. |
| Code buffer full | `tb_flush`: every TB of that process goes (section 2). |

All of these drop live TBs and none touch a persistent store. Because the
store is keyed by content, the next lookup either re-validates the hash and
reuses the entry, or misses and translates normally. Nothing needs to
invalidate the persistent cache except a change of build stamp.

Self-modifying or generated code just misses. None appeared in library
code in these runs.

### Where Unicorn would consult it

1. **`tb_find`** (`cpu-exec.c`) calls `tb_lookup__cpu_state`
   (`tb-lookup.h`): first the per-CPU jump cache, then `tb_htable_lookup`.
   Only on a miss does it call `tb_gen_code`.
2. **`tb_gen_code`** (`translate-all.c`) is where a persistent cache plugs
   in, before `gen_intermediate_code`:
   * look up (address, `cs_base`, `flags`, `cflags`);
   * hash the current guest bytes for the cached length;
   * on a match, copy the code into `code_gen_buffer`, apply relocations,
     fill `size`, `icount`, `jmp_reset_offset` and `jmp_target_arg`, write
     the restore data that `encode_search` would have produced, and
     continue at `tb_link_page`.
3. **Going through `tb_link_page` keeps everything else unchanged.**
   Page tracking, store-triggered invalidation, chaining by `goto_tb`, and
   fault restore by `cpu_restore_state` all still work.

What the stored entry must therefore hold:

* the code;
* its relocations (TB pointer in `exit_tb`, `uc` pointer, helper
  addresses, `goto_tb` slots);
* the per-instruction restore data, which is not counted in the sizes
  below;
* the TB fields above.

For the wasm emitter the natural unit is different: one module or function
per block or per hot region. It imports memory, the helper table and the
engine state, so it needs no host relocations; given pinned libraries, its
guest constants are fixed too. What gets stored is wasm, and installing it
means instantiating it and registering a TB that points at it.

## 5. Size

Distinct blocks by image-relative key. "Program" is the application's own
process; "whole run" includes the daemons it started. Gzip is level 9.
Native host code includes a block-hook call per block, as the production
wasm build does.

| Set | Blocks | Guest instructions | Guest bytes · gzip | 64-bit TCG ops | AArch64 code · gzip | TCI bytecode · gzip |
| --- | --- | --- | --- | --- | --- | --- |
| TextEdit, program | 106,155 | 514 K | 2.02 MB · 1.08 MB | 3.50 M | 42.1 MB · 7.9 MB | 49.6 MB · 5.2 MB |
| TextEdit, whole run | 129,205 | 620 K | 2.44 MB · 1.31 MB | 4.25 M | 50.8 MB · 9.8 MB | 60.5 MB · 6.4 MB |
| ∪ Calculator, programs | 133,989 | 655 K | 2.60 MB · 1.38 MB | 4.45 M | 53.1 MB · 10.1 MB | 62.3 MB · 6.5 MB |
| ∪ Calculator, whole runs | 156,839 | 760 K | 3.01 MB · 1.61 MB | 5.20 M | 61.7 MB · 12.0 MB | 73.2 MB · 7.7 MB |

The TCI columns come from the wasm runs, which saw slightly larger sets:

* blocks: 111,128 / 136,000 / 138,437 / 163,371;
* 32-bit TCG ops: 5.50 M / 6.73 M / 6.90 M / 8.14 M.

TCI's 32-bit host splits 64-bit operations into pairs, so it has more ops
for the same blocks.

Per block, guest code averages 4.8 instructions and 19 bytes. The AArch64
code averages 393 bytes (11.9 bytes per 64-bit TCG op) and TCI 445 bytes
(9.0 bytes per 32-bit op). The host-code side is about 20× the guest code.

### Wasm estimate

A wasm emitter targets a 64-bit TCG (wasm has `i64`), so its input is the
native op counts above: 4.25 M ops in 129 K blocks for TextEdit's whole
run.

**Assumption: 8–16 bytes of wasm per TCG op, plus about 40 bytes per
block** (function header, locals, entry and exit). Two things anchor it:

* **The measured AArch64 density**, 11.9 bytes per op, about three 4-byte
  instructions. A register back end is a reasonable proxy for how much
  machine work an op needs.
* **Wasm's binary encoding:**
  * a register-to-register op as `local.get, local.get, op, local.set` is
    about 7 bytes;
  * an inlined softmmu TLB check for a guest load or store is 40–60 bytes;
  * a helper call is about 10–20 bytes.

This is an assumption, not a measurement. The emitter being built in
parallel will give the real ratio, and the numbers below should be redone
then.

| Set | Wasm raw | Wasm gzip (3–5×) | Only blocks entered ≥ 100 times (≈17 % of the code, 99.4 % of executed instructions) |
| --- | --- | --- | --- |
| TextEdit, whole run | 39–73 MB | 8–24 MB | 7–12 MB raw, 1.4–4 MB gzip |
| ∪ Calculator, whole runs | 48–90 MB | 10–30 MB | 8–15 MB raw, 1.7–5 MB gzip |

The gzip ratio is assumed, from three anchors: AArch64 code here
compressed 5.2×, TCI bytecode 9.5×, and this project's own wasm32
launcher 3.1× (2,043,476 bytes raw, 667,749 gzip; wasm-spike.md).

For scale, the spike's chunked root working set for TextEdit was about
80 MB gzip. A hot-block cache of 2–5 MB is small beside it; a full cache of
10–30 MB is comparable to a large framework.

## Go/no-go

**Go**, as a part of the emitter work, in this order:

1. **Pin library placement in the kernel** with a build-time address table
   (section 1). This is a proposal, not yet prototyped. It is cheap and
   testable on its own, and it is what lets absolute keys work across
   processes and apps.
2. **Raise the wasm TCG buffer** so TextEdit stops flushing it. That
   removes 52 K retranslations; it is a one-line change, measured
   separately.
3. **Add a content-keyed cache shared by all processes** to the emitter.
   * Each process has its own Unicorn instance today, so pinning alone only
     makes keys equal. Sharing the store is what saves work: TextEdit's 234 K
     native translations per launch would become about 129 K.
   * Persisted in IndexedDB (or the Cache API) in a browser, keyed as in
     section 4, filled as blocks reach the emitter's hot threshold and
     loaded at startup, so every app after the first starts warm.
4. **Ship an AOT set**: the blocks entered at least about 100 times across
   a training corpus of apps, compiled at build time, as one module per
   library, delivered with the root image. Estimated 1.7–5 MB gzip for
   TextEdit plus Calculator.

### Why not cache today's TCI bytecode

Translation is about 5 % of wasm CPU (attribution report: 4.9 %), so a TCI
cache caps out near a 5 % saving, roughly 3 CPU seconds of 53. The cache
pays only where producing code is expensive: the emitter's wasm generation
and the browser's compile. The attribution report also found at least
94.8 % of execution happens after a block's 100th entry. So a runtime tier
that compiles hot blocks already captures most of the speedup. The AOT
cache's own contribution is the compile CPU and latency on each launch,
plus the roughly 5 % of execution that would run before tier-up. **Measure
the emitter's compile cost per block before building step 4.** If
compiling about 22 K hot blocks costs less than a few CPU seconds, steps
1–3 are enough.

### Main risks

* **Pinning and dyld:** the address table must match what dyld reserves
  (size of the image it just read), keep working for `dlopen` of bundles
  and plug-ins, and fall back cleanly when a range is taken.
* **Key completeness:** missing one input (a hook, a CPU feature, a
  Unicorn patch) runs the wrong code silently. Mitigations: a strict build
  stamp, a byte-hash check on every install, and a debug mode that
  translates anyway and compares.
* **Fault restore:** cached code needs exact restore data and relocations,
  or a fault partway through a block restores the wrong state. This is
  the same proof the attribution report asks of the emitter.
* **Corpus drift:** a different root (another 10.6.x build, or HLE patches
  changing guest bytes) invalidates shipped entries. Hashes make that safe
  but turn the cache cold, so the cache is per root image.
* **Browser storage and compile caching:** quotas, eviction, and whether
  compiled modules can be kept across sessions (browsers have moved from
  storing `WebAssembly.Module` objects to caching compiled code behind
  `compileStreaming`). Verify on the target browsers before relying on
  either.
* **Size:** a full cache across many apps could exceed the libraries
  themselves. Ship hot blocks only.
* **Runtime-generated code:** graphics-stack code generators (Calculator
  0.35 %) will always miss. That is harmless but should be watched for apps
  that lean on them.

Raw trials (per-translation CSVs and code dumps, about 100 MB per run) are
not committed. The summary JSON for every table is in
[code-cache/](code-cache/).
