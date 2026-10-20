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
`[[state+0x20]]` with a null pointer; `state` is built by `_fe_sw_quad`.
CoreUI hits it in `ApplyEffectsToImage` (button images with effects). The
fragment JIT itself works: `_fe_jit_compile_fragment_program` maps RWX
memory, copies code and `mprotect`s it R-X, and the first programs render.
Next step: break on `_fe_sw_quad` (`CHAMPAGNE_BREAK=_fe_sw_quad`) and find
which input of the second filter is null (a sampler image that failed to
load?). Dictionary first needed securityd's notification segment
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

## Performance notes

TextEdit makes about 27,000 traps to its document window; trap handling in
C++ is no longer a visible cost, so Unicorn's TCG (software TLB, block
chaining) dominates. Ideas, in order: profile with `sample`/Instruments;
make `mach_absolute_time` and `gettimeofday` native commpage code; avoid
re-writing all registers on every `run()`.
