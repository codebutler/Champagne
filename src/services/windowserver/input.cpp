// Host input into the WindowServer, routed the way the real server does it,
// and the scripted input used by tests (CHAMPAGNE_INPUT).
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <sstream>

#include "core/log.h"
#include "host/host.h"
#include "services/windowserver/events.h"
#include "services/windowserver/windowserver.h"

namespace champagne::services::ws {

namespace {
constexpr size_t SB_BUTTONS = 0x188, SB_CURSOR = 0x3B8;

bool region_contains(const std::vector<int32_t>& r, double x, double y) {
    size_t i = 0;
    bool inside = false;
    while (i + 1 < r.size()) {
        int32_t by = r[i], n = r[i + 1];
        if (by == 0x7FFFFFFF || n < 2 || by > y) break;
        inside = false;
        for (size_t j = i + 2; j + 1 < i + size_t(n) && j + 1 < r.size(); j += 2)
            if (r[j] <= x && x < r[j + 1]) inside = true;
        i += size_t(n);
    }
    return inside;
}
}  // namespace

Window* WindowServer::window_at(double gx, double gy) {
    Window* best = nullptr;
    for (auto& [id, w] : windows_) {
        if (!w->ordered || w->width() <= 1 || w->height() <= 1) continue;
        if (gx < w->x0 || gx >= w->x1 || gy < w->y0 || gy >= w->y1) continue;
        if (!best || std::tie(w->level, w->z) > std::tie(best->level, best->z)) best = w.get();
    }
    return best;
}

Window* WindowServer::key_window_now() {
    if (key_window_ && key_window_->ordered && windows_.count(key_window_->wid)) return key_window_;
    Window* best = nullptr;
    for (auto& [id, w] : windows_)
        if (w->ordered && w->level < 20 && w->width() > 1 && (!best || w->z > best->z)) best = w.get();
    return best;
}

// A mouse event at global (gx, gy). Presses grab the pointer until release;
// a press in a window's drag region makes the server move the window itself.
void WindowServer::mouse_input(int etype, double gx, double gy, int clicks, uint32_t flags) {
    event_shmem_->lef(SB_CURSOR, {float(gx), float(gy)});
    update_tracking(gx, gy);
    Window* w = nullptr;
    Window* moved = nullptr;
    const uint8_t down_byte = 1, up_byte = 0;
    if (etype == 1 || etype == 3 || etype == 25) {
        w = window_at(gx, gy);
        grab_ = w;
        event_shmem_->put(SB_BUTTONS, &down_byte, 1);
        if (w && etype == 1) {
            double lx = gx - w->x0, ly = gy - w->y0;
            auto drag = w->regions.find("kPkgDragRegion");
            auto btn = w->regions.find("kPkgButtonRegion");
            // HIToolbox gives the menu bar and menus drag regions too (the
            // Help menu's search header), but the server never moves those:
            // only windows below the main menu level (24) are dragged.
            if (w->level < 24 && drag != w->regions.end() && region_contains(drag->second, lx, ly) &&
                !(btn != w->regions.end() && region_contains(btn->second, lx, ly)))
                drag_ = Drag{w, gx, gy, w->x0, w->y0};
            if (w->level < 20) key_window_ = w;
            // a click in another application's window brings it forward
            if (w->conn && w->conn != front_ && w->level < 24) activate(*w->conn);
        }
    } else if (etype == 2 || etype == 4 || etype == 26 || etype == 6 || etype == 7 || etype == 27) {
        w = grab_;
        if (etype == 2 || etype == 4 || etype == 26) event_shmem_->put(SB_BUTTONS, &up_byte, 1);
    } else {
        w = window_at(gx, gy);
    }
    if (drag_ && (etype == 6 || etype == 2)) {
        Window* dw = drag_->w;
        move_window(*dw, int(drag_->ox + gx - drag_->sx) - dw->x0, int(drag_->oy + gy - drag_->sy) - dw->y0);
        if (etype == 6) return;
        drag_.reset();
        moved = dw;
    }
    if (!w || !w->conn) {
        if (etype == 2 || etype == 4 || etype == 26) grab_ = nullptr;
        return;
    }
    if (etype == 1 || etype == 2 || etype == 3 || etype == 4 || etype == 25 || etype == 26) evnum_++;
    bool down = etype == 1 || etype == 3 || etype == 25 || etype == 6 || etype == 7 || etype == 27;
    float lx = float(gx - w->x0), ly = float(gy - w->y0);
    std::vector<Field> fields = {{F_EVNUM, {evnum_}},
                                 {F_CLICKS, {uint32_t(etype != 5 ? clicks : 0)}},
                                 {F_PRESSURE, {down ? 255u : 0u}},
                                 {F_BUTTON, {0}},
                                 {F_UNDER, {w->wid}},
                                 {F_UNDER2, {w->wid}},
                                 {F_WIN_H, {uint32_t(w->height())}},
                                 {F_DISP_H, {uint32_t(display_h_)}}};
    post_event(*w->conn, cg_event(k_.now(), uint32_t(etype), w->wid, float(gx), float(gy), lx, ly, flags, fields));
    if (etype == 2 || etype == 4 || etype == 26) grab_ = nullptr;
    if (moved && moved->conn)
        post_event(*moved->conn, cg_event(k_.now(), 13, moved->wid, float(moved->x0), float(moved->y0), 0, 0, 0x100,
                                          {{F_SUBTYPE, {4}}}));
}

// Sends mouse-entered / -exited for every tracking area the pointer crossed.
// An area counts only in the topmost window at the pointer.
void WindowServer::update_tracking(double gx, double gy) {
    Window* top = window_at(gx, gy);
    for (auto& [wid, w] : windows_) {
        if (!w->conn) continue;
        double lx = gx - w->x0, ly = gy - w->y0;
        for (auto& [id, a] : w->tracking) {
            bool in = false;
            if (a.enabled && w.get() == top)
                for (const Rect& r : a.rects)
                    if (lx >= r.x0 && lx < r.x1 && ly >= r.y0 && ly < r.y1) in = true;
            if (in == a.inside) continue;
            a.inside = in;
            evnum_++;
            std::vector<Field> fields = {
                {F_TRACK_EVNUM, {evnum_ & 0xFFFF}},
                {F_TRACK_NUM, {uint32_t(a.id)}},
                {F_TRACK_ID64, {uint32_t(a.id), uint32_t(a.id >> 32)}, true},
                {F_TRACK_DATA64, {uint32_t(a.user_data), uint32_t(a.user_data >> 32)}, true},
                {F_WIN_H, {uint32_t(w->height())}},
                {F_DISP_H, {uint32_t(display_h_)}},
            };
            CHP_LOG(Ws, "window {}: tracking area {:#x} {}", w->wid, a.id, in ? "entered" : "exited");
            post_event(*w->conn, cg_event(k_.now(), in ? 8 : 9, w->wid, float(gx), float(gy), float(lx), float(ly), 0x100, fields));
        }
    }
}

void WindowServer::move(double gx, double gy) { mouse_input(5, gx, gy); }

void WindowServer::scroll_wheel(double gx, double gy, double dy, double dx, double py, double px, bool continuous) {
    event_shmem_->lef(SB_CURSOR, {float(gx), float(gy)});
    Window* w = grab_ ? grab_ : window_at(gx, gy);
    if (!w || !w->conn) return;
    auto lines = [](double d) {             // a fraction of a line still scrolls a line
        long v = std::lround(d);
        if (!v && d) v = d > 0 ? 1 : -1;
        return uint32_t(int32_t(v));
    };
    auto fixed = [](double d) { return uint32_t(int32_t(std::lround(d * 65536))); };
    auto pixels = [](double d) { return uint32_t(int32_t(std::lround(d))); };
    std::vector<Field> fields = {
        {F_WHEEL_DELTA1, {lines(dy)}},      {F_WHEEL_DELTA2, {lines(dx)}},
        {F_WHEEL_FIXED1, {fixed(dy)}},      {F_WHEEL_FIXED2, {fixed(dx)}},
        {F_WHEEL_POINT1, {pixels(py)}},     {F_WHEEL_POINT2, {pixels(px)}},
        {F_WHEEL_CONTINUOUS, {continuous ? 1u : 0u}},
        {F_UNDER, {w->wid}},                {F_UNDER2, {w->wid}},
        {F_WIN_H, {uint32_t(w->height())}}, {F_DISP_H, {uint32_t(display_h_)}},
    };
    post_event(*w->conn, cg_event(k_.now(), 22, w->wid, float(gx), float(gy), float(gx - w->x0), float(gy - w->y0), 0x100, fields));
}

void WindowServer::key_input(int keycode, uint32_t ch, bool down, uint32_t flags) {
    Window* w = key_window_now();
    if (!w || !w->conn) return;
    std::vector<Field> fields = {{F_KEYCODE, {uint32_t(keycode)}}, {F_AUTOREPEAT, {0}}, {F_KBDTYPE, {40}},
                                 {F_CHARSET, {0}},                 {F_CHARCODE, {ch & 0xFF}}, {F_UNICODE, {ch}}};
    post_event(*w->conn, cg_event(k_.now(), down ? 10 : 11, w->wid, 0, 0, 0, 0, flags, fields));
}

void WindowServer::key(int keycode, uint32_t ch, bool shift) {
    key_with_flags(keycode, ch, 0x100 | (shift ? 0x20000 : 0));
}

void WindowServer::key_with_flags(int keycode, uint32_t ch, uint32_t flags) {
    key_input(keycode, ch, true, flags);
    key_input(keycode, ch, false, flags);
}

// "cmd,shift" or "cmd+shift": CGEventFlags.
static uint32_t modifier_flags(const std::string& names, char sep) {
    uint32_t flags = 0;
    std::stringstream ss(names);
    std::string n;
    while (std::getline(ss, n, sep)) {
        if (n == "shift") flags |= 0x20000;
        else if (n == "ctrl") flags |= 0x40000;
        else if (n == "opt") flags |= 0x80000;
        else if (n == "cmd") flags |= 0x100000;
    }
    return flags;
}

void WindowServer::click(double gx, double gy, int clicks) {
    mouse_input(1, gx, gy, clicks);
    mouse_input(2, gx, gy, clicks);
}

// CHAMPAGNE_INPUT: "click X,Y; dclick X,Y; drag X,Y,X2,Y2; type text; key N; wait S".
// Coordinates are local to the largest window (global with gclick/gdrag).
// Starts 2 s after a document-sized window has drawn, or 6 s after any
// window has (apps such as Preview open with only the menu bar).
//
// Also: "key N,cmd,shift" (modifiers: cmd, shift, opt, ctrl); "chord cmd+a"
// (a character with modifiers); "pace MS" (later "type" steps send one
// character every MS milliseconds instead of all at once); "restore [WID]"
// (a minimized window back, the last one minimized by default, as its Dock
// tile does); "paste TEXT" (the host's clipboard, with CHAMPAGNE_CLIPBOARD set:
// the text is then on the guest's pasteboard, for a "chord cmd+v").
// With CHAMPAGNE_BENCH set, "[bench] input start|end WALL CPU IDLE" mark the
// script's first step and the end of its last, and "mark NAME" prints
// "[bench] mark NAME WALL CPU IDLE": host ns; CPU is the kernel thread's,
// IDLE the part of it spent with no guest thread runnable.
void WindowServer::start_input_script(const std::string& script) {
    struct State {
        std::vector<std::string> steps;
        size_t i = 0;
        uint64_t next = 0;
        uint64_t first_window = 0;
        std::string typing;             // characters still to type at `pace`
        size_t typed = 0;
        uint64_t pace = 0;
        bool started = false, ended = false;
    };
    auto st = std::make_shared<State>();
    std::stringstream ss(script);
    std::string item;
    while (std::getline(ss, item, ';')) {
        size_t a = item.find_first_not_of(" \t"), b = item.find_last_not_of(" \t");
        if (a != std::string::npos) st->steps.push_back(item.substr(a, b - a + 1));
    }
    k_.add_poller([this, st]() -> bool {
        uint64_t now = host::monotonic_ns();
        bool typing = st->typed < st->typing.size();
        bool pending = st->i < st->steps.size() || typing || now < st->next;
        if (bench_ && st->started && !pending && !st->ended) {
            st->ended = true;
            std::fprintf(stderr, "[bench] input end %llu %llu %llu\n", (unsigned long long)now,
                         (unsigned long long)host::thread_cpu_ns(), (unsigned long long)k_.idle_cpu_ns());
        }
        if (typing && now >= st->next) {
            char c = st->typing[st->typed++];
            int code;
            bool shift;
            if (us_keycode(c, &code, &shift)) key(code, uint32_t(uint8_t(c)), shift);
            st->next = now + (st->typed < st->typing.size() ? st->pace : 300'000'000);
            return true;
        }
        if (typing || st->i >= st->steps.size()) return pending;
        Window* doc = nullptr;
        bool any = false;
        for (auto& [id, w] : windows_) {
            if (!w->flushes || !w->ordered) continue;
            any = true;
            if (std::min(w->width(), w->height()) > 100 &&
                (!doc || w->width() * w->height() > doc->width() * doc->height()))
                doc = w.get();
        }
        if (any && !st->first_window) st->first_window = now;
        if (!st->next) {
            if (doc) st->next = now + 2'000'000'000;
            else if (st->first_window && now - st->first_window > 6'000'000'000) st->next = now;
            else return pending;
        }
        if (now < st->next) return pending;
        if (bench_ && !st->started) {
            st->started = true;
            std::fprintf(stderr, "[bench] input start %llu %llu %llu\n", (unsigned long long)now,
                         (unsigned long long)host::thread_cpu_ns(), (unsigned long long)k_.idle_cpu_ns());
        }
        std::string step = st->steps[st->i++];
        size_t sp = step.find(' ');
        std::string cmd = step.substr(0, sp), arg = sp == std::string::npos ? "" : step.substr(sp + 1);
        bool global = !cmd.empty() && cmd[0] == 'g';
        double ox = global || !doc ? 0 : doc->x0, oy = global || !doc ? 0 : doc->y0;
        std::vector<double> nums;
        {
            std::stringstream ns(arg);
            std::string n;
            while (std::getline(ns, n, ',')) nums.push_back(std::atof(n.c_str()));
        }
        CHP_LOG(Ws, "input: {}", step);
        if ((cmd == "click" || cmd == "gclick") && nums.size() >= 2) {
            click(ox + nums[0], oy + nums[1]);
            st->next = now + 400'000'000;
        } else if ((cmd == "dclick" || cmd == "gdclick") && nums.size() >= 2) {
            click(ox + nums[0], oy + nums[1], 1);       // a double click: the second has clickCount 2
            click(ox + nums[0], oy + nums[1], 2);
            st->next = now + 400'000'000;
        } else if (cmd == "type") {
            std::string text;
            for (size_t i = 0; i < arg.size(); i++) {
                if (arg[i] == '\\' && i + 1 < arg.size() && arg[i + 1] == 'n') {
                    text += '\n';
                    i++;
                } else {
                    text += arg[i];
                }
            }
            if (st->pace) {
                st->typing = text;
                st->typed = 0;
                st->next = now;
                return true;
            }
            for (char c : text) {
                int code;
                bool shift;
                if (us_keycode(c, &code, &shift)) key(code, uint32_t(uint8_t(c)), shift);
            }
            st->next = now + 300'000'000;
        } else if (cmd == "mark") {
            if (bench_)
                std::fprintf(stderr, "[bench] mark %s %llu %llu %llu\n", arg.c_str(), (unsigned long long)now,
                             (unsigned long long)host::thread_cpu_ns(), (unsigned long long)k_.idle_cpu_ns());
        } else if (cmd == "pace") {
            st->pace = uint64_t(std::atof(arg.c_str()) * 1e6);
        } else if (cmd == "chord") {
            // chord cmd+shift+z: the last character, with the modifiers before it
            uint32_t flags = 0x100;
            size_t plus = arg.rfind('+');
            std::string mods = plus == std::string::npos ? "" : arg.substr(0, plus);
            char c = arg.empty() ? 0 : arg.back();
            flags |= modifier_flags(mods, '+');
            int code;
            bool shift;
            if (c && us_keycode(c, &code, &shift)) key_with_flags(code, uint32_t(uint8_t(c)), flags | (shift ? 0x20000u : 0));
            st->next = now + 300'000'000;
        } else if ((cmd == "drag" || cmd == "gdrag") && nums.size() >= 4) {
            mouse_input(1, ox + nums[0], oy + nums[1]);
            for (int i = 1; i <= 8; i++)
                mouse_input(6, ox + nums[0] + (nums[2] - nums[0]) * i / 8, oy + nums[1] + (nums[3] - nums[1]) * i / 8);
            mouse_input(2, ox + nums[2], oy + nums[3]);
            st->next = now + 600'000'000;
        } else if ((cmd == "wheel" || cmd == "gwheel") && nums.size() >= 3) {
            // wheel X,Y,LINES: positive scrolls up
            scroll_wheel(ox + nums[0], oy + nums[1], nums[2], 0, nums[2] * 10, 0, false);
            st->next = now + 300'000'000;
        } else if ((cmd == "move" || cmd == "gmove") && nums.size() >= 2) {
            move(ox + nums[0], oy + nums[1]);
            st->next = now + 300'000'000;
        } else if (cmd == "key") {
            size_t comma = arg.find(',');
            uint32_t flags = 0x100;
            if (comma != std::string::npos) flags |= modifier_flags(arg.substr(comma + 1), ',');
            key_with_flags(std::atoi(arg.c_str()), 0, flags);
            st->next = now + 300'000'000;
        } else if (cmd == "restore") {
            restore_minimized(uint32_t(std::atoi(arg.c_str())));
            st->next = now + 300'000'000;
        } else if (cmd == "paste") {
            if (paste_) paste_(arg);
            st->next = now + 300'000'000;
        } else if (cmd == "wait") {
            st->next = now + uint64_t(std::atof(arg.c_str()) * 1e9);
        }
        return true;
    });
}

}  // namespace champagne::services::ws
