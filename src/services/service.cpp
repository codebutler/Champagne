#include "services/service.h"

#include <cstdio>

#include "core/log.h"

namespace champagne::services {

Service::Service(kernel::Kernel& k, std::string label) : k_(k), label_(std::move(label)) {
    port_ = std::make_shared<kernel::mach::Port>(label_);
    port_->receiver = this;
}

Service::~Service() {
    port_->receiver = nullptr;
    port_->dead = true;
    for (auto& p : extra_) {
        p->receiver = nullptr;
        p->dead = true;
    }
}

PortRef Service::extra_port(const std::string& label) {
    auto p = std::make_shared<kernel::mach::Port>(label);
    p->receiver = this;
    extra_.push_back(p);
    return p;
}

void Service::receive(KMsg&& m) {
    std::optional<KMsg> r;
    try {
        r = handle(m);
    } catch (const std::exception& e) {
        CHP_WARN("[{}] message {}: {}", label_, m.id, e.what());
        if (m.local) r = kernel::mach::mig_reply(m, abi::MIG_BAD_ARGUMENTS);
    }
    if (r && r->remote) kernel::mach::deliver(std::move(*r));
}

std::optional<KMsg> Service::unknown(const KMsg& m) {
    CHP_WARN("[{}] unhandled message id {} ({} bytes inline, {} descriptors)", label_, m.id, m.body.size(),
             m.descs.size());
    if (!m.local) return std::nullopt;
    return kernel::mach::mig_reply(m, abi::MIG_BAD_ID);
}

}  // namespace champagne::services
