// Host-side daemons. A Service owns one port and answers its messages; it
// uses only the kernel's public interface (ports, messages, tasks).
#pragma once

#include <optional>
#include <string>

#include "kernel/kernel.h"
#include "kernel/mach/port.h"

namespace champagne::services {

using kernel::mach::KMsg;
using kernel::mach::PortRef;

class Service : public kernel::mach::Receiver {
public:
    Service(kernel::Kernel& k, std::string label);
    ~Service() override;
    Service(const Service&) = delete;

    const PortRef& port() const { return port_; }
    const std::string& label() const { return label_; }
    kernel::Kernel& kernel() const { return k_; }

    void receive(KMsg&& m) override;

protected:
    // Returns the reply to deliver (if any).
    virtual std::optional<KMsg> handle(KMsg& m) = 0;
    // MIG_BAD_ID for routines nobody implemented.
    std::optional<KMsg> unknown(const KMsg& m);
    // Makes another port whose messages come here too.
    PortRef extra_port(const std::string& label);

    kernel::Kernel& k_;
    PortRef port_;
    std::string label_;
    std::vector<PortRef> extra_;
};

// The body of a request after its NDR record (MIG arguments).
inline const uint8_t* args(const KMsg& m) { return m.body.size() >= 8 ? m.body.data() + 8 : m.body.data(); }
inline size_t args_size(const KMsg& m) { return m.body.size() >= 8 ? m.body.size() - 8 : 0; }

}  // namespace champagne::services
