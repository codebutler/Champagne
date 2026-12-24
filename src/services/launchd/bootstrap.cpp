#include "services/launchd/bootstrap.h"

#include <algorithm>
#include <cstdio>
#include <format>
#include <utility>

#include "core/log.h"
#include "core/abi/errno.h"
#include "core/util/bytes.h"
#include "core/util/plist.h"
#include "host/host.h"
#include "kernel/bsd/vfs/vfs.h"
#include "kernel/task.h"
#include "kernel/thread.h"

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

// launch_data_pack's wire format: each node is {u64 type, u64 a, u64 b} in
// host order; a string's bytes (with the NUL, padded to 8) follow its node;
// an array or dictionary has b = count, then count pointer slots, then its
// children packed in order (a dictionary alternates keys and values).
struct LaunchData {
    enum Type : uint64_t { Dict = 1, Array = 2, Fd = 3, Integer = 4, Real = 5, Bool = 6, String = 7, Opaque = 8 };
    uint64_t type = 0;
    int64_t number = 0;
    std::string string;
    std::vector<LaunchData> items;               // array items, or dictionary key, value, key, value...

    const LaunchData* get(const std::string& key) const {
        if (type != Dict) return nullptr;
        for (size_t i = 0; i + 1 < items.size(); i += 2)
            if (items[i].string == key) return &items[i + 1];
        return nullptr;
    }
};

size_t unpack(const uint8_t* p, size_t n, LaunchData* out, int depth = 0) {
    if (n < 24 || depth > 32) return 0;
    out->type = load_le64(p);
    uint64_t a = load_le64(p + 8), b = load_le64(p + 16);
    size_t used = 24;
    switch (out->type) {
    case LaunchData::Integer:
    case LaunchData::Bool:
    case LaunchData::Fd:
        out->number = int64_t(a);
        break;
    case LaunchData::String:
    case LaunchData::Opaque: {
        size_t len = out->type == LaunchData::String ? b + 1 : b;
        if (len > n - used) return 0;
        out->string.assign(reinterpret_cast<const char*>(p + used), out->type == LaunchData::String ? b : len);
        used += (len + 7) & ~size_t(7);
        break;
    }
    case LaunchData::Dict:
    case LaunchData::Array: {
        if (b > 4096 || b * 8 > n - used) return 0;
        used += b * 8;
        for (uint64_t i = 0; i < b; i++) {
            LaunchData child;
            size_t k = unpack(p + used, n - used, &child, depth + 1);
            if (!k) return 0;
            out->items.push_back(std::move(child));
            used += k;
        }
        break;
    }
    default:
        break;
    }
    return used;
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
    k.add_exit_observer([this](kernel::Task& t, int status) { job_exited(t.pid(), status); });
    k.add_poller([this] { return look_after_jobs(); });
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
            std::vector<uint8_t> data;
            if (vfs.read_file(std::string(dir) + "/" + n, &data) < 0) continue;
            auto pl = plist::parse(data);
            if (!pl || !pl->is_dict()) {
                CHP_WARN("[launchd] {}/{}: not a property list", dir, n);
                continue;
            }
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
            labels_[job.label] = job;
        }
    }
}

PortRef Bootstrap::launch(const std::string& name) {
    const Job& job = jobs_.at(name);
    if (!allowed_.count(job.label) || running_.count(job.label)) {
        CHP_LOG(Boot, "launch {}: job {} {}", name, job.label, allowed_.count(job.label) ? "already running" : "not allowed (CHAMPAGNE_DAEMONS)");
        return nullptr;
    }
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
        const int pid = k_.spawn(job.argv[0], job.argv, env, o)->pid();
        const auto patience = patience_.find(job.label);
        launched_[pid] = {.label = job.label, .names = job.names, .patience = patience == patience_.end() ? 0 : patience->second};
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[launchd] %s: %s\n", job.label.c_str(), e.what());
        return nullptr;
    }
    return registry_[name];
}

// spawn_via_launchd: LaunchServices starts applications this way. The job
// runs as a new task with the caller's environment plus its own variables;
// it keeps the session alive. The reply carries an observer port the caller
// can wait on.
std::optional<KMsg> Bootstrap::spawn(KMsg& m) {
    LaunchData job;
    if (m.descs.empty() || m.descs[0].kind != kernel::mach::Descriptor::Kind::Ool ||
        !unpack(m.descs[0].data.data(), m.descs[0].data.size(), &job) || job.type != LaunchData::Dict) {
        std::string hex;
        if (!m.descs.empty())
            for (size_t i = 0; i < std::min<size_t>(m.descs[0].data.size(), 96); i++)
                hex += std::format("{:02x}", m.descs[0].data[i]);
        CHP_WARN("[launchd] spawn: can't decode the job ({} descriptors): {}", m.descs.size(), hex);
        return mig_reply(m, kEINVAL);
    }
    std::vector<std::string> argv;
    if (const LaunchData* pa = job.get("ProgramArguments"))
        for (auto& a : pa->items) argv.push_back(a.string);
    std::string program = argv.empty() ? "" : argv[0];
    if (const LaunchData* p = job.get("Program")) program = p->string;
    if (program.empty()) return mig_reply(m, kEINVAL);
    if (argv.empty()) argv.push_back(program);
    const LaunchData* label = job.get("Label");
    if (log::enabled(log::Boot)) {
        std::string keys;
        for (size_t i = 0; i + 1 < job.items.size(); i += 2)
            keys += job.items[i].string + (job.items[i + 1].type == LaunchData::String ? "=" + job.items[i + 1].string : job.items[i + 1].type == LaunchData::Integer || job.items[i + 1].type == LaunchData::Bool ? "=" + std::to_string(job.items[i + 1].number) : "") + " ";
        CHP_LOG(Boot, "spawn job: {}", keys);
    }

    kernel::Task* caller = nullptr;
    for (auto& t : k_.tasks())
        if (uint32_t(t->pid()) == m.sender.pid) caller = t.get();
    std::vector<std::string> env = caller ? caller->env : std::vector<std::string>{};
    if (const LaunchData* ev = job.get("EnvironmentVariables"))
        for (size_t i = 0; i + 1 < ev->items.size(); i += 2) {
            std::string key = ev->items[i].string + "=";
            std::erase_if(env, [&](const std::string& e) { return e.starts_with(key); });
            env.push_back(key + ev->items[i + 1].string);
        }

    std::fprintf(stderr, "[launchd] spawning %s: %s\n", label ? label->string.c_str() : "?", program.c_str());
    kernel::SpawnOptions o;
    o.uid = m.sender.uid;
    kernel::Task* t = nullptr;
    try {
        t = k_.spawn(program, argv, env, o);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[launchd] spawn %s: %s\n", program.c_str(), e.what());
        return mig_reply(m, kENOENT);
    }
    t->keeps_session = true;
    // LaunchServices registers the application first, then uncorks it
    const LaunchData* corked = job.get("WaitForDebugger");
    if (corked && corked->number) t->suspend_count++;
    PortRef observer = extra_port("job:" + t->name());
    jobs_by_observer_[observer.get()] = Spawned{t->pid(), false, 0, {}, label ? label->string : ""};
    Writer w;
    w.i32(t->pid());
    return mig_reply_complex(m, {port_desc(observer, MACH_MSG_TYPE_PORT_SEND)}, w.buf);
}

// kickstart: start a job from the LaunchAgents/LaunchDaemons plists by its
// label (LaunchServices starts the Finder this way).
std::optional<KMsg> Bootstrap::kickstart(KMsg& m) {
    std::string label = name_arg(m);
    auto it = labels_.find(label);
    if (it == labels_.end()) {
        CHP_LOG(Boot, "kickstart {}: no such job", label);
        return mig_reply(m, BOOTSTRAP_UNKNOWN_SERVICE);
    }
    const Job& job = it->second;
    for (auto& [port, s] : jobs_by_observer_)
        if (s.label == label && !s.exited) return mig_reply(m, kEEXIST);   // already running
    std::string home = job.agent ? k_.config().home : "/var/root";
    std::vector<std::string> env = {"PATH=/usr/bin:/bin:/usr/sbin:/sbin", "HOME=" + home, "TMPDIR=/tmp/"};
    for (auto& t : k_.tasks())
        if (uint32_t(t->pid()) == m.sender.pid) env = t->env;
    std::fprintf(stderr, "[launchd] kickstarting %s: %s\n", label.c_str(), job.argv[0].c_str());
    kernel::SpawnOptions o;
    o.uid = job.uid;
    kernel::Task* t = nullptr;
    try {
        t = k_.spawn(job.argv[0], job.argv, env, o);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[launchd] kickstart %s: %s\n", label.c_str(), e.what());
        return mig_reply(m, kENOENT);
    }
    t->keeps_session = true;
    PortRef observer = extra_port("job:" + label);
    jobs_by_observer_[observer.get()] = Spawned{t->pid(), false, 0, {}, label};
    Writer w;
    w.i32(t->pid());
    return mig_reply_complex(m, {port_desc(t->task_port(), MACH_MSG_TYPE_PORT_SEND),
                                 port_desc(observer, MACH_MSG_TYPE_PORT_SEND)}, w.buf);
}

std::optional<KMsg> Bootstrap::wait(KMsg& m) {
    auto it = jobs_by_observer_.find(m.remote.port.get());
    if (it == jobs_by_observer_.end()) return mig_reply(m, kESRCH);
    Spawned& s = it->second;
    if (!s.exited) {
        s.waiters.push_back(std::move(m));          // answered when the job exits
        return std::nullopt;
    }
    Writer w;
    w.i32(s.status);
    return mig_reply(m, 0, w.buf);
}

void Bootstrap::job_exited(int pid, int status) {
    held_.erase(pid);
    // Whoever waits for a job that ended before it took its ports hears of it.
    if (auto it = launched_.find(pid); it != launched_.end()) {
        const auto names = std::move(it->second.names);
        launched_.erase(it);
        for (auto& name : names) {
            const PortRef p = registry_[name];
            if (p && !p->dead && !p->receiver_task && !p->receiver) p->destroy();
        }
    }
    for (auto& [port, s] : jobs_by_observer_) {
        if (s.pid != pid || s.exited) continue;
        s.exited = true;
        s.status = status;
        for (auto& req : s.waiters) {
            Writer w;
            w.i32(status);
            kernel::mach::deliver(mig_reply(req, 0, w.buf));
        }
        s.waiters.clear();
    }
}

// Ends the jobs that do not attend to their services. True while one may be
// such a job.
bool Bootstrap::look_after_jobs() {
    const uint64_t now = host::monotonic_ns();
    // The host may have stood still, and the job with it.
    const uint64_t passed = std::min<uint64_t>(now - std::exchange(looked_at_, now), 100'000'000);
    std::vector<int> hung;
    bool any = false;
    for (auto& [pid, job] : launched_) {
        if (!job.patience) continue;
        uint32_t taken = 0;
        bool neglects = false;
        for (auto& name : job.names) {
            const PortRef p = registry_[name];
            if (!p || p->dead) continue;
            const bool attends = p->waitq.has_waiters() ||
                                 std::any_of(p->sets.begin(), p->sets.end(), [](auto* s) { return s->waitq.has_waiters(); });
            job.attended |= attends;
            taken += p->seqno;
            neglects |= !p->queue.empty() || (job.attended && !attends);
        }
        uint64_t ran = 0;
        bool can_run = false;
        if (const kernel::Task* t = k_.find_task(pid))
            for (const auto& thread : t->threads) {
                ran += thread->cpu_ns;
                can_run |= thread->run == kernel::Thread::State::Runnable;
            }
        if (!neglects || taken != job.taken) job.neglected = 0;
        else job.neglected += (ran > job.ran ? ran - job.ran : 0) + (can_run ? 0 : passed / 3);
        job.taken = taken;
        job.ran = ran;
        any |= neglects;
        if (job.neglected > job.patience * (taken ? 1 : 2)) hung.push_back(pid);
    }
    for (int pid : hung) {
        std::fprintf(stderr, "[launchd] %s does not answer: ended\n", launched_[pid].label.c_str());
        // Its ports and the replies it owed end with it.
        if (kernel::Task* t = k_.find_task(pid)) k_.task_exit(*t, 128 + 9);
    }
    return any;
}

void Bootstrap::let_go(int pid) {
    auto it = held_.find(pid);
    if (it == held_.end()) return;
    std::vector<KMsg> asked = std::move(it->second.asked);
    held_.erase(it);
    for (KMsg& m : asked) receive(std::move(m));
}

std::optional<KMsg> Bootstrap::handle(KMsg& m) {
    switch (m.id) {
    case 404: {                                     // look_up2
        std::string name = name_arg(m);
        if (auto h = held_.find(int(m.sender.pid)); h != held_.end() && h->second.name == name) {
            h->second.asked.push_back(std::move(m));
            return std::nullopt;
        }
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
    case 418:                                       // lookup_per_user_context
        return mig_reply_complex(m, {port_desc(port_, MACH_MSG_TYPE_PORT_SEND)});
    case 423:                                       // kickstart(label, flags) -> name port, observer port, pid
        return kickstart(m);
    case 412:                                       // getsocket
        return mig_reply(m, 1, std::vector<uint8_t>(128));
    case 416: {                                     // swap_integer(inkey, outkey, inval) -> outval
        Writer w;
        w.i64(0);
        return mig_reply(m, 0, w.buf);
    }
    case 420:                                       // swap_complex
    case 421:                                       // log_drain
    case 408:                                       // info
        return mig_reply(m, 1);
    case 407:                                       // post_fork_ping
        return mig_reply(m, 0);
    case 417:                                       // log (simpleroutine)
        return std::nullopt;
    case 413:                                       // spawn(OOL job, asport) -> observer port, pid
        return spawn(m);
    case 414:                                       // wait (on an observer port) -> status
        return wait(m);
    case 415: {                                     // uncork_fork (on an observer port): start the corked job
        auto it = jobs_by_observer_.find(m.remote.port.get());
        if (it == jobs_by_observer_.end()) return mig_reply(m, kESRCH);
        for (auto& t : k_.tasks())
            if (t->pid() == it->second.pid && t->suspend_count > 0) t->suspend_count--;
        return mig_reply(m, 0);
    }
    case 400:                                       // create_server
    case 410:                                       // setup_shmem
        return mig_reply(m, BOOTSTRAP_NOT_PRIVILEGED);
    default:
        return unknown(m);
    }
}

}  // namespace champagne::services
