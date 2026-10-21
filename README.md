# Champagne

Champagne runs Mac OS X 10.6 (Snow Leopard) x86-64 applications without a
virtual machine, the way Wine runs Windows programs. Only the kernel is
reimplemented: Mach IPC, BSD system calls, virtual memory, the commpage and
exec. Everything above it runs unmodified from a real 10.6.7 system: dyld,
libSystem, Foundation, AppKit, CoreGraphics. Daemons that need privileges or
hardware are replaced by host-side services; the main one is the
WindowServer, which shows guest windows on the host.

TextEdit 10.6.7, typing, under Champagne on an Apple Silicon Mac:

![TextEdit 10.6.7 under Champagne](tests/gui/reference/textedit-10.6-typed.png)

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

See [docs/status.md](docs/status.md) for what is missing.

## Building

Needs CMake >= 3.24, Ninja and a C++20 compiler (Apple clang on macOS).
Unicorn is a pinned submodule and is built with the project.

```bash
git submodule update --init
cmake -S . -B build -G Ninja
ninja -C build
```

### Windows

Needs Visual Studio with the C++ workload (tested with Visual Studio 2026,
MSVC 19.51; its bundled CMake and Ninja work) and git. From an "x64 Native
Tools" prompt:

```bat
git submodule update --init
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
ninja -C build
```

See [docs/status.md](docs/status.md#windows) for what works on Windows.

## A 10.6.7 system root

Apple's software can't be redistributed: build your own root from your own
install media (about 4.7 GB):

```bash
tools/make_root.sh /path/to/MacOSX-10.6.7.dmg /path/to/snowleopard-root
```

`--root` takes that directory, or a root image packed from it: one
read-only file (5.4 GB) that every host can serve, and the only way on
Windows, whose file system can't hold the 10.6 names, symlinks and modes
([decision 0008](docs/decisions/0008-root-image.md)):

```bash
build/launcher/champagne --pack-root /path/to/snowleopard-root /path/to/snowleopard.rootimg
```

Copy the image to the Windows machine and pass it as `--root`. Run
Champagne from the Windows desktop (a terminal there): programs started over
ssh run in Windows' non-interactive session, where windows don't show and
everything is about 3.5 times slower.

```bat
build\launcher\champagne.exe --root C:/path/to/snowleopard.rootimg --window /Applications/TextEdit.app/Contents/MacOS/TextEdit
```

## Running

```bash
build/launcher/champagne --root /path/to/snowleopard-root /usr/bin/sw_vers
```

```bash
build/launcher/champagne --root /path/to/snowleopard-root --window /Applications/TextEdit.app/Contents/MacOS/TextEdit
```

| Option | Meaning |
|---|---|
| `--root ROOT` | the 10.6 system (never written to): a directory or a root image |
| `--pack-root DIR IMAGE` | pack an extracted system into a root image, then exit |
| `--overlay DIR` | the writable layer above it (default `~/.champagne/overlay`) |
| `--uid N` | user to run as (501, the default, is `alpine`; 0 is root) |
| `--screenshot PNG` | write the composited screen (and each window) as PNGs |
| `--window` | show guest windows as host windows (macOS and Windows; on Windows the guest desktop is the primary monitor's work area, Ctrl is Command and Alt is Option). On macOS: the guest desktop is the primary screen without the Dock, and while Champagne is the active application the guest's menu bar covers the host's (without `--window` the display is 1024 x 768) |
| `--idle-exit S` | exit (with a thread dump) after S seconds under 5 % CPU |
| `--watchdog S` | dump every thread and exit after S seconds |

A desktop session: start the Finder, then launch applications from it.

```bash
build/launcher/champagne --root /path/to/snowleopard-root --window /usr/bin/open /System/Library/CoreServices/Finder.app
```

| Environment | Meaning |
|---|---|
| `CHAMPAGNE_LOG` | comma-separated categories: `sys` (with `CHAMPAGNE_TRACE=1`: every syscall), `msg`, `mig`, `asl`, `boot`, `task`, `thread`, `ws`, `wsall`, `file`, `vm`, `attr`, `sock`, `sysctl`, `securityd`, `sched`, `hle`, `iokit`, `all` |
| `CHAMPAGNE_DAEMONS` | launchd jobs allowed to start (default: coreservicesd, fontd, FontWorker) |
| `CHAMPAGNE_INPUT` | scripted input, e.g. `click 200,200; type Hello; key 36; wait 2` (coordinates in the largest window; `dclick` double-clicks; `gclick`, `gdclick`, `gdrag`, `gmove` take screen coordinates); starts 2 s after a document-sized window draws, or 6 s after any window does |
| `CHAMPAGNE_SLICE`, `CHAMPAGNE_STALL` | time slice (20 ms) and stall-breaker threshold (200 ms) |
| `CHAMPAGNE_HLE` | guest-function overrides: `off`, or `-name,...` to disable some (see docs/architecture.md) |
| `CHAMPAGNE_BREAK` | debugging: `_symbol,_symbol+0x2a,...` prints registers and a backtrace when guest code gets there |

## Tests

```bash
CHAMPAGNE_ROOT=/path/to/snowleopard-root ctest --test-dir build --output-on-failure
```

`CHAMPAGNE_ROOT` may be a root image too. Without Python (as on a stock
Windows), only `unit` is registered.

`unit` (Mach-O, Blowfish, plists, VM, metadata store, root images, the host
file layer, CPU backend),
`layers` (the include rules), `guest` (golden command-line runs),
`gui_textedit` (TextEdit typing, compared with the reference screenshot) and
`gui_apps` (Stickies, Font Book, Dictionary and Calculator reach their windows). The
last three are skipped without `CHAMPAGNE_ROOT`.

## Documentation

* [docs/architecture.md](docs/architecture.md): layers, dependency rules, threading, how a trap is handled
* [docs/address-space.md](docs/address-space.md): the guest's fixed address ranges
* [docs/decisions/](docs/decisions/): one short record per decision
* [docs/layer-backed-views.md](docs/layer-backed-views.md): why Calculator's content is grey, and what fixing it needs
* [docs/protocols/cgs-protocol-10.6.md](docs/protocols/cgs-protocol-10.6.md): the 10.6 WindowServer protocol
* [docs/handoff-2026-10-20.md](docs/handoff-2026-10-20.md): the hand-off this project started from, with everything the Python prototype established

## Licence

Not decided yet. Champagne links Unicorn (GPLv2), so distributed builds that
include the emulation backend are GPL; see
[docs/decisions/0002-unicorn.md](docs/decisions/0002-unicorn.md).
