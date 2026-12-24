# Developing Champagne

Champagne reimplements only the kernel: Mach IPC, BSD system calls, virtual
memory, the commpage and exec. Everything above it runs unmodified from a
real 10.6.7 system: dyld, libSystem, Foundation, AppKit, CoreGraphics.
Daemons that need privileges or hardware are replaced by host-side
services; the main one is the WindowServer, which shows guest windows on
the host. Guest code runs on Unicorn (QEMU's TCG) for now.

## Status

| Milestone | Scope | State |
|---|---|---|
| M0 | CMake skeleton, host interfaces, Mach-O, guest ABI, unit tests | done |
| M1 | VM, exec, trap gateway, Unicorn backend, commpage, BSD file calls, sysctl | done: `echo`, `ls /` |
| M2 | Mach IPC, kernel MIG, wait queues, bsdthread, workqueues, psynch, kqueue | done: `sw_vers`, `defaults`, `plutil` |
| M3 | Multiple tasks, launchd, securityd, ASL, POSIX shm, VFS metadata + volfs | done: daemons start on demand; file ids, volfs, ownership and xattrs come from Champagne's own store |
| M4 | WindowServer, PNG output | done: the TextEdit screenshot matches the reference pixel for pixel |
| M5 | Live windows and input on macOS; performance | done: live windows; document window in about 3.5 s (target ≤ 6 s) |
| M6 | Windows host, root images | done: command-line programs and live windows; the 10.6 system served from a root image |
| later | Native backend (Linux first), HLE overrides | the `hle` layer exists with one override; the rest not started |

See [status.md](status.md) for what works, what is missing, and
measurements on each host.

## Building

Needs CMake >= 3.24, Ninja and a C++20 compiler: Apple clang on macOS,
MSVC on Windows (tested with Visual Studio 2026, MSVC 19.51, whose bundled
CMake and Ninja work). Unicorn is a pinned submodule, built with the
project; CMake applies Champagne's patches to it
(`third_party/patches/unicorn/`) when it configures, so the submodule
always shows modified contents.

```bash
git submodule update --init
cmake -S . -B build -G Ninja
ninja -C build
```

The default build type is RelWithDebInfo. On Windows, configure with
`-DCMAKE_BUILD_TYPE=Release` for speed (about 15 % faster).

On Windows, run Champagne from the desktop session: a program started over
ssh runs in Windows' non-interactive session, where its windows don't show
and it runs about 3.5 times slower. From ssh, a scheduled task created with
`/it` runs in the desktop session.

## WebAssembly under Node

A single-threaded wasm32 build runs headless under Node (tested with
Node 26 and Emscripten 7). Guest code runs on TCG's bytecode interpreter,
which the build script restores in a separate copy of the Unicorn tree;
see the script's header and [wasm-spike.md](wasm-spike.md).

```bash
tools/build-node-wasm.sh build-wasm        # needs emcmake, and network the first time
export CHAMPAGNE_ROOT=/path/to/snowleopard-root
node build-wasm/launcher/champagne.js --root /guest --overlay /overlay /usr/bin/sw_vers
CHAMPAGNE_OUTPUT=/tmp/shots node build-wasm/launcher/champagne.js --root /guest --overlay /overlay \
    --screenshot /out/screen.png --idle-exit 3 /Applications/TextEdit.app/Contents/MacOS/TextEdit
```

The root must be a directory. It is mounted at `/guest`; the overlay is in
memory unless `CHAMPAGNE_OVERLAY` names a host directory, which is then
mounted at `/overlay`; `CHAMPAGNE_OUTPUT` is mounted at `/out`. Other
`CHAMPAGNE_*` variables reach the program as usual. By default this build
bounds guest runs per block (`CHAMPAGNE_BUDGET=block`) and uses the
progress clock (`CHAMPAGNE_CLOCK=progress`).

The interpreter uses 64-bit TCG registers, also on wasm32. Above it, blocks
that have been entered 50 times are compiled to WebAssembly
([wasm-emitter.md](wasm-emitter.md)); `CHAMPAGNE_WASM_TIER=N` changes the
threshold and `CHAMPAGNE_WASM_TIER=0` leaves everything to the interpreter.
With `CHAMPAGNE_WASM_TIER_STORE=DIR` the compiled code is kept in `DIR` and
later launches start from it; `tools/build-tier-packs.sh` fills such a
directory ahead of time.

The same launcher runs in a browser, in a worker: [browser.md](browser.md).

`CHAMPAGNE_TESTS=ON tools/build-node-wasm.sh build-wasm` also builds the
unit tests; run them with `node build-wasm/tests/champagne_unit_tests.js
[filter]` (the CPU tests pass; those of the root image and the host file
layer need a real filesystem).

A first launch spends most of its time building the font and
LaunchServices caches. `tools/make-warm-overlay.sh` builds them once with a
native run, and each later run, native or wasm, starts from a copy:

```bash
tools/make-warm-overlay.sh build/launcher/champagne "$ROOT" warm
cp -cR warm/. run1                         # a copy per run; keep the times
CHAMPAGNE_OVERLAY=$PWD/run1 node build-wasm/launcher/champagne.js --root /guest --overlay /overlay ...
```

`-DCHAMPAGNE_ATTRIBUTION=ON` (or `CHAMPAGNE_ATTRIBUTION=ON` for the script)
builds the CPU attribution probes that `tools/attribution/run.py` drives:
document and completion marks, block and instruction counts, the font-wait
trace and a deliberate host stall. Off (the default) none of it is
compiled. See [wasm-attribution.md](wasm-attribution.md#reproduce).

TextEdit's first document from a warm overlay takes about 5 CPU seconds
natively and about 53 under Node on an M1 Pro (median of three each,
December 2026; [wasm-attribution.md](wasm-attribution.md) has the full
breakdown). From an empty overlay, the Node build drew it after about 107 s.

## Options

| Option | Meaning |
|---|---|
| `--root ROOT` | the 10.6 system (never written to): a directory or a root image ([decision 0008](decisions/0008-root-image.md)) |
| `--pack-root DIR IMAGE` | pack an extracted system into a root image, then exit |
| `--overlay DIR` | the writable layer above it (default `~/.champagne/overlay`) |
| `--uid N` | user to run as (501, the default, is `alpine`; 0 is root) |
| `--screenshot PNG` | write the composited screen (and each window) as PNGs |
| `--window` | show guest windows as host windows (macOS, Windows and Linux; without it the display is 1024 x 768). On macOS the guest desktop is the primary screen without the Dock, and while Champagne is the active application the guest's menu bar covers the host's; on Windows it is the primary monitor's work area; on Linux it is what the compositor gives ([linux-display.md](linux-display.md)) |
| `--name NAME`, `--app-id ID` | what the desktop calls the program's windows (default: the program's file name), and the desktop entry they belong to; Linux only |
| `--clipboard` | start the pasteboard server, so that programs can copy and paste, and share its text with the desktop's clipboard ([pasteboard.md](pasteboard.md)); without `--window`, what is copied is printed |
| `--idle-exit S` | exit (with a thread dump) after S seconds under 5 % CPU |
| `--watchdog S` | dump every thread and exit after S seconds |

## Environment

| Variable | Meaning |
|---|---|
| `CHAMPAGNE_LOG` | comma-separated categories: `sys` (with `CHAMPAGNE_TRACE=1`: every syscall), `msg`, `mig`, `asl`, `boot`, `task`, `thread`, `ws`, `wsall`, `file`, `vm`, `attr`, `sock`, `sysctl`, `securityd`, `sched`, `hle`, `iokit`, `all` |
| `CHAMPAGNE_DAEMONS` | launchd jobs allowed to start (default: coreservicesd, fontd, FontWorker) |
| `CHAMPAGNE_INPUT` | scripted input, e.g. `click 200,200; type Hello; key 36; wait 2` (coordinates in the largest window; `dclick` double-clicks; `gclick`, `gdclick`, `gdrag`, `gmove` take screen coordinates; `wheel X,Y,LINES` scrolls; `key 6,cmd` and `chord cmd+z` add modifiers (`cmd`, `shift`, `opt`, `ctrl`); `pace MS` makes later `type` steps send one character every MS ms; `mark NAME` labels a benchmark phase); starts 2 s after a document-sized window draws, or 6 s after any window does |
| `CHAMPAGNE_BENCH` | set: the WindowServer prints `[bench]` lines for `tools/bench`: the input script's start and end and its marks (wall and kernel-thread CPU), and each injected key down, mouse down, drag or scroll's latency to the next flush by the app that received it ([benchmarks.md](benchmarks.md)) |
| `CHAMPAGNE_SLICE`, `CHAMPAGNE_STALL` | time slice (20 ms) and stall-breaker threshold (200 ms) |
| `CHAMPAGNE_BUDGET` | how a run of guest code that never traps is bounded: `off` (the stall-breaker thread interrupts it; the default where there are threads), `block` (charge each translated block's instruction count on entry, stop after 100,000; the default under WebAssembly), `instruction` (Unicorn's per-instruction count; for comparison only, about 3x slower than `block` under the wasm32 interpreter) |
| `CHAMPAGNE_CLOCK` | guest monotonic time: `wall` (the host's clock; the native default) or `progress` (the kernel thread's CPU time while guest threads run plus elapsed time while none can, so a host stall can't expire a guest timeout; the WebAssembly default). The watchdog, `CHAMPAGNE_INPUT` waits and guest wall-clock time stay on host time |
| `CHAMPAGNE_PIN` | `off`: place dylibs and bundles first-fit instead of at their fixed addresses ([decision 0010](decisions/0010-pinned-libraries.md)) |
| `CHAMPAGNE_TCG_BUFFER_MAX` | WebAssembly: the size in MiB a process's translation buffer may grow to when it fills (default 128; it starts at 32, or at this size for an application's own executable; 32 disables growth) |
| `CHAMPAGNE_MEMMAP` | how Unicorn updates its view of guest memory when a range is mapped, unmapped or protected: in place (the default), `rebuild` (render every region again, as stock Unicorn does) or `verify` (in place, then compare with a rebuild and abort if they differ); see [benchmarks.md](benchmarks.md#findings) |
| `CHAMPAGNE_METRICS`, `CHAMPAGNE_UNICORN_TIMES` | with the first, a `UNICORN` line at exit counts memory-map changes and translations over every CPU (attribution builds also print it at each mark); the second also times them |
| `CHAMPAGNE_HLE` | guest-function overrides: `off`, or `-name,...` to disable some (see [architecture.md](architecture.md#guest-function-overrides-hle)) |
| `CHAMPAGNE_BREAK` | debugging: `_symbol,_symbol+0x2a,...` prints registers and a backtrace when guest code gets there |

## Tests

```bash
CHAMPAGNE_ROOT=/path/to/snowleopard-root ctest --test-dir build --output-on-failure
```

`CHAMPAGNE_ROOT` may be a root image too. Without Python (as on a stock
Windows), only `unit` is registered.

| Test | What |
|---|---|
| `unit` | Mach-O, Blowfish, plists, VM, metadata store, root images, the host file layer, CPU backend |
| `layers` | the include rules |
| `guest` | golden command-line runs |
| `gui_textedit` | TextEdit typing, compared with the reference screenshot |
| `gui_apps` | Stickies, Font Book, Dictionary and Calculator reach their windows |
| `gui_scroll_hover`, `gui_resize`, `gui_open_panel`, `gui_multitask` | scrolling and hover, resizing, the open panel, several applications at once |

Every test but `unit` and `layers` is skipped without `CHAMPAGNE_ROOT`.

The unit tests also run under Node. Build them with `CHAMPAGNE_TESTS=ON
tools/build-node-wasm.sh build-wasm`, then run `CHAMPAGNE_ROOT=... node
build-wasm/tests/champagne_unit_tests.js [name filter]`; the root is mounted
at the same path through NODEFS. Tests that need a host file system Node
doesn't have (extended attributes, socketpair) print
`SKIP name (native only: ...)`, and tests of hard links and extended
attributes in root images check those parts natively only. Everything else
must pass under both.

## Documentation

* [architecture.md](architecture.md): layers, dependency rules, threading, how a trap is handled
* [status.md](status.md): what works, known gaps, measurements
* [address-space.md](address-space.md): the guest's fixed address ranges
* [decisions/](decisions/): one short record per decision
* [layer-backed-views.md](layer-backed-views.md): why Calculator's content is grey, and what fixing it needs
* [protocols/cgs-protocol-10.6.md](protocols/cgs-protocol-10.6.md): the 10.6 WindowServer protocol
* [benchmarks.md](benchmarks.md): steady-state throughput and input latency, native and WebAssembly (`tools/bench`)
* [wasm-spike.md](wasm-spike.md), [wasm-attribution.md](wasm-attribution.md): the WebAssembly build, its CPU costs and the fixes that came out of them
* [handoff-2026-10-20.md](handoff-2026-10-20.md): the hand-off this project started from, with everything the Python prototype established
