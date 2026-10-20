// launchd's bootstrap namespace (protocol_vproc, MIG subsystem 400).
//
// A name resolves to, in order: a port registered by a host service; a port
// a guest task checked in or registered; or, as launchd does, a port created
// on demand for a job in the 10.6 LaunchDaemons/LaunchAgents plists, whose
// program then starts as a new task and checks the port in. Only allowed
// jobs start (CHAMPAGNE_DAEMONS overrides the list); other names fail with
// BOOTSTRAP_UNKNOWN_SERVICE, which most clients tolerate.
#pragma once

#include <map>
#include <set>
#include <string>
#include <vector>

#include "services/service.h"

namespace champagne::services {

class Bootstrap final : public Service {
public:
    explicit Bootstrap(kernel::Kernel& k);
    void register_name(const std::string& name, PortRef port) { registry_[name] = std::move(port); }

protected:
    std::optional<KMsg> handle(KMsg& m) override;

private:
    struct Job {
        std::string label;
        std::vector<std::string> argv;
        std::vector<std::string> names;
        uint32_t uid;
        bool agent;
    };
    void scan_jobs();
    PortRef launch(const std::string& name);

    std::map<std::string, PortRef> registry_;
    std::map<std::string, Job> jobs_;           // by service name
    std::set<std::string> running_, misses_, allowed_;
};

}  // namespace champagne::services
