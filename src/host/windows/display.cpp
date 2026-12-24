// Live host windows on Windows (Win32).
//
// Each guest window on screen gets a borderless layered window (the guest
// draws its own Aqua frame). Guest pixels are big-endian premultiplied ARGB
// words; byte-swapped they are the premultiplied BGRA that UpdateLayeredWindow
// takes, so per-pixel alpha (rounded corners, translucent menus) is kept, and
// fully transparent pixels let clicks through as on macOS. The shadow is the
// one the guest asked for, in a click-through layered window just below.
//
// The guest display is the primary monitor's work area (without the
// taskbar), the guest's (0, 0) at its top-left corner. The process is not
// DPI aware, so a guest pixel is a logical pixel, as it is a point on macOS.
//
// Windows has only two bands, topmost and not: guest levels from 3 (floating
// panels, the menu bar, menus) are topmost, and the order inside each band is
// set from the guest's levels and restacking. Like on macOS, those windows
// hide while another host application is active.
//
// Keys: Mac virtual key codes come from scan codes (positions, like Mac
// codes). Ctrl is Command and Alt is Option, so Ctrl+S saves; the Windows key
// is Control. Host input methods are off in guest windows.
#include "host/host.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <imm.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <map>
#include <set>
#include <thread>
#include <vector>

namespace champagne::host {
namespace {

constexpr UINT kWake = WM_APP + 1;      // pending updates to apply
constexpr UINT kDone = WM_APP + 2;      // the work has finished
constexpr int kFloatingLevel = 3;       // kCGFloatingWindowLevel: from here on, topmost
constexpr int kNoActivateLevel = 20;    // the menu bar, menus: clicking them keeps the key window

const wchar_t* const kWindowClass = L"ChampagneWindow";
const wchar_t* const kShadowClass = L"ChampagneShadow";
const wchar_t* const kMessageClass = L"ChampagneMessages";

// CGEventFlags.
constexpr uint32_t kFlagNonCoalesced = 0x100, kFlagCapsLock = 0x10000, kFlagShift = 0x20000,
                   kFlagControl = 0x40000, kFlagOption = 0x80000, kFlagCommand = 0x100000;

uint32_t modifier_flags() {
    uint32_t f = kFlagNonCoalesced;
    if (GetKeyState(VK_SHIFT) < 0) f |= kFlagShift;
    if (GetKeyState(VK_CONTROL) < 0) f |= kFlagCommand;
    if (GetKeyState(VK_MENU) < 0) f |= kFlagOption;
    if (GetKeyState(VK_LWIN) < 0 || GetKeyState(VK_RWIN) < 0) f |= kFlagControl;
    if (GetKeyState(VK_CAPITAL) & 1) f |= kFlagCapsLock;
    return f;
}

// Set 1 scan code (0xE0 prefix as bit 8) -> Mac virtual key code (-1: none).
int mac_keycode(UINT scan) {
    static const std::map<UINT, int> table = {
        {0x01, 0x35}, {0x02, 0x12}, {0x03, 0x13}, {0x04, 0x14}, {0x05, 0x15}, {0x06, 0x17}, {0x07, 0x16},
        {0x08, 0x1A}, {0x09, 0x1C}, {0x0A, 0x19}, {0x0B, 0x1D}, {0x0C, 0x1B}, {0x0D, 0x18}, {0x0E, 0x33},
        {0x0F, 0x30}, {0x10, 0x0C}, {0x11, 0x0D}, {0x12, 0x0E}, {0x13, 0x0F}, {0x14, 0x11}, {0x15, 0x10},
        {0x16, 0x20}, {0x17, 0x22}, {0x18, 0x1F}, {0x19, 0x23}, {0x1A, 0x21}, {0x1B, 0x1E}, {0x1C, 0x24},
        {0x1E, 0x00}, {0x1F, 0x01}, {0x20, 0x02}, {0x21, 0x03}, {0x22, 0x05}, {0x23, 0x04}, {0x24, 0x26},
        {0x25, 0x28}, {0x26, 0x25}, {0x27, 0x29}, {0x28, 0x27}, {0x29, 0x32}, {0x2B, 0x2A}, {0x2C, 0x06},
        {0x2D, 0x07}, {0x2E, 0x08}, {0x2F, 0x09}, {0x30, 0x0B}, {0x31, 0x2D}, {0x32, 0x2E}, {0x33, 0x2B},
        {0x34, 0x2F}, {0x35, 0x2C}, {0x37, 0x43}, {0x39, 0x31}, {0x3B, 0x7A}, {0x3C, 0x78}, {0x3D, 0x63},
        {0x3E, 0x76}, {0x3F, 0x60}, {0x40, 0x61}, {0x41, 0x62}, {0x42, 0x64}, {0x43, 0x65}, {0x44, 0x6D},
        {0x47, 0x59}, {0x48, 0x5B}, {0x49, 0x5C}, {0x4A, 0x4E}, {0x4B, 0x56}, {0x4C, 0x57}, {0x4D, 0x58},
        {0x4E, 0x45}, {0x4F, 0x53}, {0x50, 0x54}, {0x51, 0x55}, {0x52, 0x52}, {0x53, 0x41}, {0x56, 0x0A},
        {0x57, 0x67}, {0x58, 0x6F},
        // extended keys
        {0x11C, 0x4C}, {0x135, 0x4B}, {0x147, 0x73}, {0x148, 0x7E}, {0x149, 0x74}, {0x14B, 0x7B},
        {0x14D, 0x7C}, {0x14F, 0x77}, {0x150, 0x7D}, {0x151, 0x79}, {0x152, 0x72}, {0x153, 0x75},
    };
    auto it = table.find(scan);
    return it == table.end() ? -1 : it->second;
}

// The character a key gives, as Cocoa's charactersIgnoringModifiers: Shift
// and Caps Lock count, Ctrl and Alt don't; function keys use the
// NSFunctionKey private-use characters.
uint32_t key_char(int mac, UINT vk, UINT scan) {
    switch (mac) {
    case 0x24: return '\r';
    case 0x4C: return 0x03;                         // keypad Enter
    case 0x30: return '\t';
    case 0x33: return 0x7F;                         // Delete (backspace)
    case 0x35: return 0x1B;
    case 0x75: return 0xF728;                       // forward delete
    case 0x73: return 0xF729;
    case 0x77: return 0xF72B;
    case 0x74: return 0xF72C;
    case 0x79: return 0xF72D;
    case 0x7E: return 0xF700;
    case 0x7D: return 0xF701;
    case 0x7B: return 0xF702;
    case 0x7C: return 0xF703;
    case 0x72: return 0xF746;                       // Help (Insert)
    case 0x7A: return 0xF704;
    case 0x78: return 0xF705;
    case 0x63: return 0xF706;
    case 0x76: return 0xF707;
    case 0x60: return 0xF708;
    case 0x61: return 0xF709;
    case 0x62: return 0xF70A;
    case 0x64: return 0xF70B;
    case 0x65: return 0xF70C;
    case 0x6D: return 0xF70D;
    case 0x67: return 0xF70E;
    case 0x6F: return 0xF70F;
    default: break;
    }
    BYTE state[256] = {};
    if (GetKeyState(VK_SHIFT) < 0) state[VK_SHIFT] = 0x80;
    if (GetKeyState(VK_CAPITAL) & 1) state[VK_CAPITAL] = 0x01;
    wchar_t buf[4];
    // flag 4: leave the keyboard's dead-key state alone
    int n = ToUnicode(vk, scan & 0xFF, state, buf, 4, 4);
    return n >= 1 ? uint32_t(buf[0]) : 0;
}

}  // namespace

class WinDisplay final : public Display {
public:
    WinDisplay() {
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &area_, 0);
        if (area_.right <= area_.left || area_.bottom <= area_.top)
            area_ = RECT{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
    }

    std::pair<int, int> size() const override { return {area_.right - area_.left, area_.bottom - area_.top}; }

    void update(uint32_t id, WindowUpdate u) override {
        {
            std::lock_guard g(mutex_);
            auto& p = pending_[id];
            // a geometry-only update keeps a frame that is still pending, with its own size
            bool keep_frame = p.has_frame && !u.has_frame;
            WindowUpdate pending_frame;
            if (keep_frame) pending_frame = std::move(p);
            int restack = u.restack ? u.restack : (keep_frame ? pending_frame.restack : p.restack);
            p = std::move(u);
            p.restack = restack;
            if (keep_frame) {
                p.has_frame = true;
                p.frame = std::move(pending_frame.frame);
                p.rowbytes = pending_frame.rowbytes;
                p.frame_width = pending_frame.frame_width;
                p.frame_height = pending_frame.frame_height;
                p.frame_alpha = pending_frame.frame_alpha;
            }
            closed_.erase(id);
        }
        wake();
    }

    void close(uint32_t id) override {
        {
            std::lock_guard g(mutex_);
            pending_.erase(id);
            closed_.insert(id);
        }
        wake();
    }

    int run(std::function<int()> work) override;

    LRESULT window_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    LRESULT message_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);

private:
    struct HostWindow {
        HWND hwnd = nullptr, shadow = nullptr;
        int x = 0, y = 0, w = 0, h = 0, level = 0;
        float alpha = 1;
        bool visible = false;               // as the guest wants it
        bool shown = false;                 // as it is on the host
        int64_t seq = 0;                    // order inside its level: higher is nearer the front
        std::vector<uint32_t> pix;          // the last frame, BGRA words
        int fw = 0, fh = 0;
        // the pixels on the host: a DIB section of the window's size
        HDC dc = nullptr;
        HBITMAP dib = nullptr, old = nullptr;
        uint32_t* bits = nullptr;
        int dw = 0, dh = 0;
        // the shadow
        float sstd = 0, sdensity = 0;
        int sdx = 0, sdy = 0, sm = 0;
        HDC sdc = nullptr;
        HBITMAP sdib = nullptr, sold = nullptr;
        int sw = 0, sh = 0;
    };

    void wake() {
        if (msg_ && !wake_posted_.exchange(true)) PostMessageW(msg_, kWake, 0, 0);
    }
    void tick();
    void present(HostWindow& h);
    void update_shadow(HostWindow& h, const WindowUpdate& p);
    void show(HostWindow& h);
    void restack();
    void destroy(HostWindow& h);
    HostWindow* find(HWND hwnd);
    std::pair<double, double> guest_point() const;
    void mouse(int etype, int clicks);

    RECT area_{};
    std::mutex mutex_;
    std::map<uint32_t, WindowUpdate> pending_;
    std::set<uint32_t> closed_;
    std::map<uint32_t, HostWindow> windows_;
    HWND msg_ = nullptr;
    std::atomic<bool> wake_posted_{false};
    bool active_ = false;                   // Champagne is the active host application
    bool activated_ = false;                // came to the front once, with the first window
    int64_t front_ = 0, back_ = 0;          // restacking counters
    // mouse state
    int buttons_ = 0;                       // 1 left, 2 right
    int clicks_ = 0;
    DWORD last_click_ = 0;
    POINT last_click_at_{};
    bool tracking_leave_ = false;
};

namespace {

WinDisplay* g_display = nullptr;

LRESULT CALLBACK window_thunk(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    return g_display ? g_display->window_proc(hwnd, msg, wp, lp) : DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT CALLBACK message_thunk(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    return g_display ? g_display->message_proc(hwnd, msg, wp, lp) : DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT CALLBACK shadow_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    if (msg == WM_NCHITTEST) return HTTRANSPARENT;
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// A 32-bit top-down DIB section selected into its own memory DC.
bool make_dib(int w, int h, HDC* dc, HBITMAP* dib, HBITMAP* old, uint32_t** bits) {
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* p = nullptr;
    HBITMAP b = CreateDIBSection(nullptr, &bi, DIB_RGB_COLORS, &p, nullptr, 0);
    if (!b) return false;
    if (!*dc) *dc = CreateCompatibleDC(nullptr);
    HBITMAP prev = HBITMAP(SelectObject(*dc, b));
    if (*dib) DeleteObject(*dib);
    else *old = prev;
    *dib = b;
    *bits = static_cast<uint32_t*>(p);
    return true;
}

void free_dib(HDC* dc, HBITMAP* dib, HBITMAP* old) {
    if (*dc && *old) SelectObject(*dc, *old);
    if (*dib) DeleteObject(*dib);
    if (*dc) DeleteDC(*dc);
    *dc = nullptr;
    *dib = *old = nullptr;
}

BYTE alpha_byte(float a) { return BYTE(std::clamp(a, 0.0f, 1.0f) * 255 + 0.5f); }

// How far a shadow reaches past the window: three standard deviations, plus the offset.
int shadow_margin(float std, int dx, int dy) {
    return int(std::ceil(3 * std + float(std::max(std::abs(dx), std::abs(dy)))));
}

}  // namespace

std::pair<double, double> WinDisplay::guest_point() const {
    POINT p;
    GetCursorPos(&p);
    return {double(p.x - area_.left), double(p.y - area_.top)};
}

WinDisplay::HostWindow* WinDisplay::find(HWND hwnd) {
    for (auto& [id, h] : windows_)
        if (h.hwnd == hwnd) return &h;
    return nullptr;
}

void WinDisplay::mouse(int etype, int clicks) {
    auto [gx, gy] = guest_point();
    uint32_t flags = modifier_flags();
    with_input([&](Input& in) {
        if (in.mouse) in.mouse(etype, gx, gy, clicks, flags);
    });
}

// The window's pixels and place on the host: the last frame at its own size
// in the top-left corner, area the guest hasn't drawn yet transparent.
void WinDisplay::present(HostWindow& h) {
    if (h.w <= 0 || h.h <= 0) return;
    if (h.dw != h.w || h.dh != h.h || !h.bits) {
        if (!make_dib(h.w, h.h, &h.dc, &h.dib, &h.old, &h.bits)) return;
        h.dw = h.w;
        h.dh = h.h;
    }
    int cw = std::min(h.w, h.fw), ch = std::min(h.h, h.fh);
    for (int y = 0; y < h.h; y++) {
        uint32_t* row = h.bits + size_t(y) * size_t(h.w);
        if (y < ch) {
            std::memcpy(row, h.pix.data() + size_t(y) * size_t(h.fw), size_t(cw) * 4);
            std::memset(row + cw, 0, size_t(h.w - cw) * 4);
        } else {
            std::memset(row, 0, size_t(h.w) * 4);
        }
    }
    GdiFlush();
    POINT dst{area_.left + h.x, area_.top + h.y}, src{0, 0};
    SIZE size{h.w, h.h};
    BLENDFUNCTION blend{AC_SRC_OVER, 0, alpha_byte(h.alpha), AC_SRC_ALPHA};
    UpdateLayeredWindow(h.hwnd, nullptr, &dst, &size, h.dc, &src, 0, &blend, ULW_ALPHA);
}

// The shadow the guest asked for: a Gaussian-blurred rectangle (a product
// of two error-function profiles), black at the guest's density.
void WinDisplay::update_shadow(HostWindow& h, const WindowUpdate& p) {
    bool want = h.shown && p.shadow_std > 0 && p.shadow_density > 0;
    if (!want) {
        if (h.shadow) ShowWindow(h.shadow, SW_HIDE);
        return;
    }
    if (!h.shadow) {
        h.shadow = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
                                   kShadowClass, L"", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr,
                                   GetModuleHandleW(nullptr), nullptr);
        if (!h.shadow) return;
    }
    int m = shadow_margin(p.shadow_std, p.shadow_dx, p.shadow_dy);
    int sw = h.w + 2 * m, sh = h.h + 2 * m;
    if (sw != h.sw || sh != h.sh || p.shadow_std != h.sstd || p.shadow_density != h.sdensity ||
        p.shadow_dx != h.sdx || p.shadow_dy != h.sdy) {
        uint32_t* bits = nullptr;
        if (!make_dib(sw, sh, &h.sdc, &h.sdib, &h.sold, &bits)) return;
        const double k = 1.0 / (double(p.shadow_std) * std::sqrt(2.0));
        auto profile = [&](int n, int lo, int len) {
            std::vector<double> v(static_cast<size_t>(n));
            for (int i = 0; i < n; i++) {
                double c = i + 0.5;
                v[size_t(i)] = 0.5 * (std::erf((c - lo) * k) - std::erf((c - lo - len) * k));
            }
            return v;
        };
        auto gx = profile(sw, m + p.shadow_dx, h.w), gy = profile(sh, m + p.shadow_dy, h.h);
        for (int y = 0; y < sh; y++)
            for (int x = 0; x < sw; x++) {
                uint32_t a = uint32_t(std::clamp(double(p.shadow_density) * gx[size_t(x)] * gy[size_t(y)], 0.0, 1.0) * 255 + 0.5);
                bits[size_t(y) * size_t(sw) + size_t(x)] = a << 24;     // premultiplied black
            }
        GdiFlush();
        h.sw = sw;
        h.sh = sh;
        h.sm = m;
        h.sstd = p.shadow_std;
        h.sdensity = p.shadow_density;
        h.sdx = p.shadow_dx;
        h.sdy = p.shadow_dy;
    }
    POINT dst{area_.left + h.x - h.sm, area_.top + h.y - h.sm}, src{0, 0};
    SIZE size{h.sw, h.sh};
    BLENDFUNCTION blend{AC_SRC_OVER, 0, alpha_byte(h.alpha), AC_SRC_ALPHA};
    UpdateLayeredWindow(h.shadow, nullptr, &dst, &size, h.sdc, &src, 0, &blend, ULW_ALPHA);
    SetWindowPos(h.shadow, h.hwnd, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
}

// Shows or hides the window as the guest wants it, and as the host's
// activation allows (floating windows hide while another application is active).
void WinDisplay::show(HostWindow& h) {
    bool want = h.visible && (active_ || h.level < kFloatingLevel || !activated_);
    if (want == h.shown) return;
    h.shown = want;
    ShowWindow(h.hwnd, want ? SW_SHOWNOACTIVATE : SW_HIDE);
    if (!want && h.shadow) ShowWindow(h.shadow, SW_HIDE);
}

// The host order: by level, then by restacking, each shadow just below its window.
void WinDisplay::restack() {
    std::vector<HostWindow*> order;
    for (auto& [id, h] : windows_)
        if (h.shown) order.push_back(&h);
    std::sort(order.begin(), order.end(), [](const HostWindow* a, const HostWindow* b) {
        return a->level != b->level ? a->level > b->level : a->seq > b->seq;
    });
    // each window goes just below the one before it; the first of each band at the band's top
    HWND after = nullptr;
    bool after_top = false;
    for (HostWindow* h : order) {
        bool top = h->level >= kFloatingLevel;
        if (!top && (GetWindowLongPtrW(h->hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST))
            SetWindowPos(h->hwnd, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        HWND insert = after && after_top == top ? after : top ? HWND_TOPMOST : HWND_TOP;
        SetWindowPos(h->hwnd, insert, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        after = h->hwnd;
        after_top = top;
        if (h->shadow && IsWindowVisible(h->shadow)) {
            SetWindowPos(h->shadow, after, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            after = h->shadow;
        }
    }
}

void WinDisplay::destroy(HostWindow& h) {
    if (h.shadow) DestroyWindow(h.shadow);
    if (h.hwnd) DestroyWindow(h.hwnd);
    free_dib(&h.dc, &h.dib, &h.old);
    free_dib(&h.sdc, &h.sdib, &h.sold);
    h.bits = nullptr;
}

void WinDisplay::tick() {
    wake_posted_ = false;
    std::map<uint32_t, WindowUpdate> pending;
    std::set<uint32_t> closed;
    {
        std::lock_guard g(mutex_);
        pending.swap(pending_);
        closed.swap(closed_);
    }
    bool order_changed = false;
    for (uint32_t wid : closed) {
        auto it = windows_.find(wid);
        if (it == windows_.end()) continue;
        destroy(it->second);
        windows_.erase(it);
    }
    for (auto& [wid, p] : pending) {
        if (p.width <= 1 || p.height <= 1) continue;
        auto it = windows_.find(wid);
        if (it == windows_.end()) {
            if (!p.has_frame) continue;                 // nothing to show yet
            HostWindow nh;
            DWORD ex = WS_EX_LAYERED | (p.level >= kFloatingLevel ? WS_EX_TOOLWINDOW : 0) |
                       (p.level >= kNoActivateLevel ? WS_EX_NOACTIVATE : 0);
            nh.hwnd = CreateWindowExW(ex, kWindowClass, L"Champagne", WS_POPUP, area_.left + p.x, area_.top + p.y,
                                      p.width, p.height, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
            if (!nh.hwnd) continue;
            // keys go to the guest as they are: no host input method composing them
            ImmAssociateContextEx(nh.hwnd, nullptr, 0);
            it = windows_.emplace(wid, std::move(nh)).first;
        }
        HostWindow& h = it->second;
        if (h.level != p.level) {
            LONG_PTR ex = GetWindowLongPtrW(h.hwnd, GWL_EXSTYLE) & ~LONG_PTR(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE);
            if (p.level >= kFloatingLevel) ex |= WS_EX_TOOLWINDOW;
            if (p.level >= kNoActivateLevel) ex |= WS_EX_NOACTIVATE;
            SetWindowLongPtrW(h.hwnd, GWL_EXSTYLE, ex);
            h.level = p.level;
            order_changed = true;
        }
        h.x = p.x;
        h.y = p.y;
        h.w = p.width;
        h.h = p.height;
        h.alpha = p.alpha;
        if (p.has_frame && p.frame_width > 0 && p.frame_height > 0 &&
            p.frame.size() >= size_t(p.rowbytes) * size_t(p.frame_height)) {
            h.fw = p.frame_width;
            h.fh = p.frame_height;
            h.pix.resize(size_t(h.fw) * size_t(h.fh));
            for (int y = 0; y < h.fh; y++) {
                const uint8_t* s = p.frame.data() + size_t(y) * p.rowbytes;
                uint32_t* d = h.pix.data() + size_t(y) * size_t(h.fw);
                for (int x = 0; x < h.fw; x++, s += 4) {
                    // big-endian A R G B -> little-endian B G R A
                    uint32_t a = p.frame_alpha ? s[0] : 0xFF;
                    d[x] = a << 24 | uint32_t(s[1]) << 16 | uint32_t(s[2]) << 8 | s[3];
                }
            }
        }
        present(h);
        if (p.visible && !h.visible) {
            h.seq = ++front_;
            order_changed = true;
        }
        h.visible = p.visible;
        bool was_shown = h.shown;
        show(h);
        if (h.shown && !was_shown) order_changed = true;
        if (h.shown && !activated_ && h.level < kNoActivateLevel) {
            // like any launched app, come to the front with the first window
            activated_ = active_ = true;
            SetForegroundWindow(h.hwnd);
        }
        if (p.visible && p.restack) {
            h.seq = p.restack > 0 ? ++front_ : --back_;
            order_changed = true;
        }
        update_shadow(h, p);
    }
    if (order_changed) restack();
}

LRESULT WinDisplay::message_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case kWake:
        tick();
        return 0;
    case kDone:
        tick();
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

LRESULT WinDisplay::window_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_MOUSEACTIVATE: {
        HostWindow* h = find(hwnd);
        return h && h->level >= kNoActivateLevel ? MA_NOACTIVATE : MA_ACTIVATE;
    }
    case WM_ACTIVATEAPP:
        if (active_ != bool(wp)) {
            active_ = bool(wp);
            if (active_) activated_ = true;
            bool any = false;
            for (auto& [id, h] : windows_) {
                bool was = h.shown;
                show(h);
                any |= h.shown != was;
            }
            if (any) {
                for (auto& [id, h] : windows_)
                    if (h.shown && h.shadow && h.sw) {
                        WindowUpdate p;
                        p.shadow_std = h.sstd;
                        p.shadow_density = h.sdensity;
                        p.shadow_dx = h.sdx;
                        p.shadow_dy = h.sdy;
                        update_shadow(h, p);
                    }
                restack();
            }
        }
        return 0;
    case WM_WINDOWPOSCHANGED:
        // keep the shadow just below when the host raises the window (a click)
        if (HostWindow* h = find(hwnd); h && h->shadow && IsWindowVisible(h->shadow))
            SetWindowPos(h->shadow, hwnd, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        return 0;
    case WM_LBUTTONDOWN:
    case WM_RBUTTONDOWN: {
        POINT pt;
        GetCursorPos(&pt);
        DWORD now = GetMessageTime();
        bool again = clicks_ && DWORD(now - last_click_) <= GetDoubleClickTime() &&
                     std::abs(pt.x - last_click_at_.x) <= GetSystemMetrics(SM_CXDOUBLECLK) / 2 &&
                     std::abs(pt.y - last_click_at_.y) <= GetSystemMetrics(SM_CYDOUBLECLK) / 2;
        clicks_ = again ? clicks_ + 1 : 1;
        last_click_ = now;
        last_click_at_ = pt;
        buttons_ |= msg == WM_LBUTTONDOWN ? 1 : 2;
        SetCapture(hwnd);
        mouse(msg == WM_LBUTTONDOWN ? 1 : 3, clicks_);
        return 0;
    }
    case WM_LBUTTONUP:
    case WM_RBUTTONUP:
        buttons_ &= msg == WM_LBUTTONUP ? ~1 : ~2;
        if (!buttons_) ReleaseCapture();
        mouse(msg == WM_LBUTTONUP ? 2 : 4, std::max(clicks_, 1));
        return 0;
    case WM_CAPTURECHANGED:
        buttons_ = 0;
        return 0;
    case WM_MOUSEMOVE:
        if (!tracking_leave_) {
            TRACKMOUSEEVENT t{sizeof t, TME_LEAVE, hwnd, 0};
            tracking_leave_ = TrackMouseEvent(&t);
        }
        mouse(buttons_ & 1 ? 6 : buttons_ & 2 ? 7 : 5, 0);
        return 0;
    case WM_MOUSELEAVE:
        tracking_leave_ = false;
        if (!buttons_) mouse(5, 0);             // the guest sees the pointer leave too
        return 0;
    case WM_MOUSEWHEEL:
    case WM_MOUSEHWHEEL: {
        double lines = double(GET_WHEEL_DELTA_WPARAM(wp)) / WHEEL_DELTA;
        double dy = msg == WM_MOUSEWHEEL ? lines : 0;
        double dx = msg == WM_MOUSEHWHEEL ? -lines : 0;      // the guest's positive is left
        auto [gx, gy] = guest_point();
        with_input([&](Input& in) {
            if (in.scroll) in.scroll(gx, gy, dy, dx, dy * 10, dx * 10, false);
        });
        return 0;
    }
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN:
    case WM_KEYUP:
    case WM_SYSKEYUP: {
        UINT scan = (UINT(lp) >> 16 & 0xFF) | (lp & (1 << 24) ? 0x100 : 0);
        if (!(scan & 0xFF)) {
            // injected keys may come without a scan code: the key's own
            UINT s = MapVirtualKeyW(UINT(wp), MAPVK_VK_TO_VSC_EX);
            scan = (s & 0xFF) | ((s >> 8) == 0xE0 || (s >> 8) == 0xE1 ? 0x100 : 0);
        }
        int mac = mac_keycode(scan);
        if (mac < 0) return 0;                  // modifiers and keys the guest has no code for
        bool down = msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN;
        uint32_t ch = key_char(mac, UINT(wp), scan);
        uint32_t flags = modifier_flags();
        with_input([&](Input& in) {
            if (in.key) in.key(mac, ch, down, flags);
        });
        return 0;                               // no system menu for Alt, no beeps
    }
    case WM_CHAR:
    case WM_SYSCHAR:
    case WM_DEADCHAR:
    case WM_SYSDEADCHAR:
        return 0;
    case WM_CLOSE:                              // only the guest closes its windows
        return 0;
    case WM_ERASEBKGND:
        return 1;
    default:
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

int WinDisplay::run(std::function<int()> work) {
    g_display = this;
    HINSTANCE inst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{sizeof wc};
    wc.lpfnWndProc = window_thunk;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));       // IDC_ARROW
    wc.hIcon = LoadIconW(nullptr, MAKEINTRESOURCEW(32512));   // IDI_APPLICATION
    wc.lpszClassName = kWindowClass;
    RegisterClassExW(&wc);
    WNDCLASSEXW sc{sizeof sc};
    sc.lpfnWndProc = shadow_proc;
    sc.hInstance = inst;
    sc.lpszClassName = kShadowClass;
    RegisterClassExW(&sc);
    WNDCLASSEXW mc{sizeof mc};
    mc.lpfnWndProc = message_thunk;
    mc.hInstance = inst;
    mc.lpszClassName = kMessageClass;
    RegisterClassExW(&mc);
    msg_ = CreateWindowExW(0, kMessageClass, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, inst, nullptr);

    std::atomic<int> code{0};
    std::thread worker([&] {
        code = work();
        PostMessageW(msg_, kDone, 0, 0);
    });
    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0) > 0) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    worker.join();
    for (auto& [id, h] : windows_) destroy(h);
    windows_.clear();
    DestroyWindow(msg_);
    msg_ = nullptr;
    g_display = nullptr;
    return code;
}

std::unique_ptr<Display> create_display(const DisplayOptions&) { return std::make_unique<WinDisplay>(); }

}  // namespace champagne::host
