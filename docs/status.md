# Status and known gaps

As of 2026-10-21, with the Unicorn backend: on an Apple Silicon Mac, and on
Windows (see [Windows](#windows)).

## Works

* Command-line programs: `echo`, `ls`, `sw_vers`, `defaults`, `plutil`, and
  shell pipelines (`fork`, `execve`, pipes, redirection, `wait4`).
* TextEdit 10.6.7: coreservicesd, fontd and FontWorker start on demand; the
  document window is on screen after about 5 s; scripted typing produces a
  screenshot identical to the reference (the prototype's, with window alpha
  composited since: translucent menu bar, rounded corners).
* Several applications at once, launched the way 10.6 does it: from the
  Finder, with `open`, or from a shell (test `gui_multitask`). Clicking a
  window switches applications; quitting one brings the next forward. As of
  2026-10-21 the test's Finder case fails, on macOS too (`d6ac98f` already
  failed it): the scripted double click in Applications never spawns
  Calculator.
* Live host windows (`--window`) with mouse and keyboard input. Windows keep
  their alpha (rounded corners, translucent menus, shaped windows) and the
  shadow the guest asks for; only the guest moves them. The guest desktop is
  the primary screen without the Dock. While Champagne is active, the guest's
  menu bar is drawn over the host's (window level 27, over a filler for the
  host strip at 26: light behind the guest's menu bar, black above it); switching to a host application hides
  them, and the host menu bar is back. The guest's 22-point menu bar lines up
  with the bottom of the host strip (24 points, 32 or more with a camera
  notch); guest menus that reach the notch are hidden under it. The display
  size is read once at start (no resolution or Dock changes), and other
  screens aren't used.

## Other applications

| App | State |
|---|---|
| TextEdit | works (reference screenshot test) |
| Stickies, Font Book, Dictionary, Calculator | their windows draw (smoke test `gui_apps`) |
| Calculator | works: draws and calculates (`12+30=` gives 42), through the `appkit-no-layer-backing` override; its layer-backed view would need Core Animation over OpenGL ([layer-backed-views.md](layer-backed-views.md)) |
| Finder | starts (`open /System/Library/CoreServices/Finder.app`); browses folders and launches applications by double click. No desktop picture (the Dock draws it) and no desktop icons yet |
| Preview | starts with only its menu bar (normal without a document); File > Open... shows the open panel (test `gui_open_panel`) |

**The CoreImage crash (fixed).** Calculator, Font Book and Dictionary used to
crash in `QuartzCore\`_fe_fragment_render_quad` (the prototype too). CoreImage
allocates intermediate bitmaps with `mach_vm_allocate(VM_FLAGS_ANYWHERE |
VM_FLAGS_PURGABLE)` and passes an uninitialised address. xnu ignores the
address for `VM_FLAGS_ANYWHERE`; Champagne used it as a search hint, ran past
the top of the address space and answered `KERN_NO_SPACE`, so CoreImage had
no destination and drew through a null pointer. Found on the way and fixed
too: purgeable memory now has xnu's semantics (state per VM object, old
state returned), and the commpage capability bits and `hw.optional.sse4_1`
match what the emulated CPU reports through `cpuid`.

## Debugging aids

* `CHAMPAGNE_BREAK=_symbol,_symbol+0x2a7,...` prints registers and a
  backtrace whenever guest code reaches a symbol or an offset into it
  (`___cxa_throw` finds C++ exceptions; an offset just after a call shows its
  return value in rax).
* `CHAMPAGNE_LOG=sys CHAMPAGNE_TRACE=1` traces every BSD call with paths
  (and each kevent change: ident, filter, flags).
* `CHAMPAGNE_LOG=sched` reports every 5 s how much guest CPU time the
  busiest threads used (`Preview/100 t43 1045ms`); match the thread number
  with the `--watchdog` dump to see what it runs.
* `--watchdog S` / `--idle-exit S` dump every thread's backtrace.

## Missing or approximate

* **VFS metadata.** File ids, volfs, ownership, mode changes and extended
  attributes live in Champagne's store (`<overlay>/.champagne-meta`); system
  files read as root-owned. Names are looked up ignoring case and keep the
  spelling they were created with, as on HFS+, whatever the host's file
  system does (`src/kernel/bsd/vfs/fold.cpp`: ASCII, Latin, Greek and
  Cyrillic letters; HFS+ folds all of Unicode and compares decomposed
  forms). What the guest deletes or renames of the read-only root is hidden
  there for good, with everything below it (a whiteout in the metadata
  store); an entry made again under that name is the overlay's alone.
* **Volumes** ([volumes.md](volumes.md)): an embedder's file tree shows as
  a disk at `/Volumes/<name>` (`--volume NAME=DIR`, or a page's files in the
  browser host). TextEdit opens, edits and saves documents on one, and a
  saved document keeps its file id; the Open and Save panels list it under
  Devices. Not done: change notifications for edits made outside the guest
  (as below).
* **Signals are never delivered.** A fatal signal to self ends the task.
  `fork` copies the whole address space eagerly (no copy-on-write);
  `vfork` is a `fork`. `execve` (with `#!` scripts) and `posix_spawn` work;
  `posix_spawn` ignores file actions and attributes.
* **Sockets are a stub.** `AF_UNIX` to syslog is accepted; `socketpair` is a
  host pair (read, write, `sendto`/`recvfrom`, `recvmsg`); everything else is
  refused.
* **IOKit is a registry without drivers** (`src/services/iokit`): the root,
  the platform expert, IOResources and the power root domain. Lookups,
  matching (by class and name), properties, iterators and notification
  registration work; user-client methods answer `kIOReturnUnsupported` and
  notifications never fire. No framebuffer or HID services.
* **File-system change notifications** ([fsevents.md](fsevents.md)):
  `kqueue` vnode events and FSEvents streams (answered natively for
  `com.apple.FSEvents`) report what the guest changes, so Open panels and
  the Finder refresh. Not seen: changes made outside the guest to the
  overlay or the 10.6 system; no `/dev/fsevents`.
* **Pulsing default buttons cost CPU.** AppKit's heartbeat thread redraws a
  default button (the open panel's Open) about 30 times a second, as on 10.6;
  emulated, that is about 20% of a core while one is on screen, and the
  session never goes idle. Opening a panel also does about 15 s of one-time
  work (sidebar icons, LaunchServices registration, font scans).
* **Launching by name** (`open -a Calculator`) fails until LaunchServices'
  database is built (lsregister runs in the background on first use); paths
  and the Finder work. launchd ignores most job keys (KeepAlive, throttling,
  standard file paths), and nothing relaunches a job that exits.
* **Services nobody answers** (clients tolerate it): DirectoryService,
  notifyd, configd, distnoted, DiskArbitration, mds, the Dock,
  `tsm.uiserver`, and without `--clipboard` the pasteboard.
* **10.6's `perl` does not start.** `/usr/bin/perl5.10.0` exits with status
  1 and prints nothing.
  * The first "small"-sized allocation of its startup returns NULL:
    `malloc_zone_malloc(default zone, 0xab0)` in `perl_alloc`. So `main`
    exits before `perl_construct`.
  * No system call fails. libmalloc has just mapped 16 MiB and unmapped the
    head and tail around an 8 MiB-aligned middle for its small region.
  * Next step: break in libmalloc's small allocator to see which region
    check fails.
  * `/usr/bin/perl`, a wrapper, also fails earlier: `posix_spawn` of the
    versioned binary reports `Unknown error: 0`.
  * Python 2.6 works (`tools/bench` uses it instead).
* **`confstr(_CS_DARWIN_USER_CACHE_DIR)` fails** (needs the membership
  service and `dirhelper`).
* **psynch condition variables** use pending-wakeup counts (rare spurious
  wakeups are possible).
* **WindowServer**: about 50 routines are implemented (including server-side
  scrolling, tracking areas for hover, and scroll-wheel input); the rest get
  generic replies from the generated table. No cursor; surfaces (OpenGL,
  layer-backed views) are not implemented; menus, sheets and server-side
  window dragging are untested on 10.6.
* **Windows host**: live windows (`--window`) and `--screenshot` work (PNGs
  are uncompressed: no zlib). Host input methods are off in guest windows
  (no IME composition yet); console input is untested; the Python test
  drivers need a Python install on the Windows machine.
* **Linux host**: live windows (`--window`) on a Wayland compositor
  ([linux-display.md](linux-display.md)); window titles and input methods are
  not connected to the desktop's. With `--clipboard` text on
  the clipboard is ([pasteboard.md](pasteboard.md)); on the other hosts it is not.
* **Native backend**: not started (see
  [address-space.md](address-space.md)).

## Windows

Built with MSVC 19.51 (Visual Studio 2026, Release) on an Intel Core i7-1355U
laptop at 125 % scaling, with the 10.6.7 system as a root image
([decision 0008](decisions/0008-root-image.md)):

| Test | Result |
|---|---|
| unit (with `CHAMPAGNE_ROOT` set to the image) | 21 of 21 pass |
| guest (driven from a Mac over ssh) | 10 of 10 pass |
| gui_textedit | 0 pixels differ; document window after 6.0 s (4.5 s on an M3 Pro) |
| gui_apps | Stickies, Font Book, Dictionary and Calculator reach their windows |
| `--window`, driven with host input | TextEdit's windows and menu bar on the desktop; clicks, typing, Return, Shift, Esc, Ctrl+A (Command-A), menus and dragging a window by its title bar work |

Measure from the desktop session: a program started over ssh runs in
Windows' non-interactive session and is about 3.5 times slower
(TextEdit's window after 21 s), and its windows aren't visible. To run in
the desktop session from ssh, use a scheduled task created with `/it`.

The live display (`src/host/windows/display.cpp`) gives each guest window a
layered window: guest pixels become premultiplied BGRA, so rounded corners
and translucent menus keep their alpha and transparent pixels let clicks
through. The guest display is the primary monitor's work area. The process
is not DPI aware, so Windows scales guest windows like other old
applications (a guest pixel is a logical pixel, as it is a point on macOS).
Windows has only topmost and normal bands: guest levels from 3 (floating
panels, the menu bar, menus) are topmost and hide while another
application is active, and guest levels and restacking order windows inside
each band. Ctrl is Command, Alt is Option, the Windows key is Control; key
codes come from scan codes.

The VFS caches what the overlay holds (presence, file type, link targets),
and clears that cache whenever it changes the overlay. Without the cache,
`ls -l` made a listing four times slower than on the Mac, because it reads
`/etc/localtime`, `/etc/passwd` and `/etc/group` for every entry and the
overlay's symlinks are files to open on Windows.

## Performance

TextEdit's document window is on screen after about 3.5 s (3.1 s of CPU) on
an Apple Silicon Mac; the prototype took 5.7 s. Trap handling in C++ is
negligible; the rest is Unicorn. Three Unicorn patches
(`third_party/patches/unicorn/`, applied at configure time) and real page
protections took a CPU-bound guest benchmark (`bc` computing 1500 digits of
π) from 16.3 s to 3.4 s:

1. no exit check after every memory access (only needed when hooks on valid
   accesses may stop emulation);
2. unmapped/protection hooks no longer force every write onto the slow path;
3. the self-modifying-code check on writes only for executable pages
   (Unicorn keeps no dirty bitmap, so every page looked "clean").

The backend maps pages with their real protections (data is not
executable) and drops translated code when a page's exec permission
changes or the kernel writes code directly.

Next ideas: Unicorn still calls a helper at every translation block start
to check for exit requests (an inline check, as QEMU does, would be
cheaper); `mach_absolute_time` and `gettimeofday` could be native commpage
code.
