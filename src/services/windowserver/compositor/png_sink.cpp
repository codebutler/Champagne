#include "services/windowserver/compositor/png_sink.h"

#include <format>

#include "host/host.h"

namespace champagne::services::ws {

void PngSink::flushed(const Window& w) {
    dirty_ = true;
    flushed_.insert(w.wid);
    if (host::monotonic_ns() - last_ > interval_) write();
}

void PngSink::write() {
    if (!dirty_) return;
    dirty_ = false;
    last_ = host::monotonic_ns();
    host::write_png(path_, ws_.display_width(), ws_.display_height(), ws_.composite_rgb());
    std::string stem = path_.ends_with(".png") ? path_.substr(0, path_.size() - 4) : path_;
    for (uint32_t wid : flushed_) {
        auto it = ws_.windows().find(wid);
        if (it == ws_.windows().end() || !it->second->pixels) continue;
        const Window& w = *it->second;
        int width = std::max(w.width(), 1), height = std::max(w.height(), 1);
        auto px = ws_.frame_xrgb(w);
        std::vector<uint8_t> rgb(size_t(width) * size_t(height) * 3);
        for (int y = 0; y < height; y++)
            for (int x = 0; x < width; x++)
                for (int c = 0; c < 3; c++)
                    rgb[(size_t(y) * size_t(width) + size_t(x)) * 3 + size_t(c)] =
                        px[size_t(y) * w.rowbytes + 4 * size_t(x) + 1 + size_t(c)];
        host::write_png(std::format("{}-w{}.png", stem, wid), width, height, rgb);
    }
}

}  // namespace champagne::services::ws
