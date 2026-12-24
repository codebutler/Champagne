#include "services/windowserver/windowserver.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <format>
#include <regex>

#include "core/log.h"
#include "core/util/bytes.h"
#include "host/host.h"
#include "kernel/task.h"
#include "kernel/thread.h"
#include "kernel/vm/address_space.h"
#include "services/windowserver/events.h"

namespace champagne::services::ws {

using namespace champagne::abi;
using kernel::mach::Descriptor;
using kernel::mach::mig_reply;
using kernel::mach::mig_reply_complex;
using kernel::mach::port_desc;
using kernel::mach::PortRight;

namespace {

struct CgsRoutine {
    int32_t id;
    const char* name;
    bool simple;
    uint32_t reply_size;        // 0: no reply, or a variable-size one
    bool complex;
    const char* descs;          // p port, o out-of-line memory, P out-of-line ports
};

constexpr CgsRoutine kCgsRoutines[] = {
#include "gen/cgs_routines.inc"
};

constexpr uint32_t kCGMajor = 545, kCGMinor = 0;
constexpr uint32_t kAllegianceI386 = 0x69333836;    // anything but 'ppc ' means "no byte swapping"
constexpr int32_t kCGErrorFailure = 1000;
constexpr uint32_t kDepth = 4;                      // x,R,G,B in memory (0x1004 would be B,G,R,x)
constexpr uint32_t kDisplayId = 0x04272A40;
constexpr size_t kPage = 0x1000;
constexpr size_t SB_VALID = 0x3B4, SB_CURSOR = 0x3B8;     // scoreboard offsets, 10.6
constexpr size_t INFO_SHAPE = 0x100, INFO_VIS = 0x140;

const CgsRoutine* routine(int32_t id) {
    auto it = std::lower_bound(std::begin(kCgsRoutines), std::end(kCgsRoutines), id,
                               [](const CgsRoutine& r, int32_t v) { return r.id < v; });
    return it != std::end(kCgsRoutines) && it->id == id ? &*it : nullptr;
}

// A one-rectangle CGS region: bands {y, nWords, x0, x1, ...} ending in 0x7fffffff.
std::vector<int32_t> rect_region(int x0, int y0, int x1, int y1) {
    return {INT32_MIN, 2, y0, 4, x0, x1, y1, 2, 0x7FFFFFFF};
}

void region_bounds(const std::vector<int32_t>& r, int* x0, int* y0, int* x1, int* y1) {
    std::vector<int32_t> xs, ys;
    size_t i = 0;
    while (i + 1 < r.size()) {
        int32_t y = r[i], n = r[i + 1];
        if (y == 0x7FFFFFFF || n < 2) break;
        if (y != INT32_MIN) ys.push_back(y);
        for (size_t j = i + 2; j < i + size_t(n) && j < r.size(); j++) xs.push_back(r[j]);
        i += size_t(n);
    }
    if (xs.empty() || ys.empty()) {
        *x0 = *y0 = *x1 = *y1 = 0;
        return;
    }
    *x0 = *std::min_element(xs.begin(), xs.end());
    *x1 = *std::max_element(xs.begin(), xs.end());
    *y0 = *std::min_element(ys.begin(), ys.end());
    *y1 = *std::max_element(ys.begin(), ys.end());
}

std::vector<uint8_t> mode_description(uint32_t width, uint32_t height) {
    std::vector<uint8_t> d(200);
    const uint32_t a[10] = {0, 3, width, height, 4, width * 4, 32, 8, 3, 60};
    for (int i = 0; i < 10; i++) store_le32(&d[size_t(4 * i)], a[i]);
    store_le32(&d[0x28], 72);
    store_le32(&d[0x2C], 72);
    const char* enc = "--------RRRRRRRRGGGGGGGGBBBBBBBB";
    std::memcpy(&d[0x30], enc, 32);
    const uint32_t b[5] = {1, 0xC8, 60 << 16, 7, 0x1000};
    for (int i = 0; i < 5; i++) store_le32(&d[0xB4 + size_t(4 * i)], b[i]);
    return d;
}

std::vector<int32_t> ints_at(const KMsg& m, size_t off, size_t n) {
    std::vector<int32_t> v;
    const uint8_t* a = args(m);
    size_t sz = args_size(m);
    for (size_t i = 0; i < n && off + 4 * i + 4 <= sz; i++) v.push_back(int32_t(load_le32(a + off + 4 * i)));
    return v;
}

uint32_t u32_at(const KMsg& m, size_t off) {
    return off + 4 <= args_size(m) ? load_le32(args(m) + off) : 0;
}

std::vector<int32_t> ool_ints(const KMsg& m, size_t index = 0) {
    std::vector<int32_t> v;
    if (m.descs.size() <= index) return v;
    const auto& d = m.descs[index].data;
    for (size_t i = 0; i + 4 <= d.size(); i += 4) v.push_back(int32_t(load_le32(&d[i])));
    return v;
}

// A MIG variable-length string at argument offset `off`: the text, and the offset after it.
std::pair<std::string, size_t> mig_string(const KMsg& m, size_t off) {
    uint32_t cnt = u32_at(m, off + 4);
    const uint8_t* a = args(m);
    size_t sz = args_size(m);
    size_t start = off + 8;
    std::string s = start < sz ? cstring_field(a + start, std::min<size_t>(cnt, sz - start)) : "";
    return {s, off + 8 + ((cnt + 3) & ~3u)};
}

// The first CoreGraphics/HIServices/HIToolbox/AppKit frame on the sending thread, for logs.
std::string caller(kernel::Kernel& k) {
    kernel::Thread* t = k.current();
    if (!t) return "?";
    std::string bt = t->task().backtrace(t->state, 12);
    static const std::regex re(R"((CoreGraphics|HIServices|HIToolbox|AppKit)`(\S+))");
    std::smatch m;
    std::string::const_iterator it = bt.begin();
    while (std::regex_search(it, bt.cend(), m, re)) {
        if (m[2].str().find("mach_msg") == std::string::npos) return m[1].str() + "`" + m[2].str();
        it = m[0].second;
    }
    return "?";
}

}  // namespace

std::vector<Rect> region_rects(const std::vector<int32_t>& r) {
    std::vector<Rect> out;
    size_t i = 0;
    while (i + 1 < r.size()) {
        int32_t y = r[i], n = r[i + 1];
        if (y == 0x7FFFFFFF || n < 2 || i + size_t(n) > r.size()) break;
        size_t next = i + size_t(n);
        int32_t y_end = next < r.size() ? r[next] : y;
        if (y != INT32_MIN && y_end > y)
            for (size_t j = i + 2; j + 1 < next; j += 2)
                if (r[j + 1] > r[j]) out.push_back({r[j], y, r[j + 1], y_end});
        i = next;
    }
    return out;
}

// ---- Shmem ------------------------------------------------------------------------------

Shmem::Shmem(uint32_t id, size_t size) : id_(id), size_(kernel::vm::round_page(size)) {
    obj_ = kernel::vm::MemObject::shared(size_);
}

uint8_t* Shmem::data() const { return obj_->data(); }

uint64_t Shmem::map_into(kernel::Task& t) {
    auto it = maps_.find(&t);
    if (it != maps_.end()) return it->second;
    auto a = t.vm().find_free(size_, 0x200000000);
    if (!a) throw std::bad_alloc();
    t.vm().map_object(*a, size_, 3, obj_, 0, true);
    maps_[&t] = *a;
    return *a;
}

void Shmem::le32(size_t off, std::initializer_list<uint32_t> v) {
    for (uint32_t x : v) {
        store_le32(data() + off, x);
        off += 4;
    }
}

void Shmem::lef(size_t off, std::initializer_list<float> v) {
    for (float x : v) {
        uint32_t b;
        std::memcpy(&b, &x, 4);
        store_le32(data() + off, b);
        off += 4;
    }
}

uint32_t Shmem::rd32(size_t off) const { return load_le32(data() + off); }
void Shmem::put(size_t off, const void* d, size_t n) { std::memcpy(data() + off, d, n); }

// ---- the server ----------------------------------------------------------------------

WindowServer::WindowServer(kernel::Kernel& k, int width, int height)
    : Service(k, "windowserver"), display_w_(width), display_h_(height), started_(host::monotonic_ns()),
      bench_(!host::getenv("CHAMPAGNE_BENCH").empty()) {
    death_watch_ = std::make_shared<kernel::mach::Port>("ws-session");
    setup_displays();
    // Like the real server, updates disabled for over a second come back on
    // their own (a client that dies mid-resize mustn't freeze the screen).
    k.add_poller([this] {
        if (updates_disabled_ > 0 && k_.now() - disabled_since_ > 1'000'000'000) release_updates();
        return false;
    });
    std::string script = host::getenv("CHAMPAGNE_INPUT");
    if (!script.empty()) start_input_script(script);
    k.add_exit_observer([this](kernel::Task& t, int) { client_died(t.pid()); });
}

void WindowServer::destroy_window(uint32_t wid) {
    auto it = windows_.find(wid);
    if (it == windows_.end()) return;
    Window* w = it->second.get();
    w->ordered = false;
    CHP_LOG(Ws, "window {} destroyed", wid);
    if (grab_ == w) grab_ = nullptr;
    if (key_window_ == w) key_window_ = nullptr;
    if (drag_ && drag_->w == w) drag_.reset();
    deferred_.erase(w->wid);
    for (Sink* s : sinks_) s->closed(*w);
    windows_.erase(it);
}

// A client process exited: its windows and connections go, and if it was the
// active application, the one owning the frontmost remaining window comes forward.
void WindowServer::client_died(int pid) {
    bool was_front = false;
    for (auto it = conns_.begin(); it != conns_.end();) {
        Conn* c = it->second.get();
        if (c->pid != pid) {
            ++it;
            continue;
        }
        std::vector<uint32_t> wids;
        for (auto& [wid, w] : windows_)
            if (w->conn == c) wids.push_back(wid);
        for (uint32_t wid : wids) destroy_window(wid);
        CHP_LOG(Ws, "connection {:#x} ({}) closed", c->cid, c->name);
        if (front_ == c) {
            front_ = nullptr;
            was_front = true;
        }
        it = conns_.erase(it);
    }
    if (!was_front) return;
    Window* next = nullptr;
    for (auto& [wid, w] : windows_)
        if (w->ordered && w->conn && w->level < 24 && w->width() > 1 && (!next || w->z > next->z)) next = w.get();
    if (next) activate(*next->conn, true);
}

WindowServer::~WindowServer() {
    for (auto& [p, c] : conns_) c->port->receiver = nullptr;
}

Shmem* WindowServer::new_shmem(size_t size) {
    auto s = std::make_unique<Shmem>(next_shmem_++, size);
    Shmem* p = s.get();
    shmems_[p->id()] = std::move(s);
    return p;
}

// Display lock, display table (one display) and scoreboard.
void WindowServer::setup_displays() {
    display_lock_ = new_shmem(kPage);
    Shmem* t = display_table_ = new_shmem(kPage);
    t->le32(0, {1, 1, 1, 1, 1});                    // count, seeds (sync seed 1: no Sync on lock)
    size_t r = 0x20;
    t->le32(r, {kDisplayId});
    auto md = mode_description(uint32_t(display_w_), uint32_t(display_h_));
    t->put(r + 4, md.data(), md.size());
    t->lef(r + 0xD0, {0, 0, float(display_w_), float(display_h_)});
    t->lef(r + 0xE0, {0, 0, float(display_w_), float(display_h_)});
    t->put(r + 0x100, "nknutriv", 8);
    const uint8_t flags[4] = {1, 1, 1, 1};          // online, active, main
    t->put(r + 0x10C, flags, 4);
    event_shmem_ = new_shmem(kPage);
    const uint8_t one = 1;
    event_shmem_->put(SB_VALID, &one, 1);
    event_shmem_->lef(SB_CURSOR, {display_w_ / 2.0f, display_h_ / 2.0f});
    framebuffer_ = new_shmem(size_t(display_w_) * 4 * display_h_);
}

KMsg WindowServer::ok(const KMsg& m, const std::vector<uint8_t>& payload) { return mig_reply(m, 0, payload); }

Conn* WindowServer::conn_of(const KMsg& m) {
    auto it = conns_.find(m.remote.port.get());
    return it == conns_.end() ? nullptr : it->second.get();
}

Window* WindowServer::window_arg(const KMsg& m, size_t off) {
    auto it = windows_.find(u32_at(m, off));
    return it == windows_.end() ? nullptr : it->second.get();
}

kernel::Task* WindowServer::task_of(const KMsg& m) {
    if (m.descs.empty() || !m.descs[0].right.port) return nullptr;
    auto* t = std::get_if<kernel::mach::TaskObj>(&m.descs[0].right.port->kobj);
    return t ? t->task : nullptr;
}

std::optional<KMsg> WindowServer::generic(KMsg& m) {
    const CgsRoutine* r = routine(m.id);
    if (log::enabled(log::Ws)) {
        std::string who = caller(k_);
        if (seen_[{m.id, who}]++ == 0) CHP_LOG(Ws, "generic {} {} from {}", m.id, r ? r->name : "?", who);
    }
    if (!m.local) return std::nullopt;
    if (!r || r->reply_size == 0) return mig_reply(m, kCGErrorFailure);
    if (!r->complex) return ok(m, std::vector<uint8_t>(r->reply_size - 36));
    KMsg out;
    out.id = m.id + 100;
    out.remote = m.local;
    size_t dsize = 0;
    for (const char* c = r->descs; *c; c++) {
        Descriptor d;
        if (*c == 'p') d = port_desc(nullptr, MACH_MSG_TYPE_PORT_SEND), dsize += 12;
        else if (*c == 'o') d.kind = Descriptor::Kind::Ool, dsize += 16;
        else d.kind = Descriptor::Kind::OolPorts, d.ports_type = MACH_MSG_TYPE_PORT_SEND, dsize += 16;
        out.descs.push_back(std::move(d));
    }
    size_t n = r->reply_size - 28 - dsize;
    out.body.assign(n, 0);
    if (n >= 8) std::memcpy(out.body.data(), kNdrRecord, 8);
    return out;
}

// AppKit-defined events (13): subtype 1 activated, 2 deactivated. Like the
// Process Manager, bringing a process forward raises its menu bar, and with
// `all_windows` every window it has on screen (keeping their order).
void WindowServer::activate(Conn& c, bool all_windows) {
    if (front_ == &c && c.activated) return;
    Conn* old = front_;
    front_ = &c;
    std::vector<Window*> raise_these;
    for (auto& [wid, w] : windows_)
        if (w->conn == &c && w->ordered && (all_windows || (w->level >= 24 && w->level < 100)))
            raise_these.push_back(w.get());
    std::sort(raise_these.begin(), raise_these.end(), [](auto* a, auto* b) { return a->z < b->z; });
    for (Window* w : raise_these) raise(*w, true);
    // only the active application's menu bar is on screen
    for (auto& [wid, w] : windows_)
        if (w->level == kMainMenuLevel && w->ordered && (w->conn == old || w->conn == &c)) notify(*w, kOrdered);
    if (old && old != &c && old->activated) {
        old->activated = false;
        CHP_LOG(Ws, "deactivating {}", old->name);
        post_event(*old, cg_event(k_.now(), 13, 0, 0, 0, 0, 0, 0x100, {{F_SUBTYPE, {2}}}));
    }
    c.activated = true;
    CHP_LOG(Ws, "activating {}", c.name);
    post_event(c, cg_event(k_.now(), 13, 0, 0, 0, 0, 0, 0x100, {{F_SUBTYPE, {1}}}));
}

Conn* WindowServer::conn_for_psn(uint64_t psn) {
    if (!psn) return nullptr;
    for (auto& [p, c] : conns_)
        if (c->psn == psn) return c.get();
    return nullptr;
}

void WindowServer::post_event(Conn& c, const std::vector<uint8_t>& payload) {
    CHP_LOG(Ws, "event type {} -> {}", load_be32(payload.data() + 8), c.name);
    Writer w;
    w.u32(0).u32(uint32_t(payload.size())).bytes(payload);
    c.stream.insert(c.stream.end(), w.buf.begin(), w.buf.end());
    if (bench_) {
        // Events a user waits to see answered: key down, mouse down and
        // drag, scroll wheel.
        uint32_t type = load_be32(payload.data() + 8);
        if (type == 1 || type == 6 || type == 10 || type == 22) c.unanswered.push_back(host::monotonic_ns());
    }
    c.shmem->le32(0, {uint32_t(c.stream.size())});
    if (c.event_port && !c.event_port->dead) {
        KMsg ping;
        ping.id = 29201;                            // EventPing
        ping.remote = PortRight{c.event_port, MACH_MSG_TYPE_PORT_SEND};
        kernel::mach::deliver(std::move(ping));
    }
}

std::optional<KMsg> WindowServer::create_window(KMsg& m, uint32_t type, const std::vector<int32_t>& shape,
                                                const std::vector<int32_t>& opaque, uint32_t options) {
    auto w = std::make_unique<Window>();
    w->wid = next_wid_++;
    w->conn = conn_of(m);
    region_bounds(shape, &w->x0, &w->y0, &w->x1, &w->y1);
    w->opaque = region_rects(opaque);
    w->backing_type = type;
    w->info = new_shmem(kPage);
    w->lock = new_shmem(kPage);
    Window* p = w.get();
    windows_[p->wid] = std::move(w);
    fill_window_info(*p);
    CHP_LOG(Ws, "CreateWindow {} bounds=({},{},{},{}) type={} options={:#x}", p->wid, p->x0, p->y0, p->x1, p->y1,
            type, options);
    Writer o;
    o.u32(p->info->id()).u32(0).u32(p->lock->id()).u32(0).u32(p->wid);
    return ok(m, o.buf);
}

// The read-only window info record (0xb8 bytes) with its regions after it.
void WindowServer::fill_window_info(Window& w, bool bump) {
    Shmem& i = *w.info;
    i.le32(0x00, {w.wid, w.conn ? w.conn->cid : 0, 0});
    uint8_t ord = w.ordered ? 1 : 0;
    i.put(0x0C, &ord, 1);
    const uint8_t ones[2] = {1, 1};
    i.put(0x0F, ones, 2);
    uint8_t alpha = w.has_alpha ? 1 : 0;
    i.put(0x12, &alpha, 1);
    i.le32(0x14, {uint32_t(w.level), (w.backing_type == 2 || w.backing_type == 3) ? 1u : 0u, kDepth, 4});
    i.lef(0x24, {1.0f});
    auto region = rect_region(w.x0, w.y0, w.x1, w.y1);
    i.put(INFO_SHAPE, region.data(), 4 * region.size());
    i.put(INFO_VIS, region.data(), 4 * region.size());
    uint32_t rlen = uint32_t(4 * region.size());
    i.le32(0x2C, {i.id(), uint32_t(INFO_VIS), rlen});
    i.le32(0x3C, {i.id(), 0, 0});
    i.le32(0x4C, {i.id(), uint32_t(INFO_SHAPE), rlen});
    i.lef(0x58, {float(w.x0), float(w.y0), float(w.width()), float(w.height())});
    if (bump) w.seed++;
    for (size_t off : {0x38, 0x48, 0x68, 0x6C}) i.le32(off, {w.seed});
}

// Backing info: seed, size, pixel shmem id, rowbytes. Pixels are x,R,G,B
// bytes (depth 4), row 0 at the top.
void WindowServer::make_backing(Window& w) {
    uint32_t width = uint32_t(std::max(w.width(), 1)), height = uint32_t(std::max(w.height(), 1));
    // A new backing (resize, or an alpha plane added) keeps what was drawn:
    // AppKit redraws only what it believes changed.
    Shmem* old_px = w.pixels;
    uint32_t old_rb = w.rowbytes;
    Shmem* old_alpha = w.alpha;
    uint32_t old_arb = w.alpha_rowbytes;
    w.rowbytes = (width * 4 + 63) & ~63u;
    w.pixels = new_shmem(size_t(w.rowbytes) * height);
    if (old_px && old_rb) {
        size_t n = std::min(old_rb, w.rowbytes);
        size_t rows = std::min<size_t>(old_px->size() / old_rb, height);
        for (size_t y = 0; y < rows; y++) std::memcpy(w.pixels->data() + y * w.rowbytes, old_px->data() + y * old_rb, n);
    }
    if (!w.backing) {
        w.backing = new_shmem(kPage);
        w.guard = new_shmem(kPage);
    }
    if (w.has_alpha) {
        w.alpha_rowbytes = (width + 63) & ~63u;
        w.alpha = new_shmem(size_t(w.alpha_rowbytes) * height);
        if (old_alpha && old_arb) {
            size_t n = std::min(old_arb, w.alpha_rowbytes);
            size_t rows = std::min<size_t>(old_alpha->size() / old_arb, height);
            for (size_t y = 0; y < rows; y++)
                std::memcpy(w.alpha->data() + y * w.alpha_rowbytes, old_alpha->data() + y * old_arb, n);
        }
    }
    Shmem& b = *w.backing;
    b.le32(0x04, {b.rd32(0x04) + 1, width, height, w.pixels->id(), w.has_alpha ? w.alpha->id() : 0, w.rowbytes,
                  w.alpha_rowbytes});
    CHP_LOG(Ws, "backing for window {}: {}x{} rowbytes {}", w.wid, width, height, w.rowbytes);
}

void WindowServer::notify(Window& w, Change c) {
    if (updates_disabled_ > 0) {
        deferred_[w.wid] |= c;
        return;
    }
    for (Sink* s : sinks_) {
        if (c & kOrdered) s->ordered(w);
        if (c & (kRaised | kLowered)) s->restacked(w, c & kRaised);
        if (c & kFlushed) s->flushed(w);
        else if (c & kMoved) s->moved(w);
    }
}

void WindowServer::release_updates() {
    updates_disabled_ = 0;
    auto held = std::move(deferred_);
    deferred_.clear();
    for (auto& [wid, bits] : held) {
        auto it = windows_.find(wid);
        if (it == windows_.end()) continue;
        Window& w = *it->second;
        // a window that has drawn shows its new geometry and pixels in one update
        unsigned c = bits;
        if ((c & kMoved) && w.flushes) c = (c & ~kMoved) | kFlushed;
        notify(w, Change(c));
    }
}

void WindowServer::raise(Window& w, bool front) {
    ztop_++;
    w.z = front ? ztop_ : -ztop_;
    notify(w, front ? kRaised : kLowered);
}

void WindowServer::set_ordered(Window& w, bool on, bool front) {
    if (on && (!w.ordered || front)) raise(w, front);
    if (w.ordered == on) return;
    w.ordered = on;
    if (on) w.minimized = false;
    fill_window_info(w);
    CHP_LOG(Ws, "window {} ordered {}", w.wid, on ? "in" : "out");
    if (on && w.conn && !front_) activate(*w.conn);  // the first application to show a window
    notify(w, kOrdered);
}

void WindowServer::set_minimized(uint32_t wid, bool on) {
    auto it = windows_.find(wid);
    if (it == windows_.end() || it->second->minimized == on) return;
    it->second->minimized = on;
    if (on) last_minimized_ = wid;
    CHP_LOG(Ws, "window {} {}", wid, on ? "minimized" : "no longer minimized");
    // Ordered out already: say so now (otherwise the order-out says it).
    if (!it->second->ordered) notify(*it->second, kOrdered);
}

void WindowServer::restore_minimized(uint32_t wid) {
    if (!wid) wid = last_minimized_;
    auto it = windows_.find(wid);
    if (it == windows_.end() || !it->second->minimized) return;
    CHP_LOG(Ws, "window {}: restore asked", wid);
    if (dock_restore_) dock_restore_(wid);
}

void WindowServer::bring_to_front(uint32_t wid) {
    auto it = windows_.find(wid);
    if (it == windows_.end() || !it->second->conn || !it->second->ordered) return;
    CHP_LOG(Ws, "window {}: front asked", wid);
    Conn& c = *it->second->conn;
    activate(c);
    if (dock_select_) dock_select_(c.psn, wid);
}

void WindowServer::reshape(Window* w, const std::vector<int32_t>& region) {
    if (!w) return;
    int x0, y0, x1, y1;
    region_bounds(region, &x0, &y0, &x1, &y1);
    if (x1 <= x0 || y1 <= y0) return;
    bool resized = (x1 - x0) != w->width() || (y1 - y0) != w->height();
    w->x0 = x0;
    w->y0 = y0;
    w->x1 = x1;
    w->y1 = y1;
    if (resized && w->backing) make_backing(*w);   // keeps the pixels
    fill_window_info(*w);
    CHP_LOG(Ws, "reshape window {} -> ({},{},{},{}){}", w->wid, x0, y0, x1, y1, resized ? " (resized)" : "");
    notify(*w, kMoved);
}

void WindowServer::move_window(Window& w, int dx, int dy) {
    if (!dx && !dy) return;
    w.x0 += dx;
    w.x1 += dx;
    w.y0 += dy;
    w.y1 += dy;
    if (w.info) fill_window_info(w);
    notify(w, kMoved);
}

// Moves the pixels of `region` (window-local) by (dx, dy) inside the
// backing store, clipped to it, as the real server does for scrolling.
void WindowServer::scroll_region(Window& w, const std::vector<int32_t>& region, int dx, int dy) {
    if (!w.pixels || (!dx && !dy)) return;
    const int width = std::max(w.width(), 1), height = std::max(w.height(), 1);
    uint8_t* px = w.pixels->data();
    for (const Rect& r : region_rects(region)) {
        // clip the source so both it and its destination lie in the backing
        int x0 = std::max({r.x0, 0, -dx}), x1 = std::min({r.x1, width, width - dx});
        int y0 = std::max({r.y0, 0, -dy}), y1 = std::min({r.y1, height, height - dy});
        if (x1 <= x0 || y1 <= y0) continue;
        size_t bytes = size_t(x1 - x0) * 4;
        // moving down copies bottom rows first, so overlapping rows survive
        for (int k = 0; k < y1 - y0; k++) {
            int y = dy > 0 ? y1 - 1 - k : y0 + k;
            std::memmove(px + size_t(y + dy) * w.rowbytes + size_t(x0 + dx) * 4,
                         px + size_t(y) * w.rowbytes + size_t(x0) * 4, bytes);
        }
    }
    CHP_LOG(Ws, "window {}: scroll region by ({}, {})", w.wid, dx, dy);
}

void WindowServer::flush(Window* w) {
    if (!w) return;
    w->flushes++;
    if (bench_ && w->conn && !w->conn->unanswered.empty()) {
        // The first flush by the client after an event is when the user sees
        // its answer (or the next caret blink, if the event changed nothing).
        uint64_t now = host::monotonic_ns();
        for (uint64_t t : w->conn->unanswered) std::fprintf(stderr, "[bench] latency %.3f\n", double(now - t) / 1e6);
        w->conn->unanswered.clear();
    }
    if (!first_document_ && w->ordered && std::min(w->width(), w->height()) > 100) {
        first_document_ = true;
#ifdef CHAMPAGNE_ATTRIBUTION
        if (std::getenv("CHAMPAGNE_FIRST_DOCUMENT")) {
            host::attribution::mark("document");
            k_.request_stop();
        }
#endif
        std::fprintf(stderr, "[champagne] first document window after %.2fs\n",
                     double(host::monotonic_ns() - started_) / 1e9);
    }
    w->lock->le32(0x08, {w->lock->rd32(0x08) ? w->lock->rd32(0x08) - 1 : 0});
    notify(*w, kFlushed);
}

std::optional<KMsg> WindowServer::handle(KMsg& m) {
    if (log::enabled(log::WsAll)) {
        const CgsRoutine* r = routine(m.id);
        std::string words;
        for (size_t o = 0; o + 4 <= std::min<size_t>(args_size(m), 160); o += 4)
            words += std::format(" {:x}", load_le32(args(m) + o));
        CHP_LOG(WsAll, "{} {}{}", m.id, r ? r->name : "?", words);
    }
    switch (m.id) {
    // ---- rendezvous and connections ----
    case 29000: {                                   // GetCoreGraphicsServerVersion -> port, major, minor, allegiance, flag
        Writer w;
        w.u32(kCGMajor).u32(kCGMinor).u32(kAllegianceI386).u32(1);
        return mig_reply_complex(m, {port_desc(port_, MACH_MSG_TYPE_PORT_SEND)}, w.buf);
    }
    case 29004:                                     // SessionDeathWatchPort -> port only (no NDR)
        return mig_reply_complex(m, {port_desc(death_watch_, MACH_MSG_TYPE_PORT_SEND)});
    case 29801: {                                   // NewConnectionPort(eventPort, pid, procName, ...)
        auto c = std::make_unique<Conn>();
        c->event_port = m.descs.empty() ? nullptr : m.descs[0].right.port;
        c->pid = int(u32_at(m, 0));
        uint32_t cnt = u32_at(m, 8);
        const uint8_t* a = args(m);
        c->name = 12 < args_size(m) ? cstring_field(a + 12, std::min<size_t>(cnt, args_size(m) - 12)) : "";
        c->cid = next_cid_;
        next_cid_ += 0x100;
        c->port = extra_port(std::format("ws-conn {:#x}", c->cid));
        c->shmem = new_shmem(kPage);
        CHP_LOG(Ws, "new connection {:#x} for {} (pid {})", c->cid, c->name, c->pid);
        Writer w;
        w.u32(c->cid).u32(c->shmem->id()).u32(0);
        PortRef p = c->port;
        conns_[p.get()] = std::move(c);
        return mig_reply_complex(m, {port_desc(p, MACH_MSG_TYPE_PORT_SEND)}, w.buf);
    }
    case 29831: {                                   // MapShmem(task, id, mode) -> u64 addr, size, flag
        kernel::Task* t = task_of(m);
        auto it = shmems_.find(u32_at(m, 0));
        if (it == shmems_.end() || !t) {
            CHP_LOG(Ws, "MapShmem of unknown id {:#x}", u32_at(m, 0));
            return mig_reply(m, kCGErrorFailure);
        }
        Writer w;
        w.u64(it->second->map_into(*t)).u32(uint32_t(it->second->size())).u32(0);
        return ok(m, w.buf);
    }
    case 29835: {                                   // GetDisplayShmem -> lock, table, second table
        // 10.6 walks both tables (the second is a double buffer): neither may be 0
        Writer w;
        w.u32(display_lock_->id()).u32(0).u32(display_table_->id()).u32(0).u32(display_table_->id()).u32(0);
        return ok(m, w.buf);
    }
    case 29810: {                                   // MapFramebuffer(task, display) -> addr, size, offset, flag
        kernel::Task* t = task_of(m);
        if (!t) return mig_reply(m, kCGErrorFailure);
        Writer w;
        w.u64(framebuffer_->map_into(*t)).u64(framebuffer_->size()).u64(0).u32(0);
        return ok(m, w.buf);
    }
    case 29807:                                     // DisplayModeDescription
        return ok(m, mode_description(uint32_t(display_w_), uint32_t(display_h_)));
    case 29812: {                                   // NumberOfDisplayModes
        Writer w;
        w.u32(1);
        return ok(m, w.buf);
    }
    case 29813: {                                   // GetSizeOfDisplayTransfer
        Writer w;
        w.u32(256);
        return ok(m, w.buf);
    }
    case 29879: {                                   // GetDisplayIsLCD
        Writer w;
        w.u32(1);
        return ok(m, w.buf);
    }
    case 29833: {                                   // GetEventShmem -> scoreboard ref
        Writer w;
        w.u32(event_shmem_->id()).u32(0);
        return ok(m, w.buf);
    }
    case 29822: {                                   // GetDebugOptions: non-zero turns on CG debug painting
        Writer w;
        w.u32(0);
        return ok(m, w.buf);
    }
    case 29472:                                     // CacheCreate: an error makes CG keep a local font cache
        return mig_reply(m, kCGErrorFailure);

    // ---- events ----
    case 29330: {                                   // GetPortStreamInline -> n, bytes
        Conn* c = conn_of(m);
        Writer w;
        if (!c) {
            w.u32(0);
            return ok(m, w.buf);
        }
        size_t n = std::min<size_t>(c->stream.size(), 16384);
        w.u32(uint32_t(n)).bytes(c->stream.data(), n).align(4);
        c->stream.erase(c->stream.begin(), c->stream.begin() + long(n));
        c->shmem->le32(0, {uint32_t(c->stream.size())});
        return ok(m, w.buf);
    }
    // ---- processes (the CPS routines; PSNs are {hi, lo} word pairs) ----
    case 29343: {                                   // SetNotifications(psn, mask, ...): learn the caller's PSN
        Conn* c = conn_of(m);
        uint64_t psn = uint64_t(u32_at(m, 0)) << 32 | u32_at(m, 4);
        if (c && psn && !c->psn) c->psn = psn;
        return generic(m);
    }
    case 29342: {                                   // SetFrontProcess(psn, options)
        uint64_t psn = uint64_t(u32_at(m, 0)) << 32 | u32_at(m, 4);
        bool front_window_only = u32_at(m, 8) & 1;  // kSetFrontProcessFrontWindowOnly
        Conn* c = conn_for_psn(psn);
        if (!c) {
            // an application bringing itself forward before we know its PSN
            c = conn_of(m);
            if (!c && !conns_.empty()) c = conns_.begin()->second.get();
            if (c && psn && !c->psn) c->psn = psn;
        }
        if (c) activate(*c, !front_window_only);
        return generic(m);
    }
    case 29341: {                                   // GetFrontProcess -> psn
        uint64_t psn = front_ ? front_->psn : 0;
        Writer w;
        w.u32(uint32_t(psn >> 32)).u32(uint32_t(psn)).zeros(8);
        return ok(m, w.buf);
    }
    case 29523: {                                   // GetConnectionPSN(cid) -> psn
        uint32_t cid = u32_at(m, 0);
        uint64_t psn = 0;
        for (auto& [p, c] : conns_)
            if (c->cid == cid) psn = c->psn;
        Writer w;
        w.u32(uint32_t(psn >> 32)).u32(uint32_t(psn)).zeros(8);
        return ok(m, w.buf);
    }
    case 29371: {                                   // GetWindowOwnerPSN(wid) -> psn
        auto it = windows_.find(u32_at(m, 0));
        uint64_t psn = it != windows_.end() && it->second->conn ? it->second->conn->psn : 0;
        Writer w;
        w.u32(uint32_t(psn >> 32)).u32(uint32_t(psn)).zeros(8);
        return ok(m, w.buf);
    }

    // ---- windows ----
    case 29588: {                                   // CreateWindowInline(type, nShape, shape[], nOpaque, opaque[], options, tags)
        uint32_t type = u32_at(m, 0), n = u32_at(m, 4);
        auto shape = ints_at(m, 8, n);
        size_t o = 8 + 4 * size_t(n);
        uint32_t nop = u32_at(m, o);
        auto opaque = ints_at(m, o + 4, nop);
        o += 4 + 4 * size_t(nop);
        return create_window(m, type, shape, opaque, u32_at(m, o));
    }
    case 29587:                                     // CreateWindow(OOL shape, OOL opaque; type, nShape, nOpaque, options)
        return create_window(m, u32_at(m, 0), ool_ints(m), ool_ints(m, 1), u32_at(m, 12));
    case 29282: {                                   // GetWindowInfo(wid) -> infoRef, lockRef
        Window* w = window_arg(m);
        if (!w) return mig_reply(m, kCGErrorFailure);
        Writer o;
        o.u32(w->info->id()).u32(0).u32(w->lock->id()).u32(0);
        return ok(m, o.buf);
    }
    case 29283: {                                   // GetWindowBackingInfo(wid) -> backingRef, guardRef
        Window* w = window_arg(m);
        if (!w) return mig_reply(m, kCGErrorFailure);
        if (!w->backing) make_backing(*w);
        Writer o;
        o.u32(w->backing->id()).u32(0).u32(w->guard->id()).u32(0);
        return ok(m, o.buf);
    }
    case 29210: {                                   // OrderWindow(wid, place, relative)
        if (Window* w = window_arg(m)) {
            int32_t place = int32_t(u32_at(m, 4));
            set_ordered(*w, place != 0, place > 0);
        }
        return ok(m);
    }
    case 29211: {                                   // OrderWindowList(n, wids[n], n, places[n], n, relative[n])
        uint32_t n = std::min<uint32_t>(u32_at(m, 0), 0x400);
        auto wids = ints_at(m, 4, n);
        auto places = ints_at(m, 8 + 4 * size_t(n), n);
        for (size_t i = 0; i < wids.size() && i < places.size(); i++) {
            auto it = windows_.find(uint32_t(wids[i]));
            if (it != windows_.end()) set_ordered(*it->second, places[i] != 0, places[i] > 0);
        }
        return ok(m);
    }
    case 29261:                                     // SetWindowShapeInline(wid, a2, n, ints)
        reshape(window_arg(m), ints_at(m, 12, u32_at(m, 8)));
        return ok(m);
    case 29544: {                                   // ShapeWindowInline(wid, a2, n, ints[n], len1, off2, len2, off3, len3, off4, len4)
        // four regions packed in ints: the shape at 0, the opaque shape third
        uint32_t n = std::min<uint32_t>(u32_at(m, 8), 0x4000);
        auto all = ints_at(m, 12, n);
        size_t t = 12 + 4 * size_t(n);
        uint32_t len1 = u32_at(m, t), off3 = u32_at(m, t + 12), len3 = u32_at(m, t + 16);
        Window* w = window_arg(m);
        if (w && size_t(off3) + len3 <= all.size())
            w->opaque = region_rects({all.begin() + off3, all.begin() + off3 + len3});
        all.resize(std::min<size_t>(len1, all.size()));
        reshape(w, all);
        return ok(m);
    }
    case 29260:                                     // SetWindowShape(OOL region; wid, a2, n)
        reshape(window_arg(m), ool_ints(m));
        return ok(m);
    case 29543: {                                   // ShapeWindow(4 OOL regions; wid, a2, 4 counts)
        Window* w = window_arg(m);
        if (w && m.descs.size() >= 3) w->opaque = region_rects(ool_ints(m, 2));
        reshape(w, ool_ints(m));
        return ok(m);
    }
    case 29394: {                                   // SetWindowRegion(OOL region; wid, name, n)
        uint32_t wid = u32_at(m, 0);
        auto [name, _] = mig_string(m, 4);
        if (auto it = windows_.find(wid); it != windows_.end()) it->second->regions[name] = ool_ints(m);
        return ok(m);
    }
    case 29586: {                                   // SetWindowRegionInline(wid, name, n, ints)
        uint32_t wid = u32_at(m, 0);
        auto [name, o] = mig_string(m, 4);
        if (auto it = windows_.find(wid); it != windows_.end())
            it->second->regions[name] = ints_at(m, o + 4, u32_at(m, o));
        return ok(m);
    }
    case 29396: {                                   // DeleteWindowRegion(wid, name)
        uint32_t wid = u32_at(m, 0);
        auto [name, _] = mig_string(m, 4);
        if (auto it = windows_.find(wid); it != windows_.end()) it->second->regions.erase(name);
        return ok(m);
    }
    case 29415:                                     // OrderFrontConditionally(psn, wid, ...): the window is word 3
        if (Window* w = window_arg(m, 8)) set_ordered(*w, true);
        return ok(m);
    case 29208:                                     // MoveWindow(wid, dx, dy)
        if (Window* w = window_arg(m)) move_window(*w, int32_t(u32_at(m, 4)), int32_t(u32_at(m, 8)));
        return ok(m);
    case 29285:                                     // SynchronizeWindowBackingStore(wid, mode, seed)
        if (Window* w = window_arg(m)) w->lock->le32(0x08, {0});
        return ok(m);
    case 29263:                                     // CreateWindowAlphaPlane(wid)
        if (Window* w = window_arg(m); w && !w->has_alpha) {
            w->has_alpha = true;
            if (w->backing) make_backing(*w);
            fill_window_info(*w);
        }
        return ok(m);
    case 29212:                                     // SetWindowLevel(wid, level)
        if (Window* w = window_arg(m)) {
            w->level = int32_t(u32_at(m, 4));
            fill_window_info(*w);
            notify(*w, kMoved);
        }
        return ok(m);
    case 29207: {                                   // TerminateWindowList(n, wids)
        uint32_t n = std::min<uint32_t>(u32_at(m, 0), 0x400);
        for (int32_t wid : ints_at(m, 4, n)) {
            destroy_window(uint32_t(wid));
        }
        return ok(m);
    }
    // ---- tracking areas: (wid, u64 id, ...); MIG packs the u64s 4-byte aligned ----
    case 29576: {                                   // AddTrackingAreaInline(wid, n, region[n], u64 id, u32 options, u64 data)
        Window* w = window_arg(m);
        uint32_t n = std::min<uint32_t>(u32_at(m, 4), 0x1000);
        size_t o = 8 + 4 * size_t(n);
        if (w) {
            TrackingArea a;
            a.id = uint64_t(u32_at(m, o)) | uint64_t(u32_at(m, o + 4)) << 32;
            a.options = u32_at(m, o + 8);
            a.user_data = uint64_t(u32_at(m, o + 12)) | uint64_t(u32_at(m, o + 16)) << 32;
            a.rects = region_rects(ints_at(m, 8, n));
            w->tracking[a.id] = std::move(a);
        }
        return ok(m);
    }
    case 29401: {                                   // RemoveTrackingArea(wid, u64 id)
        if (Window* w = window_arg(m)) w->tracking.erase(uint64_t(u32_at(m, 4)) | uint64_t(u32_at(m, 8)) << 32);
        return ok(m);
    }
    case 29403:                                     // RemoveAllTrackingAreas(wid)
        if (Window* w = window_arg(m)) w->tracking.clear();
        return ok(m);
    case 29404: {                                   // SetTrackingAreaEnabled(wid, u64 id, enabled)
        if (Window* w = window_arg(m)) {
            auto it = w->tracking.find(uint64_t(u32_at(m, 4)) | uint64_t(u32_at(m, 8)) << 32);
            if (it != w->tracking.end()) it->second.enabled = u32_at(m, 12) != 0;
        }
        return ok(m);
    }
    case 29521:                                     // SetTrackingAreaOption(wid, u64 id, option, value)
        return ok(m);

    // ---- AppKit scrolls by asking the server to move pixels ----
    case 29499: {                                   // ScrollWindowRegionInline(wid, n, region[n], m, region2[m], dx, dy, flags)
        Window* w = window_arg(m);
        uint32_t n = std::min<uint32_t>(u32_at(m, 4), 0x1000);
        size_t o = 8 + 4 * size_t(n);
        uint32_t n2 = std::min<uint32_t>(u32_at(m, o), 0x1000);
        size_t o2 = o + 4 + 4 * size_t(n2);
        int dx = int32_t(u32_at(m, o2)), dy = int32_t(u32_at(m, o2 + 4));
        if (w) scroll_region(*w, ints_at(m, 8, n), dx, dy);
        return std::nullopt;                        // simpleroutine
    }
    case 29243:                                     // DisableUpdateForConnections(n, cids[n])
        if (updates_disabled_++ == 0) disabled_since_ = k_.now();
        return ok(m);
    case 29244:                                     // ReenableUpdateForConnections(n, cids[n])
        if (updates_disabled_ > 0 && --updates_disabled_ == 0) release_updates();
        return ok(m);
    case 29230:                                     // SetWindowShadowParameters(wid, float std, float density, dx, dy, flags)
    case 29562: {                                   // ...WithStretch(the same, then stretch parameters)
        if (Window* w = window_arg(m)) {
            auto f = [&](size_t off) {
                uint32_t bits = u32_at(m, off);
                float v;
                std::memcpy(&v, &bits, 4);
                return std::isfinite(v) ? v : 0.0f;
            };
            w->shadow_std = std::clamp(f(4), 0.0f, 100.0f);
            w->shadow_density = std::clamp(f(8), 0.0f, 1.0f);
            w->shadow_dx = std::clamp(int32_t(u32_at(m, 12)), -100, 100);
            w->shadow_dy = std::clamp(int32_t(u32_at(m, 16)), -100, 100);
            notify(*w, kMoved);
        }
        return ok(m);
    }
    case 29247: {                                   // SetWindowListAlpha(n, wids[n], float alpha, float duration)
        uint32_t n = std::min<uint32_t>(u32_at(m, 0), 0x400);
        uint32_t bits = u32_at(m, 4 + 4 * size_t(n));
        float alpha;
        std::memcpy(&alpha, &bits, 4);
        for (int32_t wid : ints_at(m, 4, n)) {
            auto it = windows_.find(uint32_t(wid));
            if (it == windows_.end()) continue;
            it->second->opacity = std::clamp(alpha, 0.0f, 1.0f);
            notify(*it->second, kMoved);
        }
        return ok(m);
    }
    case 29279:                                     // FlushRegionInline(wid, n, ints): simpleroutine
    case 29280:                                     // FlushRegion(OOL region; wid, n): simpleroutine
        flush(window_arg(m));
        return std::nullopt;
    default:
        return generic(m);
    }
}

// ---- compositing --------------------------------------------------------------------------

constexpr int kBackdrop = 0xEC;

std::vector<uint8_t> WindowServer::frame_argb(const Window& w) const {
    const int width = std::max(w.width(), 1), height = std::max(w.height(), 1);
    const uint8_t* src = w.pixels->data();
    std::vector<uint8_t> out(src, src + size_t(w.rowbytes) * size_t(height));
    for (const Rect& r : w.opaque) {
        int xa = std::max(r.x0, 0), xb = std::min(r.x1, width);
        for (int y = std::max(r.y0, 0); y < std::min(r.y1, height); y++)
            for (int x = xa; x < xb; x++) out[size_t(y) * w.rowbytes + 4 * size_t(x)] = 0xFF;
    }
    return out;
}

std::vector<uint8_t> WindowServer::frame_xrgb(const Window& w) const {
    const int width = std::max(w.width(), 1), height = std::max(w.height(), 1);
    std::vector<uint8_t> out = frame_argb(w);
    for (int y = 0; y < height; y++) {
        uint8_t* row = out.data() + size_t(y) * w.rowbytes;
        for (int x = 0; x < width; x++) {
            uint8_t* p = row + 4 * size_t(x);
            if (p[0] == 255) continue;
            int inv = 255 - p[0];
            for (int c = 1; c < 4; c++) p[c] = uint8_t(std::min(255, p[c] + kBackdrop * inv / 255));
            p[0] = 255;
        }
    }
    return out;
}

std::vector<uint8_t> WindowServer::composite_rgb() const {
    static const uint8_t bg[3] = {0x3A, 0x6E, 0xA5};
    std::vector<uint8_t> screen(size_t(display_w_) * display_h_ * 3);
    for (size_t i = 0; i < screen.size(); i += 3) std::memcpy(&screen[i], bg, 3);
    std::vector<const Window*> wins;
    for (auto& [id, w] : windows_)
        if (shown(*w) && w->pixels) wins.push_back(w.get());
    std::sort(wins.begin(), wins.end(), [](auto* a, auto* b) { return std::tie(a->level, a->z) < std::tie(b->level, b->z); });
    for (const Window* w : wins) {
        auto px = frame_argb(*w);
        int width = std::max(w->width(), 1), height = std::max(w->height(), 1);
        for (int y = 0; y < height; y++) {
            int sy = w->y0 + y;
            if (sy < 0 || sy >= display_h_) continue;
            int xa = std::max(w->x0, 0), xb = std::min(w->x0 + width, display_w_);
            for (int sx = xa; sx < xb; sx++) {
                const uint8_t* p = &px[size_t(y) * w->rowbytes + 4 * size_t(sx - w->x0)];
                uint8_t* d = &screen[(size_t(sy) * display_w_ + size_t(sx)) * 3];
                int inv = 255 - p[0];          // premultiplied over what is below
                for (int c = 0; c < 3; c++) d[c] = uint8_t(std::min(255, p[c + 1] + d[c] * inv / 255));
            }
        }
    }
    return screen;
}

}  // namespace champagne::services::ws
