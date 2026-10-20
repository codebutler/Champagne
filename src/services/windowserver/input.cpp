// Host input into the WindowServer, routed the way the real server does it,
// and the scripted input used by tests (CHAMPAGNE_INPUT).
#include <algorithm>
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
            if (drag != w->regions.end() && region_contains(drag->second, lx, ly) &&
                !(btn != w->regions.end() && region_contains(btn->second, lx, ly)))
                drag_ = Drag{w, gx, gy, w->x0, w->y0};
            if (w->level < 20) key_window_ = w;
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
                                 {F_DISP_H, {uint32_t(kDisplayHeight)}}};
    post_event(*w->conn, cg_event(uint32_t(etype), w->wid, float(gx), float(gy), lx, ly, flags, fields));
    if (etype == 2 || etype == 4 || etype == 26) grab_ = nullptr;
    if (moved && moved->conn)
        post_event(*moved->conn, cg_event(13, moved->wid, float(moved->x0), float(moved->y0), 0, 0, 0x100,
                                          {{F_SUBTYPE, {4}}}));
}

void WindowServer::key_input(int keycode, uint32_t ch, bool down, uint32_t flags) {
    Window* w = key_window_now();
    if (!w || !w->conn) return;
    std::vector<Field> fields = {{F_KEYCODE, {uint32_t(keycode)}}, {F_AUTOREPEAT, {0}}, {F_KBDTYPE, {40}},
                                 {F_CHARSET, {0}},                 {F_CHARCODE, {ch & 0xFF}}, {F_UNICODE, {ch}}};
    post_event(*w->conn, cg_event(down ? 10 : 11, w->wid, 0, 0, 0, 0, flags, fields));
}

void WindowServer::key(int keycode, uint32_t ch, bool shift) {
    uint32_t flags = 0x100 | (shift ? 0x20000 : 0);
    key_input(keycode, ch, true, flags);
    key_input(keycode, ch, false, flags);
}

void WindowServer::click(double gx, double gy) {
    mouse_input(1, gx, gy);
    mouse_input(2, gx, gy);
}

// CHAMPAGNE_INPUT: "click X,Y; drag X,Y,X2,Y2; type text; key N; wait S".
// Coordinates are local to the largest window (global with gclick/gdrag).
// Starts 2 s after a document-sized window has drawn.
void WindowServer::start_input_script(const std::string& script) {
    struct State {
        std::vector<std::string> steps;
        size_t i = 0;
        uint64_t next = 0;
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
        bool pending = st->i < st->steps.size() || now < st->next;
        if (st->i >= st->steps.size()) return pending;
        Window* doc = nullptr;
        for (auto& [id, w] : windows_)
            if (w->flushes && w->ordered && std::min(w->width(), w->height()) > 100 &&
                (!doc || w->width() * w->height() > doc->width() * doc->height()))
                doc = w.get();
        if (!doc) return pending;
        if (!st->next) st->next = now + 2'000'000'000;
        if (now < st->next) return pending;
        std::string step = st->steps[st->i++];
        size_t sp = step.find(' ');
        std::string cmd = step.substr(0, sp), arg = sp == std::string::npos ? "" : step.substr(sp + 1);
        bool global = !cmd.empty() && cmd[0] == 'g';
        double ox = global ? 0 : doc->x0, oy = global ? 0 : doc->y0;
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
            for (char c : text) {
                int code;
                bool shift;
                if (us_keycode(c, &code, &shift)) key(code, uint32_t(uint8_t(c)), shift);
            }
            st->next = now + 300'000'000;
        } else if ((cmd == "drag" || cmd == "gdrag") && nums.size() >= 4) {
            mouse_input(1, ox + nums[0], oy + nums[1]);
            for (int i = 1; i <= 8; i++)
                mouse_input(6, ox + nums[0] + (nums[2] - nums[0]) * i / 8, oy + nums[1] + (nums[3] - nums[1]) * i / 8);
            mouse_input(2, ox + nums[2], oy + nums[3]);
            st->next = now + 600'000'000;
        } else if (cmd == "key") {
            key(std::atoi(arg.c_str()), 0, false);
            st->next = now + 300'000'000;
        } else if (cmd == "wait") {
            st->next = now + uint64_t(std::atof(arg.c_str()) * 1e9);
        }
        return true;
    });
}

}  // namespace champagne::services::ws
