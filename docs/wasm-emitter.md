# The WebAssembly tier above the interpreter

**Warm TextEdit's first document takes 11.0 to 12.1 CPU s (10.3 to 11.3 s of wall time), 2.4 to 2.9× native in the same session, when the tier's compiled code is kept in a store between launches and V8's optimized code for it is cached the way a browser caches it. Without V8's cache the store gives 13.6 s, and the tier with nothing kept 16.5 to 16.8 s; the interpreter alone took 39.6 s. The target was 15 CPU s, 3× native. Calculator goes from 17.0–18.2 to 12.5–13.7 CPU s, 2.4 to 3.0× native; in its like-for-like session 17.8 to 13.6, 2.8×.** With no store, the default, a launch costs what it did: 13.2 to 16.8 s depending on the regime. Every figure is pixel-identical to native.

Two cautions, both explained [below](#reading-these-numbers). The V8 cache was measured in Node through an addon that drives V8's embedder API, a stand-in for Chrome's code cache, not Chrome. And 3 to 4 s of the gap between 16.8 and 12 for TextEdit is a change of regime: in slower launches a guest helper loses a race and cleans the LaunchServices database once more ([the two regimes](#the-two-regimes)). Within a regime the store and the cache together are worth 2 to 2.7 s for TextEdit and 3.5 s for Calculator.

| Warm TextEdit first document | CPU s | × native |
| --- | --- | --- |
| Interpreter, 32-bit TCG registers (`e571e17`) | 53.7 | 11.0 |
| Interpreter, 64-bit registers (`314b898`) | 41.68 [41.28–41.76] | 8.5 |
| The same with the tier | 22.86 [22.80–24.29] | 4.7 |
| Interpreter, `main` at `3304383` (pinned libraries, growable buffer) | 39.55 [39.43–39.92] | 8.1 |
| The same with the tier, block threshold 50 | 20.23 [19.67–20.25] | 4.1 |
| `main` at `737d14c`, the same tier | 21.39 [19.40–21.42] | 4.4 |
| One function per piece of guest code | 16.83 [16.58–17.24] | 3.4 |
| `main` at `9b1269c`, the same with a memory budget | 16.80 [16.10–17.08] | 4.1 |
| The tier's code kept in a store | 13.57 [13.40–14.17] | 3.3 |
| The store, with V8's cache of its optimized code | **12.11 [12.04–12.14]** | **2.9** |
| The same on the merged build, another session | **11.27 [11.25–11.80]** | **2.4** |
| Native | 4.88; 4.14 in the three rows before the last, 4.62 in the last | 1 |

All figures are from one Apple M1 Pro under Node 26.13.1, `nice 10`, trials interleaved within a session; CPU seconds are median [range] of process CPU at the first-document mark (`tools/attribution/run.py`, warm overlay, block budget). CPU seconds are the gate; wall time is the elapsed time of the same runs, reported beside it from here on. Ratios to native in the last four rows use native runs of the same session: the machine's load moves every CPU figure, native included. The machine was shared, and repeated cells differ by up to ±1.5 s. The sections from "What each part contributes" to "What would get under 15" were measured on the tier before functions were shared, against `314b898`.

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



## Compiled code that outlives the process

With `CHAMPAGNE_WASM_TIER_STORE=DIR` the tier writes what it compiles to `DIR`, and a later launch starts from it: no block is translated to wasm again, and every block of known code has its function from its third entry.

**Modules hold nothing of the build that made them.** A module used to call helpers through the main module's table, by index, and to store into `tci_tb_ptr` at its address: constants of one link. Now the helpers are the module's imports, by name (`h.cc_compute_all`, `h.mmu_ldq`, ...), each called directly, and the address is an imported constant. Any link of the same sources resolves the names to its own functions. The replay and loop fixtures cost the same as before (0.257 against 0.258 CPU s, 0.021 against 0.020).

**A pack** is one module of many functions (8 MiB of code by default, `CHAMPAGNE_WASM_TIER_PACK_MB`) and an index: the helper names the module imports, then for each function the key it is shared under, guest bytes included, and the hash of its translation. Packs are filled as blocks are compiled; a full one is written at once, the last at exit. A store is one directory per build of the tier, named by a hash of what the Unicorn tree is made from: Champagne's patches, the tier's source and the pinned commits of Unicorn and of the port. Packs of another build are not looked at.

**Reading.** When the first block looks for a shared function the indexes are read and their keys join the share table. A pack is instantiated when one of its functions is first wanted, into table slots of its own, and stays: the memory budget is for code compiled in this process, so a store larger than the budget cannot make the tier drop and reload it in a cycle. (With a 1 MB budget and a Calculator-trained store, TextEdit dropped its own code twice, kept the 21 packs, and cost what it costs without a budget.)

**The store is `Module.tierStore`,** four functions an embedder provides: `open(build)`, `index(i)`, `module(i, bytes)`, `put(wasm, index)`. The Node launcher's is a directory ([nodefs.js](../src/host/wasm/nodefs.js)). A page would serve packs as static `.wasm` files and return modules it compiled with `WebAssembly.compileStreaming(fetch(url))` before starting the guest.

### What was checked

- **The key determines the code, across launches.** With option 16 a block that takes a function from the store is translated again and its hash compared with the one in the index. TextEdit from its own store: 97,028 reuses, none different. Calculator and a cold TextEdit from the store of a warm TextEdit: 87,898 and 108,702, none different.
- **Across links.** Packs written by the attribution build's launcher (a 2.78 MB binary) were read by the plain launcher (2.13 MB, other table indices throughout): 97,263 blocks took functions from them, none different.
- **Across applications.** Calculator, on the store a TextEdit launch left, compiles 10,839 functions instead of 35,527; TextEdit on Calculator's compiles 3,449 instead of 28,137. Most of what either runs is the libraries.
- **Unit tests**: after a simulated restart the same guest code compiles nothing, takes every function from the pack with the check on, and raises its faults exactly; packs stay through a drop of what the process compiled.
- **Pixels**: TextEdit identical to native from the store, warm and cold, with and without V8's cache below; Calculator identical to `main`'s.

### What it buys, and where V8's code cache comes in

A pack saves the tier's own work, which was small (0.1 s of translation), and the interpreted entries before a block's 50th. What a launch still pays is V8 compiling the modules: baseline code on first call, optimized code after that. A browser keeps the optimized code of a `.wasm` resource it compiled with the streaming API and loads it next time; that is the part that needs packs at all, because by [V8's account](https://v8.dev/blog/wasm-code-caching) it only caches resources of 128 kB or more that were fetched and compiled by `compileStreaming`, and only their optimized code.

Node has no such cache, so [tools/v8cache](../tools/v8cache/addon.cc) adds one: a small addon that drives the same V8 embedder API a browser uses (`v8::WasmStreaming` with cached module bytes, `CompiledWasmModule::Serialize`). With `CHAMPAGNE_WASM_TIER_V8CACHE` the launcher compiles the packs through it before the guest starts and keeps V8's serialized code beside each pack.

**Warm TextEdit, first document**, three interleaved runs each at load 2–4; native in the same session 4.14 [3.99–4.66] CPU s:

| | CPU s | Wall s | × native | Dispatcher entries |
| --- | --- | --- | --- | --- |
| `main` at `9b1269c` | 16.80 [16.10–17.08] | 15.2 | 4.1 | 62 M |
| Store: packs | 13.57 [13.40–14.17] | 12.4 | 3.3 | 52–53 M |
| Store: 8 MB packs with V8's cache, V8's trigger | **12.11 [12.04–12.14]** | 11.3 | **2.9** | 52 M |
| Store: 8 MB packs with V8's cache, at exit | 11.62 [11.50–11.77] | 10.6 | 2.8 | 52 M |
| Store: 1 MB packs with V8's cache, at exit | 11.91 [11.78–11.98] | 11.0 | 2.9 | 52 M |

In a later session (native 4.62 [4.58–4.69]): `main` 16.46 [16.32–16.53] CPU s, 14.9 s wall; 8 MB packs with V8's cache and V8's trigger **11.27 [11.25–11.80]**, 10.6 s wall, 2.4× native.

**On the merged tree against `main` at `4524bd1`**, three interleaved runs each on a quiet machine (load 2; native 4.38 [4.08–4.58]), where `main` itself finished early enough to be in the low regime twice:

| | CPU s | Wall s | × native | Dispatcher entries |
| --- | --- | --- | --- | --- |
| `main` at `4524bd1` | 13.67 [13.67–16.07] | 12.4 | 3.1 | 51 M, 51 M, 62 M |
| This tree, no store (the default) | 13.22 [13.19–13.59] | 12.1 | 3.0 | 51 M |
| Store: 8 MB packs with V8's cache, V8's trigger | **10.99 [10.86–11.63]** | 10.3 | **2.5** | 52 M |

Here all rows but one run are in one regime: the store and V8's cache are worth 2.7 s of 13.7, and the tree without a store is no slower than `main` (helpers called as imports cost a little less than through the table). A cold TextEdit without a store took 23.30 CPU s against 24.38.

**And against `main` at `767dc81`**, which the tree was rebased onto before it merged (load 2–5; native 4.57 [4.33–4.93]): `main` 16.36 [13.81–17.99] CPU s; this tree without a store 13.64 [13.12–16.99]; with the store and V8's cache **11.24 [11.24–11.94]**, 10.6 s wall, 2.5× native. Cold without a store: 24.72 against 25.96.

With the cache the launch compiles nothing in the tier, loads optimized code for 1 or 2 of the 2 large packs (14 of 17 at 1 MB) and is pixel-identical to native. Pack size decides whether V8's trigger captures the code: with 1 MB packs a launch optimizes 0.3–0.5 MB in each, V8 asked to cache 1 pack of 16, and the same row read 15.37 [14.90–16.78] in a busier session where at-exit read 13.50. With 8 MB packs V8 asks during the launch, and its trigger is within 0.5 s of at-exit. The default pack size is therefore 8 MB.

**The two earlier sessions**, on the build before the pack size became a setting (1 MB packs):

| | Load 5–11, native 5.09 | Load 2–3, native 3.91 |
| --- | --- | --- |
| `main` | 19.19 [18.02–19.84] | 16.85 [13.92–17.85] |
| Store present but unused | 19.81 [17.24–19.98] | |
| First launch, filling an empty store | 20.29 [17.88–21.22] | 16.21 and 16.25 in later sessions, `main` 16.80 and 16.57 |
| Packs | 17.64 [16.83–17.85] | 12.64 [12.45–16.50] |
| Packs compiled by streaming, no cached code | | 12.41 [12.32–15.56] |
| Packs with V8's cache, V8's trigger | 15.37 [14.90–16.78] | 12.15 [11.89–13.69] |
| Packs with V8's cache, at exit | 13.50 [13.49–15.71] | 11.11 [10.66–12.33] |

**By regime**, all three sessions together (median, number of runs):

| | About 62 M dispatcher entries | About 52 M |
| --- | --- | --- |
| `main` | 17.5 (8) | 13.9 (1) |
| Packs | 17.2 (4) | 13.4 (5) |
| Packs with V8's cache, V8's trigger | 15.8 (2) | 12.1 (7) |
| Packs with V8's cache, at exit | 15.7 (1) | 11.8 (11) |

Within a regime packs alone are worth 0.3–0.5 s and V8's cache another 1.3–1.6 s. The rest of the difference between the first table's rows is the regime: with the store nearly every launch is of the second kind. In the first regime the rows with V8's cache read 14.9 to 16.8 s (three runs, all in the busiest session), so whether TextEdit is under 15 depends on the regime.

**Warm Calculator**, all in one regime (67–68 M entries) but for one run, three interleaved runs each at load 4, native 5.44 [4.46–5.49]:

| | CPU s | Wall s | × native |
| --- | --- | --- | --- |
| `main` | 18.86 [18.58–19.89] | 17.2 | 3.5 |
| Store: packs | 16.30 [16.28–16.95] | 15.1 | 3.0 |
| Store: 1 MB packs with V8's cache, V8's trigger | 16.42 [15.44–16.55] | 15.3 | 3.0 |
| Store: 1 MB packs with V8's cache, at exit | 14.49 [12.53–15.46] | 13.4 | 2.7 |

On the merged build, at load 2–3, native 4.54 [4.51–5.32]:

| | CPU s | Wall s | × native |
| --- | --- | --- | --- |
| `main` | 18.22 [17.20–18.47] | 16.5 | 4.0 |
| Store: 8 MB packs with V8's cache, V8's trigger | **13.68 [13.54–14.19]** | 12.9 | **3.0** |

Both rows make 67–68 M dispatcher entries, so here the 4.5 s is like for like. Peak RSS is 3,337 MiB with the store against 3,315 MiB.

On the merged tree against `main` at `4524bd1` (load 2; native 5.22 [5.19–5.34]): `main` 17.00 [16.74–17.36] CPU s, 15.5 s wall; this tree without a store 16.04 [16.03–16.17]; with the store and V8's cache **12.45 [12.11–13.53]**, 11.6 s wall, 2.4× native. The 13.53 is the run in `main`'s regime; the other two finished inside 11.7 s and made 58 M entries.

Against `main` at `767dc81` (native 4.85 [4.60–5.17]), every run in the one regime: `main` 17.81 [17.02–18.60] CPU s, 16.2 s wall; this tree without a store 17.18 [16.26–17.63]; with the store and V8's cache **13.60 [13.41–14.49]**, 12.9 s wall, 2.8× native.

On the store and cache a TextEdit launch left, without ever having run itself, Calculator took 17.16 [17.05–17.51] against 19.70 on `main` in that session. A cold TextEdit on the same store took 27.06 CPU s (25.3 s wall) against 30.11 (27.6), compiling 4,817 functions instead of 31,861; native took 8.34.


### Reading these numbers

- **A launch has two regimes, and the cause is a race inside the guest's LaunchServices** ([below](#the-two-regimes)). In the slow one a helper process cleans the LaunchServices database a fourth time while TextEdit builds its window: 1.1 to 1.3 s of guest CPU, about 9 M dispatcher entries, 3 to 4 CPU s on the host. Whether it happens depends on how fast the emulation is, so a faster configuration gains twice, and on a quiet machine `main` itself sometimes lands in the fast one. The three native launches checked were in the fast one. Rows are compared within a regime where the text says so.
- **CPU seconds on this machine depend on its load.** The same native TextEdit launch took 3.9 CPU s in one session and 5.1 in another an hour apart; every row is from interleaved runs, and ratios to native use the native runs of the same session.
- **V8's cache was measured through a stand-in.** The addon is not Chrome. In particular Chrome stores a module's code when V8 asks it to: at once when 1 MB of newly optimized code has accumulated, otherwise only after 2 s without new code, on an event loop the launcher never returns to. "At exit" rows serialize everything optimized by the end of the run, which is what a tab that stays open would reach; "V8's trigger" rows keep only what V8 asked for during the run.

### The two regimes

The count of dispatcher entries at the first document falls in clusters: about 51.2–51.9 M, 52.6–53.3 M and 62.3–63.1 M. Tracing Mach messages, system calls and half-second per-thread CPU reports in one launch of each kind, and dumping the guest's stacks in the middle of a slow one, shows what separates them.

**What the guest does.** The emulated system starts with a LaunchServices server (`coreservicesd`) that holds no database. Each of its first clients asks it for the database, is told there is none, loads the saved one from disk and *cleans* it, checking every registered bundle again, before handing it to the server:

| At (slow launch) | Who | What |
| --- | --- | --- |
| 1.3 s | TextEdit, as the user | asks for the user's database: none. Loads and cleans it, sets it at 4.9 s |
| 1.8 s | `lsregister`, twice, as root | ask for the system database: none. Load and clean it, set it at 6.2 s |
| 5.7 s | `lssave`, as root, started 0.8 s after TextEdit set its database (0.73 s in the fast launch) | asks for the system database at 6.0 s: **none yet**. Loads and cleans it too, sets and saves it at 15.4 s |

In the fast launch `lsregister` set the system database at 4.95 s and `lssave` asked at 5.09 s: it got it, saved it and exited after 50 ms of CPU. In the slow one `lssave` asked 0.2 s too early and spent 1.26 s of guest CPU in `_LSDatabaseClean` (`_LSSave` → `_LSContextInit` → `_LSDatabaseClean` → `_LSFindOrRegisterBundleNode` → property-list parsing, in both stack dumps), spread over the nine seconds until the document appeared, because it shares one CPU with everything else. LaunchServices' own code says the same: `_LSContextInit` falls back to the file and `_LSDatabaseClean` exactly when `_LSCopyServerStore` returns nothing.

**Why speed decides it.** `lsregister`'s cleaning is CPU work, and it shrinks with a faster emulation; `lssave`'s start came 0.80 and 0.73 s after TextEdit registered in the two traces, which shrank less. Whether that delay is a guest timer was not established (guest time advances with the emulator's CPU time, so a timer would behave this way). With the store and V8's cache it wins nearly every time; without them it wins only on a quiet machine. Six launches in a row without a store at load 4–5 all lost: `lssave` took 1,053–1,158 ms each time, 62.6 M entries.

**The clusters.** 62–63 M: `lssave` cleaned. 52.6–53.3 M: it did not, and the spell-checking service was launched about a second before the document appeared, as it is in most launches. 51.2–51.9 M: neither.

**Resolved: the database is now seeded.** All of this cleaning has one cause. A LaunchServices database is *seeded* once `lsregister -seed` has scanned the default locations, and `_LSDatabaseClean` registers `CoreTypes.bundle` afresh, a second of guest CPU, for every client that loads a database that is not. `lsregister -seed` sleeps 120 s first on a system whose Setup Assistant has not run (no `/var/db/.AppleSetupDone`, as in the install image), and no session here had ever lasted that long. [make-warm-overlay.sh](../tools/make-warm-overlay.sh) now keeps its session until the guest's seeding is done and saved. From such an overlay `lsregister` exits at once, nobody registers anything, and `lssave` has nothing to clean whoever wins:

| Warm TextEdit, three interleaved runs at load 11–15 | Unseeded overlay | Seeded overlay |
| --- | --- | --- |
| Dispatcher entries | 62.6 M | 34.2 M, every run |
| Native CPU s | 3.71 [3.62–4.01] | 3.34 [3.29–3.43] |
| Node CPU s (wall) | 18.85 [18.36–20.53] (21.0) | 15.03 [13.96–16.19] (15.9) |
| Node with the store and V8's cache | | 13.17 [11.43–13.33] (14.0) |
| Chrome renderer CPU s (wall to the document) | 19.73 [19.52–20.28] (19.81) | 15.30 [15.16–15.32] (14.87) |
| Chrome with the store and its code cache | | 11.78 [11.33–11.95] (12.69) |

The machine was busy, so every figure is inflated; the columns are comparable. All 16 renders compared are pixel-identical to native. The figures elsewhere in this document were measured with unseeded overlays.

**Whose work it was.** The guest's. Nothing in the kernel or the scheduler misbehaved: a process lost a race that it would rarely lose on a multi-core Mac, where `lsregister` runs beside TextEdit instead of taking turns with it, and all of them repeated work that a system which has been up for two minutes never repeats.

### The guest clock and time-sharing

The guest's threads share one CPU, and the progress clock advances with the emulator's CPU time whichever of them is running. A timer therefore expires after less work has been done by the threads it waits on than it would on a Mac with a core for each: `lssave`'s start above is such a timer. A prototype (`CHAMPAGNE_CLOCK=shared`, not merged) credited the clock with a slice's CPU time divided by the number of runnable guest threads, as if each had its own CPU.

- **It does stretch the timer.** In a traced launch `lssave` started 1.66 s after TextEdit registered instead of 0.79 s, `lsregister` had set the database by then, and `lssave` did not clean. So that delay is a guest timer.
- **It did not remove the race.** In three untraced launches from an unseeded overlay `lssave` cleaned every time, as without it: 17.16, 15.95 and 15.58 CPU s against 18.32, 15.97 and 15.41, all at 62.6 M dispatcher entries. How far the timer stretches depends on how many threads happen to be runnable while it runs.
- **From a seeded overlay it changes little**: 13.22, 11.60 and 11.84 CPU s against 12.98, 12.55 and 12.67. Two of the three launches reached the document before the spell-checking service was launched (32.8 M entries instead of 34.2 M), which is the whole difference.
- **A cold launch was not helped**: 25.17 CPU s against 23.69, one run each.

**The clock stays as it is.** The guest is told it has one CPU (`hw.ncpu` and the rest are 1), and on a one-CPU Mac threads take turns while the clock runs at full speed: the progress clock already describes the machine the guest believes it is on, only a slower one. Dividing time among runnable threads would describe a machine with as many CPUs as there are runnable threads while reporting one, and would make every guest sleep and timeout last longer in real time whenever something else is running. With the database seeded, the race that motivated it is gone.

### Ahead of time

`tools/build-tier-packs.sh BUILD STORE OVERLAY PROGRAM...` launches programs with the store on and reports what it then holds: packs to ship with a page, so that a first visit starts where a second would.

| Store, as the tool left it | Functions | Packs | Modules | gzip | Indexes | gzip |
| --- | --- | --- | --- | --- | --- | --- |
| TextEdit | 28,625 | 3 | 17.1 MB | 1.68 MB | 2.1 MB | 1.00 MB |
| TextEdit, then Calculator | 39,445 | 4 | 24.0 MB | 2.34 MB | 3.0 MB | 1.39 MB |

A warm TextEdit first document needs 28,018 of those functions and Calculator's 35,398; a cold TextEdit adds 4,816 to TextEdit's. TextEdit launched from a copy of the second store compiled nothing, and all 89,605 functions it took passed the check.

Generated code compresses tenfold. The two applications together are 3.7 MB of gzip, inside the 1.4–5 MB the study estimated for a hot set; brotli takes the modules to 1.4 MB and the whole to 2.7 MB. A third of that is the indexes, which carry the guest bytes of every block; a strong hash in their place would shrink them to a fraction. What ships would still be only baseline-compiled on a first visit: the optimized code is the browser's to cache.

### Verifying it in Chrome

Done since: [browser.md](browser.md#measured-in-chrome) has the launcher running in Chrome, with trace events showing its code cache serving the packs and what that is worth there. The procedure, as it was written before:

1. Serve the packs with `Content-Type: application/wasm` under URLs that never change (their names are hashes of their contents).
2. In the worker, before the guest starts: `await Promise.all(urls.map((url) => WebAssembly.compileStreaming(fetch(url))))`, and hand the modules to `Module.tierStore.module`.
3. With a fresh profile, record `chrome://tracing` with the `v8.wasm` and `devtools.timeline` categories. A first load shows `v8.wasm.streamFromResponseCallback` and, once code has been optimized, `v8.wasm.cachedModule` per pack. A second load shows `v8.wasm.moduleCacheHit` per pack and no optimizing compilation of the functions it covers.
4. Compare CPU and wall time to the first document between the two loads, and count the packs that hit. If few packs are cached, raise the pack size so that a launch optimizes 1 MB in each: V8's immediate trigger.

Open questions for that test: whether Chrome caches code for responses a service worker serves from Cache Storage (needed for packs made in the browser, not shipped), and how much of a launch's optimized code its triggers capture.

### Limits of the store

- **Unicorn still translates every block** at every launch: a function needs its block's bytecode for the jump slots. That is about 1.6 s of a launch in `tb_gen_code`; sharing translations between engines could save about 0.5 s of it ([shared-translations.md](shared-translations.md#what-sharing-would-save-under-webassembly-measured)).
- **A store only grows.** Each launch adds a pack for what was new; nothing merges small packs or removes code no longer used.
- **The store is trusted** like the launcher itself: a pack is code.
- **The build hash does not cover the compiler** or its flags; a toolchain change that altered a structure layout would need the store cleared by hand. Option 16 would show it.
- **The default pack size is tuned to this V8** (14.6), whose immediate caching trigger is 1 MB of new optimized code. A browser may set its own thresholds.
- **One configuration per key.** Hooks, CPU features and tier options are part of the key, so a launcher configured differently fills its own entries.

## Memory

The tier keeps at most 32 MB of the wasm it generates in this process (`CHAMPAGNE_WASM_TIER_MB`, 0 for no limit); packs of a [store](#compiled-code-that-outlives-the-process) are outside this budget. Past that it drops every function it has compiled: their table slots are emptied, so the modules become garbage, the share table is cleared, and blocks go back to the interpreter and count again. That happens only at a safe point, before a CPU runs and when no CPU is running, so no compiled function is on the stack; each engine forgets its blocks' functions when it next runs. TextEdit and Calculator stay under the default and never drop.

**What a drop gives back.** Under Node's `--expose-gc` the tier collects right after a drop and prints the process RSS on both sides: 36–39 MiB per drop with an 8 MB budget, 17–20 MiB with 4 MB. That is 4.4 MiB of RSS per MiB of live wasm (V8's baseline and optimized code, its copy of the module, metadata), so the default bounds the code compiled in the process at about 140 MiB. A store's packs are not bounded by it: each pack that is used stays instantiated, 8 MB of wasm at a time, for as long as the process runs. That gives up part of the bound to keep a large store from being dropped and reloaded in a cycle; evicting single packs would restore it and was not built.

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
| Compiled code that persists between launches | A cached module skips wasm generation and both V8 compilers. | Towards the 12–14 s of the early-optimizing runs, if what is cached is optimized code; an estimate. **Done, [above](#compiled-code-that-outlives-the-process): 12.1 s with V8's cache, 13.6 without. It does not skip TCG translation.** |
| One translation per guest block | In the published block data the 95 K hot block instances are 56 K distinct (engine, address) pairs and 47 K distinct addresses: most duplicates are blocks translated again within one engine after an invalidation, the rest the same library code in another of TextEdit's 11 engines. | Up to a third less wasm: that share of term 1 and part of term 2. **Done for compiled code, above: 58% less wasm, 4.6 CPU s.** |
| Less wasm per block | Slow paths (helper calls, the TLB miss, the transfer sequence) are about half of the 600 bytes and could be functions shared by a module | 30–40% of term 1 |

The first two are the ground of the persistent cache studied on the `code-cache` branch. This tier is built to fit them:

- **Block base passed in.** Functions take the bytecode address as a parameter and use it for jump slots, `GETPC` values and `exit_tb`'s block pointer. The same wasm serves a block wherever its bytecode sits.
- **The bytecode is not position-independent** (helper addresses, the engine pointer, hook user data), so a cache cannot be validated against it. With library addresses pinned, the guest PC plus CPU flags is the key, checked against the guest bytes.

## Correctness

- **CPU unit tests** under wasm: 18 of 18, and 13 of 13 of the tier's own (the store and the memory budget among them). Seven are the existing tests, `cpu_fault_mid_block_resumes_exactly` and the two write-fault tests of [#5](https://github.com/codebutler/Champagne/pull/5); seven run them again with every block compiled at its first entry and fail unless compiled code ran and no block was rejected.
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
node build-wasm/tests/champagne_unit_tests.js wasm_tier    # 13 tests

CHAMPAGNE_ROOT=/path/to/root CHAMPAGNE_METRICS=1 node build-wasm/launcher/champagne.js \
    --root /guest --overlay /overlay /usr/bin/sw_vers       # prints a TIER report at exit
CHAMPAGNE_WASM_TIER=0 ...                                   # interpreter only
CHAMPAGNE_WASM_TIER=50:5 ...                                # threshold 50, options 1 + 4
CHAMPAGNE_WASM_TIER_MB=8 ...                                # keep at most 8 MB of generated wasm
CHAMPAGNE_WASM_TIER_STORE=/path/to/store ...                # keep compiled code for later launches
CHAMPAGNE_WASM_TIER=50:31 CHAMPAGNE_WASM_TIER_STORE=...     # and check everything taken from the store

tools/v8cache/build.sh build-wasm                           # the addon: V8's code cache under Node
CHAMPAGNE_WASM_TIER_STORE=... CHAMPAGNE_WASM_TIER_V8CACHE=$PWD/build-wasm/v8cache.node ...
CHAMPAGNE_ROOT=/path/to/root tools/build-tier-packs.sh build-wasm /path/to/store /path/to/overlay \
    /Applications/TextEdit.app/Contents/MacOS/TextEdit      # fill a store ahead of time

mkdir fixtures && cd fixtures                               # macOS host
../docs/wasm-emitter/build-fixtures.sh ../build-wasm head tier
CJS=./replay-head.cjs TIER=50 node ../docs/wasm-emitter/fixture.mjs replay
```

Options are a bit mask: 1 chaining, 2 inline exit and budget checks, 4 inline TLB, 8 sharing (the default is these four), 16 the reuse check. TextEdit trials use `tools/attribution/run.py` with `--seed`, `--budget block` and builds made with `CHAMPAGNE_ATTRIBUTION=ON`; `docs/wasm-emitter/pixcmp.py A.png B.png` counts differing pixels. Raw results: [fixtures](wasm-emitter/results/fixtures.jsonl), [TextEdit](wasm-emitter/results/textedit.tsv).
