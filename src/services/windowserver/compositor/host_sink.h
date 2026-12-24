// Shows guest windows as host windows (host::Display), and feeds host input
// back into the WindowServer on the kernel's thread.
#pragma once

#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "host/host.h"
#include "services/pasteboard/pasteboard.h"
#include "services/windowserver/windowserver.h"

namespace champagne::services::ws {

class HostSink final : public Sink {
public:
    // `pasteboard`: where the host's clipboard goes, or null.
    HostSink(kernel::Kernel& k, WindowServer& ws, host::Display& display, Pasteboard* pasteboard);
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
    // Host input, run on the kernel thread.
    struct Input {
        std::function<void()> run;
        bool shortcut = false;              // waits for what is pasted to be there
        bool pastes = false;
    };
    void post(std::function<void()> run, bool shortcut = false, bool pastes = false);
    void take_input();

    Pasteboard* pasteboard_;
    std::mutex mutex_;
    std::vector<Input> inbox_;
    bool paste_coming_ = false;             // the host is getting its clipboard's text
    uint64_t paste_asked_ = 0;              // since when
    uint64_t paste_until_ = 0;              // shortcuts wait no longer than this
    std::optional<std::string> pasted_;
    std::deque<Input> queue_;               // the kernel thread's
};

}  // namespace champagne::services::ws
