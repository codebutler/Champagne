# Status and known gaps

As of 2026-10-20, on an Apple Silicon Mac with the Unicorn backend.

## Works

* Command-line programs: `echo`, `ls`, `sw_vers`, `defaults`, `plutil`, and
  shell pipelines (`fork`, `execve`, pipes, redirection, `wait4`).
* TextEdit 10.6.7: coreservicesd, fontd and FontWorker start on demand; the
  document window is on screen after about 5 s; scripted typing produces a
  screenshot identical to the reference (the prototype's, with window alpha
  composited since: translucent menu bar, rounded corners).
* Several applications at once, launched the way 10.6 does it: from the
  Finder, with `open`, or from a shell (test `gui_multitask`). Clicking a
  window switches applications; quitting one brings the next forward.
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
  files read as root-owned. Still missing: case-insensitive name lookup (the
  host's file system decides today), whiteouts that persist across runs
  (deleting a file from the read-only root lasts one run), and renaming
  directory trees deeper than one level that exist only in the root.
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
* **No file-system change notifications** (FSEvents, `EVFILT_VNODE` never
  fires): changes made outside the guest app don't show in open panels until
  they resync. Nothing polls for them; on a local volume DesktopServices
  doesn't use kqueue at all (only for volumes with `VOL_CAP_INT_REMOTE_EVENT`).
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
  notifyd, configd, distnoted, DiskArbitration, FSEvents, the pasteboard,
  mds, the Dock, `tsm.uiserver`.
* **`confstr(_CS_DARWIN_USER_CACHE_DIR)` fails** (needs the membership
  service and `dirhelper`).
* **psynch condition variables** use pending-wakeup counts (rare spurious
  wakeups are possible).
* **WindowServer**: about 50 routines are implemented (including server-side
  scrolling, tracking areas for hover, and scroll-wheel input); the rest get
  generic replies from the generated table. No cursor; surfaces (OpenGL,
  layer-backed views) are not implemented; menus, sheets and server-side
  window dragging are untested on 10.6.
* **Windows host**: headless only. Command-line programs and the GUI
  applications above run from a root image, and `--screenshot` works
  (PNGs are uncompressed: no zlib); there is no live display (`--window`)
  yet. Console input is untested, and the Python test drivers need a
  Python install on the Windows machine.
* **Native backend, Linux host**: not started (see
  [address-space.md](address-space.md)).

## Windows

Built with MSVC 19.51 (Visual Studio 2026) on an Intel Core i7-1355U laptop,
with the 10.6.7 system as a root image ([decision 0008](decisions/0008-root-image.md)):

| Test | Result |
|---|---|
| unit (with `CHAMPAGNE_ROOT` set to the image) | 21 of 21 pass |
| guest (driven from a Mac over ssh) | 10 of 10 pass |
| gui_textedit | 0 pixels differ; document window after 21 s (4.5 s on an M3 Pro) |
| gui_apps | Stickies, Font Book, Dictionary and Calculator reach their windows |

A CPU-bound shell loop takes twice as long as on the Mac, but GUI start-up
takes nearly five times as long. Profiles show the time inside Unicorn
(translated code, `helper_lookup_tb_ptr`, `helper_check_exit_request`, TLB
refills). Release builds are about 15 % faster than RelWithDebInfo;
`/Ob3` and link-time code generation made no difference. Still to try:
Unicorn built with clang-cl, which honours QEMU's `always_inline`
(under MSVC, `QEMU_ALWAYS_INLINE` is `__declspec(inline)`, not `__forceinline`).

File metadata is not the bottleneck: the VFS caches what the overlay holds
(presence, file type, link targets) and clears the cache whenever it changes
the overlay. Without that cache, `ls -l`'s per-entry reads of `/etc/localtime`, `/etc/passwd`
and `/etc/group` made a listing four times slower than on the Mac.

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
