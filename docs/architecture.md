# Architecture

## Layers

```
launcher → services, hle → kernel → cpu → core
                     ↘         ↘      ↘
                       host (interfaces only; implementations chosen at build time)
```

Each layer is a static library (`champagne_<layer>`) and links only
downward. `tools/check_layers.py` (the `layers` test) checks the include
side of the rule:

* only `src/host/*` and `src/cpu/*` backends include platform or emulator
  headers, and only `src/host/macos/` has Objective-C++ (`.mm`);
* other layers include only `host/host.h` from the host layer;
* `services` and `hle` use the kernel's public interface: `kernel/kernel.h`,
  `kernel/mach/port.h` (ports, messages, `Receiver`), tasks and shared memory
  objects. Never scheduler or trap internals;
* `kernel` never calls Unicorn: it sees `cpu::Cpu`, and touches guest memory
  only through its `AddressSpace` (a `GuestMemory`);
* `core` depends on nothing but the C++ standard library.

Headers live next to their sources and are included from `src/`
(`#include "kernel/mach/port.h"`) rather than from a separate
`include/champagne/` tree; see [decision 0003](decisions/0003-headers-next-to-sources.md).

| Directory | What |
|---|---|
| `src/core/macho` | thin/fat Mach-O, segments, symbols, protected-segment decryption (own Blowfish) |
| `src/core/abi` | guest structures with fixed-width fields (`stat64`, `kevent64_s`, Mach headers, thread state); Darwin constants carry a `k` prefix so host macros (`ENOENT`, `O_CREAT`) can't shadow them |
| `src/core/util` | little-endian readers/writers, property lists |
| `src/core/guest_ptr.h` | `GuestMemory`: guest address → host pointer, copy helpers, `GuestFault` |
| `src/host` | memory, shared memory, clocks, files (Darwin errnos), fd polling, PNG, `Display`: `posix/` (macOS and Linux), `macos/` (Cocoa display), `windows/` (Win32: files with POSIX names, symlinks and in-process pipes; layered-window display), `none/` (no display) |
| `src/cpu` | `Cpu` (one per address space), `ThreadState` (Darwin `x86_thread_state64` + float state), the Unicorn backend |
| `src/kernel/sched` | the scheduler, wait queues, continuations |
| `src/kernel/vm` | address spaces, regions, memory objects |
| `src/kernel/trap` | the trap gateway |
| `src/kernel/commpage` | the commpage (assembly, assembled once into `src/gen/commpage_image.inc`) and its slow paths |
| `src/kernel/exec` | mapping the executable and dyld, the initial stack |
| `src/kernel/mach` | ports, name spaces, `mach_msg`, traps, semaphores, kernel MIG servers |
| `src/kernel/bsd` | system calls: processes, files, memory, threads, kqueue, sockets, sysctl, the VFS |
| `src/kernel/bsd/vfs` | the guest namespace: the overlay (a host directory) above the 10.6 system (a host directory or a root image, [decision 0008](decisions/0008-root-image.md)), symlink resolution, whiteouts, the metadata store |
| `src/services` | launchd's bootstrap, securityd, ASL, IOKit (the master port and a small registry), the WindowServer and its compositor |
| `src/gen` | generated tables (syscalls, CGS routines, commpage, Blowfish); see `tools/codegen` |

## Execution

The launcher creates the `Kernel`, the services, and the first task. Every
guest process is a `Task` (Mach task and BSD proc in one object) with its own
`Cpu` and `AddressSpace`. `Kernel::run` schedules every guest thread on one
host thread, round-robin.

### Processes and sessions

One launcher process holds the whole guest system: every application,
daemon and helper is a `Task` in it, sharing one kernel, one Mach port
namespace and the in-process services. Applications start the way 10.6
starts them: LaunchServices asks launchd to `spawn` a job (corked; it runs
once LaunchServices sends `uncork_fork`), or to `kickstart` a job by label
(the Finder's LaunchAgent). Tasks started so keep the session alive: it ends
when the first program has exited and none of them runs.

Several applications share the WindowServer. It keeps the front process
(the CPS routines, by process serial number), tells applications when they
are activated or deactivated, brings a process's windows forward like the
Process Manager, shows only the active application's menu bar, and cleans up
the windows of a client that exits.

Under a native backend this model needs care: every 10.6 program expects
the same fixed addresses (the executable at 0x100000000, dyld, the shared
region), so tasks in one host process can't all be mapped natively at once.
Either each task runs in a host child process with the kernel in the
launcher, or guest images are relocated ([address-space.md](address-space.md)).

A thread runs until it traps. The backend calls the trap gateway
(`Task::on_trap`) with the thread's registers in Darwin format; the gateway
takes the kernel lock, decodes the class (`rax >> 24`: 1 Mach, 2 BSD, 3
machine-dependent, 0x7F commpage slow paths) and dispatches. The handler
sets results in the registers, and may:

* return normally: the thread keeps running (no emulator stop/start);
* **block** the thread: `Scheduler::block` parks it on wait queues with a
  deadline and a continuation, and the backend stops after the trap;
* ask it to yield, or end it.

When a thread's 20 ms slice is over at a trap and another thread can run,
it yields. A host timer thread interrupts guest code that runs 200 ms
without trapping (busy-waits on memory another thread changes).

### Blocking

Blocking never polls. A blocked thread sits on wait queues (a port's or a
port set's, a semaphore's, a condition variable's, a kqueue's, the child-exit
queue...). A wake or the deadline makes it runnable; when it is picked, its
continuation re-checks the condition and either completes the call (sets the
registers) or waits again. Spurious wakes are harmless, so every waker can
simply wake everyone interested. Host descriptors (stdin, pipes) are watched
with `poll()` while the scheduler is idle; callouts drive timers (mk_timer,
kevent timers). Contended commpage spinlocks and mutexes wait on
`memory_waiters`, which is woken after every time slice.

With real host threads later, each wait maps onto a condition variable, and
the kernel lock (taken at every entry already) serialises kernel state.

### Memory

The kernel owns guest memory. Every region of an `AddressSpace` points into
a `MemObject` (host memory, refcounted, so a mapping can outlive every name
for it), and every change is mirrored into the task's `Cpu`. Kernel code
reads and writes guest memory directly through `translate()`; under Unicorn
the backend maps the same host memory with `uc_mem_map_ptr`. Shared memory
(POSIX shm, memory entries, WindowServer surfaces) is a shared `MemObject`
mapped into several address spaces.

A mapping of a file is a copy of it. One made with `MAP_SHARED` from a file
open for writing also has a `Backing` (`kernel/bsd/fd/mapping.h`), which
keeps what the file held: the bytes that differ from it are what the guest
wrote, and they go to the file at `msync`, `fsync`, `munmap`, exec and exit,
before a call reads them from the file, every five seconds, and when the
session ends. `msync`, `fsync` and `munmap` give the guest the file's error;
at exec and exit it can only be logged. Mappings of the same part of a file
share one `MemObject`, in one process or several.

## The overlay when the disk is full

The guest gets the host's error, and what it had stays. A system file that is
opened to be changed is copied up under another name and renamed when the copy
is whole. A change that belongs in the metadata store (an owner, a mode, an
attribute, that a system file was deleted or renamed) is refused when it can't
be written there. `fsync` waits for the host's disk; it and `close` pass on
`ENOSPC`, `EDQUOT` and `EIO`.

### Messages

`mach_msg` copies a message in (rights out of the sender's name space,
out-of-line data copied, credentials recorded), then delivers it: to a port
queue (waking receivers and port sets), to a host service (`Receiver`), or
to a kernel MIG server (task, thread, host, clock, semaphore, memory entry
ports) which replies at once. Receiving copies it out into the receiver's
name space with a trailer carrying the sender's audit token.

## Guest-function overrides (hle)

`src/hle` holds optional patches to guest code, for things Champagne can't
provide yet or hot paths. Each is keyed by a dylib's UUID, checks the
original bytes at every site before writing (all sites or none), and runs
from the kernel's image-loaded hook (`Kernel::add_image_observer`) before
the image's code executes; the kernel drops any translated code at the
patched addresses. Overrides change guest behaviour, never the host, so they
work on every host. `CHAMPAGNE_HLE=off` disables them all,
`CHAMPAGNE_HLE=-name,...` the ones named; `CHAMPAGNE_LOG=hle` shows what was
applied.

| Override | Why |
|---|---|
| `appkit-no-layer-backing` | layer-backed views draw as ordinary views until Core Animation has OpenGL ([layer-backed-views.md](layer-backed-views.md)) |

## Threading model

Today: one host thread runs the kernel and all guest threads. The design
keeps the way open to real host threads:

* the kernel lock at every entry (trap gateway, scheduler loop, host input);
* blocking through wait queues only;
* one thread-state format, owned by the kernel, so any host thread can run
  any guest thread.

Multi-threaded emulation is hard with Unicorn (atomics across instances
aren't guaranteed atomic), so real parallelism is expected with a native
backend.

With `--window` the host UI owns the main thread (Cocoa's run loop on
macOS, the message loop on Windows) and the kernel loop runs on a second
thread. The compositor hands frames to the UI
under a mutex; host input is queued and run on the kernel thread.

## Toward native execution

See handoff §4.3. What is already in place: guest memory is VM-owned and
reached through `translate()` (an identity under a native backend); thread
state is Darwin's format; the trap gateway takes an event without caring how
it arrived; faults are events (`cpu::Stop::Fault`). Still to design: reserving
the fixed guest ranges at startup on hosts where they collide
([address-space.md](address-space.md)), `%gs` switching, and shared memory
mapped at several guest addresses (`host::SharedMemory` has a handle slot for
it).
