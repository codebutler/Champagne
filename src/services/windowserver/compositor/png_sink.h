// Writes the composited desktop to a PNG (at most once a second while
// windows flush, and on demand), plus one PNG per flushed window.
#pragma once

#include <set>
#include <string>

#include "services/windowserver/windowserver.h"

namespace champagne::services::ws {

class PngSink final : public Sink {
public:
    PngSink(WindowServer& ws, std::string path, uint64_t interval_ns = 1'000'000'000)
        : ws_(ws), path_(std::move(path)), interval_(interval_ns) {}

    void flushed(const Window& w) override;
    // Writes if anything changed since the last write.
    void write();

private:
    WindowServer& ws_;
    std::string path_;
    uint64_t interval_;
    uint64_t last_ = 0;
    bool dirty_ = false;
    std::set<uint32_t> flushed_;
};

}  // namespace champagne::services::ws
