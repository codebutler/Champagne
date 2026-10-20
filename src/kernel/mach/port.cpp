#include "kernel/mach/port.h"

#include <algorithm>

#include "core/log.h"
#include "core/util/bytes.h"
#include "kernel/mach/mig/mig.h"

namespace champagne::kernel::mach {
namespace {
uint64_t g_next_id = 1;
}

uint32_t KMsg::size() const {
    uint32_t n = abi::kMsgHeaderSize + uint32_t(body.size());
    if (!descs.empty()) {
        n += 4;
        for (auto& d : descs) n += d.kind == Descriptor::Kind::Port ? abi::kPortDescriptorSize : abi::kOolDescriptorSize;
    }
    return n;
}

Port::Port(std::string label) : id_(g_next_id++), label_(std::move(label)) {}

Port::~Port() { leave_all_sets(); }

void Port::enqueue(KMsg&& m) {
    m.sender_task = nullptr;
    queue.push_back(std::move(m));
    waitq.wake_all();
    for (PortSet* s : sets) s->waitq.wake_all();
}

void Port::leave_all_sets() {
    for (PortSet* s : sets) std::erase(s->members, this);
    sets.clear();
}

void Port::destroy() {
    dead = true;
    receiver_task = nullptr;
    auto q = std::move(queue);
    queue.clear();
    for (auto& m : q) destroy_message(std::move(m));
    leave_all_sets();
    waitq.wake_all();
}

PortSet::PortSet() : id_(g_next_id++) {}

PortSet::~PortSet() {
    for (Port* p : members) std::erase(p->sets, this);
}

Port* PortSet::ready() const {
    for (Port* p : members)
        if (!p->queue.empty()) return p;
    return nullptr;
}

void PortSet::add(Port* p) {
    if (std::find(members.begin(), members.end(), p) != members.end()) return;
    members.push_back(p);
    p->sets.push_back(this);
    if (!p->queue.empty()) waitq.wake_all();
}

void PortSet::remove(Port* p) {
    std::erase(members, p);
    std::erase(p->sets, this);
}

void destroy_message(KMsg&& m) {
    auto notify = [](const PortRight& r) {
        if (r && r.type == abi::MACH_MSG_TYPE_PORT_SEND_ONCE && !r.port->dead) {
            KMsg n;
            n.id = abi::MACH_NOTIFY_SEND_ONCE;
            n.remote = PortRight{r.port, abi::MACH_MSG_TYPE_PORT_SEND_ONCE};
            n.body.assign(std::begin(abi::kNdrRecord), std::end(abi::kNdrRecord));
            deliver(std::move(n));
        }
    };
    notify(m.local);
    for (auto& d : m.descs)
        if (d.kind == Descriptor::Kind::Port) notify(d.right);
}

void deliver(KMsg&& m) {
    Port* p = m.remote.port.get();
    if (!p) return;
    if (p->is_kobject() && !std::holds_alternative<std::shared_ptr<MkTimer>>(p->kobj)) {
        mig::serve(std::move(m));
        return;
    }
    if (p->receiver) {
        p->receiver->receive(std::move(m));
        return;
    }
    if (p->dead) {
        destroy_message(std::move(m));
        return;
    }
    p->enqueue(std::move(m));
}

KMsg mig_reply(const KMsg& req, int32_t ret, const std::vector<uint8_t>& payload) {
    KMsg r;
    r.id = req.id + 100;
    r.remote = req.local;
    Writer w;
    w.bytes(abi::kNdrRecord, 8).i32(ret).bytes(payload);
    r.body = std::move(w.buf);
    return r;
}

KMsg mig_reply_complex(const KMsg& req, std::vector<Descriptor> descs, const std::vector<uint8_t>& payload) {
    KMsg r;
    r.id = req.id + 100;
    r.remote = req.local;
    r.descs = std::move(descs);
    if (!payload.empty()) {
        Writer w;
        w.bytes(abi::kNdrRecord, 8).bytes(payload);
        r.body = std::move(w.buf);
    }
    return r;
}

Descriptor port_desc(PortRef p, uint32_t type) {
    Descriptor d;
    d.kind = Descriptor::Kind::Port;
    d.right = PortRight{std::move(p), type};
    return d;
}

}  // namespace champagne::kernel::mach
