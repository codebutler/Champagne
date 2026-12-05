# Attribution of Snow Leopard launch under WebAssembly

> **Since this report.** It records the measurements on branch
> [`wasm-attribution`](https://github.com/codebutler/Champagne/tree/wasm-attribution),
> whose commit hashes are cited below. On `main`: the block budget is the
> WebAssembly default (`CHAMPAGNE_BUDGET=block`; `instruction` remains for
> comparison); the progress clock, a diagnostic here, is the WebAssembly
> default (`CHAMPAGNE_CLOCK=progress`) and reads the thread's CPU time at most
> once a millisecond; the NODEFS stat fix is in; the warm overlay is built by
> `tools/make-warm-overlay.sh`; the probes stay behind `CHAMPAGNE_ATTRIBUTION`,
> and the runner takes `--clock progress` instead of `--progress-clock`. The
> per-translation CSV files and V8 profiles (about 65 MB) stay on the branch;
> the tables below link there.

**The corrected, block-budget TextEdit build passes both emitter gates.** Its median CPU speedup ceiling is 2.62×.

With the original instruction budget, cold TextEdit spent **69.4% of process CPU** in the interpreter loop. **98.0% of retired x86 instructions** belonged to translation instances entered at least 100 times. With a cloned native overlay those figures were **68.8%** and **98.4%**. The corresponding figures for sw_vers were 38.4% and 92.0%.

## Environment and endpoints

All figures use a 10-core Apple M1 Pro with 32 GiB, macOS 27.0 (26A428) and Snow Leopard 10.6.7 (10J4139). CMake/Ninja Release, Apple clang 21.0.0 (clang-2100.4.1.1) and Unicorn’s AArch64 emitter supplied the native baseline. Emscripten 7.0.0-git compiled the wasm32 TCI interpreter. Node v26.13.1 ran it with a NODEFS root and private overlay. Both launchers ran headless. Every measured child ran serially at nice 10. Host page caches were allowed to persist. The native baseline, JS and wasm SHA-256 hashes are recorded with the build conditions below.

Tables give the median [minimum–maximum] across independent processes. CPU seconds include user and system execution. For CLI budgets they cover exec through exit using Darwin wait4. GUI CPU is cumulative process CPU at the document mark, with wall measured from entry to main. The profile tables use main to document or main to CLI completion and include all process threads. The per-run ledger preserves both endpoints, whole-process rusage, one-minute load immediately before and after launch, peak RSS in bytes and completion status. Empty counters denote an uninstrumented run. [Run ledger](wasm-attribution/runs.tsv)

A document must be ordered, exceed 100 pixels in both dimensions and flush its backing store. The launcher requests a stop at that flush. PNG encoding, stack export and teardown follow the mark. Only completed document trials contribute to first-frame medians. Matched background-font trials stopped at the first observation of both a document and a generation result. A separate through-idle control continued through idle exit or its watchdog. Each cold overlay starts empty. Each warm overlay is an APFS clone of one overlay from a completed native run. The seed contains the 10,995,592-byte ATS annex, 174,080-byte ATS font file, 2,887,680-byte registry and 356,352-byte LaunchServices store. Cloning finishes before the launch timer starts. The earlier spike used a MEMFS overlay in Node.

## Instruction-budget cost

| Workload | Budget | Retired, millions | Process CPU, s | Wall, s | Timing / counted runs |
| --- | --- | --- | --- | --- | --- |
| echo | off | 0.6110 [0.6110–0.6110] | 0.576 [0.529–0.588] | 0.75 [0.47–0.99] | 3 / 3 |
| echo | instruction | 0.6110 [0.6110–0.6110] | 0.652 [0.615–0.655] | 0.71 [0.56–0.71] | 3 / 3 |
| echo | block | 0.6110 [0.6110–0.6110] | 0.597 [0.596–0.611] | 0.70 [0.64–1.25] | 3 / 3 |
| sw_vers | off | 8.3428 [8.3428–8.3428] | 1.099 [1.033–1.125] | 1.79 [1.03–2.29] | 3 / 3 |
| sw_vers | instruction | 8.3444 [8.3442–8.3444] | 1.753 [1.643–1.818] | 2.46 [2.04–2.65] | 3 / 3 |
| sw_vers | block | 8.3444 [8.3428–8.3446] | 1.139 [1.089–1.186] | 1.69 [1.43–1.80] | 3 / 3 |
| loop | off | 30.6025 [30.6025–30.6025] | 1.232 [1.136–1.264] | 1.44 [1.24–2.30] | 3 / 3 |
| loop | instruction | 30.6025 [30.6025–30.6025] | 3.597 [3.470–3.629] | 5.57 [4.81–9.04] | 3 / 3 |
| loop | block | 30.6025 [30.6025–30.6025] | 1.453 [1.386–1.476] | 2.65 [1.71–3.64] | 3 / 3 |

The relative CPU changes against budget off were echo +13.1% / +3.6%, sw_vers +59.6% / +3.7%, loop +192.1% / +18.0% for instruction / block budgeting. Raw timing processes carried no retirement hooks. A second cohort collected retirement independently.

Unicorn’s uc_emu_start with count 100,000 inserts hook_count_cb at the head of the full-address-space UC_HOOK_CODE list. TCG emits a call to the hook for every guest instruction. The callback increments emu_counter and stops before instruction 100,001. With the counter off Unicorn omits that counting hook. The prototype charges TranslationBlock::icount once in its block-entry callback. After the credit reaches zero, the following block returns to the scheduler before executing. The overshoot is bounded by one block’s static instruction count. Repeated strings and data faults can separate this accounting from architectural retirement.

The loop fixture preserves the system echo executable’s dyld startup and replaces its private entry with increment, decrement, conditional branch and exit. A 1,000-iteration check retired 3,005 entry instructions in each mode. An independent 1,024-byte REP store retired eight entry instructions in each mode. The full benchmark uses ten million loop iterations.

## First document and overlay

| Engine | Overlay | Retired, millions | Process CPU at frame, s | Wall from main, s | Timing frames / trials | Counted frames / trials |
| --- | --- | --- | --- | --- | --- | --- |
| native | cold | 2,597.69 [2,460.12–2,603.97] | 9.78 [9.56–10.80] | 16.01 [13.11–22.80] | 3/3 | 3/4 |
| native | warm | 1,150.41 [1,150.34–1,150.45] | 5.64 [5.45–6.75] | 9.51 [7.75–13.95] | 3/3 | 3/3 |
| wasm | cold | 1,373.46 [1,362.81–1,549.37] | 164.05 [137.43–218.91] | 276.68 [140.75–570.28] | 4/4 | 3/3 |
| wasm | warm | 1,556.45 [1,473.21–1,613.14] | 170.84 [147.41–212.12] | 400.31 [161.34–839.46] | 4/4 | 3/3 |

| Warm TextEdit budget | Profile process CPU, s | Retired, millions | Interpreter self, % CPU | Retired in ≥100-entry blocks, % | Profiles / traces |
| --- | --- | --- | --- | --- | --- |
| instruction | 194.96 [173.13–204.56] | 1,556.45 [1,473.21–1,613.14] | 68.80 [66.70–69.07] | 98.40 [98.30–98.43] | 3 / 3 |
| block | 69.84 [60.96–74.44] | 1,450.22 [1,444.99–1,592.69] | 58.63 [57.07–59.69] | 98.37 [98.37–98.46] | 3 / 3 |

On the original warm NODEFS overlay, the raw instruction budget took 170.84 [147.41–212.12] process CPU seconds. The matched raw block budget took **58.44 [57.97–59.71]** over 3 frames. The raw block cohort ran after a host reboot using the same frozen binary and seed. The matched named-profile cohorts from the original session show the same ordering. Native warming reduced median CPU from 9.78 to 5.64 s. The original wasm overlay carried an incompatible font timestamp, investigated below.

The native cold retirement probes changed scheduling enough to let substantially more background work run. They retired 2.598 billion instructions at the median. One additional native cold trace ended before the document, with all threads blocked and TextEdit waiting in thread_get_state during Objective-C cache reclamation. A separately logged attempt reached the document. The failed stack identifies the receive where the application stopped. The sender and fate of the reply remain unknown.

## Process CPU breakdown

| Exclusive process CPU, % | sw_vers | TextEdit cold | TextEdit warm | TextEdit warm, block |
| --- | --- | --- | --- | --- |
| interpreter | 38.40 [38.08–41.68] | 69.45 [68.59–71.35] | 68.81 [66.74–69.09] | 58.68 [57.13–59.71] |
| hook | 2.98 [2.80–3.12] | 5.69 [5.67–5.72] | 5.72 [5.61–5.78] | 2.76 [2.68–2.78] |
| MMU loads | 2.97 [2.92–3.44] | 4.89 [4.72–5.12] | 5.00 [4.95–5.09] | 10.82 [10.46–11.04] |
| MMU stores | 1.01 [0.84–1.27] | 2.03 [1.92–2.16] | 2.00 [1.96–2.01] | 4.55 [4.54–4.73] |
| MMU slow or refill | 0.06 [0.00–0.45] | 0.05 [0.04–0.06] | 0.05 [0.05–0.09] | 0.05 [0.03–0.10] |
| MMU/TLB management | 0.18 [0.13–0.19] | 0.05 [0.04–0.06] | 0.05 [0.03–0.05] | 0.10 [0.09–0.11] |
| other helpers | 3.17 [3.14–3.39] | 4.74 [4.68–5.06] | 4.65 [4.58–4.70] | 0.41 [0.36–0.45] |
| translation | 11.92 [9.94–12.93] | 5.31 [4.95–5.50] | 4.38 [4.28–4.70] | 4.27 [4.24–4.38] |
| optimize | 0.00 [0.00–0.00] | 0.01 [0.01–0.02] | 0.01 [0.01–0.01] | 0.01 [0.01–0.01] |
| CPU engine | 1.51 [1.23–1.72] | 1.84 [1.57–2.11] | 2.00 [1.82–2.46] | 3.98 [3.80–4.35] |
| kernel | 10.80 [9.59–12.27] | 2.79 [2.21–3.07] | 4.25 [3.78–4.58] | 9.38 [8.68–9.45] |
| services | 0.34 [0.20–0.40] | 0.07 [0.07–0.07] | 0.07 [0.07–0.07] | 0.19 [0.14–0.19] |
| HLE | 0.00 [0.00–0.12] | 0.00 [0.00–0.00] | 0.00 [0.00–0.00] | 0.00 [0.00–0.00] |
| scheduler idle | 0.00 [0.00–0.00] | 0.00 [0.00–0.00] | 0.00 [0.00–0.00] | 0.00 [0.00–0.00] |
| probe | 0.13 [0.00–0.37] | 0.00 [0.00–0.00] | 0.00 [0.00–0.00] | 0.01 [0.00–0.01] |
| unresolved | 1.17 [1.12–1.87] | 0.48 [0.45–0.53] | 0.44 [0.43–0.44] | 1.09 [1.03–1.39] |
| unsampled interval | 0.00 [0.00–0.00] | 0.00 [0.00–0.00] | 0.00 [0.00–0.03] | 0.00 [0.00–0.01] |
| worker threads | 24.35 [23.98–24.70] | 2.55 [1.47–2.92] | 3.04 [2.43–3.69] | 4.15 [2.79–4.85] |
| other process CPU / sampling residual | -0.42 [-0.59–0.09] | -0.00 [-0.01–-0.00] | -0.00 [-0.00–0.00] | -0.01 [-0.01–0.00] |

Each row charges the nearest identifiable leaf or caller once. The interpreter row includes wrappers calling the TCI loop. The decision uses only samples whose leaf is tcg_qemu_tb_exec_x86_64. Its self time includes bytecode decoding, scalar operation bodies and dispatch. A compiled block would still have to execute the equivalent guest operations. The hook row includes helper dispatch to Unicorn tracing and the stop flag check. Under TCI all guest loads and stores call softmmu helpers. Their common bodies contain fast TLB hits as well as inlined slow work. Visible refill, victim-TLB, unaligned and I/O functions have their own row. Translation and optimize are exclusive rows. The inclusive translation measure below also captures memory allocation and code fetch while beneath the translator. The optimizer can inline into an outer translator function.

The kernel and services rows include host calls made on their behalf. Guest fontd, LaunchServices and the application run x86 code and contribute to the interpreter and helper rows. Worker CPU includes V8 compilation and the V8 sampling thread. The signed residual includes short-lived threads and interpolation across the interval boundaries. Per-trial seconds and named kernel/service subsystem charges are downloadable. [CPU seconds](wasm-attribution/profiles.tsv) · [Subsystems](wasm-attribution/subsystems.tsv) · [V8 profiles and Darwin thread samples](https://github.com/codebutler/Champagne/tree/wasm-attribution/docs/wasm-attribution/profiles)

| Profile interval | sw_vers | TextEdit cold | TextEdit warm | TextEdit warm, block |
| --- | --- | --- | --- | --- |
| cpu, s | 1.67 [1.65–1.78] | 167.11 [136.87–188.65] | 194.96 [173.13–204.56] | 69.84 [60.96–74.44] |
| main CPU, s | 1.26 [1.25–1.35] | 162.86 [134.87–183.15] | 189.06 [168.93–197.01] | 66.94 [59.27–70.83] |
| dispatch self, s | 0.63 [0.63–0.74] | 116.03 [97.63–129.32] | 134.66 [119.11–136.44] | 40.95 [36.39–42.48] |
| translation incl., s | 0.20 [0.18–0.21] | 9.08 [7.31–9.46] | 8.47 [8.24–9.28] | 3.05 [2.62–3.34] |
| idle_cpu, s | 0.000 [0.000–0.000] | 0.000 [0.000–0.000] | 0.000 [0.000–0.000] | 0.000 [0.000–0.000] |
| idle_wall, s | 0.000 [0.000–0.000] | 0.000 [0.000–0.000] | 0.000 [0.000–0.000] | 0.000 [0.000–0.000] |
| running wall, s | — | 237.34 [135.76–322.72] | 359.65 [238.75–549.01] | 138.53 [70.97–208.72] |
| blocked wall, s | — | 0.77 [0.57–1.38] | 1.27 [1.17–2.87] | 1.05 [0.84–1.23] |
| V8 samples | 861 [797–1,014] | 106,677 [95,997–123,010] | 136,296 [99,211–141,798] | 48,471 [40,207–56,881] |
| dispatch self, % process CPU | 38.40 [38.08–41.68] | 69.43 [68.55–71.34] | 68.80 [66.70–69.07] | 58.63 [57.07–59.69] |
| translation incl., % process CPU | 11.87 [10.22–12.76] | 5.33 [5.01–5.55] | 4.54 [4.34–4.76] | 4.36 [4.30–4.49] |

V8 sampled a named wasm build every 1 ms. Darwin libproc sampled the isolate thread’s cumulative user and system times approximately every 50 ms. Each interval’s actual thread CPU delta was spread over the V8 sample stacks inside it. Empty intervals retain their own bucket. Every process calibrated the offset from V8’s uptime clock to Node’s raw monotonic clock. Other process threads were sampled separately by thread ID and role. The first sw_vers pilot profiles predate worker accounting and are retained in the ledger. The table uses only profiles with the worker observations.

The host running-wall figure includes time the Darwin thread was runnable while another process had a core. Blocked-wall covers the other observed Darwin thread states. Both are estimates from thread-state samples. The guest scheduler’s no-runnable-thread CPU and wall come directly from timers around the host poll. The --idle-exit heuristic uses elapsed wall duration of runnable slices over its lookback window. Host descheduling inside such a slice counts as busy for that heuristic. The watchdog also expires in elapsed time. Neither control supplies process CPU attribution.

The earlier untraced timeout had consumed 156 process CPU seconds at 1,157 elapsed seconds. Its final stack showed TextEdit waiting for font registration while fontd and two LaunchServices threads were runnable. That log has no thread-state timeline with which to apportion the 1,001-second wall-minus-process-CPU gap. In this replication, every cold and warm first-document profile recorded **0.000 s** in the guest’s no-runnable-thread poll. For example, a warm profile spent 197.01 s on the isolate thread over 551.88 s elapsed. Darwin sampled the thread as running or runnable for 549.01 s and in other states for 2.87 s. This supports host descheduling as the main source of that measured wall gap, while interpreter self time accounts for most CPU.

## Translation heat and instruction length

| Workload | Translated block instances | ≥10, % | ≥100, % | ≥1,000, % | ≥10,000, % |
| --- | --- | --- | --- | --- | --- |
| sw_vers | 14,102 [14,101–14,102] | 98.67 [98.67–98.67] | 91.98 [91.98–91.99] | 67.39 [67.39–67.39] | 9.40 [9.40–9.40] |
| TextEdit cold | 593,668 [592,775–628,716] | 99.67 [99.66–99.70] | 98.04 [98.03–98.14] | 90.54 [90.37–90.56] | 65.76 [65.07–66.11] |
| TextEdit warm | 547,334 [545,371–549,793] | 99.74 [99.72–99.74] | 98.40 [98.30–98.43] | 91.64 [91.38–91.92] | 68.40 [67.57–70.02] |

| Workload | Distinct (engine, start) | Instances entered | Block entries, millions | Static instructions p50 | Static instructions p90 | Retired / entry |
| --- | --- | --- | --- | --- | --- | --- |
| sw_vers | 14,097 [14,096–14,097] | 14,102 [14,101–14,102] | 1.688 [1.688–1.688] | 3 [3–3] | 9 [9–9] | 4.94 [4.94–4.94] |
| TextEdit cold | 338,553 [337,801–344,818] | 593,538 [592,604–628,553] | 280.877 [278.527–318.064] | 3 [3–3] | 10 [10–10] | 4.89 [4.87–4.89] |
| TextEdit warm | 287,166 [286,280–287,430] | 547,216 [545,254–549,480] | 313.352 [295.665–325.131] | 3 [3–3] | 10 [10–10] | 4.97 [4.96–4.98] |

| Workload | Instances entered ≥100 times | % of translated instances | % retired strictly after 100 entries, lower bound |
| --- | --- | --- | --- |
| sw_vers | 1,415 [1,415–1,415] | 10.03 [10.03–10.03] | 83.15 [83.15–83.15] |
| TextEdit cold | 86,984 [85,351–97,931] | 14.65 [14.40–15.58] | 94.78 [94.75–94.88] |
| TextEdit warm | 86,848 [84,525–87,091] | 15.80 [15.50–15.91] | 95.50 [95.33–95.64] |

Each guest CPU assigns a fresh ID to every translation, including translations later invalidated. Entered instances, unique (engine, address) starts and dynamic entries are different counts. Heat adds the retired guest instructions from instances whose entry count reaches each threshold. An additional lower bound subtracts up to one full static block per entry before the threshold. That bound measures how much work could still run at a higher tier after observing the first 100 entries. [Per-translation CSV files](https://github.com/codebutler/Champagne/tree/wasm-attribution/docs/wasm-attribution/blocks) · [Trial heat and length histograms](wasm-attribution/heat.tsv)

The independent instruction hook tracks instruction starts, coalesces successive iterations of a REP string per guest thread and subtracts abandoned data-fault starts. The CSV reduction checks the published counts against the runtime counters. Probes change thread interleaving, especially under the native stall timer. Use the raw cohorts for latency and the counted cohorts for retired work.

## Commpage and Objective-C dispatch

| Guest location, % retired | sw_vers | TextEdit cold | TextEdit warm |
| --- | --- | --- | --- |
| Commpage memory combined | 0.6568 [0.6568–0.6568] | 0.8631 [0.8188–0.8643] | 0.6619 [0.6472–0.6777] |
| objc_msgSend | 0.1445 [0.1445–0.1445] | 0.3002 [0.2755–0.3023] | 0.2709 [0.2644–0.2828] |
| Commpage bzero | 0.2200 [0.2200–0.2200] | 0.1545 [0.1543–0.1558] | 0.1465 [0.1461–0.1472] |
| Commpage bcopy | 0.0016 [0.0016–0.0016] | 0.0020 [0.0019–0.0020] | 0.0012 [0.0010–0.0012] |
| Commpage memmove | 0.4352 [0.4352–0.4352] | 0.7069 [0.6610–0.7078] | 0.5135 [0.4996–0.5304] |
| Commpage memset_pattern | 0.0000 [0.0000–0.0000] | 0.0000 [0.0000–0.0000] | 0.0000 [0.0000–0.0000] |
| Commpage longcopy | 0.0000 [0.0000–0.0000] | 0.0000 [0.0000–0.0000] | 0.0000 [0.0000–0.0000] |
| libSystem _memcpy | 0.0083 [0.0083–0.0083] | 0.0342 [0.0315–0.0345] | 0.0103 [0.0089–0.0108] |
| libSystem _memmove | 0.0522 [0.0522–0.0522] | 0.0648 [0.0610–0.0650] | 0.0620 [0.0616–0.0638] |
| libSystem _bcopy | 0.0016 [0.0016–0.0016] | 0.0020 [0.0019–0.0020] | 0.0012 [0.0010–0.0012] |
| libSystem _bzero | 0.0002 [0.0002–0.0002] | 0.0000 [0.0000–0.0000] | 0.0000 [0.0000–0.0000] |
| libSystem _memset | 0.0989 [0.0989–0.0989] | 0.0701 [0.0700–0.0707] | 0.0665 [0.0662–0.0668] |
| libSystem _strlen | 0.7067 [0.7067–0.7067] | 0.1748 [0.1625–0.1753] | 0.1949 [0.1882–0.2035] |

The combined commpage and objc_msgSend rows classify each retired instruction by guest address. The commpage sum covers bzero, bcopy, memmove, pattern fill and longcopy. bcopy and longcopy transfer to the shared memmove body. Ordinary strlen lives in libSystem. Each engine resolves the slid libobjc symbol to the next symbol boundary for ordinary objc_msgSend, excluding distinct dispatch variants. The per-routine commpage and libSystem estimates use the block start and its retired count. Symbols that share addresses can overlap. The table measures guest instructions. A REP copy counts as one retired instruction even when it moves many bytes.

## Font generation and repeatability

| Engine | Guest | Mode | n | Process CPU, s | Wall, s | Generated objects by trial | ATS timeout messages | Traced timeout wakes |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| native | textedit | fonts | 3 | 10.64 [10.44–11.05] | 14.38 [11.03–14.90] | 179; 179; 179 | 0 | 0 |
| native | genatsdb | time | 4 | 1.02 [0.86–1.44] | 1.66 [1.00–6.13] | 179; 179; 179; 179 | 0 | 0 |
| native | genatsdb | pause | 3 | 1.15 [1.14–1.16] | 6.61 [6.46–6.86] | 179; 179; 179 | 3 | 3 |
| wasm | textedit | fonts | 4 | 160.76 [141.68–179.55] | 218.55 [144.95–294.01] | 179; 179; 179; 179 | 0 | 0 |
| wasm | genatsdb | time | 3 | 15.66 [14.93–16.58] | 48.93 [34.48–80.27] | 179; 179; 179 | 2 | 2 |

The historical guest log identifies the failing lookup as the system font directory (domain −32766, type font). The guest’s ATSFindFolderWithInvalidatingCaches launches a folder worker and waits on a condition with a three-second relative timeout. Its x86-64 code sets the interval at unslid 0x101a2, creates the worker at 0x1024a, calls the wait at 0x10262 and tests the completion byte on return. The worker calls FSFindFolder at 0x1041f. If that byte is clear, ATS reports error −120. The original successful native runs logged 179 objects after the first frame. The historical wasm zero occurred before its frame.

The native control held the emulator for five host seconds immediately after the guest armed one wait. Holding the **fourth** wait produced a timed-out semaphore wake, the same system-directory message, error −120 and zero font objects in all three runs. Holding the other waits produced 179. A timeout for the temporary directory (type vtmp) can coexist with a successful system font scan. [Recorded wake reasons and guest elapsed times](wasm-attribution/font-wakes.tsv)

| Wait ordinal | n | CPU, s | Wall, s | Generated by trial | One-minute load |
| --- | --- | --- | --- | --- | --- |
| 1 | 4 | 1.206 [0.866–1.255] | 6.73 [6.11–7.47] | 179; 179; 179; 179 | 27.72 [21.44–28.16] |
| 2 | 3 | 0.832 [0.793–0.920] | 6.07 [6.02–6.24] | 179; 179; 179 | 122.36 [121.93–122.74] |
| 3 | 4 | 0.853 [0.687–0.970] | 5.99 [5.70–6.18] | 179; 179; 179; 179 | 11.58 [10.52–43.12] |
| 4 | 3 | 0.334 [0.332–0.341] | 5.40 [5.34–5.74] | 0; 0; 0 | 7.79 [7.77–7.95] |
| 5 | 3 | 1.077 [0.841–1.082] | 6.41 [6.19–6.71] | 179; 179; 179 | 115.67 [115.19–115.70] |

| Wasm budget, clock, hold | n | CPU, s | Wall, s | Fourth wake | Guest wait, s | −120 trials | Font objects per trial |
| --- | --- | --- | --- | --- | --- | --- | --- |
| instruction, wall, no hold | 3 | 13.63 [12.77–13.80] | 13.55 [12.44–13.96] | 3 wake | 0.011 [0.010–0.014] | 0 | 179, 179, 179 |
| instruction, wall, 5 s hold | 3 | 3.39 [3.23–3.40] | 8.11 [7.88–8.99] | 3 timeout | 5.009 [5.009–5.013] | 3 | 0, 0, 0 |
| instruction, progress, 5 s hold | 3 | 13.43 [13.30–14.53] | 20.26 [18.05–32.82] | 3 wake | 0.012 [0.012–0.019] | 0 | 179, 179, 179 |
| block, wall, no hold | 3 | 5.90 [5.83–5.98] | 5.50 [5.42–5.67] | 3 wake | 0.006 [0.006–0.007] | 0 | 179, 179, 179 |
| block, wall, 5 s hold | 3 | 1.85 [1.75–2.01] | 6.52 [6.50–8.84] | 3 timeout | 5.011 [5.006–5.014] | 3 | 0, 0, 0 |
| block, progress, 5 s hold | 3 | 6.88 [6.21–7.19] | 11.75 [10.80–17.12] | 3 wake | 0.009 [0.008–0.010] | 0 | 179, 179, 179 |

The Node control repeated that fourth-wait intervention on the same executable under both budgets and both clocks. With the wall clock, a five-second host stall expired the three-second guest deadline even with block budgeting. With the progress clock, the guest received the worker’s signal and generated 179 objects under both budgets. The progress clock advances by the isolate thread’s user plus system CPU during runnable work and by elapsed time during a genuine guest-idle poll. Guest Mach monotonic time and the commpage share the clock. The launcher watchdog and trial stopwatch use host wall time. This diagnostic leaves UTC file timestamps on their ordinary clock.

With no deliberate hold, both budgets generated 179 in every standalone run. The block budget also produced 179 in all 4 matched cold TextEdit trials through both the frame and generation result, using 102.20 [96.68–142.48] process CPU seconds. The ordinary instruction budget succeeded in all four equivalent trials. Faster budgeting sufficed in those observed launches. Only the progress clock rescued the deliberately reproduced system-folder failure. The zero was a scheduling-dependent guest timeout.

A separate through-idle wasm trial illustrates the importance of the endpoint. Its document appeared after 230.16 wall seconds and 179 objects were generated afterward. At the 1,800 s watchdog, TextEdit was runnable inside AppKit repainting and fontd was waiting for a message. That process accumulated 993.37 CPU seconds through the watchdog, including 154.97 seconds inside the guest idle poll. Post-document CPU is excluded from the first-document profiles.

### Native overlay metadata

The native seed contained 188 registered SQL rows and a bookmark for LastResort.ttf. Its stored creation and modification dates differed by one second. The guest stat utility returned the same inode (1453) and size (13,894,924 bytes) on both engines, but native reported creation second 1796155326 and mtime 1796155327.012402060. The original NODEFS path substituted change time for birth time and rounded mtime to 1796155327.012000000. Reading the Node bigint stat snapshot restored the native values in every check. The fix preserves fallback stat handling for other filesystem mounts. [Guest stat results and per-run load](wasm-attribution/file-stat.tsv)

| Warm overlay | n | Raw CPU at frame, s | Wall, s | LastResort warning lines by trial |
| --- | --- | --- | --- | --- |
| Original NODEFS | 4 | 170.84 [147.41–212.12] | 400.31 [161.34–839.46] | 2, 2, 2, 2 |
| Precise NODEFS | 4 | 139.89 [129.27–173.15] | 179.72 [129.52–255.17] | 0, 0, 0, 0 |

| Warm overlay, precise stat and block budget | Median [range] |
| --- | --- |
| Profile CPU, s | 63.41 [62.23–65.19] |
| Interpreter self, % | 61.81 [61.02–61.95] |
| Translation inclusive, % | 4.89 [4.62–5.05] |
| Retired, millions | 1,340.46 [1,340.13–1,870.80] |
| Translated instances | 489,306 [489,103–522,804] |
| Retired in ≥100-entry blocks, % | 98.45 [98.45–98.78] |
| Profiles / traces | 3 / 4 |

The two original log lines are one protected-font warning reported through two logging paths. Correcting the timestamps removed the warning in all four warm timing trials. The observed median fell by 30.95 CPU seconds. Host contention and run-to-run guest scheduling also varied, so that difference estimates the launch benefit. The cache fix and the three-second system-folder timeout have independent reproductions.

### Spread and completion

A CPU spread above 25% of the median triggered a later repeat. The tables retain the original trials and the repeat. The later launch samples another scheduling and cache state. The full spread remains visible. [Initial CPU spreads, repeat values and loads](wasm-attribution/spreads.tsv)

| First-document cell | Initial CPU spread | Later CPU at frame, s |
| --- | --- | --- |
| original wasm instruction-raw-cold-time | 46.4% | 152.61 |
| original wasm instruction-raw-warm-time | 35.2% | 157.88 |
| original wasm instruction-raw-cold-profile | 31.0% | 167.26 |
| precise wasm instruction-raw-warm-time | 31.6% | 140.81 |
| precise wasm block-exact-warm-time | 37.5% | 161.19 |

All eight original raw wasm overlay trials reached a first document. Their retirement and profile cohorts are separate processes. Across 54 successful first-document comparisons, 54 screenshots were pixel-identical to the native reference. The comparison ledger gives the absolute differing-pixel count for every captured frame. [Frame comparisons](wasm-attribution/frames.tsv)

## Reproduce

Configure both builds with CHAMPAGNE_ATTRIBUTION enabled. The normal setting is off. The wasm link enables --profiling-funcs. The runner copies private overlays and holds one advisory lock per output directory across the entire launch. Keep the root, overlays and raw traces outside the source tree.

```sh
cmake -S . -B build-native -G Ninja -DCMAKE_BUILD_TYPE=Release -DCHAMPAGNE_ATTRIBUTION=ON
nice -n 10 cmake --build build-native --target champagne --parallel 1
CHAMPAGNE_ATTRIBUTION=ON CMAKE_BUILD_PARALLEL_LEVEL=1 nice -n 10 tools/build-node-wasm.sh build-wasm

nice -n 10 python3 tools/attribution/run.py --root "$ROOT" \
  --native build-native/launcher/champagne --wasm build-wasm/launcher/champagne.js \
  --out "$TRIALS" --engine wasm --program sw_vers --budget instruction --runs 3
```

Use echo, sw_vers or loop with budget off, instruction or block. Add --counts exact for a separate retirement cohort and --profile for a separate named V8 cohort. For TextEdit use --program textedit and optionally --seed "$SEED". For the matched background-font endpoint use --stop-after-fonts. The launcher runs until the parent observes both log records, polling at 250 ms. A planned SIGTERM at that endpoint is recorded in the ledger. Use --through-idle to retain later repaints until the idle detector or watchdog exits. The generator alone is --program genatsdb. For the selective deadline control, add --pause-font-wait 5 --pause-font-nth N --pause-at-arm. The scheduler pauses directly after the guest computes the chosen absolute deadline. For its progress-clock counterpart, add --clock progress (or --clock wall for the wall clock, now that the wasm build defaults to progress). Use tools/attribution/blocks.py with the counted trial directories and tools/attribution/profile.py --build build-wasm --nm /path/to/llvm-nm with the profiled directories. To replay a published profile without compiling, extract its archive into a directory and run tools/attribution/profile.py --symbols with symbols.json.gz from the [profiles directory](https://github.com/codebutler/Champagne/tree/wasm-attribution/docs/wasm-attribution/profiles).

The original timing and retirement cohorts used commit 742da23. The corrected stat path was committed as 2adc0ce and the clock control as 34e1998. The December 4 follow-up retained the same host hardware, OS, Node version and Release configuration after a reboot. [Executable sizes and SHA-256 hashes](wasm-attribution/builds.tsv)

## Recommendation

**Proceed to a fault-unwind proof for a tiered runtime emitter for TextEdit.** With both the block budget and corrected overlay in place, interpreter-loop self time was **61.81% [61.02–61.95%]** of process CPU, and **98.45% [98.45–98.78%]** of retired instructions were in blocks entered at least 100 times. Both exceed the 50% CPU and 60% heat gates. In the original cold workload, at least 94.78% of all retirement still remained after the qualifying blocks’ first 100 entries. A runtime tier can make its admission decision after observing those entries.

At the corrected warm median, eliminating the entire measured loop would cap process-CPU speedup at **2.62×** under Amdahl’s law, or about **24.2 CPU seconds** from 63.41. The individual-profile ceilings are 2.57–2.63×. Compiled blocks still execute guest operations and pay compilation and fault-handling costs. Translation itself was 4.89% [4.62–5.05%] of corrected warm CPU, giving an upper bound of about 1.05× for merely caching all front-end translation. The data favor a runtime hot tier over pretranslating the library bytecode alone.

For sw_vers, dispatch was 38.40% of CPU, below the gate. The measured first choice is per-block budgeting, which saved 0.614 CPU seconds. Reusing V8 startup work is the next candidate (roughly 0.36–0.38 s on the named V8 workers), followed by avoiding repeat front-end translation (0.20 s median inclusive). Those latter figures are ceilings on recoverable CPU and depend on the host’s reuse model.

The first emitter task is to prove that a guest memory fault partway through a compiled block unwinds through the wasm exception or longjmp path. Verify the precise guest instruction pointer and architectural state, let the kernel resolve the fault and resume that instruction, then compare results with the interpreter.
