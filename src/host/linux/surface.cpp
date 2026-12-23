#include "host/linux/surface.h"

#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>

#include <algorithm>
#include <new>

namespace champagne::host {
namespace {

const wl_buffer_listener kBufferListener = {
    .release = [](void* data, wl_buffer*) { static_cast<Buffer*>(data)->busy = false; },
};

const wl_surface_listener kSurfaceListener = {
    .enter = [](void*, wl_surface*, wl_output*) {},
    .leave = [](void*, wl_surface*, wl_output*) {},
    .preferred_buffer_scale =
        [](void* data, wl_surface*, int32_t scale) {
            auto* s = static_cast<Surface*>(data);
            if (scale < 1 || scale == s->scale) return;
            s->scale = scale;
            s->stale = true;
        },
    .preferred_buffer_transform = [](void*, wl_surface*, uint32_t) {},
};

}  // namespace

Buffer::Buffer(wl_shm* shm, int width, int height) : width(width), height(height) {
    const int row = width * 4, size = row * height;
    const int fd = memfd_create("window", MFD_CLOEXEC);
    void* p = MAP_FAILED;
    if (fd >= 0 && ftruncate(fd, size) == 0) p = mmap(nullptr, size_t(size), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED) {
        if (fd >= 0) ::close(fd);
        throw std::bad_alloc();
    }
    pixels = static_cast<uint32_t*>(p);
    wl_shm_pool* pool = wl_shm_create_pool(shm, fd, size);
    buffer = wl_shm_pool_create_buffer(pool, 0, width, height, row, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    ::close(fd);
    wl_buffer_add_listener(buffer, &kBufferListener, this);
}

Buffer::~Buffer() {
    wl_buffer_destroy(buffer);
    munmap(pixels, size_t(width) * size_t(height) * 4);
}

Surface::Surface(wl_compositor* compositor, wl_shm* shm)
    : surface(wl_compositor_create_surface(compositor)), shm_(shm) {
    wl_surface_add_listener(surface, &kSurfaceListener, this);
}

Surface::~Surface() {
    if (frame_) wl_callback_destroy(frame_);
    wl_surface_destroy(surface);
}

Buffer* Surface::free_buffer(int width, int height) {
    std::erase_if(buffers_, [=](const auto& b) { return !b->busy && (b->width != width || b->height != height); });
    for (auto& b : buffers_)
        if (!b->busy) return b.get();
    if (buffers_.size() >= 4) return nullptr;
    return buffers_.emplace_back(std::make_unique<Buffer>(shm_, width, height)).get();
}

bool Surface::draw(int width, int height, const std::function<void(uint32_t*)>& paint) {
    static const wl_callback_listener kFrameListener = {
        .done =
            [](void* data, wl_callback* callback, uint32_t) {
                wl_callback_destroy(callback);
                static_cast<Surface*>(data)->frame_ = nullptr;
            },
    };
    Buffer* to = free_buffer(width * scale, height * scale);
    if (!to) return false;
    if (scale == 1) {
        paint(to->pixels);
    } else {
        // Whole pixels: the guest's are as it drew them, only larger.
        small_.resize(size_t(width) * size_t(height));
        paint(small_.data());
        const uint32_t* from = small_.data();
        for (int y = 0; y < height; y++, from += width) {
            uint32_t* row = to->pixels + size_t(y) * size_t(scale) * size_t(to->width);
            uint32_t* at = row;
            for (int x = 0; x < width; x++, at += scale) std::fill(at, at + scale, from[x]);
            for (int i = 1; i < scale; i++) std::copy(row, row + to->width, row + size_t(i) * size_t(to->width));
        }
    }
    if (!frame_) {
        frame_ = wl_surface_frame(surface);
        wl_callback_add_listener(frame_, &kFrameListener, this);
    }
    wl_surface_set_buffer_scale(surface, scale);
    wl_surface_attach(surface, to->buffer, 0, 0);
    wl_surface_damage_buffer(surface, 0, 0, to->width, to->height);
    wl_surface_commit(surface);
    to->busy = true;
    stale = false;
    return true;
}

}  // namespace champagne::host
