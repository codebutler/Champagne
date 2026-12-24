// A host-side WindowServer for Snow Leopard's (10.6, x86-64) CoreGraphics
// clients. The protocol is in docs/protocols/cgs-protocol-10.6.md: message
// bodies, shared records and regions are little-endian; only the CGEvent
// payload inside event datagrams stays big-endian.
//
// Bulk data lives in "shmem" regions the client maps with MapShmem: shared
// memory objects mapped into the guest task, so the host reads window pixels
// directly. Windows use depth 4 (memory bytes x,R,G,B), which 10.6 clients
// still accept.
#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "services/service.h"

namespace champagne::kernel::vm {
class MemObject;
}

namespace champagne::services::ws {

// The display without a host screen (PNG output, tests).
constexpr int kDefaultDisplayWidth = 1024, kDefaultDisplayHeight = 768;

class Shmem {
public:
    Shmem(uint32_t id, size_t size);
    uint32_t id() const { return id_; }
    size_t size() const { return size_; }
    uint8_t* data() const;
    const std::shared_ptr<kernel::vm::MemObject>& object() const { return obj_; }
    // Maps into a task (once per task); returns the guest address.
    uint64_t map_into(kernel::Task& t);

    void le32(size_t off, std::initializer_list<uint32_t> v);
    void lef(size_t off, std::initializer_list<float> v);
    uint32_t rd32(size_t off) const;
    void put(size_t off, const void* d, size_t n);

private:
    uint32_t id_;
    size_t size_;
    std::shared_ptr<kernel::vm::MemObject> obj_;
    std::map<kernel::Task*, uint64_t> maps_;
};

struct Conn {
    uint32_t cid = 0;
    PortRef port, event_port;
    Shmem* shmem = nullptr;
    int pid = 0;
    std::string name;
    std::vector<uint8_t> stream;
    bool activated = false;
    // The process serial number LaunchServices gave the app (CPS calls name
    // processes by it); 0 until the app tells us.
    uint64_t psn = 0;
    // CHAMPAGNE_BENCH: when input events were posted that no flush of this
    // client's windows has answered yet (host monotonic ns).
    std::vector<uint64_t> unanswered;
};

// A rectangle of a CGS region (window-local, top-left origin).
struct Rect {
    int x0, y0, x1, y1;
};

// Server-side tracking areas: the server tells the client when the pointer
// enters or leaves them (NSTrackingArea, cursor rects, button rollovers).
struct TrackingArea {
    uint64_t id = 0;
    uint64_t user_data = 0;
    uint32_t options = 0;
    std::vector<Rect> rects;
    bool enabled = true;
    bool inside = false;
};

struct Window {
    uint32_t wid = 0;
    Conn* conn = nullptr;
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    uint32_t backing_type = 0;
    int level = 0;
    bool ordered = false;
    // In the Dock: minimized and ordered out until the Dock restores it.
    bool minimized = false;
    Shmem *info = nullptr, *lock = nullptr, *backing = nullptr, *guard = nullptr, *pixels = nullptr, *alpha = nullptr;
    uint32_t rowbytes = 0, alpha_rowbytes = 0;
    bool has_alpha = false;
    // Where the window is opaque (window-local). Elsewhere (a titled window's
    // rounded corners, shaped windows) the backing's premultiplied alpha counts.
    std::vector<Rect> opaque;
    float opacity = 1;                  // window-level alpha (SetWindowListAlpha)
    // SetWindowShadowParameters: the server draws the shadow (0: none)
    float shadow_std = 0, shadow_density = 0;
    int shadow_dx = 0, shadow_dy = 0;
    int flushes = 0;
    uint32_t seed = 0;
    int64_t z = 0;
    std::map<std::string, std::vector<int32_t>> regions;
    std::map<uint64_t, TrackingArea> tracking;
    int width() const { return x1 - x0; }
    int height() const { return y1 - y0; }
};

// Gets told about changes, to show them (PNG, host windows).
class Sink {
public:
    virtual ~Sink() = default;
    virtual void flushed(const Window&) {}
    virtual void ordered(const Window&) {}
    virtual void moved(const Window&) {}
    virtual void restacked(const Window&, bool front) {}
    virtual void closed(const Window&) {}
};

// The rectangles of a CGS region: bands {y, nWords, x0, x1, ...}, each
// reaching to the next band's y, ending with 0x7fffffff.
std::vector<Rect> region_rects(const std::vector<int32_t>& region);

class WindowServer final : public Service {
public:
    // One display of `width` x `height` points (the host screen in --window mode).
    WindowServer(kernel::Kernel& k, int width = kDefaultDisplayWidth, int height = kDefaultDisplayHeight);
    int display_width() const { return display_w_; }
    int display_height() const { return display_h_; }
    ~WindowServer() override;

    const std::map<uint32_t, std::unique_ptr<Window>>& windows() const { return windows_; }
    // On screen: ordered in, and for a menu bar, owned by the active application.
    bool shown(const Window& w) const {
        return w.ordered && !(w.level == kMainMenuLevel && w.conn && front_ && w.conn != front_);
    }
    static constexpr int kMainMenuLevel = 24;
    void add_sink(Sink* s) { sinks_.push_back(s); }

    // The window as premultiplied ARGB rows: the backing, opaque inside the
    // window's opaque shape.
    std::vector<uint8_t> frame_argb(const Window& w) const;
    // The same over a light backdrop, as opaque xRGB rows.
    std::vector<uint8_t> frame_xrgb(const Window& w) const;
    // The desktop: every ordered-in window with a backing store, by level, as RGB.
    std::vector<uint8_t> composite_rgb() const;

    // Input from the host (global display coordinates, top-left origin).
    void mouse_input(int etype, double gx, double gy, int clicks = 1, uint32_t flags = 0x100);
    void key_input(int keycode, uint32_t ch, bool down, uint32_t flags = 0x100);
    void key(int keycode, uint32_t ch, bool shift);
    void key_with_flags(int keycode, uint32_t ch, uint32_t flags);     // CGEventFlags
    void click(double gx, double gy, int clicks = 1);
    // The pointer moved to (gx, gy) with no button down.
    void move(double gx, double gy);
    // Scrolling at (gx, gy): deltas in lines (positive: up / left) and in
    // pixels; continuous for trackpads.
    void scroll_wheel(double gx, double gy, double dy, double dx, double py, double px, bool continuous);

    // The Dock (services/dock) marks the windows it minimized: ordered out,
    // they stay the application's, and the host shows them as minimized.
    // Ordering a window in again ends it.
    void set_minimized(uint32_t wid, bool on);
    // The host asks for a minimized window back, as clicking its Dock tile
    // does: the Dock tells the application, which restores the window.
    void restore_minimized(uint32_t wid);
    void set_dock_restore(std::function<void(uint32_t wid)> f) { dock_restore_ = std::move(f); }
    // Asks a window's application to bring it to the front (docs/dock.md).
    void bring_to_front(uint32_t wid);
    // Where the input script's "paste TEXT" goes: the host's clipboard.
    void set_paste(std::function<void(std::string text)> f) { paste_ = std::move(f); }
    void set_dock_select(std::function<void(uint64_t psn, uint32_t wid)> f) { dock_select_ = std::move(f); }

protected:
    std::optional<KMsg> handle(KMsg& m) override;

private:
    Shmem* new_shmem(size_t size);
    void setup_displays();
    std::optional<KMsg> generic(KMsg& m);
    KMsg ok(const KMsg& m, const std::vector<uint8_t>& payload = {});
    Conn* conn_of(const KMsg& m);
    Window* window_arg(const KMsg& m, size_t off = 0);
    kernel::Task* task_of(const KMsg& m);

    std::optional<KMsg> create_window(KMsg& m, uint32_t type, const std::vector<int32_t>& shape,
                                      const std::vector<int32_t>& opaque, uint32_t options);
    void fill_window_info(Window& w, bool bump = true);
    void make_backing(Window& w);
    void set_ordered(Window& w, bool on, bool front = true);
    void raise(Window& w, bool front);
    void reshape(Window* w, const std::vector<int32_t>& region);
    void move_window(Window& w, int dx, int dy);
    void flush(Window* w);
    // Makes c's application the front one: the previous one is told it was
    // deactivated, c that it was activated.
    void activate(Conn& c, bool all_windows = false);
    Conn* conn_for_psn(uint64_t psn);
    void destroy_window(uint32_t wid);
    void client_died(int pid);
    void post_event(Conn& c, const std::vector<uint8_t>& payload);
    Window* window_at(double gx, double gy);
    Window* key_window_now();
    void start_input_script(const std::string& script);
    void scroll_region(Window& w, const std::vector<int32_t>& region, int dx, int dy);

    // Telling sinks about changes. Between DisableUpdateForConnections and
    // ReenableUpdateForConnections (AppKit brackets resizes with them) changes
    // are held and then shown at once: geometry and pixels together.
    enum Change : unsigned { kMoved = 1, kFlushed = 2, kOrdered = 4, kRaised = 8, kLowered = 16 };
    void notify(Window& w, Change c);
    void release_updates();
    void update_tracking(double gx, double gy);

    std::map<uint32_t, std::unique_ptr<Shmem>> shmems_;
    uint32_t next_shmem_ = 0x100;
    std::map<const kernel::mach::Port*, std::unique_ptr<Conn>> conns_;
    uint32_t next_cid_ = 0x5003;
    std::map<uint32_t, std::unique_ptr<Window>> windows_;
    uint32_t next_wid_ = 0x10;
    std::vector<Sink*> sinks_;
    Window *grab_ = nullptr, *key_window_ = nullptr;
    Conn* front_ = nullptr;                 // the active application
    int display_w_, display_h_;
    struct Drag {
        Window* w;
        double sx, sy;
        int ox, oy;
    };
    std::optional<Drag> drag_;
    int64_t ztop_ = 0;
    uint32_t evnum_ = 0;
    PortRef death_watch_;
    Shmem *display_lock_ = nullptr, *display_table_ = nullptr, *event_shmem_ = nullptr, *framebuffer_ = nullptr;
    std::map<std::pair<int32_t, std::string>, int> seen_;
    uint64_t started_;
    bool first_document_ = false;
    // CHAMPAGNE_BENCH: report input-to-flush latency and mark the input
    // script's start and end (tools/bench).
    bool bench_ = false;
    int updates_disabled_ = 0;
    uint64_t disabled_since_ = 0;
    std::map<uint32_t, unsigned> deferred_;     // wid -> Change bits held while disabled
    std::function<void(uint32_t)> dock_restore_;
    std::function<void(std::string)> paste_;
    std::function<void(uint64_t, uint32_t)> dock_select_;
    uint32_t last_minimized_ = 0;
};

}  // namespace champagne::services::ws
