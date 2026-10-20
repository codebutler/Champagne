# Status and known gaps

As of 2026-10-20, on an Apple Silicon Mac with the Unicorn backend.

## Works

* Command-line programs: `echo`, `ls`, `sh -c`, `sw_vers`, `defaults`, `plutil`.
* TextEdit 10.6.7: coreservicesd, fontd and FontWorker start on demand; the
  document window is on screen after about 5 s; scripted typing produces a
  screenshot identical to the prototype's reference.
* Live host windows (`--window`) with mouse and keyboard input.

## Missing or approximate

* **VFS metadata store.** File ids, volfs (`/.vol/<fsid>/<id>`), extended
  attributes, resource forks, FinderInfo and modes come from the host file
  system; volfs uses the macOS host's own volfs. Linux and Windows hosts need
  the planned metadata store in the overlay (handoff §4.4). Whiteouts
  (deleted files from the read-only root) last only for one run.
* **Signals are never delivered.** A fatal signal to self ends the task.
  `fork`/`execve` are unsupported; `posix_spawn` works (file actions are
  ignored).
* **Sockets are a stub.** `AF_UNIX` to syslog is accepted; `socketpair` is a
  host pair; everything else is refused.
* **Services nobody answers** (clients tolerate it): DirectoryService,
  notifyd, configd, distnoted, DiskArbitration, FSEvents, the pasteboard,
  mds, the Dock, `tsm.uiserver`, IOKit.
* **`confstr(_CS_DARWIN_USER_CACHE_DIR)` fails** (needs the membership
  service and `dirhelper`).
* **psynch condition variables** use pending-wakeup counts (rare spurious
  wakeups are possible).
* **Timezone**: the guest has no local time zone configured.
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
