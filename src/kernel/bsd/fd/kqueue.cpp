// kqueue / kevent / kevent64, as libdispatch uses them: EVFILT_USER,
// EVFILT_MACHPORT on port sets, EVFILT_TIMER, EVFILT_READ/WRITE on host
// descriptors, EVFILT_VNODE on files and directories (the VFS's change
// notifications); EV_DISPATCH, EV_CLEAR, EV_RECEIPT and timeouts.
#include <format>

#include "core/abi/bsd.h"
#include "core/log.h"
#include "kernel/bsd/syscall.h"
#include "kernel/bsd/vfs/vfs.h"
#include "kernel/mach/ipc_space.h"
#include "kernel/mach/mach_msg.h"

namespace champagne::kernel::bsd {

using namespace champagne::abi;

namespace {

struct Event {
    uint64_t ident;
    int16_t filter;
    uint16_t flags;
    uint32_t fflags;
    int64_t data;
    uint64_t udata;
    uint64_t ext[2];
};

bool host_readable(int fd) {
    host::PollFd p{fd, true, false};
    return host::poll(std::span(&p, 1), 0) > 0 && (p.readable || p.hangup);
}

void arm_timer(Kernel& k, FileDescription& kq, Knote& kn) {
    if (kn.callout) k.cancel(kn.callout);
    kn.callout = 0;
    if (!kn.deadline) return;
    WaitQueue* q = &kq.kq_waitq;
    // the knote may be deleted before this fires: wake the queue only
    kn.callout = k.callout(kn.deadline, [q] { q->wake_all(); });
}

// EVFILT_VNODE: watch the file descriptor `ident` names, by file system
// and id (so the watch follows renames).
int watch_vnode(Sys& s, const FileRef& kqref, Knote& kn) {
    auto it = s.p.fds.find(int(kn.ident));
    if (it == s.p.fds.end()) return kEBADF;
    const std::string& p = it->second.file->current_path();
    if (p.empty() || p[0] != '/' || p.rfind("/dev/", 0) == 0) return kEINVAL;
    Vfs& vfs = s.k.vfs();
    std::weak_ptr<FileDescription> wkq = kqref;
    auto key = std::make_pair(kn.ident, kn.filter);
    int handle = 0;
    handle = vfs.watch_vnode(vfs.fs_info(p).dev, vfs.file_id(p), [wkq, key](uint32_t notes) {
        auto q = wkq.lock();
        if (!q) return false;
        auto k = q->knotes.find(key);
        if (k == q->knotes.end()) return false;
        uint32_t hit = notes & k->second.fflags;
        if (hit) {
            k->second.pending |= hit;
            q->kq_waitq.wake_all();
        }
        return true;
    }, p);
    kn.vnode = handle;
    return 0;
}

int change(Sys& s, const FileRef& kqref, const Event& ev) {
    Kernel& k = s.k;
    FileDescription& kq = *kqref;
    auto key = std::make_pair(ev.ident, ev.filter);
    auto it = kq.knotes.find(key);
    if (ev.flags & kEV_DELETE) {
        if (it == kq.knotes.end()) return kENOENT;
        if (it->second.callout) k.cancel(it->second.callout);
        if (it->second.vnode) k.vfs().unwatch_vnode(it->second.vnode);
        kq.knotes.erase(it);
        return 0;
    }
    if (it == kq.knotes.end()) {
        if (!(ev.flags & kEV_ADD)) return kENOENT;
        Knote kn;
        kn.ident = ev.ident;
        kn.filter = ev.filter;
        it = kq.knotes.emplace(key, kn).first;
    }
    Knote& kn = it->second;
    if (ev.flags & kEV_ADD) {
        kn.flags = ev.flags & ~(kEV_ADD | kEV_RECEIPT);
        kn.udata = ev.udata;
        kn.enabled = true;
        switch (ev.filter) {
        case kEVFILT_USER:
            kn.fflags = ev.fflags & kNOTE_FFLAGSMASK;
            break;
        case kEVFILT_TIMER: {
            uint64_t unit = (ev.fflags & kNOTE_SECONDS) ? 1000000000 : (ev.fflags & kNOTE_USECONDS) ? 1000
                            : (ev.fflags & kNOTE_NSECONDS) ? 1 : 1000000;
            kn.period = uint64_t(std::max<int64_t>(ev.data, 0)) * unit;
            kn.deadline = k.now() + kn.period;
            kn.data = 0;
            arm_timer(k, kq, kn);
            break;
        }
        case kEVFILT_MACHPORT:
            kn.fflags = ev.fflags;
            kn.ext[0] = ev.ext[0];
            kn.ext[1] = ev.ext[1];
            break;
        case kEVFILT_VNODE:
            kn.fflags = ev.fflags;
            if (!kn.vnode) {
                if (int err = watch_vnode(s, kqref, kn); err) {
                    kq.knotes.erase(it);
                    return err;
                }
            }
            break;
        default:
            kn.fflags = ev.fflags;
        }
    }
    if (ev.flags & kEV_ENABLE) kn.enabled = true;
    if (ev.flags & kEV_DISABLE) kn.enabled = false;
    if (ev.filter == kEVFILT_USER) {
        uint32_t v = ev.fflags & kNOTE_FFLAGSMASK;
        switch (ev.fflags & kNOTE_FFCTRLMASK) {
        case kNOTE_FFAND: kn.fflags &= v; break;
        case kNOTE_FFOR: kn.fflags |= v; break;
        case kNOTE_FFCOPY: kn.fflags = v; break;
        }
        if (ev.fflags & kNOTE_TRIGGER) {
            kn.triggered = true;
            kq.kq_waitq.wake_all();
        }
    }
    return 0;
}

// The event a knote reports now, if it is ready.
std::optional<Event> ready(Thread& t, Knote& kn) {
    Event e{kn.ident, kn.filter, kn.flags, 0, 0, kn.udata, {kn.ext[0], kn.ext[1]}};
    Kernel& k = t.task().kernel();
    switch (kn.filter) {
    case kEVFILT_USER:
        if (!kn.triggered) return std::nullopt;
        e.fflags = kn.fflags;
        return e;
    case kEVFILT_TIMER: {
        uint64_t now = k.now();
        if (!kn.deadline || now < kn.deadline) return std::nullopt;
        uint64_t n = 1 + (kn.period ? (now - kn.deadline) / kn.period : 0);
        kn.deadline = (kn.flags & kEV_ONESHOT) ? 0 : kn.deadline + n * std::max<uint64_t>(kn.period, 1000000);
        e.data = int64_t(n);
        return e;
    }
    case kEVFILT_MACHPORT: {
        auto src = t.task().ipc().source(uint32_t(kn.ident));
        if (!src) return e;                 // a dead name fires once with data 0
        mach::Port* p = src.ready();
        if (!p) return std::nullopt;
        if (kn.fflags & MACH_RCV_MSG) {
            // receive straight into ext[0]; ext[1] gets the size
            uint32_t size = 0;
            kern_return_t r = mach::try_receive(t, uint32_t(kn.ident), kn.ext[0], uint32_t(kn.ext[1]), kn.fflags, &size);
            if (r == -1) return std::nullopt;
            e.fflags = uint32_t(r);
            e.ext[1] = size;
            return e;
        }
        // data: the name of the member port with a message
        e.data = t.task().ipc().name_of(p);
        return e;
    }
    case kEVFILT_READ: {
        auto& fds = t.task().proc().fds;
        auto it = fds.find(int(kn.ident));
        if (it == fds.end() || it->second.file->host_fd < 0) return std::nullopt;
        if (!host_readable(it->second.file->host_fd)) return std::nullopt;
        e.data = 1;
        return e;
    }
    case kEVFILT_WRITE:
        e.data = 65536;
        return e;
    case kEVFILT_VNODE:
        if (!kn.pending) return std::nullopt;
        e.fflags = kn.pending;
        if (kn.flags & (kEV_CLEAR | kEV_ONESHOT | kEV_DISPATCH)) kn.pending = 0;
        return e;
    default:
        return std::nullopt;                // PROC, SIGNAL, FS: never fire
    }
}

std::vector<Event> collect(Thread& t, FileDescription& kq, size_t max) {
    std::vector<Event> out;
    for (auto it = kq.knotes.begin(); it != kq.knotes.end() && out.size() < max;) {
        Knote& kn = it->second;
        if (!kn.enabled) {
            ++it;
            continue;
        }
        auto e = ready(t, kn);
        if (!e) {
            ++it;
            continue;
        }
        out.push_back(*e);
        if (kn.filter == kEVFILT_USER && (kn.flags & kEV_CLEAR)) kn.triggered = false;
        if (kn.flags & kEV_ONESHOT) {
            if (kn.callout) t.task().kernel().cancel(kn.callout);
            if (kn.vnode) t.task().kernel().vfs().unwatch_vnode(kn.vnode);
            it = kq.knotes.erase(it);
            continue;
        }
        if (kn.flags & kEV_DISPATCH) kn.enabled = false;
        if (kn.filter == kEVFILT_TIMER) arm_timer(t.task().kernel(), kq, kn);
        ++it;
    }
    return out;
}

void write_events(GuestMemory& m, uint64_t addr, const std::vector<Event>& evs, bool k64) {
    for (size_t i = 0; i < evs.size(); i++) {
        const Event& e = evs[i];
        if (k64) {
            kevent64_s r{e.ident, e.filter, e.flags, e.fflags, e.data, e.udata, {e.ext[0], e.ext[1]}};
            m.store(addr + 48 * i, r);
        } else {
            kevent32 r{e.ident, e.filter, e.flags, e.fflags, e.data, e.udata};
            m.store(addr + 32 * i, r);
        }
    }
}

int64_t do_kevent(Sys& s, int kqfd, uint64_t changes, uint32_t nchanges, uint64_t events, uint32_t nevents,
                  uint64_t timeout, uint32_t flags, bool k64) {
    FileRef kq = s.p.fd(kqfd);
    if (kq->kind != FileDescription::Kind::Kqueue) throw Errno{kEBADF};
    const size_t rec = k64 ? 48 : 32;
    std::vector<Event> receipts;
    for (uint32_t i = 0; i < nchanges; i++) {
        Event ev{};
        if (k64) {
            auto r = s.mem.load<kevent64_s>(changes + rec * i);
            ev = {r.ident, r.filter, r.flags, r.fflags, r.data, r.udata, {r.ext[0], r.ext[1]}};
        } else {
            auto r = s.mem.load<kevent32>(changes + rec * i);
            ev = {r.ident, r.filter, r.flags, r.fflags, r.data, r.udata, {0, 0}};
        }
        if (log::trace())
            CHP_LOG(Sys, "  change ident {} filter {} flags {:#x} fflags {:#x}", ev.ident, ev.filter, ev.flags, ev.fflags);
        int err = change(s, kq, ev);
        if (err || (ev.flags & kEV_RECEIPT)) {
            Event out = ev;
            out.flags |= kEV_ERROR;
            out.data = err;
            receipts.push_back(out);
        }
    }
    if (!receipts.empty() && receipts.size() <= nevents) {
        write_events(s.mem, events, receipts, k64);
        return int64_t(receipts.size());
    }
    if (nevents == 0) return 0;
    uint64_t deadline = 0;
    bool immediate = flags & 1;             // KEVENT_FLAG_IMMEDIATE
    if (timeout) {
        auto ts = s.mem.load<timespec64>(timeout);
        uint64_t ns = uint64_t(ts.tv_sec) * 1000000000 + uint64_t(ts.tv_nsec);
        if (!ns) immediate = true;
        deadline = s.k.now() + ns;
    }
    auto evs = collect(s.th, *kq, nevents);
    if (!evs.empty() || immediate) {
        write_events(s.mem, events, evs, k64);
        return int64_t(evs.size());
    }
    // Wait on everything that can make a knote ready.
    Wait w;
    w.deadline = deadline;
    w.desc = std::format("kevent fd {}", kqfd);
    Kernel& k = s.k;
    Thread& th = s.th;
    FileDescription* kqp = kq.get();
    auto queues = [kqp](Thread& t) {
        std::vector<WaitQueue*> q{&kqp->kq_waitq};
        for (auto& [key, kn] : kqp->knotes) {
            if (kn.filter != kEVFILT_MACHPORT) continue;
            auto src = t.task().ipc().source(uint32_t(kn.ident));
            if (WaitQueue* wq = src.waitq()) q.push_back(wq);
        }
        return q;
    };
    w.queues = queues(th);
    w.arm = [&k, &th, kqp] {
        auto& fds = th.task().proc().fds;
        for (auto& [key, kn] : kqp->knotes)
            if (kn.filter == kEVFILT_READ && kn.enabled)
                if (auto it = fds.find(int(kn.ident)); it != fds.end() && it->second.file->host_fd >= 0)
                    k.watch_fd(it->second.file->host_fd, true, false, th);
    };
    w.cont = [kq, events, nevents, k64, queues](Thread& t, WakeReason why) {
        auto evs = collect(t, *kq, nevents);
        if (evs.empty() && why != WakeReason::TimedOut) {
            t.wait.queues = queues(t);      // the port sets may have changed
            return Resume::Again;
        }
        write_events(t.task().vm(), events, evs, k64);
        complete(t, int64_t(evs.size()));
        return Resume::Done;
    };
    return s.park(std::move(w));
}

int64_t sys_kqueue(Sys& s) {
    return s.p.add_fd(std::make_shared<FileDescription>(FileDescription::Kind::Kqueue));
}

int64_t sys_kevent(Sys& s) {
    return do_kevent(s, s.iarg(0), s.a[1], s.uarg(2), s.a[3], s.uarg(4), s.a[5], 0, false);
}

int64_t sys_kevent64(Sys& s) {
    return do_kevent(s, s.iarg(0), s.a[1], s.uarg(2), s.a[3], s.uarg(4), s.arg(6), s.uarg(5), true);
}

}  // namespace

void add_kqueue_calls(Registry& r) {
    r["kqueue"] = sys_kqueue;
    r["kevent"] = sys_kevent;
    r["kevent64"] = sys_kevent64;
}

}  // namespace champagne::kernel::bsd
