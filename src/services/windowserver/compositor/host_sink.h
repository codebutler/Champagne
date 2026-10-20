// Shows guest windows as host windows (host::Display), and feeds host input
// back into the WindowServer on the kernel's thread.
#pragma once

#include <functional>
#include <mutex>
#include <vector>

#include "host/host.h"
#include "services/windowserver/windowserver.h"

namespace champagne::services::ws {

class HostSink final : public Sink {
public:
    HostSink(kernel::Kernel& k, WindowServer& ws, host::Display& display);
    ~HostSink() override;

    void flushed(const Window& w) override;
    void ordered(const Window& w) override;
    void moved(const Window& w) override;
    void restacked(const Window& w, bool front) override;
    void closed(const Window& w) override;

private:
    host::WindowUpdate geometry(const Window& w) const;
    void send(const Window& w, bool with_frame, int restack = 0);

    WindowServer& ws_;
    host::Display& display_;
    std::mutex mutex_;
    std::vector<std::function<void()>> inbox_;  // host input, run on the kernel thread
};

}  // namespace champagne::services::ws
