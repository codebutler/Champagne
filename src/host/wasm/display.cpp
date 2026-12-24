// The browser display of the wasm32 launcher: guest windows go out of the
// worker as messages, host input comes in through a ring in shared memory.
//
// The launcher blocks its worker in the kernel loop until the guest exits, so
// nothing can be delivered to it as a message. Outgoing, a worker may still
// post: each window update is posted to the embedder's port (a MessagePort,
// typically to a painter worker that owns one OffscreenCanvas per window;
// display-painter.mjs). Incoming, the embedder writes input records into a
// SharedArrayBuffer (input-ring.mjs) and wakes the kernel's idle wait, and
// pump() takes them on the kernel's thread. browser.js holds the JavaScript
// half (champagneDisplay) and documents the messages; docs/browser.md the API.
//
// Under Node (no Module.champagne.display) there is no display, as before.
#include <emscripten.h>

#include "host/host.h"

namespace champagne::host {

namespace {

EM_JS(int, chp_display_present, (), {
    return typeof champagneDisplay !== 'undefined' && champagneDisplay.present() ? 1 : 0;
});
EM_JS(int, chp_display_width, (), { return champagneDisplay.width(); });
EM_JS(int, chp_display_height, (), { return champagneDisplay.height(); });
// Arguments pass through unchanged (pointers are unsigned on the JavaScript
// side: champagneDisplay converts them).
EM_JS(void, chp_display_update,
      (uint32_t id, int x, int y, int width, int height, int level, int visible, double alpha, int restack,
       double shadow_std, double shadow_density, int shadow_dx, int shadow_dy, const uint8_t* frame, uint32_t length,
       uint32_t rowbytes, int frame_width, int frame_height, int frame_alpha, int minimized),
      {
          champagneDisplay.update(id, x, y, width, height, level, visible, alpha, restack, shadow_std, shadow_density,
                                  shadow_dx, shadow_dy, frame, length, rowbytes, frame_width, frame_height,
                                  frame_alpha, minimized);
      });
EM_JS(void, chp_display_close, (uint32_t id), { champagneDisplay.close(id); });
// Copies up to `max` input records (8 doubles each) to `out`; returns how many.
EM_JS(int, chp_display_take, (double* out, int max), { return champagneDisplay.take(out, max); });

// Input record types (input-ring.mjs).
enum : int { kMouse = 1, kKey = 2, kScroll = 3, kEnd = 4, kRestore = 5 };

class BrowserDisplay final : public Display {
public:
    void update(uint32_t id, WindowUpdate u) override {
        const bool frame = u.has_frame && u.frame_width > 0 && u.frame_height > 0 &&
                           u.frame.size() >= size_t(u.rowbytes) * size_t(u.frame_height);
        chp_display_update(id, u.x, u.y, u.width, u.height, u.level, u.visible, u.alpha, u.restack, u.shadow_std,
                           u.shadow_density, u.shadow_dx, u.shadow_dy, frame ? u.frame.data() : nullptr,
                           frame ? uint32_t(u.frame.size()) : 0, u.rowbytes, u.frame_width, u.frame_height,
                           u.frame_alpha, u.minimized);
    }
    void close(uint32_t id) override { chp_display_close(id); }
    std::pair<int, int> size() const override { return {chp_display_width(), chp_display_height()}; }
    // No threads: the kernel runs here, and input arrives through pump().
    int run(std::function<int()> work) override { return work(); }

    void pump() override {
        double records[64 * 8];
        for (;;) {
            const int n = chp_display_take(records, 64);
            if (n <= 0) return;
            with_input([&](Input& in) {
                for (int i = 0; i < n; i++) {
                    const double* r = records + i * 8;
                    switch (int(r[0])) {
                    case kMouse:
                        if (in.mouse) in.mouse(int(r[1]), r[2], r[3], int(r[4]), uint32_t(r[5]));
                        break;
                    case kKey:
                        if (in.key) in.key(int(r[1]), uint32_t(r[2]), r[3] != 0, uint32_t(r[4]));
                        break;
                    case kScroll:
                        if (in.scroll) in.scroll(r[1], r[2], r[3], r[4], r[5], r[6], r[7] != 0);
                        break;
                    case kEnd:
                        if (in.end) in.end();
                        break;
                    case kRestore:
                        if (in.restore) in.restore(uint32_t(r[1]));
                        break;
                    default:
                        break;
                    }
                }
            });
        }
    }
};

}  // namespace

std::unique_ptr<Display> create_display(const DisplayOptions&) {
    if (!chp_display_present()) return nullptr;
    return std::make_unique<BrowserDisplay>();
}

}  // namespace champagne::host
