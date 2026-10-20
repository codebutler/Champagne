champagne_layer(kernel SOURCES
    kernel.cpp
    task.cpp
    thread.cpp
    sched/scheduler.cpp
    vm/address_space.cpp
    trap/gateway.cpp
    exec/exec.cpp
    commpage/commpage.cpp
    mach/port.cpp
    mach/ipc_space.cpp
    mach/mach_msg.cpp
    mach/semaphore.cpp
    mach/traps.cpp
    mach/mig/mig.cpp
    bsd/syscalls.cpp
    bsd/misc.cpp
    bsd/mman.cpp
    bsd/proc/proc.cpp
    bsd/fd/files.cpp
    bsd/fd/stat.cpp
    bsd/fd/kqueue.cpp
    bsd/fd/socket.cpp
    bsd/thread/threads.cpp
    bsd/sysctl/sysctl.cpp
    bsd/vfs/vfs.cpp
    bsd/vfs/attrlist.cpp
    DEPS champagne_cpu champagne_host champagne_core)
