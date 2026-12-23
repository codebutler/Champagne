#include "services/windowserver/compositor/host_sink.h"

namespace champagne::services::ws {

HostSink::HostSink(kernel::Kernel& k, WindowServer& ws, host::Display& display) : ws_(ws), display_(display) {
    host::Display::Input in;
    in.mouse = [this](int etype, double gx, double gy, int clicks, uint32_t flags) {
        std::lock_guard g(mutex_);
        inbox_.push_back([this, etype, gx, gy, clicks, flags] { ws_.mouse_input(etype, gx, gy, clicks, flags); });
    };
    in.key = [this](int keycode, uint32_t ch, bool down, uint32_t flags) {
        std::lock_guard g(mutex_);
        inbox_.push_back([this, keycode, ch, down, flags] { ws_.key_input(keycode, ch, down, flags); });
    };
    in.scroll = [this](double gx, double gy, double dy, double dx, double py, double px, bool cont) {
        std::lock_guard g(mutex_);
        inbox_.push_back([this, gx, gy, dy, dx, py, px, cont] { ws_.scroll_wheel(gx, gy, dy, dx, py, px, cont); });
    };
    in.restore = [this](uint32_t id) {
        std::lock_guard g(mutex_);
        inbox_.push_back([this, id] { ws_.restore_minimized(id); });
    };
    in.front = [this](uint32_t id) {
        std::lock_guard g(mutex_);
        inbox_.push_back([this, id] { ws_.bring_to_front(id); });
    };
    in.end = [this, &k] {
        std::lock_guard g(mutex_);
        inbox_.push_back([&k] { k.request_stop(); });
    };
    display_.set_input(std::move(in));
    k.add_poller([this] {
        display_.pump();
        std::vector<std::function<void()>> todo;
        {
            std::lock_guard g(mutex_);
            todo.swap(inbox_);
        }
        for (auto& f : todo) f();
        return true;                    // a live session never exits for being idle
    });
}

// The host UI keeps running after the session ends (the kernel is torn
// down first): input from then on must not reach this sink.
HostSink::~HostSink() { display_.set_input({}); }

host::WindowUpdate HostSink::geometry(const Window& w) const {
    host::WindowUpdate u;
    u.x = w.x0;
    u.y = w.y0;
    u.width = w.width();
    u.height = w.height();
    u.level = w.level;
    u.visible = ws_.shown(w);
    u.minimized = w.minimized && !u.visible;
    u.alpha = w.opacity;
    u.shadow_std = w.shadow_std;
    u.shadow_density = w.shadow_density;
    u.shadow_dx = w.shadow_dx;
    u.shadow_dy = w.shadow_dy;
    return u;
}

void HostSink::send(const Window& w, bool with_frame, int restack) {
    host::WindowUpdate u = geometry(w);
    u.restack = restack;
    if (with_frame && w.pixels && w.width() > 1 && w.height() > 1) {
        u.has_frame = true;
        // the host composites, with the window's alpha (rounded corners,
        // shaped windows such as the Help menu's arrow)
        u.frame = ws_.frame_argb(w);
        u.frame_alpha = true;
        u.rowbytes = w.rowbytes;
        u.frame_width = w.width();
        u.frame_height = w.height();
    }
    display_.update(w.wid, std::move(u));
}

void HostSink::flushed(const Window& w) { send(w, true); }
void HostSink::ordered(const Window& w) { send(w, w.flushes > 0); }
void HostSink::moved(const Window& w) { send(w, false); }
void HostSink::restacked(const Window& w, bool front) { send(w, false, front ? 1 : -1); }
void HostSink::closed(const Window& w) { display_.close(w.wid); }

}  // namespace champagne::services::ws
