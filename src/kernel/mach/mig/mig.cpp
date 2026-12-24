#include "kernel/mach/mig/mig.h"

#include <cstring>
#include <format>
#include <optional>
#include <unordered_map>

#include "core/log.h"
#include "core/util/bytes.h"
#include "kernel/kernel.h"
#include "kernel/mach/ipc_space.h"
#include "kernel/task.h"
#include "kernel/thread.h"
#include "kernel/vm/address_space.h"

namespace champagne::kernel::mach::mig {

using namespace champagne::abi;

namespace {

struct Ctx {
    KMsg& req;
    Task& task;                     // the target task
    Thread* thread;                 // the target thread, for thread ports
    Reader args;                    // after the NDR record
};

using Handler = std::optional<KMsg> (*)(Ctx&);

std::vector<uint8_t> words(std::initializer_list<uint32_t> v) {
    Writer w;
    for (auto x : v) w.u32(x);
    return w.buf;
}

KMsg ok(const KMsg& req, const std::vector<uint8_t>& payload = {}) { return mig_reply(req, KERN_SUCCESS, payload); }

// ---- ports (subsystem 3200) -------------------------------------------------------

std::optional<KMsg> port_allocate(Ctx& c) {
    uint32_t right = c.args.u32();
    auto& ipc = c.task.ipc();
    switch (right) {
    case MACH_PORT_RIGHT_RECEIVE: return ok(c.req, words({ipc.new_receive(nullptr, "user")}));
    case MACH_PORT_RIGHT_PORT_SET: return ok(c.req, words({ipc.new_port_set()}));
    case MACH_PORT_RIGHT_DEAD_NAME: return ok(c.req, words({ipc.new_dead_name()}));
    default: return mig_reply(c.req, KERN_INVALID_VALUE);
    }
}

std::optional<KMsg> port_type(Ctx& c) {
    Entry* e = c.task.ipc().lookup(c.args.u32());
    if (!e) return mig_reply(c.req, KERN_INVALID_NAME);
    uint32_t t = 0;
    if (e->pset) t = MACH_PORT_TYPE_PORT_SET;
    else if (e->dead_name || (e->port && e->port->dead && !e->recv)) t = MACH_PORT_TYPE_DEAD_NAME;
    else t = (e->recv ? MACH_PORT_TYPE_RECEIVE : 0) | (e->srefs ? MACH_PORT_TYPE_SEND : 0) |
             (e->sorefs ? MACH_PORT_TYPE_SEND_ONCE : 0);
    return ok(c.req, words({t}));
}

std::optional<KMsg> port_deallocate(Ctx& c) {
    uint32_t name = c.args.u32();
    Entry* e = c.task.ipc().lookup(name);
    if (!e) return mig_reply(c.req, KERN_INVALID_NAME);
    if (e->srefs) e->srefs--;
    else if (e->sorefs) e->sorefs--;
    else if (e->dead_name) e->dead_name = false;
    c.task.ipc().drop_if_empty(name);
    return ok(c.req);
}

void destroy_receive(Entry& e) {
    if (e.port) e.port->destroy();
}

std::optional<KMsg> port_mod_refs(Ctx& c) {
    uint32_t name = c.args.u32(), right = c.args.u32();
    int32_t delta = c.args.i32();
    auto& ipc = c.task.ipc();
    Entry* e = ipc.lookup(name);
    if (!e) return mig_reply(c.req, KERN_INVALID_NAME);
    switch (right) {
    case MACH_PORT_RIGHT_SEND: e->srefs = uint32_t(std::max<int64_t>(0, int64_t(e->srefs) + delta)); break;
    case MACH_PORT_RIGHT_RECEIVE:
        if (delta < 0 && e->recv) {
            e->recv = false;
            destroy_receive(*e);
        }
        break;
    case MACH_PORT_RIGHT_SEND_ONCE: e->sorefs = uint32_t(std::max<int64_t>(0, int64_t(e->sorefs) + delta)); break;
    case MACH_PORT_RIGHT_PORT_SET:
        if (delta < 0) e->pset.reset();
        break;
    case MACH_PORT_RIGHT_DEAD_NAME:
        if (delta < 0) {
            e->dead_name = false;
            if (e->srefs) e->srefs = 0;
        }
        break;
    }
    ipc.drop_if_empty(name);
    return ok(c.req);
}

std::optional<KMsg> port_destroy(Ctx& c) {
    uint32_t name = c.args.u32();
    auto& ipc = c.task.ipc();
    Entry* e = ipc.lookup(name);
    if (!e) return mig_reply(c.req, KERN_INVALID_NAME);
    if (e->recv) destroy_receive(*e);
    ipc.erase(name);
    return ok(c.req);
}

std::optional<KMsg> port_move_member(Ctx& c) {
    uint32_t member = c.args.u32(), after = c.args.u32();
    auto& ipc = c.task.ipc();
    Entry* e = ipc.lookup(member);
    if (!e || !e->recv) return mig_reply(c.req, KERN_INVALID_NAME);
    e->port->leave_all_sets();
    if (after) {
        Entry* s = ipc.lookup(after);
        if (!s || !s->pset) return mig_reply(c.req, KERN_INVALID_NAME);
        s->pset->add(e->port.get());
    }
    return ok(c.req);
}

std::optional<KMsg> port_insert_member(Ctx& c) {
    uint32_t name = c.args.u32(), pset = c.args.u32();
    auto& ipc = c.task.ipc();
    Entry *e = ipc.lookup(name), *s = ipc.lookup(pset);
    if (!e || !s || !s->pset || !e->recv) return mig_reply(c.req, KERN_INVALID_NAME);
    s->pset->add(e->port.get());
    return ok(c.req);
}

std::optional<KMsg> port_extract_member(Ctx& c) {
    uint32_t name = c.args.u32(), pset = c.args.u32();
    auto& ipc = c.task.ipc();
    Entry *e = ipc.lookup(name), *s = ipc.lookup(pset);
    if (!e || !s || !s->pset || !e->port) return mig_reply(c.req, KERN_INVALID_NAME);
    s->pset->remove(e->port.get());
    return ok(c.req);
}

std::optional<KMsg> port_get_set_status(Ctx& c) {
    Entry* s = c.task.ipc().lookup(c.args.u32());
    if (!s || !s->pset) return mig_reply(c.req, KERN_INVALID_NAME);
    Descriptor d;
    d.kind = Descriptor::Kind::Ool;
    Writer w;
    for (Port* p : s->pset->members) w.u32(c.task.ipc().name_of(p));
    d.data = w.buf;
    return mig_reply_complex(c.req, {d}, words({uint32_t(s->pset->members.size())}));
}

std::optional<KMsg> port_request_notification(Ctx& c) {
    return mig_reply_complex(c.req, {port_desc(nullptr, MACH_MSG_TYPE_PORT_SEND_ONCE)});
}

std::optional<KMsg> port_insert_right(Ctx& c) {
    uint32_t name = c.args.u32();
    if (!c.req.descs.empty() && c.req.descs[0].right)
        c.task.ipc().insert(c.req.descs[0].right.port, c.req.descs[0].right.type, name);
    return ok(c.req);
}

std::optional<KMsg> port_extract_right(Ctx& c) {
    uint32_t name = c.args.u32(), msgt = c.args.u32();
    auto r = c.task.ipc().copyin(name, msgt);
    if (!r) return mig_reply(c.req, KERN_INVALID_NAME);
    return mig_reply_complex(c.req, {port_desc(r->port, r->type)});
}

std::optional<KMsg> port_rename(Ctx& c) {
    uint32_t from = c.args.u32(), to = c.args.u32();
    if (!c.task.ipc().lookup(from)) return mig_reply(c.req, KERN_INVALID_NAME);
    c.task.ipc().rename(from, to);
    return ok(c.req);
}

std::optional<KMsg> port_get_attributes(Ctx& c) {
    uint32_t name = c.args.u32(), flavor = c.args.u32(), cnt = c.args.u32();
    Entry* e = c.task.ipc().lookup(name);
    if (!e) return mig_reply(c.req, KERN_INVALID_NAME);
    std::vector<uint32_t> info;
    if (flavor == 1) info = {5};                                // MACH_PORT_LIMITS_INFO: queue limit
    else if (flavor == 2)                                       // MACH_PORT_RECEIVE_STATUS
        info = {0, 0, 0, 5, uint32_t(e->port ? e->port->queue.size() : 0), 0, 1, 0, 0, 0};
    else info = {0};
    info.resize(std::min<size_t>(info.size(), cnt));
    Writer w;
    w.u32(uint32_t(info.size()));
    for (auto x : info) w.u32(x);
    return ok(c.req, w.buf);
}

std::optional<KMsg> port_get_refs(Ctx& c) {
    uint32_t name = c.args.u32(), right = c.args.u32();
    Entry* e = c.task.ipc().lookup(name);
    if (!e) return mig_reply(c.req, KERN_INVALID_NAME);
    uint32_t n = right == MACH_PORT_RIGHT_SEND ? e->srefs : right == MACH_PORT_RIGHT_RECEIVE ? (e->recv ? 1 : 0)
                 : right == MACH_PORT_RIGHT_SEND_ONCE ? e->sorefs : right == MACH_PORT_RIGHT_PORT_SET ? (e->pset ? 1 : 0)
                 : (e->dead_name ? 1 : 0);
    return ok(c.req, words({n}));
}

// ---- tasks (3400) and threads (3600) -------------------------------------------------

std::optional<KMsg> task_get_special_port(Ctx& c) {
    int which = c.args.i32();
    PortRef p;
    if (which == 1) p = c.task.task_port();
    else if (which == 2) p = c.task.kernel().host_port();
    else if (auto it = c.task.special_ports.find(which); it != c.task.special_ports.end()) p = it->second;
    return mig_reply_complex(c.req, {port_desc(p, MACH_MSG_TYPE_PORT_SEND)});
}

std::optional<KMsg> task_set_special_port(Ctx& c) {
    int which = c.args.i32();
    c.task.special_ports[which] = c.req.descs.empty() ? nullptr : c.req.descs[0].right.port;
    return ok(c.req);
}

std::optional<KMsg> ports_lookup(Ctx& c) {
    Descriptor d;
    d.kind = Descriptor::Kind::OolPorts;
    d.ports = {nullptr, nullptr, nullptr};
    d.ports_type = MACH_MSG_TYPE_PORT_SEND;
    return mig_reply_complex(c.req, {d}, words({3}));
}

std::optional<KMsg> task_info(Ctx& c) {
    uint32_t flavor = c.args.u32(), cnt = c.args.u32();
    std::vector<uint32_t> info(std::min<uint32_t>(cnt, 12));
    if (flavor == 15) {                                         // TASK_AUDIT_TOKEN
        Task& t = c.task;
        info = {t.uid, t.uid, t.gid, t.uid, t.gid, uint32_t(t.pid()), 0, 0};
        info.resize(std::min<size_t>(info.size(), cnt));
    }
    Writer w;
    w.u32(uint32_t(info.size()));
    for (auto x : info) w.u32(x);
    return ok(c.req, w.buf);
}

std::optional<KMsg> task_threads(Ctx& c) {
    Descriptor d;
    d.kind = Descriptor::Kind::OolPorts;
    d.ports_type = MACH_MSG_TYPE_PORT_SEND;
    for (auto& t : c.task.threads)
        if (t->run != Thread::State::Dead) d.ports.push_back(t->port);
    uint32_t n = uint32_t(d.ports.size());
    return mig_reply_complex(c.req, {d}, words({n}));
}

std::optional<KMsg> semaphore_create(Ctx& c) {
    c.args.u32();                                               // policy
    auto s = std::make_shared<Semaphore>();
    s->value = c.args.i32();
    auto p = std::make_shared<Port>("semaphore");
    p->kobj = s;
    return mig_reply_complex(c.req, {port_desc(p, MACH_MSG_TYPE_PORT_SEND)});
}

std::optional<KMsg> exception_ports(Ctx& c) {
    std::vector<Descriptor> d(32, port_desc(nullptr, MACH_MSG_TYPE_PORT_SEND));
    return mig_reply_complex(c.req, std::move(d), words({0}));
}

std::optional<KMsg> zero_info(Ctx& c) {
    c.args.u32();
    uint32_t cnt = c.args.u32();
    Writer w;
    w.u32(std::min<uint32_t>(cnt, 12)).zeros(4 * std::min<uint32_t>(cnt, 12));
    return ok(c.req, w.buf);
}

std::optional<KMsg> policy_get(Ctx& c) {
    c.args.u32();
    uint32_t cnt = c.args.u32();
    Writer w;
    w.u32(cnt).zeros(4 * size_t(cnt)).u32(1);
    return ok(c.req, w.buf);
}

std::optional<KMsg> thread_terminate(Ctx& c) {
    if (!c.thread) return mig_reply(c.req, KERN_INVALID_ARGUMENT);
    c.task.kernel().thread_exit(*c.thread);
    return ok(c.req);
}

// thread_get_state(flavor, count) / thread_set_state(flavor, count, state[])
std::optional<KMsg> thread_get_state(Ctx& c) {
    if (!c.thread) return mig_reply(c.req, KERN_INVALID_ARGUMENT);
    int flavor = c.args.i32();
    uint32_t cnt = c.args.u32();
    cpu::ThreadState& ts = c.thread->state;
    c.task.cpu().sync_float(ts);
    Writer st;
    switch (flavor) {
    case x86_THREAD_STATE64:
        st.pod(ts.gpr);
        break;
    case x86_THREAD_STATE:
        st.u32(x86_THREAD_STATE64).u32(42).pod(ts.gpr);
        break;
    case x86_FLOAT_STATE64:
        st.pod(ts.fpu);
        break;
    case x86_FLOAT_STATE:
        st.u32(x86_FLOAT_STATE64).u32(131).pod(ts.fpu);
        break;
    case x86_EXCEPTION_STATE64:
        st.zeros(16);
        break;
    case x86_DEBUG_STATE64:
        st.zeros(64);
        break;
    default:
        return mig_reply(c.req, KERN_INVALID_ARGUMENT);
    }
    st.align(4);
    uint32_t n = uint32_t(st.size() / 4);
    if (n > cnt) return mig_reply(c.req, KERN_INVALID_ARGUMENT);
    Writer w;
    w.u32(n).bytes(st.buf);
    return ok(c.req, w.buf);
}

std::optional<KMsg> thread_set_state(Ctx& c) {
    if (!c.thread) return mig_reply(c.req, KERN_INVALID_ARGUMENT);
    int flavor = c.args.i32();
    uint32_t cnt = c.args.u32();
    size_t off = 8 + 8;                                          // NDR, flavor, count
    auto& b = c.req.body;
    if (off + 4 * size_t(cnt) > b.size()) return mig_reply(c.req, KERN_INVALID_ARGUMENT);
    const uint8_t* data = b.data() + off;
    cpu::ThreadState& ts = c.thread->state;
    if (flavor == x86_THREAD_STATE) {
        flavor = int(load_le32(data));
        data += 8;
        cnt -= 2;
    }
    if (flavor == x86_THREAD_STATE64 && cnt * 4 >= sizeof ts.gpr) {
        std::memcpy(&ts.gpr, data, sizeof ts.gpr);
    } else if (flavor == x86_FLOAT_STATE64 && cnt * 4 >= sizeof ts.fpu) {
        c.task.cpu().sync_float(ts);
        std::memcpy(&ts.fpu, data, sizeof ts.fpu);
        c.task.cpu().float_changed(ts);
    } else {
        return mig_reply(c.req, KERN_INVALID_ARGUMENT);
    }
    return ok(c.req);
}

// ---- virtual memory (3800, 4800) --------------------------------------------------------

std::optional<KMsg> vm_allocate_impl(Ctx& c, uint64_t addr, uint64_t size, int flags, uint64_t align,
                                     uint64_t* out) {
    auto& vm = c.task.vm();
    size = vm::round_page(size);
    *out = addr;
    if (!size) return std::nullopt;
    if (flags & 1) {                                            // VM_FLAGS_ANYWHERE
        auto a = vm.find_free(size, addr ? addr : vm::kAnywhereBase, align);
        if (!a) return mig_reply(c.req, KERN_NO_SPACE);
        addr = *a;
    } else if (!vm.is_free(addr, size) && !(flags & 0x4000)) {  // VM_FLAGS_OVERWRITE
        return mig_reply(c.req, KERN_NO_SPACE);
    }
    vm.map_anonymous(addr, size, 3);
    if (flags & 0x2)                                            // VM_FLAGS_PURGABLE
        vm.region_containing(addr)->obj->purgeable_state = 0;  // VM_PURGABLE_NONVOLATILE
    *out = addr;
    return std::nullopt;
}

std::optional<KMsg> vm_allocate(Ctx& c) {
    uint64_t a = c.args.u64(), s = c.args.u64();
    int flags = c.args.i32();
    CHP_LOG(Vm, "{}: vm_allocate {:#x}+{:#x} flags {:#x}", c.task.name(), a, s, flags);
    // xnu's mach_vm_allocate ignores the address for VM_FLAGS_ANYWHERE and
    // searches from the bottom of the map; callers pass uninitialised values
    // (CoreImage does), which as a hint ran past the top: KERN_NO_SPACE.
    if (flags & 1) a = 0;
    // dyld reserving the range for the image whose header it just read: put
    // it at the image's fixed address (vm/library_placement.h).
    auto& pending = c.task.pending_image;
    if ((flags & 1) && pending && vm::round_page(s) == pending->span) {
        if (auto pinned = vm::pinned_address(c.task.vm(), pending->path, pending->span)) {
            CHP_LOG(Vm, "{}: {} pinned at {:#x}", c.task.name(), pending->path, *pinned);
            a = *pinned;
            flags &= ~1;
        }
        pending.reset();
    }
    uint64_t out;
    if (auto err = vm_allocate_impl(c, a, s, flags, vm::kPageSize, &out)) return err;
    Writer w;
    w.u64(out);
    return ok(c.req, w.buf);
}

std::optional<KMsg> vm_deallocate(Ctx& c) {
    uint64_t a = c.args.u64(), s = c.args.u64();
    if (s) c.task.vm().unmap(vm::trunc_page(a), vm::round_page(s + (a & vm::kPageMask)));
    return ok(c.req);
}

std::optional<KMsg> vm_protect(Ctx& c) {
    uint64_t a = c.args.u64(), s = c.args.u64();
    int setmax = c.args.i32(), prot = c.args.i32();
    if (setmax) return ok(c.req);
    uint64_t start = vm::trunc_page(a), size = vm::round_page(s + (a & vm::kPageMask));
    if (!c.task.vm().may_protect(start, size, prot & 7)) return mig_reply(c.req, KERN_PROTECTION_FAILURE);
    c.task.vm().protect(start, size, prot & 7);
    return ok(c.req);
}

// msync's Mach form.
std::optional<KMsg> vm_msync(Ctx& c) {
    uint64_t a = c.args.u64(), s = c.args.u64();
    int flags = c.args.i32();
    int r = c.task.vm().write_back(vm::trunc_page(a), vm::round_page(s + (a & vm::kPageMask)),
                                   !(flags & 1));               // VM_SYNC_ASYNCHRONOUS
    return r < 0 ? mig_reply(c.req, KERN_FAILURE) : ok(c.req);
}

std::optional<KMsg> vm_map(Ctx& c) {
    uint64_t a = c.args.u64(), s = c.args.u64(), mask = c.args.u64();
    int flags = c.args.i32();
    uint64_t off = c.args.u64();
    c.args.i32();                                               // copy
    int cur = c.args.i32();
    std::shared_ptr<MemoryEntry> entry;
    if (!c.req.descs.empty() && c.req.descs[0].right.port)
        if (auto* e = std::get_if<std::shared_ptr<MemoryEntry>>(&c.req.descs[0].right.port->kobj)) entry = *e;
    uint64_t align = std::max<uint64_t>(vm::kPageSize, mask + 1);
    if (entry) {
        auto& vm = c.task.vm();
        uint64_t size = vm::round_page(s);
        if (flags & 1) {
            auto f = vm.find_free(size, a ? a : vm::kAnywhereBase, align);
            if (!f) return mig_reply(c.req, KERN_NO_SPACE);
            a = *f;
        }
        if (entry->offset + off + size > entry->obj->size()) return mig_reply(c.req, KERN_INVALID_ARGUMENT);
        vm.map_object(a, size, cur ? cur & 7 : 3, entry->obj, entry->offset + off, true);
        Writer w;
        w.u64(a);
        return ok(c.req, w.buf);
    }
    uint64_t out;
    if (auto err = vm_allocate_impl(c, a, s, flags, align, &out)) return err;
    Writer w;
    w.u64(out);
    return ok(c.req, w.buf);
}

std::optional<KMsg> vm_read(Ctx& c) {
    uint64_t a = c.args.u64(), s = c.args.u64();
    Descriptor d;
    d.kind = Descriptor::Kind::Ool;
    d.data = c.task.vm().read_bytes(a, s);
    return mig_reply_complex(c.req, {d}, words({uint32_t(s)}));
}

std::optional<KMsg> vm_read_overwrite(Ctx& c) {
    uint64_t a = c.args.u64(), s = c.args.u64(), d = c.args.u64();
    // the source is the target task, the destination the caller
    Task* caller = c.req.sender_task ? c.req.sender_task : &c.task;
    auto data = c.task.vm().read_bytes(a, s);
    caller->vm().write(d, data.data(), data.size());
    Writer w;
    w.u64(s);
    return ok(c.req, w.buf);
}

std::optional<KMsg> vm_copy(Ctx& c) {
    uint64_t a = c.args.u64(), s = c.args.u64(), d = c.args.u64();
    auto data = c.task.vm().read_bytes(a, s);
    c.task.vm().write(d, data.data(), data.size());
    return ok(c.req);
}

// vm_purgable_control(address, control, inout state). The state belongs to
// the VM object; SET_STATE returns the previous state, GET_STATE the current
// one. Only objects allocated with VM_FLAGS_PURGABLE qualify.
std::optional<KMsg> vm_purgable_control(Ctx& c) {
    enum { SET_STATE = 0, GET_STATE = 1, PURGE_ALL = 3, STATE_MASK = 3 };
    uint64_t addr = c.args.u64();
    int control = c.args.i32(), state = c.args.i32();
    if (control == PURGE_ALL) return ok(c.req, words({0}));
    const vm::Region* r = c.task.vm().region_containing(addr);
    if (!r || r->obj->purgeable_state < 0) return mig_reply(c.req, KERN_INVALID_ARGUMENT);
    int old = r->obj->purgeable_state;
    if (control == SET_STATE) {
        int want = state & STATE_MASK;
        // EMPTY can't be set; asking for it is asking for VOLATILE
        r->obj->purgeable_state = want == 2 ? 1 : want;
    } else if (control != GET_STATE) {
        return mig_reply(c.req, KERN_INVALID_ARGUMENT);
    }
    CHP_LOG(Mig, "{}: purgable_control {:#x} control {} state {:#x} (was {})", c.task.name(), addr, control,
            state, old);
    return ok(c.req, words({uint32_t(old)}));
}

std::optional<KMsg> vm_region(Ctx& c) {
    uint64_t a = c.args.u64();
    c.args.i32();                                               // flavor
    uint32_t cnt = c.args.u32();
    const vm::Region* r = c.task.vm().region_at_or_above(a);
    if (!r) return mig_reply(c.req, KERN_INVALID_ADDRESS);
    // vm_region_basic_info_64: protection, max_protection, inheritance, shared, reserved, offset (u64), behavior, user_wired_count
    std::vector<uint32_t> info = {uint32_t(r->prot), 7, 1, 0, 0, 0, 0, 0, 0};
    info.resize(std::min<size_t>(info.size(), cnt));
    Writer w;
    w.u64(r->start).u64(r->size()).u32(uint32_t(info.size()));
    for (auto x : info) w.u32(x);
    return mig_reply_complex(c.req, {port_desc(nullptr, MACH_MSG_TYPE_PORT_SEND)}, w.buf);
}

std::optional<KMsg> vm_region_recurse(Ctx& c) {
    uint64_t a = c.args.u64();
    uint32_t depth = c.args.u32(), cnt = c.args.u32();
    const vm::Region* r = c.task.vm().region_at_or_above(a);
    if (!r) return mig_reply(c.req, KERN_INVALID_ADDRESS);
    std::vector<uint32_t> info = {uint32_t(r->prot), 7, 1, 0, 0, 0, uint32_t(r->size() >> 12), 0, 0, 0,
                                  1, 0, 1, 0, 0, 0, 0, 0, 0};
    info.resize(std::min<size_t>(info.size(), cnt));
    Writer w;
    w.u64(r->start).u64(r->size()).u32(depth).u32(uint32_t(info.size()));
    for (auto x : info) w.u32(x);
    return ok(c.req, w.buf);
}

// mach_make_memory_entry(_64)(size, offset, permission, parent): a memory
// entry for an existing range (moved into shareable memory first), or new
// memory with MAP_MEM_NAMED_CREATE.
std::optional<KMsg> make_memory_entry(Ctx& c) {
    uint64_t size = c.args.u64(), off = c.args.u64();
    uint32_t perm = c.args.u32();
    auto& vm = c.task.vm();
    auto entry = std::make_shared<MemoryEntry>();
    size = vm::round_page(size);
    entry->size = size;
    const vm::Region* r = (perm & 0x20000) ? nullptr : vm.region_containing(off);
    if (r && off + size <= r->end) {
        if (!r->obj->is_shared()) {
            // move the whole region into shareable memory, keeping its contents
            uint64_t start = r->start, len = r->size();
            int prot = r->prot;
            auto obj = vm::MemObject::shared(len);
            vm.read(start, obj->data(), len);
            vm.map_object(start, len, prot, obj, 0, true);
            r = vm.region_containing(off);
        }
        entry->obj = r->obj;
        entry->offset = r->offset + (off - r->start);
    } else {
        entry->obj = vm::MemObject::shared(size ? size : vm::kPageSize);
        entry->offset = 0;
    }
    auto p = std::make_shared<Port>("memory-entry");
    p->kobj = entry;
    Writer w;
    w.u64(size);
    return mig_reply_complex(c.req, {port_desc(p, MACH_MSG_TYPE_PORT_SEND)}, w.buf);
}

// ---- host (200), clock (1000) ----------------------------------------------------------

std::optional<KMsg> host_info(Ctx& c) {
    uint32_t flavor = c.args.u32(), cnt = c.args.u32();
    CHP_LOG(Mig, "host_info flavor {} count {}", flavor, cnt);
    std::vector<uint32_t> info;
    switch (flavor) {
    case 1: info = {1, 1, 1u << 30, 7, 3, 0, 1, 1, 1, 1, 0, 1u << 30}; break;   // HOST_BASIC_INFO
    case 3: info = {10, 10}; break;                                              // HOST_SCHED_INFO
    case 5: info = {31, 31, 0, 31, 47, 63, 79, 95}; break;                       // HOST_PRIORITY_INFO
    default: info.assign(cnt, 0);
    }
    info.resize(std::min<size_t>(info.size(), cnt));
    Writer w;
    w.u32(uint32_t(info.size()));
    for (auto x : info) w.u32(x);
    return ok(c.req, w.buf);
}

std::optional<KMsg> host_kernel_version(Ctx& c) {
    std::string s = "Darwin Kernel Version 10.7.0: Sat Jan 29 15:17:16 PST 2011; root:xnu-1504.9.37~1/RELEASE_I386";
    Writer w;
    w.u32(0).u32(uint32_t(s.size() + 1)).cstr(s).align(4);
    return ok(c.req, w.buf);
}

std::optional<KMsg> host_page_size(Ctx& c) {
    Writer w;
    w.u64(vm::kPageSize);
    return ok(c.req, w.buf);
}

std::optional<KMsg> host_get_clock_service(Ctx& c) {
    return mig_reply_complex(c.req, {port_desc(c.task.kernel().clock_port(), MACH_MSG_TYPE_PORT_SEND)});
}

std::optional<KMsg> host_statistics(Ctx& c) {
    c.args.u32();
    uint32_t cnt = c.args.u32();
    Writer w;
    w.u32(cnt).zeros(4 * size_t(cnt));
    return ok(c.req, w.buf);
}

std::optional<KMsg> null_port(Ctx& c) { return mig_reply_complex(c.req, {port_desc(nullptr, MACH_MSG_TYPE_PORT_SEND)}); }

// The scheduler runs no thread of a task whose suspend count is positive.
std::optional<KMsg> task_suspend(Ctx& c) {
    c.task.suspend_count++;
    return ok(c.req);
}

std::optional<KMsg> task_resume(Ctx& c) {
    if (c.task.suspend_count <= 0) return mig_reply(c.req, KERN_FAILURE);
    c.task.suspend_count--;
    return ok(c.req);
}

std::optional<KMsg> host_get_io_master(Ctx& c) {
    return mig_reply_complex(c.req, {port_desc(c.task.kernel().io_master_port(), MACH_MSG_TYPE_PORT_SEND)});
}

std::optional<KMsg> clock_get_time(Ctx& c) {
    uint64_t ns = c.task.kernel().now();
    Writer w;
    w.u32(uint32_t(ns / 1000000000)).i32(int32_t(ns % 1000000000));
    return ok(c.req, w.buf);
}

std::optional<KMsg> clock_get_attributes(Ctx& c) { return ok(c.req, words({1, 1000})); }

std::optional<KMsg> just_ok(Ctx& c) { return ok(c.req); }

const std::unordered_map<int32_t, std::pair<const char*, Handler>>& handlers() {
    static const std::unordered_map<int32_t, std::pair<const char*, Handler>> h = {
        {3201, {"mach_port_type", port_type}},
        {3202, {"mach_port_rename", port_rename}},
        {3204, {"mach_port_allocate", port_allocate}},
        {3205, {"mach_port_destroy", port_destroy}},
        {3206, {"mach_port_deallocate", port_deallocate}},
        {3207, {"mach_port_get_refs", port_get_refs}},
        {3208, {"mach_port_mod_refs", port_mod_refs}},
        {3210, {"mach_port_set_mscount", just_ok}},
        {3211, {"mach_port_get_set_status", port_get_set_status}},
        {3212, {"mach_port_move_member", port_move_member}},
        {3213, {"mach_port_request_notification", port_request_notification}},
        {3214, {"mach_port_insert_right", port_insert_right}},
        {3215, {"mach_port_extract_right", port_extract_right}},
        {3216, {"mach_port_set_seqno", just_ok}},
        {3217, {"mach_port_get_attributes", port_get_attributes}},
        {3218, {"mach_port_set_attributes", just_ok}},
        {3226, {"mach_port_insert_member", port_insert_member}},
        {3227, {"mach_port_extract_member", port_extract_member}},
        {3402, {"task_threads", task_threads}},
        {3403, {"mach_ports_register", just_ok}},
        {3404, {"mach_ports_lookup", ports_lookup}},
        {3405, {"task_info", task_info}},
        {3407, {"task_suspend", task_suspend}},
        {3408, {"task_resume", task_resume}},
        {3409, {"task_get_special_port", task_get_special_port}},
        {3410, {"task_set_special_port", task_set_special_port}},
        {3413, {"task_set_exception_ports", just_ok}},
        {3414, {"task_get_exception_ports", exception_ports}},
        {3415, {"task_swap_exception_ports", exception_ports}},
        {3418, {"semaphore_create", semaphore_create}},
        {3419, {"semaphore_destroy", just_ok}},
        {3420, {"task_policy_set", just_ok}},
        {3421, {"task_policy_get", policy_get}},
        {3600, {"thread_terminate", thread_terminate}},
        {3603, {"thread_get_state", thread_get_state}},
        {3604, {"thread_set_state", thread_set_state}},
        {3605, {"thread_suspend", just_ok}},
        {3606, {"thread_resume", just_ok}},
        {3612, {"thread_info", zero_info}},
        {3613, {"thread_set_exception_ports", just_ok}},
        {3614, {"thread_get_exception_ports", exception_ports}},
        {3615, {"thread_swap_exception_ports", exception_ports}},
        {3616, {"thread_policy", just_ok}},
        {3617, {"thread_policy_set", just_ok}},
        {3618, {"thread_policy_get", policy_get}},
        {3626, {"thread_set_policy", just_ok}},
        {3801, {"vm_allocate", vm_allocate}},
        {3802, {"vm_deallocate", vm_deallocate}},
        {3803, {"vm_protect", vm_protect}},
        {3804, {"vm_inherit", just_ok}},
        {3805, {"vm_read", vm_read}},
        {3808, {"vm_copy", vm_copy}},
        {3809, {"vm_read_overwrite", vm_read_overwrite}},
        {3810, {"vm_msync", vm_msync}},
        {3811, {"vm_behavior_set", just_ok}},
        {3812, {"vm_map", vm_map}},
        {3822, {"vm_region_recurse_64", vm_region_recurse}},
        {3824, {"vm_region_64", vm_region}},
        {3825, {"mach_make_memory_entry_64", make_memory_entry}},
        {3826, {"vm_map_64", vm_map}},
        {3830, {"vm_purgable_control", vm_purgable_control}},
        {4800, {"mach_vm_allocate", vm_allocate}},
        {4801, {"mach_vm_deallocate", vm_deallocate}},
        {4802, {"mach_vm_protect", vm_protect}},
        {4803, {"mach_vm_inherit", just_ok}},
        {4804, {"mach_vm_read", vm_read}},
        {4807, {"mach_vm_copy", vm_copy}},
        {4808, {"mach_vm_read_overwrite", vm_read_overwrite}},
        {4809, {"mach_vm_msync", vm_msync}},
        {4810, {"mach_vm_behavior_set", just_ok}},
        {4811, {"mach_vm_map", vm_map}},
        {4815, {"mach_vm_region_recurse", vm_region_recurse}},
        {4816, {"mach_vm_region", vm_region}},
        {4817, {"_mach_make_memory_entry", make_memory_entry}},
        {4818, {"mach_vm_purgable_control", vm_purgable_control}},
        {200, {"host_info", host_info}},
        {201, {"host_kernel_version", host_kernel_version}},
        {202, {"host_page_size", host_page_size}},
        {205, {"host_get_io_master", host_get_io_master}},
        {206, {"host_get_clock_service", host_get_clock_service}},
        {216, {"host_statistics", host_statistics}},
        {217, {"host_request_notification", just_ok}},
        {219, {"host_statistics64", host_statistics}},
        {412, {"host_get_special_port", null_port}},
        {1000, {"clock_get_time", clock_get_time}},
        {1001, {"clock_get_attributes", clock_get_attributes}},
    };
    return h;
}

}  // namespace

void serve(KMsg&& req) {
    Port* p = req.remote.port.get();
    Task* target = nullptr;
    Thread* thread = nullptr;
    if (auto* t = std::get_if<TaskObj>(&p->kobj)) {
        target = t->task;
    } else if (auto* th = std::get_if<ThreadObj>(&p->kobj)) {
        thread = th->thread;
        target = thread ? &thread->task() : nullptr;
    } else {
        target = req.sender_task;
    }
    if (!target) {
        destroy_message(std::move(req));
        return;
    }
    auto& h = handlers();
    auto it = h.find(req.id);
    std::optional<KMsg> reply;
    if (it == h.end()) {
        CHP_WARN("[mach] unimplemented kernel MIG {} on {}", req.id, p->label());
        reply = mig_reply(req, MIG_BAD_ID);
    } else {
        Ctx c{req, *target, thread, Reader(req.body, 8)};
        try {
            reply = it->second.second(c);
        } catch (const GuestFault&) {
            reply = mig_reply(req, KERN_INVALID_ADDRESS);
        }
        CHP_LOG(Mig, "{}: {}", target->name(), it->second.first);
    }
    if (reply && reply->remote) deliver(std::move(*reply));
}

}  // namespace champagne::kernel::mach::mig
