// launchd's bootstrap namespace (protocol_vproc, MIG subsystem 400).
//
// A name resolves to, in order: a port registered by a host service; a port
// a guest task checked in or registered; or, as launchd does, a port created
// on demand for a job in the 10.6 LaunchDaemons/LaunchAgents plists, whose
// program then starts as a new task and checks the port in. Only allowed
// jobs start (CHAMPAGNE_DAEMONS overrides the list); other names fail with
// BOOTSTRAP_UNKNOWN_SERVICE, which most clients tolerate. spawn starts
// applications for LaunchServices.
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
    // Lets a job start that does not by default.
    void allow(const std::string& label) { allowed_.insert(label); }
    // Leaves task `pid`'s look-ups of `name` without an answer until let_go.
    void hold(int pid, const std::string& name) { held_[pid].name = name; }
    void let_go(int pid);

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
    std::optional<KMsg> spawn(KMsg& m);
    std::optional<KMsg> wait(KMsg& m);
    std::optional<KMsg> kickstart(KMsg& m);
    void job_exited(int pid, int status);

    struct Spawned {
        int pid;
        bool exited;
        int status;
        std::vector<KMsg> waiters;
        std::string label;
    };
    std::map<const kernel::mach::Port*, Spawned> jobs_by_observer_;

    struct Held {
        std::string name;
        std::vector<KMsg> asked;
    };
    std::map<int, Held> held_;                  // by pid
    std::map<int, std::vector<std::string>> launched_;  // the service names of the jobs that run, by pid

    std::map<std::string, PortRef> registry_;
    std::map<std::string, Job> jobs_;           // by service name
    std::map<std::string, Job> labels_;         // by label
    std::set<std::string> running_, misses_, allowed_;
};

}  // namespace champagne::services
