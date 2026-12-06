# Steady-state benchmarks

Launch time is measured elsewhere ([wasm-attribution.md](wasm-attribution.md)).
These benchmarks measure what happens after launch: typing, editing,
scrolling, resizing, a calculator session and plain computation. Native and
WebAssembly are compared, by CPU time, wall time and, for interactive work,
input latency.

**Headline** (`main` at `9b1269c`, with the wasm tier shared across engines):

* Busy CPU under WebAssembly is **1.2–5.2× native** for the interactive
  workloads and **2.1–2.6×** for the command-line ones.
* Input latency medians stay below 32 ms in every workload but Font Book,
  where WebAssembly falls about 2 s behind while scrolling.
* While waiting for input, the wasm build **spins**: an idle guest costs a
  full core (raw against busy CPU below).
* Natively, **typing in TextEdit costs about 50 ms of CPU per keystroke**.
  Almost all of it is spent looking up translated blocks, not running guest
  code (see Findings).

## Running

```sh
tools/make-warm-overlay.sh build/launcher/champagne "$ROOT" warm      # once; about five minutes
nice -n 10 tools/bench/run.py --root "$ROOT" --seed warm \
    --native build/launcher/champagne --wasm build-wasm/launcher/champagne.js \
    --out bench --runs 3                    # --workloads a,b  --engines native
```

* Runs are interleaved: each round runs every workload on every engine.
* Every run starts from a fresh copy of the warm overlay.
* `bench/results.jsonl` gets one line per run, and `bench/summary.md` the
  medians; `--summary-only` rebuilds the summary.

The interactive workloads drive the application with `CHAMPAGNE_INPUT` and
set `CHAMPAGNE_BENCH`. For them the WindowServer prints:

| Line | Meaning |
| --- | --- |
| `[bench] input start\|end WALL CPU IDLE` | the first step of the input script and the end of its last |
| `[bench] mark NAME WALL CPU IDLE` | a phase boundary (the script's `mark NAME` step) |
| `[bench] latency MS` | an injected key down, mouse down or drag, or scroll, to the next flush by the application that received it |

`CPU` is the kernel thread's CPU time, which runs all guest code. `IDLE` is
the part of it spent while no guest thread could run. **Busy CPU** is
`CPU − IDLE`.

Latency counts only inside the measured phases, after the first mark. Setup
typing before it is excluded. If an event changes nothing on screen, its
"answer" is the next unrelated flush, such as a caret blink.

The script language gained three things for this: `pace MS`, which types
one character every MS milliseconds; `key N,cmd` and `chord cmd+z`, for
modifiers; and `mark NAME` ([development.md](development.md#environment)).

## Workloads

| Workload | What | Measured phase |
| --- | --- | --- |
| `textedit-typing` | type 2,040 characters (60-character lines) at 20 a second; select all, cut, paste three times, undo twice; scroll 25 steps down and 25 up | typing, editing, scrolling |
| `textedit-resize` | type 4,000 characters at once (setup), then grow and shrink the window 10 times | resizing |
| `calculator` | 30 multiplications typed on the keyboard at 25 keys a second, cleared after each | computing |
| `fontbook-scroll` | scroll Font Book's font list 15 steps down and 15 up (it draws a sample per font) | scrolling |
| `textedit-idle` | TextEdit open with nothing to do for 60 s | idle |
| `cli-bc` | `bc -l` computing π to 700 digits | whole process |
| `cli-python` | Python 2.6 summing `i² mod 7` for i up to 600,000 | whole process |

10.6's `perl` exits during startup under Champagne, so Python stands in for
it. That is a compatibility gap to look at.

## Results

* **Setup:** M1 Pro, macOS 27; Node 26, Emscripten 7; warm overlay; three
  interleaved runs per cell; one-minute load 3–8.
* **Status:** all 36 runs completed and validated: the script finished, the
  output was correct, and there was no guest fault.
* **Columns:** medians. Raw CPU is the kernel thread's; process CPU also
  includes Node's own threads. Wasm CPU includes the tier's compilation.
* **Interactive rows:** the steady state, from the script's first step to
  the end of its last; launch is excluded.

| Workload | Engine | Busy CPU, s | Raw CPU, s | Wall, s | Busy vs native | Latency median, ms | Latency p95, ms |
| --- | --- | --- | --- | --- | --- | --- | --- |
| textedit-typing | native | 109.91 | 113.46 | 142.40 | 1.0× | 14.3 | 37.2 |
| textedit-typing | wasm | 135.62 | 142.19 | 142.94 | **1.2×** | 31.7 | 78.7 |
| textedit-resize | native | 0.75 | 0.84 | 19.47 | 1.0× | 251.5 | 540.5 |
| textedit-resize | wasm | 2.75 | 19.30 | 19.34 | **3.7×** | 254.1 | 519.0 |
| calculator | native | 11.81 | 13.80 | 34.36 | 1.0× | 13.9 | 39.1 |
| calculator | wasm | 31.55 | 33.13 | 33.24 | **2.7×** | 28.7 | 99.0 |
| fontbook-scroll | native | 2.13 | 2.23 | 11.19 | 1.0× | 19.9 | 458.3 |
| fontbook-scroll | wasm | 11.16 | 11.17 | 11.21 | **5.2×** | 1,971.2 | 3,471.3 |

| Command line | Engine | Process CPU, s | Wall, s | vs native |
| --- | --- | --- | --- | --- |
| cli-bc | native | 0.97 | 0.98 | 1.0× |
| cli-bc | wasm | 2.49 | 2.04 | **2.6×** |
| cli-python | native | 1.55 | 1.57 | 1.0× |
| cli-python | wasm | 3.18 | 2.66 | **2.1×** |

Per phase, busy / raw CPU and wall, in seconds (medians):

| Phase | Native busy / raw / wall | Wasm busy / raw / wall |
| --- | --- | --- |
| TextEdit typing | 105.41 / 108.84 / 118.80 | 118.93 / 118.93 / 119.52 |
| TextEdit editing (cut, paste, undo) | 3.16 / 3.25 / 6.19 | 6.14 / 6.14 / 6.18 |
| TextEdit scrolling | 0.70 / 0.74 / 17.35 | 10.53 / 17.12 / 17.23 |
| TextEdit resizing | 0.38 / 0.41 / 14.15 | 0.67 / 13.99 / 14.03 |
| Calculator | 11.81 / 13.80 / 34.34 | 31.54 / 33.12 / 33.23 |
| Font Book scrolling | 2.13 / 2.23 / 11.19 | 11.16 / 11.17 / 11.21 |

Per-run data: [benchmarks/results.jsonl](benchmarks/results.jsonl).
Process CPU includes launch: about 5 CPU s natively and about 20 under wasm.

On the earlier `main` (`737d14c`, before the tier was shared across engines),
the same suite gave busy ratios of 1.3× (typing), 3.3× (resize), 1.7×
(Calculator) and 3.7× (Font Book). Run-to-run variation is large for
Calculator natively (busy 11.8–17.7 s across the two sessions), so ratios
differing by less than about 30 % are within noise.

## Findings

**The wasm build burns a core while idle.**
* In idle phases its raw CPU equals the wall clock: scrolling 17.1 s over
  17.2 s, resizing 14.0 s over 14.0 s. Natively the same phases use
  0.4–0.7 s.
* Cause: under Emscripten `poll` cannot block, so the scheduler's idle loop
  (`Kernel::idle_wait`) returns at once and runs again.
* In a browser that is battery, heat and a starved desktop.
* **Fixed since:** the wasm build now blocks in `Atomics.wait` until the next
  deadline (or rechecks watched descriptors every 2 ms). The
  `textedit-idle` workload, TextEdit open and idle for 60 s, went from
  59.98 to 3.74 s of raw CPU. Its busy CPU stayed the same (3.49 against
  3.39 s); natively it is 1.6 s. Latency and busy CPU in the other
  workloads did not change.

**Native typing is dominated by translated-block lookups.**
* A native TextEdit typing run spends about 50 ms of CPU per keystroke, all
  on TextEdit's main thread, and it grows with the document. Typing 400
  rather than 100 characters adds only about 11 M guest instructions, so the
  time is not guest work.
* `sample` shows where it goes: `helper_lookup_tb_ptr`,
  `helper_check_exit_request`, `qemu_ram_addr_from_host` and
  `qht_lookup_custom` lead the profile.
* The chain: indirect branches, notably `objc_msgSend` jumping to method
  implementations, miss the per-CPU jump cache and go to `tb_htable_lookup`.
  That calls `get_page_addr_code`, which calls `qemu_ram_addr_from_host`.
* `qemu_ram_addr_from_host` walks every RAM block linearly. Champagne
  creates one per mapping. Its most-recently-used cache is never updated.
* Making that lookup constant-time is the clearest native win in sight.
  So is keeping the jump cache warm across unrelated `uc_mem_map`/`unmap`
  calls: unmapping calls `tlb_flush`, which in QEMU also clears the jump
  cache. Both probably help wasm too, which enters blocks through the same
  lookup code (not measured separately).
* It also explains why wasm typing is only 1.2× native: both are bound by
  the same lookup overhead rather than by guest code.

**Since: cheaper block lookup** (Unicorn patch 0007). Counters on a native
typing run gave, per keystroke, about 360,000 indirect-branch lookups (every
`ret`), 39,000 of them missing the jump cache, and about four full TLB
flushes, each of which empties the jump cache. Four changes:

* The block-entry exit check is now inline, with the helper as the slow
  path, instead of a helper call on entry to every block.
* `get_page_addr_code` takes the RAM address from the code TLB's I/O entry
  in constant time, instead of `qemu_ram_addr_from_host`'s walk over every
  RAM block.
* `uc_mem_map_ptr`, `uc_mem_unmap` and `uc_mem_protect` flush only the
  pages they change. The memory-map commit inside them skips its full
  flush; every other path keeps it.
* The jump cache has 16,384 entries instead of 4,096.

Per keystroke that halved the hash-table lookups (39 K to 19 K) and left
almost no full flushes. Busy CPU against `main` `767dc81` (medians of three,
interleaved):

| Workload | Native before → after | Wasm before → after |
| --- | --- | --- |
| TextEdit typing, per keystroke | 45.2 → 36.1 ms (−20 %) | 55.2 → 53.2 ms |
| TextEdit editing | 0.70 → 0.50 s | 6.10 → 5.26 s |
| TextEdit resizing | 0.73 → 0.49 s | 1.14 → 0.84 s |
| Calculator | 12.26 → 11.71 s | 31.34 → 31.50 s |
| Font Book scrolling | 2.83 → 1.62 s (−43 %; p95 latency 516 → 97 ms) | 11.18 → 11.10 s |
| bc (process CPU) | 0.95 → 0.57 s (−40 %) | 2.40 → 2.47 s |
| Python (process CPU) | 1.48 → 1.03 s (−30 %) | 2.99 → 2.91 s |

What is left in native typing is mostly guest code: about 360,000 function
returns per keystroke.

**Font Book's 2 s scroll latency under wasm was launch work, not
scrolling.** Font Book keeps working for about 10 s after its window appears
(wasm; much less natively), and the first version of `fontbook-scroll`
started scrolling 2 s after the window.

* Its latencies came in descending staircases: one flush every 1.5–3 s
  answered every event queued since the last (2,974, 2,674, … 234 ms). After
  about 10 s they settled at 35–70 ms.
* With Font Book left open and idle for 40 s, it used 10.5 s of busy CPU;
  scrolling through the same 40 s used 12.9 s. So scrolling itself costs
  little.
* The workload now waits 15 s before measuring. Steady-state scrolling under
  wasm then has a median latency of 58 ms and a p95 of 117 ms, against 15 and
  43 ms natively. Busy CPU is 13.0 s against 2.26 s (5.8×). Medians of three
  on `main` `30dc489`.

Where Font Book's wasm time goes. Node CPU profiles of a 40 s session,
idle and scrolling (the minified JS function that shows as `u` is the idle
`Atomics.wait` and is excluded):

| Category | Idle session, s | Scrolling session, s |
| --- | --- | --- |
| Tier-compiled guest code | 12.8 | 15.1 |
| Interpreter | 4.4 | 5.1 |
| Memory-map rebuilds | about 3 | about 3 |
| Translation | 1.5 | 1.7 |
| Reading the thread CPU clock (the progress clock) | 0.6–0.9 | 0.6–0.9 |
| Tier compilation | negligible | 0.23 |

* **Not tier compilation.** Compiling newly hot code costs almost nothing
  here, so there is nothing to hand to the tier.
* **Memory-map rebuilds** are `qemu_ram_alloc_from_ptr`,
  `phys_page_compact`, `render_memory_region` and `mmap`. Every Unicorn map
  or unmap rebuilt the memory topology at a cost proportional to the number
  of regions. Font Book's launch window makes about 1,100
  `vm_allocate`/`vm_deallocate` calls and 450 `mmap`s, plus out-of-line Mach
  messages. Since changed in place (below).
* **`find_ram_offset`** (Unicorn) compared every RAM block with every other
  once any block had been freed: O(n²) per mapping. Also fixed below.
* **Overlapping RAM ranges.** Before the first free, Unicorn hands out the
  end of `ram_list.last_block`. That block is the tail of a list sorted by
  size, not the highest block, so most mappings get the same RAM range.
  Aliasing is safe, since unmapping invalidates all translations in the
  range, but it over-invalidates. Unchanged.
* **A first fix was tried and not landed.** A sorted, overlap-free search
  (branch `ram-offset-search`) gave no clear
  gain and an 8–10 % regression on the command-line workloads (wasm bc 2.50
  → 2.70 s, Python 3.01 → 3.24 s). What landed below leaves allocation
  before the first free alone, and the command-line workloads did not move.

**Other interactive work keeps up.** Calculator and TextEdit typing and
editing keep their latency medians at 29–32 ms. Calculator costs 2.7× native
CPU, with a p95 of 99 ms against 39 ms natively.

**Since: memory-map changes in place** (Unicorn patches 0008 and 0009).
Every `uc_mem_map_ptr`, `uc_mem_unmap` and `uc_mem_protect` ends in a
"commit", and a commit rendered every region of the guest's memory into a
new flat view and built a new page map for it. An `mprotect` of the middle
of a region is four or five commits (unmap, map three pieces, mark one
read-only). A warm TextEdit launch to its first document makes 5,460
changes across its processes (3,700 regions mapped, 1,590 unmapped, 175
protection changes): 10,600 views rendered, 692,000 ranges in all. Closing
an engine added a commit for every region still mapped, 2,100 more.

* **Changes are made in place.** A guest's memory is page-aligned RAM
  regions that do not overlap, and for those the view is one range per
  region: a commit now inserts, removes or re-marks that one range and its
  one section in the page map. The page map is no longer compacted, so that
  it can be changed (a lookup walks a level or two more, on a TLB miss), and
  the section numbers of removed regions are used again. Anything else
  (containers, priorities, MMIO, snapshots, an overlap, a lone region at
  address 0) renders from scratch as before, and so does every change after
  it until a rendered view is simple again. 5,450 of the launch's 5,460
  changes are made in place; the rest are each process's first mapping.
* **Closing an engine** takes every region out with one commit.
* **A RAM address for a new block** is past the last live block while there
  is room (always, on a 64-bit host), and otherwise the smallest gap that
  fits among the blocks in address order, found by sorting them once.
* **`CHAMPAGNE_MEMMAP=verify`** renders from scratch after every change made
  in place and aborts if the view or the page map differs; `=rebuild` is the
  old way. The native test suite passes with `verify` set, as do a TextEdit
  launch (5,450 changes) and the new unit tests (13,000 random changes,
  among them the cases a page map changed in place has to split).
* **Two holes in how permissions reach the TLB**, found by those tests and
  fixed in patch 0009. Both let a guest do what the kernel had not allowed,
  on a page it had touched before. A region mapped read-only with
  `uc_mem_map_ptr` was not marked read-only, so a page that was read first
  got a TLB entry that let later stores through (patch 0003's fast path for
  data pages skips the permission check; `uc_mem_protect` did mark it). And
  a store that faulted on a page with no read permission left a TLB entry
  that let later loads through. A fault ends the guest process (nothing in
  the kernel resolves one), and no run here, of `main` or of this, has one:
  the launches and workloads below, and the GUI tests, which fail on one.
* **A page map changed in place does not give nodes back.** It grows with
  the address space a process has ever mapped (2 KB per 2 MiB touched,
  less where whole spans were mapped at once) until a view is next rendered
  from scratch.

Time in commits to the first document, from counters in Unicorn
(`CHAMPAGNE_UNICORN_TIMES`): 3.5 ms natively and 7–11 ms under wasm, against
317–350 ms and 380–460 ms for the same build with `CHAMPAGNE_MEMMAP=rebuild`
(which still closes an engine with one commit: with a commit per region, as
on `main`, a native launch measured 371 ms). So this cost was nearly the
same natively, not an excess of the wasm build.

Warm TextEdit to its first document against `main` `9e2aa72`, interleaved,
stores and Chrome profiles made afresh for both builds and trained alike
(CPU s, median [range], launches). The Node and Chrome rows are compared
within one outcome ([browser.md](browser.md#where-it-stands)):

| | `main` | In place |
| --- | --- | --- |
| Native | 3.31 [3.17–3.68], 9 | 2.79 [2.49–3.02], 9 |
| Node, no store | 13.6 [12.6–14.8], 8 | 13.6 [11.7–16.0], 8 |
| Node, store and V8's cache, service first | 12.20 [11.44–12.34], 3 | 10.86 [10.59–11.50], 3 |
| Chrome worker, service first | 9.79 [8.82–10.62], 7 | 9.06 [8.62–10.11], 5 |
| Chrome worker, document first | 8.51 and 8.67 | 7.81 [7.38–8.14], 4 |

Without a store the half second is lost in the noise of V8 compiling the
tier's modules. All 42 renders compared are pixel-identical to native's.

`tools/bench`, medians, interleaved (three rounds; eight for Font Book
under wasm, whose runs vary most):

| Workload | Native, `main` → in place | Wasm, `main` → in place |
| --- | --- | --- |
| Font Book scrolling, process CPU | 8.18 → 6.91 s | 33.4 → 29.1 s |
| Font Book scrolling, steady busy CPU | 1.79 → 1.17 s | 15.2 → 11.4 s |
| Font Book scrolling, latency median / p95 | 13 / 42 → 13 / 16 ms | 61 / 122 → 64 / 92 ms |
| bc (process CPU) | 0.59 → 0.59 s | 2.60 → 2.62 s |
| Python (process CPU) | 1.04 → 1.06 s | 2.89 → 2.84 s |

**Since: less translation** (Unicorn patches 0010 and 0011). A warm TextEdit
launch to its first document translates 235,000 blocks natively, in 1.0 s,
and under wasm translated 269,000 (296,000 when the spelling service is
launched before the document) in 1.5 to 1.7 s. One row per translation
(`CHAMPAGNE_COUNTS=block` with `CHAMPAGNE_BLOCKS`, attribution builds; under
wasm with the tier's sharing off, `CHAMPAGNE_WASM_TIER=50:7`, because the
probe's block numbers are per process) says what they are:

| Of all translations | Native (235,015) | Wasm, before (296,476, service first) |
| --- | --- | --- |
| The same block again in the same process | 30 | 38,982 (13 %) |
| An address another process also translated | 105,962 (45 %) | 121,685 (41 %) |
| Blocks entered once | 33 % | 33 % |
| Blocks entered fewer than three times | 42 % | 44 % |

* **Translated again in the same process: fixed.** All 38,982 were
  TextEdit's. Under wasm a process's translation buffer starts at 32 MiB,
  which holds about 110,000 blocks, and is replaced by a 128 MiB one when it
  fills, dropping every translation (patch 0005). TextEdit fills it shortly
  before its first document, and translated what it still needed a second
  time. The kernel now tells the CPU when it loads an application's own
  executable (`.app/Contents/MacOS/`, `Cpu::expect_large_program`), and the
  wasm build takes the full-size buffer then, with nothing to lose
  (patch 0011). Other processes start at 32 MiB as before; none of the
  launch's others gets near it.
* **A scan of the whole TLB for every translation: fixed.** After each
  translation Unicorn re-marks the write entries of the block's one or two
  pages (`tlb_reset_dirty_by_vaddr`), and looked for them in every entry of
  every TLB. An entry for a page is in that page's slot or among the eight
  victim entries; patch 0010 looks there.
* **The same code in another process: not cheap.** It is the largest part,
  and what sharing translations between engines would save
  ([shared-translations.md](shared-translations.md): 0.45 to 0.57 s net when
  measured, for a 3 to 6 day change).
* **Blocks translated although the store has their function: not cheap.**
  82,000 to 91,000 blocks a launch take their compiled function from the
  store, about 30 % of the translations. Each is still translated because
  the function works on the block's bytecode: the slots that chain it to
  other blocks, the table that restores guest state at a fault, and the
  bytecode itself for when the tier drops its functions. A store that could
  stand in for a translation would have to carry all three.
* **The rest are cold.** A third of the blocks are entered once, and nothing
  runs a block without translating it.

Counters in Unicorn (`CHAMPAGNE_UNICORN_TIMES`), six interleaved launches
against `main` `7bee65f`, medians:

| | `main` | This |
| --- | --- | --- |
| Native: translations, time | 234,957, 1.00 s | 234,968, 0.81 s |
| Wasm, service first: translations, time | 296,470, 1.69 s | 257,521, 1.18 s |
| Wasm, document first: translations, time | 268,874, 1.48 s (one launch) | 235,800, 1.11 s |

The wasm times include the counters' own two clock reads per translation,
0.05 to 0.1 s. **The excess over native in translation was 0.48 s and is
0.30 s**: the same number of blocks now, at 4.7 µs each against 3.4. For
the memory-map commits of the previous section it is 8 ms against 3.

Warm TextEdit to its first document, same session (CPU s, median [range],
launches; stores and Chrome profiles made afresh for both and trained
alike):

| | `main` | This |
| --- | --- | --- |
| Native | 2.79 [2.59–3.34], 6 | 2.39 [2.23–2.97], 6 |
| Node, no store, service first | 13.11 [11.90–15.18], 6 | 12.72 [11.81–13.32], 4 |
| Node, store and V8's cache, document first | 9.48 [9.40–9.75], 4 | 9.25 [8.53–10.84], 6 |
| Chrome worker, document first | 7.52 [7.23–8.54], 4 | 7.27 [6.69–7.54], 6 |

With a store, `main` launched the spelling service first in 4 of 12
launches and this build in none of 12.

`tools/bench`, medians, interleaved against `main` (three rounds; nine for
Font Book natively):

| Workload | Native, `main` → this | Wasm, `main` → this |
| --- | --- | --- |
| Font Book scrolling, process CPU | 5.80 → 5.42 s | 29.7 → 27.6 s |
| Font Book scrolling, steady busy CPU | 0.92 → 0.96 s | 12.1 → 10.9 s |
| Font Book scrolling, latency median / p95 | 11 / 17 → 13 / 18 ms | 63 / 90 → 53 / 74 ms |
| bc (process CPU) | 0.60 → 0.59 s | 2.78 → 2.51 s |
| Python (process CPU) | 1.04 → 1.01 s | 3.01 → 2.69 s |

All 32 TextEdit renders of these sessions are pixel-identical to native's.
