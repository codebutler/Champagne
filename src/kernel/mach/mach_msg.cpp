#include "kernel/mach/mach_msg.h"

#include <format>

#include "core/log.h"
#include "core/util/bytes.h"
#include "kernel/kernel.h"
#include "kernel/mach/ipc_space.h"
#include "kernel/task.h"
#include "kernel/thread.h"
#include "kernel/vm/address_space.h"

namespace champagne::kernel::mach {

using namespace champagne::abi;

namespace {

uint32_t right_type_for(uint32_t disposition) {
    switch (disposition) {
    case MACH_MSG_TYPE_MOVE_RECEIVE: return MACH_MSG_TYPE_PORT_RECEIVE;
    case MACH_MSG_TYPE_MAKE_SEND_ONCE:
    case MACH_MSG_TYPE_MOVE_SEND_ONCE: return MACH_MSG_TYPE_PORT_SEND_ONCE;
    default: return MACH_MSG_TYPE_PORT_SEND;
    }
}

uint32_t trailer_size(uint32_t option) {
    static const uint32_t sizes[] = {8, 12, 20, 52, 60, 64, 68};
    uint32_t e = (option >> 24) & 0xF;
    return e < 7 ? sizes[e] : 68;
}

std::vector<uint8_t> make_trailer(uint32_t option, uint32_t seqno, const Credentials& c) {
    uint32_t size = trailer_size(option);
    Writer w;
    w.u32(0).u32(size).u32(seqno);
    w.u32(c.uid).u32(c.gid);                                    // security token
    // audit token: [auid, euid, egid, ruid, rgid, pid, asid, tid]
    w.u32(c.uid).u32(c.uid).u32(c.gid).u32(c.uid).u32(c.gid).u32(c.pid).u32(0).u32(0);
    w.zeros(16);
    w.buf.resize(size);
    return w.buf;
}

std::string describe(const KMsg& m) {
    std::string d;
    for (auto& x : m.descs) {
        if (x.kind == Descriptor::Kind::Port) d += std::format(" port:{}", x.right.port ? x.right.port->label() : "null");
        else if (x.kind == Descriptor::Kind::Ool) d += std::format(" ool:{}", x.data.size());
        else d += std::format(" ports:{}", x.ports.size());
    }
    return d;
}

}  // namespace

std::optional<KMsg> copyin_message(Task& t, uint64_t addr, uint32_t size, kern_return_t* err) {
    if (size < kMsgHeaderSize) {
        *err = MACH_SEND_MSG_TOO_SMALL;
        return std::nullopt;
    }
    std::vector<uint8_t> raw = t.vm().read_bytes(addr, size);
    auto h = *reinterpret_cast<const mach_msg_header*>(raw.data());
    auto& ipc = t.ipc();
    KMsg k;
    k.id = h.id;
    auto remote = ipc.copyin(h.remote_port, h.bits & 0xFF);
    if (!remote || !remote->port) {
        *err = MACH_SEND_INVALID_DEST;
        return std::nullopt;
    }
    k.remote = *remote;
    if (h.local_port) {
        auto local = ipc.copyin(h.local_port, (h.bits >> 8) & 0xFF);
        if (!local) {
            *err = MACH_SEND_INVALID_REPLY;
            return std::nullopt;
        }
        k.local = *local;
    }
    size_t off = kMsgHeaderSize;
    if (h.bits & MACH_MSGH_BITS_COMPLEX) {
        uint32_t n = size >= 28 ? load_le32(&raw[24]) : 0;
        off = 28;
        for (uint32_t i = 0; i < n; i++) {
            if (off + 12 > raw.size()) break;
            uint8_t type = raw[off + 11];
            Descriptor d;
            if (type == MACH_MSG_PORT_DESCRIPTOR) {
                uint32_t name = load_le32(&raw[off]);
                uint8_t disp = raw[off + 10];
                d.kind = Descriptor::Kind::Port;
                auto r = ipc.copyin(name, disp);
                d.right = r ? *r : PortRight{};
                off += kPortDescriptorSize;
            } else if (type == MACH_MSG_OOL_DESCRIPTOR || type == MACH_MSG_OOL_VOLATILE_DESCRIPTOR) {
                uint64_t a = load_le64(&raw[off]);
                bool dealloc = raw[off + 8];
                uint32_t sz = load_le32(&raw[off + 12]);
                d.kind = Descriptor::Kind::Ool;
                if (a && sz) d.data = t.vm().read_bytes(a, sz);
                if (dealloc && a && sz) t.vm().unmap(vm::trunc_page(a), vm::round_page(sz + (a & vm::kPageMask)));
                off += kOolDescriptorSize;
            } else {
                uint64_t a = load_le64(&raw[off]);
                bool dealloc = raw[off + 8];
                uint8_t disp = raw[off + 10];
                uint32_t cnt = load_le32(&raw[off + 12]);
                d.kind = Descriptor::Kind::OolPorts;
                d.ports_type = right_type_for(disp);
                for (uint32_t j = 0; j < cnt; j++) {
                    auto r = ipc.copyin(t.vm().r32(a + 4 * j), disp);
                    d.ports.push_back(r ? r->port : nullptr);
                }
                if (dealloc && a && cnt) t.vm().unmap(vm::trunc_page(a), vm::round_page(4 * cnt + (a & vm::kPageMask)));
                off += kOolDescriptorSize;
            }
            k.descs.push_back(std::move(d));
        }
    }
    if (off < raw.size()) k.body.assign(raw.begin() + long(off), raw.end());
    k.sender = {t.uid, t.gid, uint32_t(t.pid())};
    k.sender_task = &t;
    *err = KERN_SUCCESS;
    return k;
}

// Builds the received form of `m` in task `t` (inserting its rights).
static std::vector<uint8_t> copyout_message(Task& t, KMsg& m, const Port* dest) {
    auto& ipc = t.ipc();
    uint32_t reply_name = m.local ? ipc.insert(m.local.port, m.local.type) : 0;
    uint32_t bits = (m.local ? m.local.type : 0) |
                    ((m.remote.type == MACH_MSG_TYPE_PORT_SEND_ONCE ? MACH_MSG_TYPE_PORT_SEND_ONCE
                                                                   : MACH_MSG_TYPE_PORT_SEND) << 8);
    Writer body;
    if (!m.descs.empty()) {
        bits |= MACH_MSGH_BITS_COMPLEX;
        body.u32(uint32_t(m.descs.size()));
        for (auto& d : m.descs) {
            switch (d.kind) {
            case Descriptor::Kind::Port: {
                uint32_t name = d.right ? ipc.insert(d.right.port, d.right.type) : 0;
                // a null port keeps its declared disposition: MIG reply checks test it
                body.u32(name).u32(0).u16(0).u8(uint8_t(d.right.type)).u8(MACH_MSG_PORT_DESCRIPTOR);
                break;
            }
            case Descriptor::Kind::Ool: {
                uint64_t a = 0;
                if (!d.data.empty()) {
                    a = t.alloc(d.data.size());
                    t.vm().write(a, d.data.data(), d.data.size());
                }
                body.u64(a).u8(0).u8(1).u8(0).u8(MACH_MSG_OOL_DESCRIPTOR).u32(uint32_t(d.data.size()));
                break;
            }
            case Descriptor::Kind::OolPorts: {
                uint64_t a = 0;
                if (!d.ports.empty()) {
                    a = t.alloc(4 * d.ports.size());
                    for (size_t i = 0; i < d.ports.size(); i++)
                        t.vm().w32(a + 4 * i, d.ports[i] ? ipc.insert(d.ports[i], d.ports_type) : 0);
                }
                body.u64(a).u8(0).u8(1).u8(uint8_t(d.ports_type)).u8(MACH_MSG_OOL_PORTS_DESCRIPTOR)
                    .u32(uint32_t(d.ports.size()));
                break;
            }
            }
        }
    }
    body.bytes(m.body);
    Writer out;
    out.u32(bits).u32(uint32_t(kMsgHeaderSize + body.size())).u32(reply_name).u32(dest ? ipc.name_of(dest) : 0)
        .u32(0).i32(m.id);
    out.bytes(body.buf);
    return out.buf;
}

kern_return_t try_receive(Thread& th, uint32_t name, uint64_t buf, uint32_t buf_size, uint32_t option,
                          uint32_t* size) {
    Task& t = th.task();
    auto src = t.ipc().source(name);
    if (!src) return MACH_RCV_INVALID_NAME;
    Port* p = src.ready();
    if (!p) return -1;
    KMsg& m = p->queue.front();
    uint32_t tsize = trailer_size(option);
    uint32_t need = m.size() + tsize;
    *size = need;
    if (need > buf_size) {
        if (option & MACH_RCV_LARGE) {
            t.vm().w32(buf + 4, need);
            return MACH_RCV_TOO_LARGE;
        }
        KMsg dead = std::move(m);
        p->queue.pop_front();
        destroy_message(std::move(dead));
        return MACH_RCV_TOO_LARGE;
    }
    KMsg msg = std::move(m);
    p->queue.pop_front();
    uint32_t seqno = p->seqno++;
    auto out = copyout_message(t, msg, p);
    auto tr = make_trailer(option, seqno, msg.sender);
    out.insert(out.end(), tr.begin(), tr.end());
    t.vm().write(buf, out.data(), out.size());
    CHP_LOG(Msg, "{}: recv {} on {}", t.name(), msg.id, p->label());
    return KERN_SUCCESS;
}

void mach_msg_trap(Thread& th, bool overwrite) {
    Task& t = th.task();
    auto& g = th.state.gpr;
    uint64_t msg = g.rdi;
    uint32_t option = uint32_t(g.rsi);
    uint32_t send_size = uint32_t(g.rdx);
    uint32_t rcv_size = uint32_t(g.r10);
    uint32_t rcv_name = uint32_t(g.r8);
    uint32_t timeout = uint32_t(g.r9);
    uint64_t rcv_buf = msg;
    if (overwrite) {
        uint64_t rcv_msg = t.vm().r64(g.rsp + 16);              // 8th argument
        if (rcv_msg) rcv_buf = rcv_msg;
    }
    if (option & MACH_SEND_MSG) {
        kern_return_t err;
        auto k = copyin_message(t, msg, send_size, &err);
        if (!k) {
            g.rax = uint64_t(uint32_t(err));
            return;
        }
        CHP_LOG(Msg, "{}: send {} to {} reply={}{}", t.name(), k->id, k->remote.port->label(),
                k->local ? k->local.port->label() : "none", describe(*k));
        deliver(std::move(*k));
        if (t.exiting || th.run == Thread::State::Dead) return;
    }
    if (!(option & MACH_RCV_MSG)) {
        g.rax = KERN_SUCCESS;
        return;
    }
    uint32_t size = 0;
    kern_return_t r = try_receive(th, rcv_name, rcv_buf, rcv_size, option, &size);
    if (r != -1) {
        g.rax = uint64_t(uint32_t(r));
        return;
    }
    if ((option & MACH_RCV_TIMEOUT) && timeout == 0) {
        g.rax = MACH_RCV_TIMED_OUT;
        return;
    }
    Wait w;
    auto src = t.ipc().source(rcv_name);
    w.queues = {src.waitq()};
    if (option & MACH_RCV_TIMEOUT) w.deadline = t.kernel().now() + uint64_t(timeout) * 1000000;
    w.desc = std::format("mach_msg rcv {:#x}", rcv_name);
    w.cont = [rcv_name, rcv_buf, rcv_size, option](Thread& th2, WakeReason why) {
        uint32_t sz = 0;
        kern_return_t r2 = try_receive(th2, rcv_name, rcv_buf, rcv_size, option, &sz);
        if (r2 == -1) {
            if (why == WakeReason::TimedOut) {
                th2.state.gpr.rax = MACH_RCV_TIMED_OUT;
                return Resume::Done;
            }
            auto s2 = th2.task().ipc().source(rcv_name);
            if (!s2) {
                th2.state.gpr.rax = MACH_RCV_PORT_DIED;
                return Resume::Done;
            }
            th2.wait.queues = {s2.waitq()};
            return Resume::Again;
        }
        th2.state.gpr.rax = uint64_t(uint32_t(r2));
        return Resume::Done;
    };
    th.scheduler().block(th, std::move(w));
}

}  // namespace champagne::kernel::mach
