# Snow Leopard applications on wasm32

> **Since this report.** It records the spike on branch
> [`wasm-spike`](https://github.com/codebutler/Champagne/tree/wasm-spike); its
> commit hashes are on that branch. The build script, the TCI port and the
> helper-argument fix are on `main` ([development.md](development.md#webassembly-under-node)).
> Changed since: guest runs are bounded per translated block rather than by
> Unicorn's per-instruction count (`CHAMPAGNE_BUDGET`; about 3x less CPU for
> TextEdit), guest time follows emulated progress (`CHAMPAGNE_CLOCK`), the
> overlay can be a host directory (`CHAMPAGNE_OVERLAY`), and the budget probe
> below became the unit test `cpu_block_budget_bounds_a_loop`. The follow-up
> measurements are in [wasm-attribution.md](wasm-attribution.md).

**Go for a browser-host prototype. No-go for shipping interactive TextEdit on the measured interpreter.** Real 10.6.7 binaries ran in single-threaded wasm32 under Node, including a complete TextEdit document render. Launch latency, a 2.84 GiB linear memory high-water mark, and untested browser input and presentation remain the decision points.

## CPU choice

Use Unicorn with TCG's bytecode interpreter for the first implementation. Stock Champagne at `bbed4be4` fails the Release `emcmake` configure at Unicorn's host compiler check. Its pinned Unicorn tree has native TCG emitters and no `tcg/tci.c` or `tcg/tci/`. Enabling a CMake option alone cannot produce an interpreter.

The deciding evidence was that unicorn.js at `1220477c` and Champagne both use Unicorn `8028ec43`. The build script restores the QEMU 5.0.1 TCI files, applies the port's two relevant patches and generates its helper adapters. WebAssembly checks indirect-call signatures. The adapters give TCI one call signature and reconstruct narrow and 64-bit x86 helper arguments from register pairs. Champagne keeps its syscall hooks, page protections, FPU state and shared backing buffers.

The port initially passed `cpu_rep_movs_with_protections` but crashed in `tcg_optimize` in `cpu_protection_faults`. The helper call generator allocated a fresh wide temporary for every narrow argument and never freed it. Supplying a shared zero high word per call and releasing it made both existing tests pass, including a copy executed at `0x7fffffe007a0` into memory above 4 GiB. Build Unicorn C with Wasm longjmp support and Champagne C++ with Wasm exceptions so unwinding works across their boundary.

| Route | Integration cost, estimated engineering time |
| --- | --- |
| Restore the matching TCI port | Implemented here. Preserves the existing CPU interface. |
| Backport ktock's QEMU 8.2 wasm emitter | Roughly 3–6 weeks for a tested prototype. The pinned tree has 120,969 bytes in the target emitter and 43,370 bytes in its Wasm support C file alone. Reconcile the TCG op and constraint APIs, translation-block linking, helper calling convention and dynamic module instantiation with Unicorn's 5.0-based fork. No port or throughput measurement on this route. |
| Replace Unicorn with Blink's interpreter | Roughly 2–4 weeks for a CLI prototype. Blink has Emscripten support and x86-64 register state, but needs an adapter for Champagne's externally backed shared pages, protection faults, Darwin syscall handling, thread register and floating-point state, and translated-code invalidation. No benchmark on this route. |

[Matching interpreter port](https://github.com/AlexAltea/unicorn.js/tree/1220477c7fb0f8fe4b500f4bd211de52f6dfe638) · [QEMU emitter](https://github.com/ktock/qemu-wasm/tree/0ef7b4e2814b231705d8371dd7997f5b72e70baf/tcg/wasm32) · [Blink](https://github.com/jart/blink)

## Reproduce

On a Mac with CMake, Ninja, Emscripten and Node installed, use a Snow Leopard install DVD containing the four base packages. The extracted system stays outside the checkout.

```sh
git submodule update --init
tools/make_root.sh "$DVD" "$ROOT"
cmake -S . -B build-native -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build-native --target champagne --parallel 4
tools/build-node-wasm.sh build-node
export CHAMPAGNE_ROOT="$ROOT"
node build-node/launcher/champagne.js --root /guest --overlay /overlay /bin/echo hi
node build-node/launcher/champagne.js --root /guest --overlay /overlay /usr/bin/sw_vers
```

Each Node process mounts the host root with NODEFS and creates an empty writable overlay in MEMFS. Set `CHAMPAGNE_OUTPUT` to a host output directory and pass `--screenshot /out/screen.png` to save PNGs. Set `CHAMPAGNE_PROFILE` to a host JSON filename for linear-memory size at exit and every positive root payload read as a path, byte offset and returned length. Linear memory grows monotonically. Native comparisons use the same program arguments with the host root and a fresh overlay directory per process.

## Measurement conditions

All runs used the same shared Apple M1 Pro (10 cores, 32 GiB), macOS 27.0 build 26A428, arm64 Node 26.13.1, Emscripten 7.0.0-git with clang 24.0.0git, and Ninja Release builds. Native used Apple clang 21.0.0. No browser participated in these measurements. The system load average sampled during the trials was 34.25 over one minute. The install DVD was 8,535,310,336 bytes, SHA-1 `a9becb64dce5b585536c1e1b8409af7612efe978`, extracted with `tools/make_root.sh`. The guest identified itself as **Mac OS X 10.6.7, build 10J4139**. The directory used 4.70 GiB of allocated storage. [Installer record](https://archive.org/details/mbp-13-install-dvd-10.6.7)

Wall times below run from process launch through exit, including Node startup. RSS comes from the macOS child-process high-water mark (`wait4().ru_maxrss`, bytes). The CLI and native TextEdit entries list three consecutive independent runs in order. The two wasm TextEdit rows are individual attempts. Filesystem caches were left warm between trials. CLI exit status and stdout were checked. TextEdit's first frame uses the WindowServer's first flush of an ordered window larger than 100 points on both axes. Whole-process RSS includes startup and the three-second idle-exit period.

| Workload | Wall seconds | Peak RSS per run, MiB | First document, seconds |
| --- | --- | --- | --- |
| Native echo | 0.378, 0.059, 0.061 | 16.2, 16.4, 16.3 | — |
| Node wasm echo | 1.140, 1.155, 1.198 | 182.0, 173.9, 180.6 | — |
| Native sw_vers | 0.155, 0.137, 0.174 | 32.2, 32.1, 32.2 | — |
| Node wasm sw_vers | 4.180, 2.357, 1.788 | 194.3, 196.8, 224.4 | — |
| Native TextEdit | 19.155, 19.330, 30.506 | 587.5, 743.6, 394.7 | 12.94, 13.16, 23.79 |
| Node wasm TextEdit, file tracing | 602.666 (watchdog) | 862.4 | 588.40 |
| Node wasm TextEdit, untraced repeat | 1202.760 (watchdog) | 331.3 | No document by 1,200 s |

The median launch-to-exit slowdown was 19.0× for echo and 15.2× for sw_vers. As a startup control, the native launcher's help path took 15–184 ms, the Node launcher's help path 281–503 ms, and an empty Node process 153–316 ms (four runs each, same host). Per-process measurements on this shared host vary substantially.

The clean single-threaded Release build produced **2,043,476 bytes** of wasm (**667,749 bytes** with `gzip -n -9`) plus **81,350 bytes** of JavaScript. It uses wasm32 pointers and 64-bit guest addresses. The 4 GiB guest PAGEZERO segment reserves a guest range without allocating linear memory. A guest address-space limit and a linear-memory allocation limit are separate in this implementation.

The timer thread is disabled for this build. Unicorn returns to the scheduler at each 100,000-instruction budget using its instruction counter. The [probe](https://github.com/codebutler/Champagne/blob/wasm-spike/tools/wasm-budget-probe.cpp) ran an increment-and-jump loop mapped at 4 GiB. Each of six slices completed exactly 50,000 increments and returned Interrupted. Slice times were 63.7, 7.3, 7.6, 7.2, 43.4 and 12.7 ms on Node, in order. A count budget gives guest threads a chance to run. A browser worker also needs to return to its JS event loop or sample a shared input queue between slices. The current synchronous outer kernel loop stays in Wasm until exit.

## Root working set and memory

Separate profiled runs recorded the following positive reads from the extracted guest root. Unique bytes are the union of byte intervals **per file**. The chunk model rounds each interval to 64 KiB file-relative chunks, clips at EOF and fetches each touched chunk once. The last column is the measured result of independently gzipping those actual chunks at level 6. A package also needs a directory/symlink/metadata index. HTTP overhead, cache persistence, overlay data and filesystem metadata lookups are outside these counts.

| Workload and per-file manifest | Files | Read calls | Bytes returned | Distinct bytes | Linear memory at exit | Cold chunks | Cold raw chunk bytes | Cold gzip bytes |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| [echo](wasm-spike/echo.tsv) | 242 | 249 | 3,670,544 | 3,662,352 | 67,043,328 | 294 | 3,752,928 | 1,531,722 |
| [sw_vers](wasm-spike/sw_vers.tsv) | 250 | 284 | 10,825,080 | 10,791,768 | 115,933,184 | 409 | 11,093,320 | 3,960,387 |
| [TextEdit through the 600 s watchdog](wasm-spike/textedit.tsv) | 710 | 4,302 | 671,172,480 | 219,312,097 | 3,053,125,632 | 3,978 | 224,271,388 | 80,567,814 |

An independent macOS trace of successful `read` and `pread` calls (Darwin interposing, paths recovered by `F_GETPATH`) gave identical per-file CLI manifests. [Native TextEdit](wasm-spike/native-textedit.tsv) read 671,356,297 bytes in 4,939 calls across 743 files, with 223,664,799 distinct bytes through idle exit. The CLI workloads include launch-job metadata as well as executable and library pages. The TextEdit counts include its guest daemons and background work after the first visible frame.

A single wasm32 address space held TextEdit and its guest daemons through the document frame. The traced Node run reached 2.84 GiB of linear memory and 862.4 MiB peak process RSS. Linear memory measures allocated Wasm capacity, while RSS measures resident pages for the whole process. The evidence supports wasm32 for these workloads. The headroom under the configured 4 GiB limit is about 1.16 GiB for this trace.

## TextEdit as a browser window

Only one of two full wasm TextEdit trials reached a document. The untraced repeat timed out after 1,200 s and produced no screenshot. At 1,157 s elapsed it had consumed 156 s of process CPU time. Its watchdog stack showed TextEdit waiting in a Mach receive for the font registry, fontd inserting font names through SQLite, and two runnable LaunchServices registration tasks parsing property lists. That locates the wait at the deadline. The relative contributions of shared-host contention, interpreter cost, and guest scheduling to the run-to-run difference remain unresolved.

The [composited wasm screenshot](wasm-spike/textedit.png) shows the Untitled document, ruler, formatting controls and menu bar. Across the 1024 × 768 image, exactly 14 pixels differed from the first native run, all in the one-pixel-wide insertion caret. The saved PNG was recompressed losslessly and checked against the original.

The traced wasm run reached the ordered document at **588.40 s**. It exited 124 at the 600 s watchdog, 602.67 s after process launch. A separately launched 50 s diagnostic run overlapped part of that trace on the shared host. Its guest stacks showed LaunchServices registration and property-list parsing. Later the primary run logged font database regeneration. The native trace reported 179 font objects generated and this wasm trace reported zero. The matching screenshot establishes this document's appearance only. No browser frame rate, interaction latency, saving, or general font coverage was measured.

| Remaining work | Estimate for one engineer | Acceptance measurement |
| --- | --- | --- |
| CPU and memory | 3–7 days to profile dyld, translation, memory growth, and counter overhead on a dedicated host. Budget a further 3–6 weeks if a wasm emitter is required. | Compare warm/cold first document, RSS, linear memory and time in each guest task. A faster emitter has no measured speedup yet. |
| Per-window frames | 2–4 days. Implement the existing Display interface in a worker, preserve window IDs/geometry/restacking, convert premultiplied ARGB with its stride and transfer completed frames. | Count guest flushes against presented frames and compare per-window pixels and alpha with native. |
| Input | 2–4 days. Map pointer coordinates, focus, Darwin keycodes, modifiers and scroll deltas into HostSink's input queue. | Type, select and scroll in a real document. Measure input-to-present latency. |
| Root and overlay | 3–6 days. Index the packed root, coalesce range requests, cache chunks, persist the writable overlay and test metadata/resource forks. | Measure actual cold transferred bytes, request count, fail/retry and subsequent launches. |
| Worker scheduling | 2–4 days. Run all guest threads on one worker. Yield the outer scheduler between slices or poll a SharedArrayBuffer queue. Park during idle waits and wake for input or a deadline. | Test a no-trap loop alongside a second runnable thread and record host heartbeat gaps while the guest draws. |

An initial interactive prototype is roughly **12–25 engineer-days** on this interpreter, including CPU investigation. Achieving acceptable launch time is an open performance task with a separate emitter contingency. The existing host sink already emits per-window frames, so the display path does not need to reconstruct windows from the composited PNG.
