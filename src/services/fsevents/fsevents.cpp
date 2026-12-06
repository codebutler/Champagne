#include "services/fsevents/fsevents.h"

#include <algorithm>
#include <format>

#include "core/abi/mach.h"
#include "core/log.h"
#include "core/util/bytes.h"
#include "host/host.h"

namespace champagne::services {

using kernel::bsd::FsChange;
using kernel::mach::Descriptor;

namespace {

// The f2d ("to daemon") routines of CarbonCore's FSEvents client; replies
// are +100. The daemon answers with d2f's callback_rpc on each stream's
// own port.
enum : int32_t {
    kRegister = 66000, kFlush = 66001, kGetServerUuid = 66002, kGetCurrentEventId = 66003,
    kUnregister = 66006, kCallback = 67000,
};
constexpr uint32_t kCreateFlagNoDefer = 0x2;
constexpr uint64_t kSinceNow = ~0ull;

uint32_t le32(const uint8_t* p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; }
uint64_t le64(const uint8_t* p) { return uint64_t(le32(p)) | uint64_t(le32(p + 4)) << 32; }

bool under(const std::string& p, const std::string& dir) {
    if (dir == "/") return true;
    return p == dir || (p.size() > dir.size() && p.compare(0, dir.size(), dir) == 0 && p[dir.size()] == '/');
}

std::string parent(const std::string& p) {
    size_t s = p.find_last_of('/');
    return s == 0 || s == std::string::npos ? "/" : p.substr(0, s);
}

}  // namespace

FsEvents::FsEvents(kernel::Kernel& k) : Service(k, "fsevents") {
    // Event ids keep growing across sessions (clients may keep one): start
    // from the clock, in microseconds. The server's UUID is new each session,
    // so a client never takes ids from an earlier one as history we have.
    auto now = host::realtime();
    next_id_ = uint64_t(now.sec) * 1000000 + uint64_t(now.nsec) / 1000;
    uint64_t r = host::monotonic_ns() ^ (next_id_ * 0x9E3779B97F4A7C15ull);
    uuid_ = std::format("{:08X}-{:04X}-4{:03X}-8{:03X}-{:012X}", uint32_t(r >> 32), uint32_t(r >> 16) & 0xFFFF,
                        uint32_t(r) & 0xFFF, uint32_t(next_id_ >> 4) & 0xFFF, next_id_ & 0xFFFFFFFFFFFFull);
    watch_ = k.vfs().watch([this](const FsChange& c) { changed(c); });
}

FsEvents::~FsEvents() {
    k_.vfs().unwatch(watch_);
    for (auto& st : streams_)
        if (st->callout) k_.cancel(st->callout);
}

FsEvents::Stream* FsEvents::stream_for(const KMsg& m) {
    for (auto& st : streams_)
        if (m.remote.port == st->handle) return st.get();
    return nullptr;
}

// f2d_register_rpc: a port (the stream's callback port), the path offsets
// and the paths (NUL-terminated, one blob); then dev, the number of paths,
// both counts, latency (µs), the create flags and "since".
std::optional<KMsg> FsEvents::do_register(KMsg& m) {
    if (m.descs.size() != 3 || m.descs[0].kind != Descriptor::Kind::Port || args_size(m) < 36)
        return kernel::mach::mig_reply(m, -304);                    // MIG_BAD_ARGUMENTS
    const uint8_t* a = args(m);
    auto st = std::make_unique<Stream>();
    st->client = m.descs[0].right.port;
    st->pid = m.sender.pid;
    st->dev = int32_t(le32(a));
    uint32_t count = le32(a + 4);
    st->latency_ns = le64(a + 16) * 1000;
    st->flags = le32(a + 24);
    uint64_t since = le64(a + 28);
    if (st->dev) {
        for (auto& fs : k_.vfs().file_systems())
            if (fs.dev == st->dev) st->root = fs.mount_point == "/" ? "" : fs.mount_point;
    }
    const auto& offs = m.descs[1].data;
    const auto& blob = m.descs[2].data;
    for (uint32_t i = 0; i < count && 4 * (i + 1) <= offs.size(); i++) {
        uint32_t o = le32(&offs[4 * i]);
        if (o >= blob.size()) continue;
        std::string p(reinterpret_cast<const char*>(&blob[o]), strnlen(reinterpret_cast<const char*>(&blob[o]), blob.size() - o));
        if (st->dev) p = st->root + (p.empty() || p[0] != '/' ? "/" : "") + p;
        std::string g;
        if (k_.vfs().resolve(p.empty() ? "/" : p, "/", true, &g) == 0) p = g;
        while (p.size() > 1 && p.back() == '/') p.pop_back();
        st->paths.push_back(p);
    }
    st->handle = extra_port("fsevents-stream");
    PortRef h = st->handle;
    std::string what;
    for (auto& p : st->paths) what += " " + p;
    CHP_LOG(File, "[fsevents] pid {} watches{} (latency {} ms, flags {:#x})", st->pid, what, st->latency_ns / 1000000, st->flags);
    Stream& s = *st;
    streams_.push_back(std::move(st));
    if (since != kSinceNow && since != 0) {
        // History from before now: there is none to replay. Say so: rescan
        // each path, then history done.
        std::vector<std::string> paths;
        std::vector<uint32_t> flags;
        for (auto& p : s.paths) {
            paths.push_back(p);
            flags.push_back(kMustScanSubDirs);
        }
        paths.push_back(s.paths.empty() ? "/" : s.paths[0]);
        flags.push_back(kHistoryDone);
        send(s, paths, flags);
    }
    return kernel::mach::mig_reply_complex(m, {kernel::mach::port_desc(h, abi::MACH_MSG_TYPE_PORT_SEND)}, {});
}

void FsEvents::changed(const FsChange& c) {
    if (streams_.empty() || c.path.rfind("/dev/", 0) == 0) return;
    // 10.6's events name directories: the one each entry is in.
    std::string dirs[2] = {parent(c.path), c.from.empty() ? "" : parent(c.from)};
    for (auto& st : streams_)
        for (auto& d : dirs)
            if (!d.empty()) dirty(*st, d);
}

void FsEvents::dirty(Stream& st, const std::string& dir) {
    if (st.client->dead) return;
    bool watched = false;
    for (auto& p : st.paths) watched = watched || under(dir, p);
    if (!watched || !st.pending.insert(dir).second || st.callout) return;
    // After the stream's latency; at once with NoDefer when it has been quiet.
    uint64_t now = k_.now(), at = now + st.latency_ns;
    if ((st.flags & kCreateFlagNoDefer) && now >= st.last_sent + st.latency_ns) at = now;
    Stream* sp = &st;
    st.callout = k_.callout(at, [this, sp] {
        sp->callout = 0;
        flush(*sp);
    });
}

void FsEvents::flush(Stream& st) {
    if (st.pending.empty()) return;
    std::vector<std::string> paths;
    for (auto& d : st.pending) {
        std::string p = d;
        if (st.dev) p = p.size() > st.root.size() ? p.substr(st.root.size()) : "/";
        paths.push_back(p == "/" ? p : p + "/");
    }
    st.pending.clear();
    send(st, paths, std::vector<uint32_t>(paths.size(), 0));
}

// callback_rpc: the paths' offsets, the event flags (int32) and ids (int64)
// and the paths themselves, out of line; inline, the counts.
void FsEvents::send(Stream& st, const std::vector<std::string>& paths, const std::vector<uint32_t>& flags) {
    if (paths.empty() || st.client->dead) return;
    Writer offs, fl, ids, blob;
    for (size_t i = 0; i < paths.size(); i++) {
        offs.u32(uint32_t(blob.size()));
        blob.str(paths[i]).u8(0);
        fl.u32(flags[i]);
        ids.u64(++next_id_);
    }
    KMsg m;
    m.id = kCallback;
    m.remote = kernel::mach::PortRight{st.client, abi::MACH_MSG_TYPE_COPY_SEND};
    for (auto* w : {&offs, &fl, &ids, &blob}) {
        Descriptor d;
        d.kind = Descriptor::Kind::Ool;
        d.data = w->buf;
        m.descs.push_back(std::move(d));
    }
    uint32_t n = uint32_t(paths.size());
    Writer b;
    b.bytes(abi::kNdrRecord, 8).u32(n).u32(n).u32(n).u32(n).u32(uint32_t(blob.size()));
    m.body = std::move(b.buf);
    st.last_sent = k_.now();
    if (log::enabled(log::File)) {
        std::string list;
        for (auto& p : paths) list += " " + p;
        CHP_LOG(File, "[fsevents] to pid {}:{}", st.pid, list);
    }
    kernel::mach::deliver(std::move(m));
}

std::optional<KMsg> FsEvents::handle(KMsg& m) {
    std::erase_if(streams_, [this](const std::unique_ptr<Stream>& st) {
        if (!st->client->dead) return false;
        if (st->callout) k_.cancel(st->callout);
        return true;
    });
    switch (m.id) {
    case kRegister:
        return do_register(m);
    case kFlush: {
        if (Stream* st = stream_for(m)) {
            if (st->callout) k_.cancel(st->callout);
            st->callout = 0;
            flush(*st);
        }
        Writer w;
        w.u64(next_id_);
        return kernel::mach::mig_reply(m, 0, w.buf);
    }
    case kGetCurrentEventId: {
        Writer w;
        w.u64(next_id_);
        return kernel::mach::mig_reply(m, 0, w.buf);
    }
    case kGetServerUuid: {
        Writer w;
        w.bytes(reinterpret_cast<const uint8_t*>(uuid_.data()), 36);
        return kernel::mach::mig_reply(m, 0, w.buf);
    }
    case kUnregister: {
        std::erase_if(streams_, [&](const std::unique_ptr<Stream>& st) {
            if (m.remote.port != st->handle) return false;
            if (st->callout) k_.cancel(st->callout);
            return true;
        });
        return kernel::mach::mig_reply(m, 0);
    }
    default:
        // per-device history (get_last_event_for_device_before_time, purge):
        // there is none
        return unknown(m);
    }
}

}  // namespace champagne::services
