#include "services/launchd/bootstrap.h"

#include <cstdio>
#include <format>

#include "core/log.h"
#include "core/util/bytes.h"
#include "core/util/plist.h"
#include "host/host.h"
#include "kernel/bsd/vfs/vfs.h"
#include "kernel/task.h"

namespace champagne::services {

using namespace champagne::abi;
using kernel::mach::mig_reply;
using kernel::mach::mig_reply_complex;
using kernel::mach::port_desc;

namespace {

constexpr int32_t BOOTSTRAP_NOT_PRIVILEGED = 1100;
constexpr int32_t BOOTSTRAP_UNKNOWN_SERVICE = 1102;
constexpr const char* kDefaultDaemons = "com.apple.coreservicesd,com.apple.fontd,com.apple.FontWorker";

std::string name_arg(const KMsg& m) {
    return cstring_field(args(m), std::min<size_t>(128, args_size(m)));
}

}  // namespace

Bootstrap::Bootstrap(kernel::Kernel& k) : Service(k, "bootstrap") {
    std::string allowed = host::getenv("CHAMPAGNE_DAEMONS");
    if (allowed.empty()) allowed = kDefaultDaemons;
    size_t pos = 0;
    while (pos <= allowed.size()) {
        size_t e = allowed.find(',', pos);
        if (e == std::string::npos) e = allowed.size();
        if (e > pos) allowed_.insert(allowed.substr(pos, e - pos));
        pos = e + 1;
    }
    scan_jobs();
}

void Bootstrap::scan_jobs() {
    auto& vfs = k_.vfs();
    for (const char* dir : {"/System/Library/LaunchDaemons", "/System/Library/LaunchAgents", "/Library/LaunchDaemons",
                            "/Library/LaunchAgents"}) {
        std::vector<std::string> names;
        if (vfs.list(dir, &names) < 0) continue;
        bool agent = std::string_view(dir).ends_with("Agents");
        for (auto& n : names) {
            if (!n.ends_with(".plist")) continue;
            auto h = vfs.existing(std::string(dir) + "/" + n);
            std::vector<uint8_t> data;
            if (!h || host::fs::read_file(*h, &data) < 0) continue;
            auto pl = plist::parse(data);
            if (!pl || !pl->is_dict()) continue;
            Job job;
            job.agent = agent;
            const plist::Value* label = pl->get("Label");
            job.label = label && label->string() ? *label->string() : n;
            if (const plist::Value* pa = pl->get("ProgramArguments"); pa && pa->array())
                for (auto& a : *pa->array())
                    if (a.string()) job.argv.push_back(*a.string());
            if (const plist::Value* p = pl->get("Program"); p && p->string()) {
                if (job.argv.empty()) job.argv.push_back(*p->string());
                else job.argv[0] = *p->string();
            }
            if (job.argv.empty()) continue;
            const plist::Value* user = pl->get("UserName");
            job.uid = agent || (user && user->string() && *user->string() != "root") ? k_.config().uid : 0;
            if (const plist::Value* ms = pl->get("MachServices"); ms && ms->dict())
                for (auto& [svc, _] : *ms->dict()) job.names.push_back(svc);
            for (auto& svc : job.names) jobs_[svc] = job;
        }
    }
}

PortRef Bootstrap::launch(const std::string& name) {
    const Job& job = jobs_.at(name);
    if (!allowed_.count(job.label) || running_.count(job.label)) return nullptr;
    running_.insert(job.label);
    for (auto& svc : job.names)
        if (!registry_.count(svc)) registry_[svc] = std::make_shared<kernel::mach::Port>("svc:" + svc);
    std::string home = job.agent ? k_.config().home : "/var/root";
    std::vector<std::string> env = {"PATH=/usr/bin:/bin:/usr/sbin:/sbin", "HOME=" + home, "TMPDIR=/tmp/"};
    std::string cmd;
    for (auto& a : job.argv) cmd += (cmd.empty() ? "" : " ") + a;
    std::fprintf(stderr, "[launchd] starting %s: %s\n", job.label.c_str(), cmd.c_str());
    kernel::SpawnOptions o;
    o.name = job.label.substr(job.label.find_last_of('.') + 1);
    o.uid = job.uid;
    try {
        k_.spawn(job.argv[0], job.argv, env, o);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[launchd] %s: %s\n", job.label.c_str(), e.what());
        return nullptr;
    }
    return registry_[name];
}

std::optional<KMsg> Bootstrap::handle(KMsg& m) {
    switch (m.id) {
    case 404: {                                     // look_up2
        std::string name = name_arg(m);
        auto it = registry_.find(name);
        PortRef p = it != registry_.end() ? it->second : nullptr;
        if ((!p || p->dead) && jobs_.count(name))
            if (auto q = launch(name)) p = q;
        if (!p || p->dead) {
            if (misses_.insert(name).second) CHP_LOG(Boot, "look_up {}: unknown", name);
            return mig_reply(m, BOOTSTRAP_UNKNOWN_SERVICE);
        }
        CHP_LOG(Boot, "look_up {}: {}", name, p->label());
        return mig_reply_complex(m, {port_desc(p, MACH_MSG_TYPE_PORT_SEND)});
    }
    case 402: {                                     // check_in: the job takes the receive right
        std::string name = name_arg(m);
        auto& p = registry_[name];
        if (!p || p->receiver_task || p->receiver || p->dead) p = std::make_shared<kernel::mach::Port>("svc:" + name);
        CHP_LOG(Boot, "check_in {}", name);
        return mig_reply_complex(m, {port_desc(p, MACH_MSG_TYPE_PORT_RECEIVE)});
    }
    case 403: {                                     // register2
        std::string name = name_arg(m);
        registry_[name] = m.descs.empty() ? nullptr : m.descs[0].right.port;
        CHP_LOG(Boot, "register {}", name);
        return mig_reply(m, 0);
    }
    case 406:                                       // parent
    case 409:                                       // subset
    case 419:                                       // lookup_per_user_context
        return mig_reply_complex(m, {port_desc(port_, MACH_MSG_TYPE_PORT_SEND)});
    case 412:                                       // getsocket
        return mig_reply(m, 1, std::vector<uint8_t>(128));
    case 416: {                                     // swap_integer(inkey, outkey, inval) -> outval
        Writer w;
        w.i64(0);
        return mig_reply(m, 0, w.buf);
    }
    case 421:                                       // swap_complex
    case 408:                                       // info
        return mig_reply(m, 1);
    case 407:                                       // post_fork_ping
        return mig_reply(m, 0);
    case 418:                                       // log (simpleroutine)
        return std::nullopt;
    case 400:                                       // create_server
    case 410:                                       // create_service
        return mig_reply(m, BOOTSTRAP_NOT_PRIVILEGED);
    default:
        return unknown(m);
    }
}

}  // namespace champagne::services
