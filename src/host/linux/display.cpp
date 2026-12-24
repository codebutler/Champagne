// Live host windows on Linux (Wayland).
//
// Each guest window on screen gets a surface of its own (the guest draws its
// own Aqua frame; the shadow it asked for is drawn around it):
//
//   documents, dialogs      a toplevel each, with a button in the host's taskbar
//   floating panels, the    toplevels that belong to the front document, so
//   menu bar (levels 3-99)  they are above it; empty while another host
//                           program is used, as they hide on a Mac
//   menus, tooltips, what   popups, each over the one before it
//   is dragged (100 and up)
//
// The guest places its windows on its own screen, and goes by where they are.
// xx-zones (experimental) tells the compositor where that is: the zone is the
// guest's display. A compositor without it puts windows where it likes; each
// works all the same, but the guest cannot move one.
//
// Pointer positions come relative to a surface: the guest's are those plus
// where the guest has the window. While a button is held the guest may be
// moving that very window, so then they are counted from where it was at the
// press, plus what the compositor says it moved.
//
// The connection to the compositor is this thread's (run()); updates come
// from the emulation thread and wait in `pending_`.
#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/signalfd.h>
#include <unistd.h>
#include <wayland-client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <format>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include "cursor-shape-v1.h"
#include "host/host.h"
#include "host/linux/keyboard.h"
#include "host/linux/surface.h"
#include "xdg-activation-v1.h"
#include "xdg-shell.h"
#include "xx-zones-v1.h"

namespace champagne::host {
namespace {

using Clock = std::chrono::steady_clock;
using std::chrono::milliseconds;

// How long none of the windows has the keyboard before another program has
// it: going from one of them to the next, there is a moment too.
constexpr milliseconds kLeaving{80};
constexpr milliseconds kDoubleClick{500};
constexpr int kDoubleClickDistance = 5;
constexpr double kWheelStep = 120, kPixelsPerLine = 10;

// Text on the clipboard: how it is offered, the best way first.
constexpr const char* kTextTypes[] = {"text/plain;charset=utf-8", "UTF8_STRING", "text/plain"};
constexpr auto kPasting = milliseconds(2000);
// The guest says what it copied within this, or nothing comes of it.
constexpr auto kCopying = milliseconds(8000);
constexpr size_t kMostText = 16 << 20;

constexpr int kKeyQ = 0x0C, kKeyW = 0x0D, kKeyEscape = 0x35;

// CGWindowLevels: from kCGFloatingWindowLevel, from kCGMainMenuWindowLevel's
// neighbourhood, and from where what is only there for a moment begins.
constexpr int kPanelLevel = 3, kPopupLevel = 100, kMenuLevel = 101;

// What the clipboard, or a drag, has for this program.
struct Offer {
    wl_data_offer* offer = nullptr;
    std::set<std::string> types;

    Offer() = default;
    Offer(const Offer&) = delete;
    Offer& operator=(const Offer&) = delete;
    ~Offer() {
        if (offer) wl_data_offer_destroy(offer);
    }
};

// What the guest copied, which is only known a moment after it did.
class Copy {
public:
    void is(std::optional<std::string> text) {
        {
            std::lock_guard g(mutex_);
            known_ = true;
            text_ = std::move(text);
        }
        now_known_.notify_all();
    }
    bool is_known() {
        std::lock_guard g(mutex_);
        return known_;
    }
    bool may_be_text() {
        std::lock_guard g(mutex_);
        return !known_ || text_;
    }
    // Waits for it. Empty: it is no text, or nobody says.
    std::string text() {
        std::unique_lock g(mutex_);
        now_known_.wait_for(g, kCopying, [this] { return known_; });
        return text_.value_or(std::string());
    }

private:
    std::mutex mutex_;
    std::condition_variable now_known_;
    bool known_ = false;
    std::optional<std::string> text_;
};

struct Point {
    int x = 0, y = 0;
    bool operator==(const Point&) const = default;
};

struct Shadow {
    float std = 0, density = 0;
    int dx = 0, dy = 0;
    bool operator==(const Shadow&) const = default;
    // How far it reaches past the window: three standard deviations and the offset.
    int margin() const {
        if (std <= 0 || density <= 0) return 0;
        return int(std::ceil(3 * std)) + std::max(std::abs(dx), std::abs(dy));
    }
};

struct HostWindow {
    uint32_t id = 0;

    // As the guest has it.
    Point at;
    int w = 0, h = 0, level = 0;
    bool visible = false, minimized = false;
    float alpha = 1;
    Shadow shadow;
    std::vector<uint32_t> pixels;       // the last frame: premultiplied ARGB words
    int frame_w = 0, frame_h = 0;

    // As it is on the host. No surface: it is not shown.
    std::unique_ptr<Surface> surface;
    xdg_surface* shell = nullptr;
    xdg_toplevel* toplevel = nullptr;
    xdg_popup* popup = nullptr;
    xx_zone_item_v1* item = nullptr;
    HostWindow* parent = nullptr;
    bool configured = false, mapped = false;
    uint32_t unanswered = 0;            // the serial of a configure event
    bool empty = false;                 // drawn as nothing: another program is used
    bool force = false;                 // draw without waiting for the last picture
    bool strayed = false;               // a popup moved before it was there
    bool dismissed = false;             // a popup the compositor took away
    std::optional<Point> place;         // in the zone, as the compositor says
    int margin = 0;                     // around it, for the shadow
    std::vector<uint8_t> shade;         // the shadow's alpha, window and margin
    int shade_w = 0, shade_h = 0;
    Shadow shaded;

    bool is_popup() const { return level >= kPopupLevel; }
    bool is_document() const { return level < kPanelLevel; }

    HostWindow() = default;
    HostWindow(const HostWindow&) = delete;
    HostWindow& operator=(const HostWindow&) = delete;
    ~HostWindow() { hide(); }
    void hide() {
        if (item) xx_zone_item_v1_destroy(item);
        if (toplevel) xdg_toplevel_destroy(toplevel);
        if (popup) xdg_popup_destroy(popup);
        if (shell) xdg_surface_destroy(shell);
        item = nullptr;
        toplevel = nullptr;
        popup = nullptr;
        shell = nullptr;
        surface.reset();
        parent = nullptr;
        configured = mapped = empty = force = strayed = false;
        unanswered = 0;
        place.reset();
    }
};

// The shadow the guest asked for: a Gaussian-blurred rectangle (a product of
// two error-function profiles) at the guest's density.
void cast_shadow(HostWindow& w) {
    const int sw = w.w + 2 * w.margin, sh = w.h + 2 * w.margin;
    if (sw == w.shade_w && sh == w.shade_h && w.shaded == w.shadow) return;
    w.shade_w = sw;
    w.shade_h = sh;
    w.shaded = w.shadow;
    w.shade.assign(size_t(sw) * size_t(sh), 0);
    if (!w.margin) return;
    const double k = 1.0 / (double(w.shadow.std) * std::sqrt(2.0));
    auto profile = [&](int n, int from, int length) {
        std::vector<double> v(static_cast<size_t>(n));
        for (int i = 0; i < n; i++) {
            const double c = i + 0.5;
            v[size_t(i)] = 0.5 * (std::erf((c - from) * k) - std::erf((c - from - length) * k));
        }
        return v;
    };
    const auto across = profile(sw, w.margin + w.shadow.dx, w.w), down = profile(sh, w.margin + w.shadow.dy, w.h);
    uint8_t* to = w.shade.data();
    for (int y = 0; y < sh; y++)
        for (int x = 0; x < sw; x++)
            *to++ = uint8_t(std::clamp(double(w.shadow.density) * across[size_t(x)] * down[size_t(y)], 0.0, 1.0) * 255 + 0.5);
}

// A premultiplied pixel at alpha/256 of itself.
uint32_t faded(uint32_t p, uint32_t alpha) {
    const uint32_t rb = (((p & 0x00FF00FF) * alpha) >> 8) & 0x00FF00FF;
    const uint32_t ag = ((p >> 8 & 0x00FF00FF) * alpha) & 0xFF00FF00;
    return ag | rb;
}

// The window over its shadow. Where the guest has drawn nothing yet it is
// transparent.
void paint(HostWindow& w, uint32_t* to) {
    const int sw = w.w + 2 * w.margin, sh = w.h + 2 * w.margin;
    const size_t count = size_t(sw) * size_t(sh);
    if (w.empty) {
        std::fill(to, to + count, 0u);
        return;
    }
    cast_shadow(w);
    for (size_t i = 0; i < count; i++) to[i] = uint32_t(w.shade[i]) << 24;
    const int cols = std::min(w.w, w.frame_w), rows = std::min(w.h, w.frame_h);
    for (int y = 0; y < rows; y++) {
        const uint32_t* from = w.pixels.data() + size_t(y) * size_t(w.frame_w);
        uint32_t* row = to + size_t(y + w.margin) * size_t(sw) + w.margin;
        for (int x = 0; x < cols; x++) {
            const uint32_t p = from[x], a = p >> 24, under = row[x] >> 24;
            row[x] = a == 0xFF ? p : p + ((under * (0xFF - a) + 0x7F) / 0xFF << 24);
        }
    }
    if (w.alpha < 1) {
        const uint32_t alpha = uint32_t(std::clamp(w.alpha, 0.0f, 1.0f) * 256);
        for (size_t i = 0; i < count; i++) to[i] = faded(to[i], alpha);
    }
}

// Where a popup is over its parent, as the guest has the two. The guest has
// seen to it that it is on the screen, so the compositor is not to adjust it.
xdg_positioner* positioner(xdg_wm_base* wm, const HostWindow& w) {
    xdg_positioner* p = xdg_wm_base_create_positioner(wm);
    xdg_positioner_set_size(p, w.w, w.h);
    xdg_positioner_set_anchor_rect(p, 0, 0, 1, 1);
    xdg_positioner_set_anchor(p, XDG_POSITIONER_ANCHOR_TOP_LEFT);
    xdg_positioner_set_gravity(p, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT);
    xdg_positioner_set_offset(p, w.at.x - w.parent->at.x, w.at.y - w.parent->at.y);
    return p;
}

}  // namespace

class LinuxDisplay final : public Display {
public:
    explicit LinuxDisplay(const DisplayOptions& options) : options_(options) {}
    ~LinuxDisplay() override;

    // False: there is no compositor to show windows on.
    bool connect();
    std::pair<int, int> size() const override { return {room_w_, room_h_}; }
    void update(uint32_t id, WindowUpdate u) override;
    void close(uint32_t id) override;
    int run(std::function<int()> work) override;
    void copying() override;
    void copied(std::optional<std::string> text) override;

private:
    static LinuxDisplay& of(void* data) { return *static_cast<LinuxDisplay*>(data); }

    void announced(uint32_t number, const std::string& interface, uint32_t version);
    void listen_to_seat();
    void wake() const;
    bool dispatch(int timeout_ms);
    void end_session();

    void take_updates();
    void take(HostWindow& w, WindowUpdate& u);
    void sync();
    void show(HostWindow& w);
    void show_popup(HostWindow& w);
    void shape(HostWindow& w);
    void put(HostWindow& w);
    void forget(HostWindow& w);
    void hide_popups_from(HostWindow& w);
    void set_parents();
    void draw_all();
    void activate(HostWindow& w);

    HostWindow* on(wl_surface* s);
    HostWindow* mapped_toplevel(uint32_t id);
    HostWindow* front_document();
    HostWindow* popup_parent();

    void entered(HostWindow* w);
    void left();
    void press_key(uint32_t code, bool down);
    void release_all_but(std::span<const uint32_t> still);
    void send_key(uint32_t code, int mac, bool down);
    void shortcut(int mac, uint32_t ch, uint32_t flags);
    void close_menus();
    void close_asked(HostWindow& w);

    void listen_to_clipboard();
    void offer_copied();
    void offer(std::shared_ptr<Copy> copy);
    void drop_refused();
    void get_pasted();
    void read_pasted();
    void end_pasted(std::optional<std::string> text, bool is_read = true);

    std::pair<double, double> guest_point();
    void mouse(int etype, int clicks);
    void moved() { mouse(buttons_ & kLeft ? 6 : buttons_ & kRight ? 7 : 5, 0); }
    void button(uint32_t code, bool down);
    void scroll();

    static constexpr int kLeft = 1, kRight = 2;

    const DisplayOptions options_;
    int room_w_ = 0, room_h_ = 0;

    // The connection, and what the compositor has.
    wl_display* display_ = nullptr;
    wl_registry* registry_ = nullptr;
    wl_compositor* compositor_ = nullptr;
    wl_shm* shm_ = nullptr;
    wl_seat* seat_ = nullptr;
    wl_output* output_ = nullptr;
    int output_w_ = 0, output_h_ = 0, output_scale_ = 1;
    xdg_wm_base* wm_ = nullptr;
    xdg_activation_v1* activation_ = nullptr;
    wp_cursor_shape_manager_v1* cursors_ = nullptr;
    xx_zone_manager_v1* zones_ = nullptr;
    xx_zone_v1* zone_ = nullptr;
    wl_data_device_manager* data_manager_ = nullptr;
    wl_data_device* data_ = nullptr;
    wl_pointer* pointer_ = nullptr;
    wl_keyboard* wl_keyboard_ = nullptr;
    wp_cursor_shape_device_v1* cursor_ = nullptr;
    std::string token_;                 // the user started this program: for its first window

    int wake_ = -1, signals_ = -1;
    std::mutex mutex_;
    std::map<uint32_t, WindowUpdate> pending_;
    std::set<uint32_t> closed_;
    std::shared_ptr<Copy> copy_;        // what the guest copied last
    bool copy_is_new_ = false;          // it goes on the clipboard
    bool copied_again_ = false;         // before it was known what the one before is

    std::map<uint32_t, HostWindow> windows_;
    std::vector<HostWindow*> popups_;   // shown, each over the one before
    uint32_t front_ = 0;                // the document used last

    // The keyboard.
    Keyboard keyboard_;
    HostWindow* focus_ = nullptr;
    bool active_ = false, ever_active_ = false;
    std::optional<Clock::time_point> leaving_;
    std::map<uint32_t, int> held_;      // evdev code -> Mac key code
    uint32_t repeated_ = 0;
    std::optional<Clock::time_point> repeat_at_;
    int repeat_rate_ = 25, repeat_delay_ = 600;
    uint32_t serial_ = 0;

    // The clipboard.
    struct Offered {
        LinuxDisplay& display;
        std::shared_ptr<Copy> copy;
    };
    std::string own_type_;              // offered with what is copied here, to know it by
    wl_data_source* source_ = nullptr;  // the last one, unless it was refused or replaced
    std::set<wl_data_source*> sources_; // while there is one, the clipboard is the guest's
    std::string source_type_;           // the type only `source_` has
    int offers_ = 0;
    int unanswered_ = 0;                // the compositor has not said whether it takes it
    std::shared_ptr<Copy> offered_;     // what it has; whether that was ever taken, or not at all
    bool taken_ = false, refused_ = false;
    std::unique_ptr<Offer> new_offer_, clipboard_, dragged_;
    int pasting_ = -1;                  // where the clipboard's text comes from
    std::string pasted_, known_;        // `known_`: what it had when it was last read
    Clock::time_point paste_until_{};

    // The pointer.
    HostWindow* under_ = nullptr;
    double px_ = 0, py_ = 0;            // on the surface
    int buttons_ = 0;
    uint32_t pressed_ = 0;              // the window it was pressed in, and where that was
    Point pressed_at_;
    std::optional<Point> pressed_place_;
    std::pair<double, double> last_{};
    int clicks_ = 0;
    Clock::time_point last_click_{};
    std::pair<double, double> last_click_at_{};
    double wheel_x_ = 0, wheel_y_ = 0, axis_x_ = 0, axis_y_ = 0;
    bool continuous_ = false;
};

LinuxDisplay::~LinuxDisplay() {
    while (!popups_.empty()) hide_popups_from(*popups_.back());
    windows_.clear();
    new_offer_.reset();
    clipboard_.reset();
    dragged_.reset();
    if (display_) {
        wl_display_flush(display_);
        wl_display_disconnect(display_);
    }
    for (int fd : {wake_, signals_, pasting_})
        if (fd >= 0) ::close(fd);
}

// ---- connecting -------------------------------------------------------------

void LinuxDisplay::announced(uint32_t number, const std::string& interface, uint32_t version) {
    auto bind = [&]<class T>(T*& to, const wl_interface& wanted, uint32_t most) {
        if (to || interface != wanted.name) return;
        to = static_cast<T*>(wl_registry_bind(registry_, number, &wanted, std::min(version, most)));
    };
    bind(compositor_, wl_compositor_interface, 6);
    bind(shm_, wl_shm_interface, 1);
    bind(seat_, wl_seat_interface, 8);
    bind(output_, wl_output_interface, 2);
    bind(data_manager_, wl_data_device_manager_interface, 3);
    bind(wm_, xdg_wm_base_interface, 3);
    bind(activation_, xdg_activation_v1_interface, 1);
    bind(cursors_, wp_cursor_shape_manager_v1_interface, 1);
    bind(zones_, xx_zone_manager_v1_interface, 1);
}

bool LinuxDisplay::connect() {
    static const wl_registry_listener kRegistry = {
        .global = [](void* data, wl_registry*, uint32_t number, const char* interface,
                     uint32_t version) { of(data).announced(number, interface, version); },
        .global_remove = [](void*, wl_registry*, uint32_t) {},
    };
    static const xdg_wm_base_listener kWm = {
        .ping = [](void*, xdg_wm_base* wm, uint32_t serial) { xdg_wm_base_pong(wm, serial); },
    };
    static const wl_output_listener kOutput = {
        .geometry = [](void*, wl_output*, int32_t, int32_t, int32_t, int32_t, int32_t, const char*, const char*,
                       int32_t) {},
        .mode =
            [](void* data, wl_output*, uint32_t flags, int32_t width, int32_t height, int32_t) {
                if (!(flags & WL_OUTPUT_MODE_CURRENT)) return;
                of(data).output_w_ = width;
                of(data).output_h_ = height;
            },
        .done = [](void*, wl_output*) {},
        .scale = [](void* data, wl_output*, int32_t scale) { of(data).output_scale_ = std::max(scale, 1); },
    };
    static const xx_zone_v1_listener kZone = {
        .size =
            [](void* data, xx_zone_v1* zone, int32_t width, int32_t height) {
                LinuxDisplay& d = of(data);
                if (width < 0 || height < 0) {          // there is no zone to be had
                    xx_zone_v1_destroy(zone);
                    d.zone_ = nullptr;
                } else if (!d.room_w_ && width && height) {
                    // The guest's display is as large as this from its start on.
                    d.room_w_ = width;
                    d.room_h_ = height;
                }
            },
        .handle = [](void*, xx_zone_v1*, const char*) {},
        .done = [](void*, xx_zone_v1*) {},
        .item_blocked = [](void*, xx_zone_v1*, xx_zone_item_v1*) {},
        .item_entered = [](void*, xx_zone_v1*, xx_zone_item_v1*) {},
        .item_left = [](void*, xx_zone_v1*, xx_zone_item_v1*) {},
    };

    display_ = wl_display_connect(nullptr);
    if (!display_) return false;
    registry_ = wl_display_get_registry(display_);
    wl_registry_add_listener(registry_, &kRegistry, this);
    wl_display_roundtrip(display_);
    if (!compositor_ || !shm_ || !seat_ || !wm_) return false;
    xdg_wm_base_add_listener(wm_, &kWm, nullptr);
    if (output_) wl_output_add_listener(output_, &kOutput, this);
    if (zones_) {
        zone_ = xx_zone_manager_v1_get_zone(zones_, nullptr);
        xx_zone_v1_add_listener(zone_, &kZone, this);
    }
    listen_to_seat();
    listen_to_clipboard();
    wl_display_roundtrip(display_);
    if (!room_w_) {
        room_w_ = output_w_ ? output_w_ / output_scale_ : 1024;
        room_h_ = output_h_ ? output_h_ / output_scale_ : 768;
    }
    token_ = getenv("XDG_ACTIVATION_TOKEN");
    ::unsetenv("XDG_ACTIVATION_TOKEN");

    // Ended from outside (at logout), the guest ends in order too. Threads
    // started from here on leave these signals to run().
    sigset_t ends;
    sigemptyset(&ends);
    for (int s : {SIGTERM, SIGINT, SIGHUP}) sigaddset(&ends, s);
    pthread_sigmask(SIG_BLOCK, &ends, nullptr);
    signals_ = signalfd(-1, &ends, SFD_CLOEXEC | SFD_NONBLOCK);
    std::signal(SIGPIPE, SIG_IGN);
    wake_ = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    return true;
}

void LinuxDisplay::wake() const {
    const uint64_t one = 1;
    [[maybe_unused]] ssize_t n = ::write(wake_, &one, sizeof one);
}

// ---- from the emulation thread ----------------------------------------------

void LinuxDisplay::update(uint32_t id, WindowUpdate u) {
    {
        std::lock_guard g(mutex_);
        WindowUpdate& p = pending_[id];
        // a geometry-only update keeps a frame that is still pending, with its own size
        if (p.has_frame && !u.has_frame) {
            u.has_frame = true;
            u.frame = std::move(p.frame);
            u.rowbytes = p.rowbytes;
            u.frame_width = p.frame_width;
            u.frame_height = p.frame_height;
            u.frame_alpha = p.frame_alpha;
        }
        if (!u.restack) u.restack = p.restack;
        p = std::move(u);
        closed_.erase(id);
    }
    wake();
}

void LinuxDisplay::close(uint32_t id) {
    {
        std::lock_guard g(mutex_);
        pending_.erase(id);
        closed_.insert(id);
    }
    wake();
}

// ---- windows ----------------------------------------------------------------

HostWindow* LinuxDisplay::on(wl_surface* s) {
    if (!s) return nullptr;
    for (auto& [id, w] : windows_)
        if (w.surface && w.surface->surface == s) return &w;
    return nullptr;
}

HostWindow* LinuxDisplay::mapped_toplevel(uint32_t id) {
    auto it = windows_.find(id);
    return it != windows_.end() && it->second.toplevel && it->second.mapped ? &it->second : nullptr;
}

HostWindow* LinuxDisplay::front_document() {
    if (HostWindow* w = mapped_toplevel(front_); w && !w->minimized) return w;
    for (auto& [id, w] : windows_)
        if (w.is_document() && w.toplevel && w.mapped && !w.minimized) return &w;
    return nullptr;
}

void LinuxDisplay::take_updates() {
    std::map<uint32_t, WindowUpdate> pending;
    std::set<uint32_t> closed;
    {
        std::lock_guard g(mutex_);
        pending.swap(pending_);
        closed.swap(closed_);
    }
    for (uint32_t id : closed) {
        auto it = windows_.find(id);
        if (it == windows_.end()) continue;
        forget(it->second);
        windows_.erase(it);
    }
    for (auto& [id, u] : pending) {
        if (u.width <= 1 || u.height <= 1) continue;
        auto it = windows_.find(id);
        if (it == windows_.end()) {
            if (!u.has_frame) continue;             // nothing to show yet
            it = windows_.try_emplace(id).first;
            it->second.id = id;
        }
        take(it->second, u);
    }
}

void LinuxDisplay::take(HostWindow& w, WindowUpdate& u) {
    // What was a menu cannot become a document, nor the other way round.
    if ((w.level >= kPopupLevel) != (u.level >= kPopupLevel)) forget(w);
    if (u.has_frame && u.frame_width > 0 && u.frame_height > 0 && u.rowbytes >= uint32_t(u.frame_width) * 4 &&
        u.frame.size() >= size_t(u.rowbytes) * size_t(u.frame_height)) {
        w.frame_w = u.frame_width;
        w.frame_h = u.frame_height;
        w.pixels.resize(size_t(w.frame_w) * size_t(w.frame_h));
        uint32_t* to = w.pixels.data();
        for (int y = 0; y < w.frame_h; y++) {
            const uint8_t* from = u.frame.data() + size_t(y) * u.rowbytes;
            for (int x = 0; x < w.frame_w; x++, from += 4) {
                const uint32_t a = u.frame_alpha ? from[0] : 0xFF;
                *to++ = a << 24 | uint32_t(from[1]) << 16 | uint32_t(from[2]) << 8 | from[3];
            }
        }
    }
    const Point at{u.x, u.y};
    const Shadow shadow{u.shadow_std, u.shadow_density, u.shadow_dx, u.shadow_dy};
    const bool moved = at != w.at, resized = u.width != w.w || u.height != w.h || shadow != w.shadow;
    const bool redrawn = u.has_frame || resized || u.alpha != w.alpha;
    const bool returns = u.visible && w.minimized, goes = u.minimized && !w.minimized;
    w.at = at;
    w.w = u.width;
    w.h = u.height;
    w.level = u.level;
    w.alpha = u.alpha;
    w.shadow = shadow;
    w.visible = u.visible;
    w.minimized = u.minimized;
    if (!w.visible) w.dismissed = false;
    if (!w.visible && !w.minimized) forget(w);
    if (!w.surface) return;
    if (redrawn) w.surface->stale = true;
    if (resized) shape(w);
    if (resized || moved) put(w);
    // A picture of its new size takes the new place with it.
    if (moved && !w.surface->stale && w.mapped) wl_surface_commit(w.surface->surface);
    if (goes && w.toplevel) {
        set_parents();                              // what belongs to it stays
        xdg_toplevel_set_minimized(w.toplevel);
    }
    // The guest brought it back, or to the front, by itself.
    if (w.is_document() && (returns || (u.restack > 0 && w.id != front_))) {
        front_ = w.id;
        if (focus_ != &w) activate(w);
    }
}

// Its size, and what of it takes the pointer (its shadow does not).
void LinuxDisplay::shape(HostWindow& w) {
    w.margin = w.shadow.margin();
    if (w.toplevel) {
        xdg_toplevel_set_min_size(w.toplevel, w.w, w.h);
        xdg_toplevel_set_max_size(w.toplevel, w.w, w.h);
    }
    xdg_surface_set_window_geometry(w.shell, w.margin, w.margin, w.w, w.h);
    wl_region* takes = wl_compositor_create_region(compositor_);
    if (!w.empty) wl_region_add(takes, w.margin, w.margin, w.w, w.h);
    wl_surface_set_input_region(w.surface->surface, takes);
    wl_region_destroy(takes);
}

// Where the guest has it.
void LinuxDisplay::put(HostWindow& w) {
    if (w.item) xx_zone_item_v1_set_position(w.item, w.at.x, w.at.y);
    if (!w.popup) return;
    w.strayed = !w.mapped;
    if (w.strayed || xdg_popup_get_version(w.popup) < XDG_POPUP_REPOSITION_SINCE_VERSION) return;
    // Those over it would move with it, and are not to.
    for (auto it = std::find(popups_.begin(), popups_.end(), &w); it != popups_.end(); ++it) {
        if (!(*it)->mapped) continue;
        xdg_positioner* p = positioner(wm_, **it);
        xdg_popup_reposition((*it)->popup, p, 0);
        xdg_positioner_destroy(p);
    }
}

void LinuxDisplay::show(HostWindow& w) {
    static const xdg_surface_listener kShell = {
        .configure =
            [](void* data, xdg_surface*, uint32_t serial) {
                auto* w = static_cast<HostWindow*>(data);
                w->unanswered = serial;
                w->configured = true;
                w->surface->stale = true;
            },
    };
    static const xdg_toplevel_listener kToplevel = {
        .configure = [](void*, xdg_toplevel*, int32_t, int32_t, wl_array*) {},
        .close =
            [](void* data, xdg_toplevel* toplevel) {
                for (auto& [id, w] : of(data).windows_)
                    if (w.toplevel == toplevel) return of(data).close_asked(w);
            },
        .configure_bounds = [](void*, xdg_toplevel*, int32_t, int32_t) {},
        .wm_capabilities = [](void*, xdg_toplevel*, wl_array*) {},
    };
    static const xx_zone_item_v1_listener kItem = {
        .frame_extents = [](void*, xx_zone_item_v1*, int32_t, int32_t, int32_t, int32_t) {},
        .position = [](void* data, xx_zone_item_v1*, int32_t x,
                       int32_t y) { static_cast<HostWindow*>(data)->place = Point{x, y}; },
        .position_failed = [](void*, xx_zone_item_v1*) {},
        .closed = [](void*, xx_zone_item_v1*) {},
    };

    if (w.is_popup() && !(w.parent = popup_parent())) return;   // it waits for a window to be over
    w.surface = std::make_unique<Surface>(compositor_, shm_);
    w.shell = xdg_wm_base_get_xdg_surface(wm_, w.surface->surface);
    xdg_surface_add_listener(w.shell, &kShell, &w);
    if (w.is_popup()) {
        show_popup(w);
    } else {
        w.toplevel = xdg_surface_get_toplevel(w.shell);
        xdg_toplevel_add_listener(w.toplevel, &kToplevel, this);
        xdg_toplevel_set_title(w.toplevel, options_.name.c_str());
        if (!options_.app_id.empty()) xdg_toplevel_set_app_id(w.toplevel, options_.app_id.c_str());
        if (!w.is_document() && (w.parent = front_document()))
            xdg_toplevel_set_parent(w.toplevel, w.parent->toplevel);
        if (zone_) {
            w.item = xx_zone_manager_v1_get_zone_item(zones_, w.toplevel);
            xx_zone_item_v1_add_listener(w.item, &kItem, &w);
            xx_zone_v1_add_item(zone_, w.item);
            put(w);
        }
    }
    shape(w);
    wl_surface_commit(w.surface->surface);
}

// What a popup is over: the last popup, or the window the user is at.
HostWindow* LinuxDisplay::popup_parent() {
    if (!popups_.empty()) return popups_.back()->mapped ? popups_.back() : nullptr;
    for (HostWindow* w : {buttons_ ? mapped_toplevel(pressed_) : nullptr, under_, focus_, front_document()})
        if (w && w->toplevel && w->mapped) return w;
    for (auto& [id, w] : windows_)
        if (w.toplevel && w.mapped && !w.minimized) return &w;
    return nullptr;
}

void LinuxDisplay::show_popup(HostWindow& w) {
    static const xdg_popup_listener kPopup = {
        .configure = [](void*, xdg_popup*, int32_t, int32_t, int32_t, int32_t) {},
        .popup_done =
            [](void* data, xdg_popup* popup) {
                LinuxDisplay& d = of(data);
                for (HostWindow* w : d.popups_) {
                    if (w->popup != popup) continue;
                    d.close_menus();
                    w->dismissed = true;
                    return d.hide_popups_from(*w);
                }
            },
        .repositioned = [](void*, xdg_popup*, uint32_t) {},
    };
    xdg_positioner* p = positioner(wm_, w);
    w.popup = xdg_surface_get_popup(w.shell, w.parent->shell, p);
    xdg_positioner_destroy(p);
    xdg_popup_add_listener(w.popup, &kPopup, this);
    popups_.push_back(&w);
}

// Popups end from the last to the first; those the guest still has are shown
// anew by the next sync().
void LinuxDisplay::hide_popups_from(HostWindow& w) {
    auto from = std::find(popups_.begin(), popups_.end(), &w);
    if (from == popups_.end()) return;
    const std::vector<HostWindow*> gone(from, popups_.end());
    popups_.erase(from, popups_.end());
    for (auto it = gone.rbegin(); it != gone.rend(); ++it) {
        if (under_ == *it) under_ = nullptr;
        (*it)->hide();
    }
}

// Takes a window off the host, and out of everything that knows it.
void LinuxDisplay::forget(HostWindow& w) {
    if (!w.surface) return;
    // The compositor says nothing any more of a button that is held in it.
    if (buttons_ && pressed_ == w.id)
        for (uint32_t code : {uint32_t(BTN_LEFT), uint32_t(BTN_RIGHT)}) button(code, false);
    if (w.popup) return hide_popups_from(w);
    for (HostWindow* p : popups_)
        if (p->parent == &w) {
            hide_popups_from(*p);
            break;
        }
    for (auto& [id, other] : windows_)
        if (other.parent == &w) {
            other.parent = nullptr;
            xdg_toplevel_set_parent(other.toplevel, nullptr);
        }
    if (under_ == &w) under_ = nullptr;
    if (focus_ == &w) {
        focus_ = nullptr;
        leaving_ = Clock::now() + kLeaving;
    }
    w.hide();
}

// Shows what the guest shows and the host does not yet, the lowest first.
void LinuxDisplay::sync() {
    std::vector<HostWindow*> missing;
    for (auto& [id, w] : windows_)
        if (w.visible && !w.surface && !w.dismissed) missing.push_back(&w);
    std::stable_sort(missing.begin(), missing.end(), [](auto* a, auto* b) { return a->level < b->level; });
    for (HostWindow* w : missing) show(*w);
    set_parents();
}

// Panels and the menu bar go with the document in front.
void LinuxDisplay::set_parents() {
    HostWindow* front = front_document();
    for (auto& [id, w] : windows_) {
        if (!w.toplevel || w.is_document() || w.parent == front) continue;
        w.parent = front;
        xdg_toplevel_set_parent(w.toplevel, front ? front->toplevel : nullptr);
    }
}

void LinuxDisplay::draw_all() {
    for (auto& [id, w] : windows_) {
        if (!w.surface) continue;
        const bool empty = w.toplevel && !w.is_document() && ever_active_ && !active_;
        if (empty != w.empty) {
            w.empty = empty;
            w.force = w.surface->stale = true;
            shape(w);
        }
        if (!w.configured || !w.surface->stale || (w.mapped && !w.force && !w.surface->rested())) continue;
        if (w.unanswered) xdg_surface_ack_configure(w.shell, w.unanswered);
        w.unanswered = 0;
        if (!w.surface->draw(w.w + 2 * w.margin, w.h + 2 * w.margin, [&](uint32_t* to) { paint(w, to); })) continue;
        w.force = false;
        if (w.mapped) continue;
        w.mapped = true;
        if (w.strayed) put(w);
        if (w.is_document() && !token_.empty() && activation_) {
            xdg_activation_v1_activate(activation_, token_.c_str(), w.surface->surface);
            token_.clear();
        }
        wake();                                     // others may have waited for it
    }
}

// The guest wants this window in front: the compositor allows it to the
// program the user is at.
void LinuxDisplay::activate(HostWindow& w) {
    struct Request {
        LinuxDisplay& display;
        uint32_t id;
    };
    static const xdg_activation_token_v1_listener kToken = {
        .done =
            [](void* data, xdg_activation_token_v1* token, const char* text) {
                std::unique_ptr<Request> r(static_cast<Request*>(data));
                if (HostWindow* w = r->display.mapped_toplevel(r->id))
                    xdg_activation_v1_activate(r->display.activation_, text, w->surface->surface);
                xdg_activation_token_v1_destroy(token);
            },
    };
    if (!activation_ || !focus_ || !focus_->surface) return;
    xdg_activation_token_v1* token = xdg_activation_v1_get_activation_token(activation_);
    xdg_activation_token_v1_add_listener(token, &kToken, new Request{*this, w.id});
    xdg_activation_token_v1_set_serial(token, serial_, seat_);
    xdg_activation_token_v1_set_surface(token, focus_->surface->surface);
    if (!options_.app_id.empty()) xdg_activation_token_v1_set_app_id(token, options_.app_id.c_str());
    xdg_activation_token_v1_commit(token);
}

// Only the guest closes its windows: this is how it is asked to.
void LinuxDisplay::close_asked(HostWindow& w) {
    if (!w.is_document()) return shortcut(kKeyQ, 'q', kFlagNonCoalesced | kFlagCommand);
    if (w.id != front_) {
        front_ = w.id;
        with_input([&](Input& in) {
            if (in.front) in.front(w.id);
        });
    }
    shortcut(kKeyW, 'w', kFlagNonCoalesced | kFlagCommand);
}

// ---- the keyboard -----------------------------------------------------------

void LinuxDisplay::shortcut(int mac, uint32_t ch, uint32_t flags) {
    with_input([&](Input& in) {
        if (!in.key) return;
        in.key(mac, ch, true, flags);
        in.key(mac, ch, false, flags);
    });
}

// The guest tracks a menu until it is told: the user is elsewhere now.
void LinuxDisplay::close_menus() {
    if (std::any_of(popups_.begin(), popups_.end(), [](auto* w) { return w->level == kMenuLevel; }))
        shortcut(kKeyEscape, 0x1B, kFlagNonCoalesced);
}

void LinuxDisplay::send_key(uint32_t code, int mac, bool down) {
    const uint32_t ch = keyboard_.character(code, mac), flags = keyboard_.flags();
    with_input([&](Input& in) {
        if (in.key) in.key(mac, ch, down, flags);
    });
}

void LinuxDisplay::press_key(uint32_t code, bool down) {
    const int mac = mac_keycode(code);
    if (mac < 0 || down == held_.contains(code)) return;
    if (down) held_[code] = mac;
    else held_.erase(code);
    if (down && (refused_ || ((keyboard_.flags() & kFlagCommand) && (keyboard_.character(code, mac) | 0x20) == 'v'))) get_pasted();
    if (down && repeat_rate_ > 0 && keyboard_.repeats(code)) {
        repeated_ = code;
        repeat_at_ = Clock::now() + milliseconds(repeat_delay_);
    } else if (!down && code == repeated_) {
        repeat_at_.reset();
    }
    send_key(code, mac, down);
}

// Those of the held keys that are not among `still` were released where nobody
// said so.
void LinuxDisplay::release_all_but(std::span<const uint32_t> still) {
    const auto held = held_;
    for (const auto& [code, mac] : held)
        if (std::find(still.begin(), still.end(), code) == still.end()) press_key(code, false);
}

// A window has the keyboard, or, with nullptr, one that is gone by now.
void LinuxDisplay::entered(HostWindow* w) {
    focus_ = w;
    leaving_.reset();
    active_ = ever_active_ = true;
    if (!w || !w->is_document()) return;
    const bool other = w->id != front_;
    front_ = w->id;
    // The user came to it past the guest: by the taskbar, or by a key. (A
    // click in it says so to the guest itself.)
    if (w->minimized || (other && under_ != w))
        with_input([&](Input& in) {
            if (w->minimized && in.restore) in.restore(w->id);
            else if (!w->minimized && in.front) in.front(w->id);
        });
}

// Another program has the keyboard.
void LinuxDisplay::left() {
    leaving_.reset();
    active_ = false;
    repeat_at_.reset();
    release_all_but({});
    close_menus();
}

// ---- the clipboard ----------------------------------------------------------

void LinuxDisplay::copying() {
    {
        std::lock_guard g(mutex_);
        // It is still being said what the one before is: that will be this.
        if (copy_ && !copy_->is_known()) copied_again_ = true;
        else copy_ = std::make_shared<Copy>();
        copy_is_new_ = true;
    }
    wake();
}

void LinuxDisplay::copied(std::optional<std::string> text) {
    {
        std::lock_guard g(mutex_);
        if (!copy_ || copy_->is_known()) copy_ = std::make_shared<Copy>(), copy_is_new_ = true;
        // It was offered as text.
        if (!text) copy_is_new_ = true;
        copy_->is(std::move(text));
    }
    wake();
}

void LinuxDisplay::offer_copied() {
    std::shared_ptr<Copy> copy;
    bool again;
    {
        std::lock_guard g(mutex_);
        if (!std::exchange(copy_is_new_, false)) return;
        again = std::exchange(copied_again_, false);
        copy = copy_;
    }
    if (copy == offered_) {
        // Another program has copied since, which is newer, unless the guest
        // did so once more.
        const bool is_replaced = taken_ && !source_;
        if (is_replaced ? !again : copy->may_be_text()) return;
        if (is_replaced) taken_ = false;
    }
    offer(copy);
}

// Puts what the guest copied on the clipboard. The compositor takes that only
// from the program that is used.
void LinuxDisplay::offer(std::shared_ptr<Copy> copy) {
    if (!data_) return;
    if (pasting_ >= 0) end_pasted(std::nullopt);
    clipboard_.reset();
    static const wl_data_source_listener kSource = {
        .target = [](void*, wl_data_source*, const char*) {},
        .send =
            [](void* data, wl_data_source*, const char*, int32_t fd) {
                // The guest may still be asked, and the reader may take its time.
                std::thread([copy = static_cast<Offered*>(data)->copy, fd] {
                    const std::string text = copy->text();
                    for (size_t sent = 0; sent < text.size();) {
                        const ssize_t n = ::write(fd, text.data() + sent, text.size() - sent);
                        if (n <= 0) break;
                        sent += size_t(n);
                    }
                    ::close(fd);
                }).detach();
            },
        .cancelled =
            [](void* data, wl_data_source* source) {
                const std::unique_ptr<Offered> offered(static_cast<Offered*>(data));
                if (offered->display.source_ == source) offered->display.source_ = nullptr;
                offered->display.sources_.erase(source);
                wl_data_source_destroy(source);
            },
        .dnd_drop_performed = [](void*, wl_data_source*) {},
        .dnd_finished = [](void*, wl_data_source*) {},
        .action = [](void*, wl_data_source*, uint32_t) {},
    };
    static const wl_callback_listener kAnswered = {
        .done =
            [](void* data, wl_callback* callback, uint32_t) {
                wl_callback_destroy(callback);
                LinuxDisplay& d = *static_cast<LinuxDisplay*>(data);
                if (--d.unanswered_) return;
                // One it takes is the selection by now. That it refuses one a
                // compositor need not say: it does not hold up the others'.
                d.refused_ = !d.taken_;
                if (d.refused_) d.sources_.erase(d.source_);
            },
    };
    // The one before is cancelled by this one, unless it was refused.
    drop_refused();
    source_ = wl_data_device_manager_create_data_source(data_manager_);
    source_type_ = std::format("{}.{}", own_type_, ++offers_);
    sources_.insert(source_);
    wl_data_source_add_listener(source_, &kSource, new Offered{*this, copy});
    if (copy->may_be_text())
        for (const char* type : kTextTypes) wl_data_source_offer(source_, type);
    wl_data_source_offer(source_, source_type_.c_str());
    wl_data_device_set_selection(data_, source_, serial_);
    taken_ = false;
    offered_ = std::move(copy);
    unanswered_++;
    wl_callback_add_listener(wl_display_sync(display_), &kAnswered, this);
}

void LinuxDisplay::drop_refused() {
    if (!std::exchange(refused_, false) || !source_) return;
    delete static_cast<Offered*>(wl_data_source_get_user_data(source_));
    wl_data_source_destroy(std::exchange(source_, nullptr));
}

// The user may be about to paste: gets the text the clipboard has, if the guest
// does not have it yet and copied nothing itself since. If there is none the
// guest hears that: what it has from before is not to be pasted.
void LinuxDisplay::get_pasted() {
    if (pasting_ >= 0) return;
    // It copied something while another program was used: now that can be offered,
    // unless what the clipboard has is not what it had before.
    if (refused_ && (!clipboard_ || clipboard_->types.empty())) return offer(offered_);
    if (unanswered_ || !clipboard_) return;
    {
        std::lock_guard g(mutex_);
        if (copy_is_new_) return;
    }
    bool wanted = false;
    with_input([&](Input& in) { wanted = bool(in.paste); });
    if (!wanted) return;
    const std::unique_ptr<Offer> offer = std::move(clipboard_);
    const auto type = std::find_if(std::begin(kTextTypes), std::end(kTextTypes),
                                   [&](const char* t) { return offer->types.contains(t); });
    with_input([](Input& in) {
        if (in.paste_coming) in.paste_coming();
    });
    int fds[2];
    if (type == std::end(kTextTypes) || ::pipe2(fds, O_CLOEXEC) < 0) return end_pasted(std::string());
    wl_data_offer_receive(offer->offer, *type, fds[1]);
    ::close(fds[1]);
    ::fcntl(fds[0], F_SETFL, O_NONBLOCK);
    pasting_ = fds[0];
    pasted_.clear();
    paste_until_ = Clock::now() + kPasting;
}

void LinuxDisplay::read_pasted() {
    if (pasting_ < 0) return;
    char part[16384];
    ssize_t n;
    while ((n = ::read(pasting_, part, sizeof part)) > 0 && pasted_.size() <= kMostText)
        pasted_.append(part, size_t(n));
    if (n == 0) end_pasted(std::move(pasted_));
    else if (n > 0 || errno != EAGAIN || Clock::now() >= paste_until_) end_pasted(std::string(), false);
}

// Without `is_read` there may have been a text: nobody knows what it was.
void LinuxDisplay::end_pasted(std::optional<std::string> text, bool is_read) {
    if (pasting_ >= 0) ::close(pasting_);
    pasting_ = -1;
    if (text && refused_) {
        if (is_read && *text == known_) {
            offer(offered_);
            text.reset();
        } else {
            // Another program has copied since, or may have: that is the last one.
            drop_refused();
            taken_ = true;
        }
    }
    if (text && is_read) known_ = *text;
    with_input([&](Input& in) {
        if (in.paste) in.paste(std::move(text));
    });
}

void LinuxDisplay::listen_to_clipboard() {
    static const wl_data_offer_listener kOffer = {
        .offer = [](void* data, wl_data_offer*, const char* type) { static_cast<Offer*>(data)->types.insert(type); },
        .source_actions = [](void*, wl_data_offer*, uint32_t) {},
        .action = [](void*, wl_data_offer*, uint32_t) {},
    };
    static const wl_data_device_listener kData = {
        .data_offer =
            [](void* data, wl_data_device*, wl_data_offer* offer) {
                auto fresh = std::make_unique<Offer>();
                fresh->offer = offer;
                wl_data_offer_add_listener(offer, &kOffer, fresh.get());
                of(data).new_offer_ = std::move(fresh);
            },
        // Nothing can be dropped on the guest yet.
        .enter =
            [](void* data, wl_data_device*, uint32_t serial, wl_surface*, wl_fixed_t, wl_fixed_t, wl_data_offer* offer) {
                of(data).dragged_ = std::move(of(data).new_offer_);
                if (offer) wl_data_offer_accept(offer, serial, nullptr);
            },
        .leave = [](void* data, wl_data_device*) { of(data).dragged_.reset(); },
        .motion = [](void*, wl_data_device*, uint32_t, wl_fixed_t, wl_fixed_t) {},
        .drop = [](void* data, wl_data_device*) { of(data).dragged_.reset(); },
        .selection =
            [](void* data, wl_data_device*, wl_data_offer* offer) {
                LinuxDisplay& d = of(data);
                // One without any types: there is nothing.
                d.clipboard_ = offer ? std::move(d.new_offer_) : std::make_unique<Offer>();
                const auto& types = d.clipboard_->types;
                const bool is_own = std::any_of(types.begin(), types.end(),
                                                [&](const auto& t) { return t.starts_with(d.own_type_); });
                if (types.contains(d.source_type_)) d.taken_ = true, d.refused_ = false, d.known_.clear();
                // What was copied here the guest has.
                if (is_own || !d.sources_.empty()) d.clipboard_.reset();
            },
    };
    if (!data_manager_) return;
    std::random_device random;
    own_type_ = std::format("application/x-champagne-{:08x}{:08x}", random(), random());
    data_ = wl_data_device_manager_get_data_device(data_manager_, seat_);
    wl_data_device_add_listener(data_, &kData, this);
}

// ---- the pointer ------------------------------------------------------------

std::pair<double, double> LinuxDisplay::guest_point() {
    if (!under_) return last_;
    Point origin = under_->at;
    if (buttons_ && under_->id == pressed_) {
        origin = pressed_at_;
        if (pressed_place_ && under_->place) {
            origin.x += under_->place->x - pressed_place_->x;
            origin.y += under_->place->y - pressed_place_->y;
        }
    }
    return last_ = {origin.x + px_ - under_->margin, origin.y + py_ - under_->margin};
}

void LinuxDisplay::mouse(int etype, int clicks) {
    const auto at = guest_point();
    const uint32_t flags = keyboard_.flags();
    with_input([&](Input& in) {
        if (in.mouse) in.mouse(etype, at.first, at.second, clicks, flags);
    });
}

void LinuxDisplay::button(uint32_t code, bool down) {
    if (code != BTN_LEFT && code != BTN_RIGHT) return;
    const int which = code == BTN_LEFT ? kLeft : kRight;
    if (!down) {
        if (!(buttons_ & which)) return;
        mouse(which == kLeft ? 2 : 4, std::max(clicks_, 1));
        buttons_ &= ~which;
        return;
    }
    if (!under_) return;
    get_pasted();
    const auto now = Clock::now();
    const auto at = guest_point();
    const bool again = clicks_ && now - last_click_ <= kDoubleClick &&
                       std::abs(at.first - last_click_at_.first) <= kDoubleClickDistance &&
                       std::abs(at.second - last_click_at_.second) <= kDoubleClickDistance;
    clicks_ = again ? clicks_ + 1 : 1;
    last_click_ = now;
    last_click_at_ = at;
    if (!buttons_) {
        pressed_ = under_->id;
        pressed_at_ = under_->at;
        pressed_place_ = under_->place;
    }
    buttons_ |= which;
    mouse(which == kLeft ? 1 : 3, clicks_);
}

// What the axis events of one frame add up to. The guest's positive is up and
// left.
void LinuxDisplay::scroll() {
    const bool wheel = wheel_x_ || wheel_y_;
    if (wheel || axis_x_ || axis_y_) {
        const auto at = guest_point();
        const double dy = wheel ? -wheel_y_ : -axis_y_ / kPixelsPerLine;
        const double dx = wheel ? -wheel_x_ : -axis_x_ / kPixelsPerLine;
        const bool continuous = !wheel && continuous_;
        with_input([&](Input& in) {
            if (in.scroll) in.scroll(at.first, at.second, dy, dx, dy * kPixelsPerLine, dx * kPixelsPerLine, continuous);
        });
    }
    axis_x_ = axis_y_ = wheel_x_ = wheel_y_ = 0;
}

void LinuxDisplay::listen_to_seat() {
    static const wl_pointer_listener kPointer = {
        .enter =
            [](void* data, wl_pointer*, uint32_t serial, wl_surface* surface, wl_fixed_t x, wl_fixed_t y) {
                LinuxDisplay& d = of(data);
                d.under_ = d.on(surface);
                d.px_ = wl_fixed_to_double(x);
                d.py_ = wl_fixed_to_double(y);
                if (d.cursor_)
                    wp_cursor_shape_device_v1_set_shape(d.cursor_, serial, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT);
                if (d.under_) d.moved();
            },
        .leave =
            [](void* data, wl_pointer*, uint32_t, wl_surface*) {
                LinuxDisplay& d = of(data);
                if (!d.under_) return;
                d.under_ = nullptr;
                if (d.buttons_) return;
                // Past the guest's screen: nothing of the guest's is under it.
                d.last_ = {d.room_w_, d.room_h_};
                d.moved();
            },
        .motion =
            [](void* data, wl_pointer*, uint32_t, wl_fixed_t x, wl_fixed_t y) {
                LinuxDisplay& d = of(data);
                d.px_ = wl_fixed_to_double(x);
                d.py_ = wl_fixed_to_double(y);
                if (d.under_) d.moved();
            },
        .button =
            [](void* data, wl_pointer*, uint32_t serial, uint32_t, uint32_t code, uint32_t state) {
                of(data).serial_ = serial;
                of(data).button(code, state == WL_POINTER_BUTTON_STATE_PRESSED);
            },
        .axis =
            [](void* data, wl_pointer* pointer, uint32_t, uint32_t axis, wl_fixed_t value) {
                LinuxDisplay& d = of(data);
                (axis == WL_POINTER_AXIS_VERTICAL_SCROLL ? d.axis_y_ : d.axis_x_) += wl_fixed_to_double(value);
                if (wl_pointer_get_version(pointer) < WL_POINTER_FRAME_SINCE_VERSION) d.scroll();
            },
        .frame = [](void* data, wl_pointer*) { of(data).scroll(); },
        .axis_source =
            [](void* data, wl_pointer*, uint32_t source) {
                of(data).continuous_ = source == WL_POINTER_AXIS_SOURCE_FINGER || source == WL_POINTER_AXIS_SOURCE_CONTINUOUS;
            },
        .axis_stop = [](void*, wl_pointer*, uint32_t, uint32_t) {},
        .axis_discrete =
            [](void* data, wl_pointer*, uint32_t axis, int32_t steps) {
                (axis == WL_POINTER_AXIS_VERTICAL_SCROLL ? of(data).wheel_y_ : of(data).wheel_x_) += steps;
            },
        .axis_value120 =
            [](void* data, wl_pointer*, uint32_t axis, int32_t part) {
                (axis == WL_POINTER_AXIS_VERTICAL_SCROLL ? of(data).wheel_y_ : of(data).wheel_x_) += part / kWheelStep;
            },
    };
    static const wl_keyboard_listener kKeyboard = {
        .keymap = [](void* data, wl_keyboard*, uint32_t, int32_t fd,
                     uint32_t size) { of(data).keyboard_.set_keymap(fd, size); },
        .enter =
            [](void* data, wl_keyboard*, uint32_t serial, wl_surface* surface, wl_array* keys) {
                of(data).serial_ = serial;
                of(data).release_all_but({static_cast<const uint32_t*>(keys->data), keys->size / sizeof(uint32_t)});
                of(data).entered(of(data).on(surface));
            },
        .leave =
            [](void* data, wl_keyboard*, uint32_t, wl_surface*) {
                of(data).focus_ = nullptr;
                of(data).leaving_ = Clock::now() + kLeaving;
            },
        .key =
            [](void* data, wl_keyboard*, uint32_t serial, uint32_t, uint32_t code, uint32_t state) {
                of(data).serial_ = serial;
                of(data).press_key(code, state == WL_KEYBOARD_KEY_STATE_PRESSED);
            },
        .modifiers = [](void* data, wl_keyboard*, uint32_t, uint32_t depressed, uint32_t latched, uint32_t locked,
                        uint32_t group) { of(data).keyboard_.set_modifiers(depressed, latched, locked, group); },
        .repeat_info =
            [](void* data, wl_keyboard*, int32_t rate, int32_t delay) {
                of(data).repeat_rate_ = rate;
                of(data).repeat_delay_ = delay;
            },
    };
    static const wl_seat_listener kSeat = {
        .capabilities =
            [](void* data, wl_seat* seat, uint32_t has) {
                LinuxDisplay& d = of(data);
                // One that was taken away never speaks again, even if another
                // is there soon.
                if (!(has & WL_SEAT_CAPABILITY_POINTER) && d.pointer_) {
                    if (d.cursor_) wp_cursor_shape_device_v1_destroy(d.cursor_);
                    d.cursor_ = nullptr;
                    wl_pointer_release(d.pointer_);
                    d.pointer_ = nullptr;
                    d.button(BTN_LEFT, false);
                    d.button(BTN_RIGHT, false);
                    d.under_ = nullptr;
                }
                if (!(has & WL_SEAT_CAPABILITY_KEYBOARD) && d.wl_keyboard_) {
                    wl_keyboard_release(d.wl_keyboard_);
                    d.wl_keyboard_ = nullptr;
                    d.focus_ = nullptr;
                    d.leaving_ = Clock::now() + kLeaving;
                }
                if ((has & WL_SEAT_CAPABILITY_POINTER) && !d.pointer_) {
                    d.pointer_ = wl_seat_get_pointer(seat);
                    wl_pointer_add_listener(d.pointer_, &kPointer, data);
                    if (d.cursors_) d.cursor_ = wp_cursor_shape_manager_v1_get_pointer(d.cursors_, d.pointer_);
                }
                if ((has & WL_SEAT_CAPABILITY_KEYBOARD) && !d.wl_keyboard_) {
                    d.wl_keyboard_ = wl_seat_get_keyboard(seat);
                    wl_keyboard_add_listener(d.wl_keyboard_, &kKeyboard, data);
                }
            },
        .name = [](void*, wl_seat*, const char*) {},
    };
    wl_seat_add_listener(seat_, &kSeat, this);
}

// ---- running ----------------------------------------------------------------

void LinuxDisplay::end_session() {
    with_input([](Input& in) {
        if (in.end) in.end();
    });
}

// Hears the compositor once. False: it is gone.
bool LinuxDisplay::dispatch(int timeout_ms) {
    while (wl_display_prepare_read(display_) != 0)
        if (wl_display_dispatch_pending(display_) < 0) return false;
    wl_display_flush(display_);
    // A descriptor of -1 is left out.
    pollfd fds[] = {{wl_display_get_fd(display_), POLLIN, 0}, {wake_, POLLIN, 0}, {signals_, POLLIN, 0}, {pasting_, POLLIN, 0}};
    const bool any = ::poll(fds, 4, timeout_ms) > 0;
    if (any && (fds[0].revents & POLLIN)) wl_display_read_events(display_);
    else wl_display_cancel_read(display_);
    if (any && (fds[1].revents & POLLIN)) {
        uint64_t count;
        [[maybe_unused]] ssize_t n = ::read(wake_, &count, sizeof count);
    }
    if (any && (fds[2].revents & POLLIN)) {
        signalfd_siginfo info;
        [[maybe_unused]] ssize_t n = ::read(signals_, &info, sizeof info);
        end_session();
    }
    return wl_display_dispatch_pending(display_) >= 0 && !(any && (fds[0].revents & (POLLERR | POLLHUP)));
}

int LinuxDisplay::run(std::function<int()> work) {
    std::atomic<bool> done = false;
    int code = 0;
    std::thread worker([&] {
        code = work();
        done = true;
        wake();
    });
    bool there = true;
    while (!done && there) {
        take_updates();
        offer_copied();
        sync();
        draw_all();
        int patience = -1;
        const auto now = Clock::now();
        const auto pasting = pasting_ >= 0 ? std::optional(paste_until_) : std::nullopt;
        for (const auto& then : {leaving_, repeat_at_, pasting}) {
            if (!then) continue;
            const int ms = std::max(0, int(std::chrono::ceil<milliseconds>(*then - now).count()));
            patience = patience < 0 ? ms : std::min(patience, ms);
        }
        there = dispatch(patience);
        read_pasted();
        if (leaving_ && Clock::now() >= *leaving_) left();
        if (repeat_at_ && Clock::now() >= *repeat_at_) {
            // After a halt it does not make up for the ones it missed.
            const milliseconds between(1000 / std::max(repeat_rate_, 1));
            repeat_at_ = std::max(*repeat_at_ + between, Clock::now());
            if (auto it = held_.find(repeated_); it != held_.end()) send_key(it->first, it->second, true);
        }
    }
    if (!there) {
        std::fprintf(stderr, "champagne: the connection to the compositor ended\n");
        end_session();
    }
    worker.join();
    return code;
}

std::unique_ptr<Display> create_display(const DisplayOptions& options) {
    auto display = std::make_unique<LinuxDisplay>(options);
    if (!display->connect()) return nullptr;
    return display;
}

}  // namespace champagne::host
