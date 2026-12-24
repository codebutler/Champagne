// A Wayland surface that takes a new picture whenever the last one was shown.
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

struct wl_buffer;
struct wl_callback;
struct wl_compositor;
struct wl_shm;
struct wl_surface;

namespace champagne::host {

// A picture in memory the compositor reads too: premultiplied ARGB words.
class Buffer {
public:
    Buffer(wl_shm* shm, int width, int height);
    ~Buffer();
    Buffer(const Buffer&) = delete;
    Buffer& operator=(const Buffer&) = delete;

    const int width, height;
    uint32_t* pixels = nullptr;
    wl_buffer* buffer = nullptr;
    bool busy = false;                      // the compositor still reads it
};

class Surface {
public:
    Surface(wl_compositor* compositor, wl_shm* shm);
    ~Surface();
    Surface(const Surface&) = delete;
    Surface& operator=(const Surface&) = delete;

    wl_surface* const surface;
    int scale = 1;                          // host pixels to one of the picture's
    bool stale = true;                      // the picture has to be drawn again
    // The last picture is on the screen, or was dropped.
    bool rested() const { return !frame_; }

    // Has `paint` fill in the whole picture, and commits it. False: no buffer
    // is free now, and nothing was committed.
    bool draw(int width, int height, const std::function<void(uint32_t*)>& paint);

private:
    Buffer* free_buffer(int width, int height);

    wl_shm* shm_;
    std::vector<std::unique_ptr<Buffer>> buffers_;
    std::vector<uint32_t> small_;           // the picture before it is enlarged
    wl_callback* frame_ = nullptr;
};

}  // namespace champagne::host
