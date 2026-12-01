# Attribution of Snow Leopard launch under WebAssembly

The CLI timing, retirement and profiler cohorts are complete. The first-document and overlay cohorts are still collecting independent repeats. Individual run records include the starting and ending load, user and system CPU seconds, measurement marks, retirement totals and outcome. [Run ledger](wasm-attribution/runs.tsv)

## Instruction budget

| Workload | Budget | Retired, millions | Process CPU, s | Wall, s | Raw / counted runs |
| --- | --- | --- | --- | --- | --- |
| echo | off | 0.6110 (0.6110–0.6110) | 0.576 (0.529–0.588) | 0.75 (0.47–0.99) | 3 / 3 |
| echo | instruction | 0.6110 (0.6110–0.6110) | 0.652 (0.615–0.655) | 0.71 (0.56–0.71) | 3 / 3 |
| echo | block | 0.6110 (0.6110–0.6110) | 0.597 (0.596–0.611) | 0.70 (0.64–1.25) | 3 / 3 |
| sw_vers | off | 8.3428 (8.3428–8.3428) | 1.099 (1.033–1.125) | 1.79 (1.03–2.29) | 3 / 3 |
| sw_vers | instruction | 8.3444 (8.3442–8.3444) | 1.753 (1.643–1.818) | 2.46 (2.04–2.65) | 3 / 3 |
| sw_vers | block | 8.3444 (8.3428–8.3446) | 1.139 (1.089–1.186) | 1.69 (1.43–1.80) | 3 / 3 |
| loop | off | 30.6025 (30.6025–30.6025) | 1.232 (1.136–1.264) | 1.44 (1.24–2.30) | 3 / 3 |
| loop | instruction | 30.6025 (30.6025–30.6025) | 3.597 (3.470–3.629) | 5.57 (4.81–9.04) | 3 / 3 |
| loop | block | 30.6025 (30.6025–30.6025) | 1.453 (1.386–1.476) | 2.65 (1.71–3.64) | 3 / 3 |

Cells show the median followed by the minimum and maximum. Each of the nine timing cells used fresh processes for three raw measurements and three retirement traces. The analytic check at 1,000 iterations counted exactly 3,005 guest instructions in the fixture entry in all three budget modes.

## CLI profiles and first-document observations

Three sw_vers profiles with worker accounting put the interpreter loop itself at **38.40% [38.08–41.68%] of process CPU**. Inclusive translation took **11.87% [10.22–12.76%]**. In three independent retirement traces about 91.98% of instructions belonged to blocks entered at least 100 times. The 1,415 qualifying instances accounted for 10.03% of translations. At least 83.15% of retirement remained after those blocks' first 100 entries. Commpage memory routines accounted for 0.6568% and ordinary objc_msgSend for 0.1445%. [CPU by trial](wasm-attribution/profiles.tsv) · [Heat by trial](wasm-attribution/heat.tsv)

The first warm TextEdit instruction-budget profile reached the document in 204.56 process CPU seconds from main, with 136.44 seconds (66.70%) in the interpreter loop. The first warm block-budget profile took 74.44 seconds, including 42.48 seconds (57.07%) in the loop. A separate warm instruction-budget trace retired 1,613,139,492 guest instructions. 98.43% were in blocks entered at least 100 times. These GUI observations are single trials pending the full matched cohorts. [Translation counts](wasm-attribution/blocks)

## Measurement design

The executable, dyld, libraries, daemons and fonts come from Snow Leopard 10.6.7 (10J4139). Every invocation is a new process with the same read-only root. The host is a 10-core Apple M1 Pro with 32 GiB, running macOS 27.0 (26A428). Both builds use CMake/Ninja Release. The native build uses Apple clang 21 and Unicorn's AArch64 emitter. The wasm32 build uses Emscripten 7.0.0, Node v26.13.1 and the fork's TCI interpreter. Runs execute serially at nice 10. Host filesystem caches stay enabled. Load is the one-minute average immediately before each process launch.

For the CLI, process CPU is the sum of user and system seconds from Darwin wait4. For the GUI, the first-document mark occurs in WindowServer when the first ordered window larger than 100 pixels in both dimensions flushes. The launcher stops the guest at that mark. PNG encoding, counter export, guest shutdown and process teardown are outside the first-document interval. The run log also records whole-process rusage. An expired watchdog is a censored attempt. Its CPU and wall time cannot stand in for time to a document.

Raw timing and instruction counting use distinct processes. The counter installs a Unicorn block hook and an instruction hook, subtracts unsuccessful data-fault attempts, and coalesces consecutive iterations of an x86 REP string at the same address. Each translation instance has an independent ID, including retranslations of the same address. Per-block CSVs contain static x86 instructions, dynamic entries and retired instructions. Heat is the sum of retired instructions for qualifying translation instances divided by all retired instructions. The block-entry estimate is also recorded so its error can be checked. Per-instruction addresses classify the commpage copy/zero/pattern entry points and the mapped range of the ordinary libobjc message dispatch symbol. Each guest task reports its own symbol slide.

The original scheduler budget passes 100,000 to Unicorn's `uc_emu_start`. Its `uc.c` installs `hook_count_cb` at the head of the full-address-space `UC_HOOK_CODE` list. The generated code calls a hook helper per guest instruction. The callback increments `emu_counter` and stops before executing instruction 100,001. The prototype charges `TranslationBlock::icount` at block entry and yields before entering the next block after credit runs out. The nominal quantum can overshoot by one translation block. A burst of REP iterations or a fault can also separate the charged amount from architectural retirement. Budget-off and per-block raw tests use no budget-driven instruction hook.

The finite-loop fixture in the runner copies the root's echo executable into the private overlay and replaces its entry with a three-instruction increment/decrement/branch loop and a successful exit syscall. Its entry retires exactly three instructions per iteration plus five. dyld and library initialization execute normally and are counted separately from this analytic check.

For the overlay A/B, each cold trial starts with an empty directory. Each warm trial receives an APFS copy-on-write clone of the same overlay from a completed native launch. Both wasm conditions mount the private overlay via NODEFS. The earlier feasibility run used MEMFS. The seed includes a 10,995,592-byte ATS annex, 174,080-byte ATS font file, 2,887,680-byte fontregistry.user, 356,352-byte LaunchServices store, and overlay metadata. No state is carried between trials.

The profiler samples the Node isolate every 1 ms. Darwin libproc reports its main thread's user plus system time in nanoseconds. The runner polls that counter approximately every 50 ms. Within each observed interval we share its CPU delta among the V8 sample stacks whose timestamps fall inside the interval. The analysis clips at the main and first-document (or CLI completion) marks. V8 uses the uptime clock on this host and Node hrtime uses the raw monotonic clock, so each trial measures the offset between those clocks. Empty sample intervals, off-isolate work and boundary error are reported separately. These are sampled CPU estimates. Scheduler idle wall and process CPU are also timed directly around the no-runnable-thread poll. A sampling interval covers whatever inlined code the compiler retained in its outer function.

## Reading the historical font logs

Three new native through-idle trials also produced 179 objects after the document, with 12.49–13.60 total CPU seconds and starting loads of 52.61, 47.22 and 42.54.

All three native feasibility logs put the 179-object message after the first document. The successful wasm log puts its zero-object message before the first document. The preceding guest messages identify an `ATSFindFolder` timeout for the system font directory and error −120 activating fonts. The other wasm attempt was blocked in TextEdit's font-registry Mach receive when its watchdog fired. The watchdog also found runnable fontd and LaunchServices threads. The foreground wait alone cannot account for the process's CPU or wall time.

The x86-64 slice of `libATSServer.dylib` supplies a direct test. At unslid address 0x101a2, `ATSFindFolderWithInvalidatingCaches` initializes the relative timeout to three seconds. It creates a pthread at 0x1024a and waits on its condition variable at 0x10262. The worker calls `FSFindFolder` at 0x1041f. On return from the wait, the parent tests the worker's completion byte. If it is clear, it prints the timeout message and returns −120. The attribution build records wake reasons and elapsed times for the generator's three-second waits.

## Reproduction

Enable `CHAMPAGNE_ATTRIBUTION` at configure time for each build. Enable named wasm functions with this option at link time. The runner accepts the root, both executables and a directory outside the checkout for output.

```sh
cmake -S . -B build-native -DCMAKE_BUILD_TYPE=Release -DCHAMPAGNE_ATTRIBUTION=ON
cmake --build build-native --target champagne --parallel 1
CHAMPAGNE_ATTRIBUTION=ON CMAKE_BUILD_PARALLEL_LEVEL=1 tools/build-node-wasm.sh build-wasm

nice -n 10 python3 tools/attribution/run.py --root "$ROOT" \
  --native build-native/launcher/champagne --wasm build-wasm/launcher/champagne.js \
  --out "$TRIALS" --engine wasm --program sw_vers --budget instruction --runs 3
```

Add `--counts exact` for per-translation CSVs and the retirement totals. Add `--profile` in a separate invocation for a V8 CPU profile and Darwin main-thread CPU timestamps. For the warm condition, add `--seed /absolute/path/to/completed/native/overlay`. Archive the output directory to retain the load, marks, CPU, profile, logs and screenshot for each run. Analyze a profile with `python3 tools/attribution/profile.py --build build-wasm --nm /path/to/llvm-nm "$TRIAL"`.
