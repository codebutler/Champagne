# Status and known gaps

As of 2026-10-20, on an Apple Silicon Mac with the Unicorn backend.

## Works

* Command-line programs: `echo`, `ls`, `sw_vers`, `defaults`, `plutil`, and
  shell pipelines (`fork`, `execve`, pipes, redirection, `wait4`).
* TextEdit 10.6.7: coreservicesd, fontd and FontWorker start on demand; the
  document window is on screen after about 5 s; scripted typing produces a
  screenshot identical to the prototype's reference.
* Live host windows (`--window`) with mouse and keyboard input.

## Other applications

| App | State |
|---|---|
| TextEdit | works (reference test) |
| Stickies | works: its window draws |
| Preview | starts, shows no window (normal without a document) |
| Calculator, Font Book, Dictionary | crash in CoreImage's software renderer (the prototype too, see below) |

**CoreImage crash.** `QuartzCore\`_fe_fragment_render_quad+0xb3` reads
through a null destination bitmap: `_fe_sw_quad` builds a render state
whose field +0x20 (an `fe_bitmap`, later passed to
`_fe_bitmap_ensure_data`) comes from the software context (`[ctx+0x228]`,
or a path through `[ctx+0x200]`), and it is null for the second filter
program CoreUI renders in `ApplyEffectsToImage`; the first programs render.
The fragment JIT works (RWX buffer, then R-X), no IOSurface is involved,
and the prototype crashes identically. Next step: break on
`_fe_context_load_kernel` / `_fe_tree_render_apply_1` and find where the
intermediate destination for a multi-pass filter should be created.
Dictionary first needed securityd's notification segment
(`/var/db/mds/messages/se_SecurityMessages`), which the securityd service
now creates.

## Debugging aids

* `CHAMPAGNE_BREAK=_symbol,...` prints the arguments and a backtrace each
  time a guest function is entered (`___cxa_throw` finds C++ exceptions).
* `CHAMPAGNE_LOG=sys CHAMPAGNE_TRACE=1` traces every BSD call with paths.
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
  host pair; everything else is refused.
* **Services nobody answers** (clients tolerate it): DirectoryService,
  notifyd, configd, distnoted, DiskArbitration, FSEvents, the pasteboard,
  mds, the Dock, `tsm.uiserver`, IOKit.
* **`confstr(_CS_DARWIN_USER_CACHE_DIR)` fails** (needs the membership
  service and `dirhelper`).
* **psynch condition variables** use pending-wakeup counts (rare spurious
  wakeups are possible).
* **WindowServer**: about 40 routines are implemented, the rest get generic
  replies from the generated table; no cursor; menus, sheets and server-side
  window dragging are untested on 10.6.
* **Native backend, Windows and Linux hosts**: not started (see
  [address-space.md](address-space.md)).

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
