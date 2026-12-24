#include "services/windowserver/compositor/host_sink.h"

#include <iterator>
#include <utility>

namespace champagne::services::ws {

namespace {
constexpr uint32_t kFlagCommand = 0x100000;
constexpr uint64_t kPastePatience = 4'000'000'000;
}  // namespace

HostSink::HostSink(kernel::Kernel& k, WindowServer& ws, host::Display& display, Pasteboard* pasteboard)
    : ws_(ws), display_(display), pasteboard_(pasteboard) {
    host::Display::Input in;
    in.mouse = [this](int etype, double gx, double gy, int clicks, uint32_t flags) {
        post([this, etype, gx, gy, clicks, flags] { ws_.mouse_input(etype, gx, gy, clicks, flags); });
    };
    in.key = [this](int keycode, uint32_t ch, bool down, uint32_t flags) {
        const bool shortcut = down && (flags & kFlagCommand);
        post([this, keycode, ch, down, flags] { ws_.key_input(keycode, ch, down, flags); }, shortcut,
             shortcut && (ch == 'v' || ch == 'V'));
    };
    in.scroll = [this](double gx, double gy, double dy, double dx, double py, double px, bool cont) {
        post([this, gx, gy, dy, dx, py, px, cont] { ws_.scroll_wheel(gx, gy, dy, dx, py, px, cont); });
    };
    in.restore = [this](uint32_t id) { post([this, id] { ws_.restore_minimized(id); }); };
    in.front = [this](uint32_t id) { post([this, id] { ws_.bring_to_front(id); }); };
    in.end = [this, &k] { post([&k] { k.request_stop(); }); };
    if (pasteboard_) {
        in.paste_coming = [this] {
            std::lock_guard g(mutex_);
            paste_coming_ = true;
            paste_asked_ = host::monotonic_ns();
            paste_until_ = paste_asked_ + kPastePatience;
        };
        in.paste = [this](std::optional<std::string> text) {
            std::lock_guard g(mutex_);
            paste_coming_ = false;
            pasted_ = std::move(text);
        };
    }
    display_.set_input(std::move(in));
    k.add_poller([this] {
        display_.pump();
        take_input();
        return true;                    // a live session never exits for being idle
    });
}

void HostSink::post(std::function<void()> run, bool shortcut, bool pastes) {
    std::lock_guard g(mutex_);
    inbox_.push_back({std::move(run), shortcut, pastes});
}

// In order. A shortcut may be the one that pastes, so it waits for the text
// the host has for it, and what the user does next waits behind it. If that
// takes too long nothing is pasted: what the guest has is from before.
void HostSink::take_input() {
    std::optional<std::string> pasted;
    bool coming;
    uint64_t asked, until;
    {
        std::lock_guard g(mutex_);
        queue_.insert(queue_.end(), std::make_move_iterator(inbox_.begin()), std::make_move_iterator(inbox_.end()));
        inbox_.clear();
        pasted.swap(pasted_);
        coming = paste_coming_;
        asked = paste_asked_;
        until = paste_until_;
    }
    if (pasted && pasteboard_) pasteboard_->paste(std::move(*pasted), asked);
    const bool missing = pasteboard_ && (coming || pasteboard_->busy() || pasteboard_->lacks());
    const bool wait = missing && (coming || pasteboard_->busy()) && host::monotonic_ns() < until;
    while (!queue_.empty() && !(wait && queue_.front().shortcut)) {
        if (!(missing && queue_.front().pastes)) queue_.front().run();
        queue_.pop_front();
    }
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
