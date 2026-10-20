#include "kernel/mach/ipc_space.h"

#include <vector>

namespace champagne::kernel::mach {

using namespace champagne::abi;

IpcSpace::~IpcSpace() { destroy_all(); }

uint32_t IpcSpace::new_name() {
    for (;;) {
        uint32_t n = (next_++ << 8) | 3;
        if (n && n != MACH_PORT_DEAD && !names_.count(n)) return n;
    }
}

uint32_t IpcSpace::insert(const PortRef& p, uint32_t type, uint32_t want_name) {
    if (!p) return MACH_PORT_NULL;
    uint32_t name = want_name;
    if (!name) {
        auto it = byport_.find(p.get());
        name = it != byport_.end() ? it->second : 0;
    }
    if (!name || !names_.count(name)) {
        if (!name) name = new_name();
        Entry e;
        e.port = p;
        names_[name] = std::move(e);
        byport_[p.get()] = name;
    }
    Entry& e = names_[name];
    if (type == MACH_MSG_TYPE_PORT_RECEIVE) {
        e.recv = true;
        p->receiver_task = owner_;
        p->dead = false;
    } else if (type == MACH_MSG_TYPE_PORT_SEND) {
        e.srefs++;
    } else {
        e.sorefs++;
    }
    return name;
}

std::optional<PortRight> IpcSpace::copyin(uint32_t name, uint32_t disp) {
    if (name == MACH_PORT_NULL || name == MACH_PORT_DEAD) return PortRight{};
    auto it = names_.find(name);
    if (it == names_.end() || it->second.pset || !it->second.port) return std::nullopt;
    Entry& e = it->second;
    PortRef p = e.port;
    switch (disp) {
    case MACH_MSG_TYPE_COPY_SEND:
        if (!e.srefs) return std::nullopt;
        return PortRight{p, MACH_MSG_TYPE_PORT_SEND};
    case MACH_MSG_TYPE_MOVE_SEND:
        if (!e.srefs) return std::nullopt;
        e.srefs--;
        drop_if_empty(name);
        return PortRight{p, MACH_MSG_TYPE_PORT_SEND};
    case MACH_MSG_TYPE_MAKE_SEND:
        if (!e.recv) return std::nullopt;
        return PortRight{p, MACH_MSG_TYPE_PORT_SEND};
    case MACH_MSG_TYPE_MAKE_SEND_ONCE:
        if (!e.recv) return std::nullopt;
        return PortRight{p, MACH_MSG_TYPE_PORT_SEND_ONCE};
    case MACH_MSG_TYPE_MOVE_SEND_ONCE:
        if (!e.sorefs) return std::nullopt;
        e.sorefs--;
        drop_if_empty(name);
        return PortRight{p, MACH_MSG_TYPE_PORT_SEND_ONCE};
    case MACH_MSG_TYPE_MOVE_RECEIVE:
        if (!e.recv) return std::nullopt;
        e.recv = false;
        p->leave_all_sets();
        p->receiver_task = nullptr;
        drop_if_empty(name);
        return PortRight{p, MACH_MSG_TYPE_PORT_RECEIVE};
    default:
        return std::nullopt;
    }
}

Entry* IpcSpace::lookup(uint32_t name) {
    auto it = names_.find(name);
    return it == names_.end() ? nullptr : &it->second;
}

uint32_t IpcSpace::name_of(const Port* p) const {
    auto it = byport_.find(p);
    return it == byport_.end() ? 0 : it->second;
}

uint32_t IpcSpace::new_receive(PortRef* out, const std::string& label) {
    auto p = std::make_shared<Port>(label);
    if (out) *out = p;
    return insert(p, MACH_MSG_TYPE_PORT_RECEIVE);
}

uint32_t IpcSpace::new_port_set() {
    uint32_t n = new_name();
    Entry e;
    e.pset = std::make_shared<PortSet>();
    names_[n] = std::move(e);
    return n;
}

uint32_t IpcSpace::new_dead_name() {
    uint32_t n = new_name();
    Entry e;
    e.dead_name = true;
    e.srefs = 1;
    names_[n] = std::move(e);
    return n;
}

void IpcSpace::drop_if_empty(uint32_t name) {
    auto it = names_.find(name);
    if (it != names_.end() && it->second.empty()) erase(name);
}

void IpcSpace::erase(uint32_t name) {
    auto it = names_.find(name);
    if (it == names_.end()) return;
    if (it->second.port) {
        auto b = byport_.find(it->second.port.get());
        if (b != byport_.end() && b->second == name) byport_.erase(b);
    }
    names_.erase(it);
}

void IpcSpace::rename(uint32_t from, uint32_t to) {
    auto it = names_.find(from);
    if (it == names_.end()) return;
    Entry e = std::move(it->second);
    names_.erase(it);
    if (e.port) byport_[e.port.get()] = to;
    names_[to] = std::move(e);
}

Port* IpcSpace::Source::ready() const {
    if (set) return set->ready();
    return port && !port->queue.empty() ? port : nullptr;
}

WaitQueue* IpcSpace::Source::waitq() const { return set ? &set->waitq : port ? &port->waitq : nullptr; }

IpcSpace::Source IpcSpace::source(uint32_t name) {
    Source s;
    auto it = names_.find(name);
    if (it == names_.end()) return s;
    if (it->second.pset) s.set = it->second.pset.get();
    else if (it->second.recv) s.port = it->second.port.get();
    return s;
}

void IpcSpace::destroy_all() {
    // Receive rights die (queued messages are destroyed, which notifies their
    // reply ports); then outstanding send-once rights fire.
    std::vector<PortRef> sendonce;
    auto names = std::move(names_);
    names_.clear();
    byport_.clear();
    for (auto& [n, e] : names) {
        if (e.recv && e.port && e.port->receiver_task == owner_) e.port->destroy();
    }
    for (auto& [n, e] : names)
        for (uint32_t i = 0; i < e.sorefs; i++)
            if (e.port && !e.port->dead) sendonce.push_back(e.port);
    for (auto& p : sendonce) {
        KMsg m;
        m.id = MACH_NOTIFY_SEND_ONCE;
        m.remote = PortRight{p, MACH_MSG_TYPE_PORT_SEND_ONCE};
        m.body.assign(std::begin(kNdrRecord), std::end(kNdrRecord));
        deliver(std::move(m));
    }
}

}  // namespace champagne::kernel::mach
