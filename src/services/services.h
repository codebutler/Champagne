// The built-in host services, started together.
#pragma once

#include <memory>
#include <string>

#include "services/asl/asl.h"
#include "services/dock/dock.h"
#include "services/fsevents/fsevents.h"
#include "services/iokit/iokit.h"
#include "services/launchd/bootstrap.h"
#include "services/pasteboard/pasteboard.h"
#include "services/securityd/securityd.h"
#include "services/windowserver/compositor/host_sink.h"
#include "services/windowserver/compositor/png_sink.h"
#include "services/windowserver/windowserver.h"

namespace champagne::services {

struct Options {
    std::string screenshot;         // PNG path, or empty
    host::Display* display = nullptr;   // live host windows, or none
    bool clipboard = false;         // copy and paste, shared with the host
};

class Services {
public:
    Services(kernel::Kernel& k, const Options& o);
    ~Services();
    // Final output (the screenshot) before exit.
    void finish();

    std::unique_ptr<Bootstrap> bootstrap;
    std::unique_ptr<SecurityServer> securityd;
    std::unique_ptr<FsEvents> fsevents;
    std::unique_ptr<Logger> logger;
    std::unique_ptr<IoKit> iokit;
    std::unique_ptr<Dock> dock;
    std::unique_ptr<ws::WindowServer> windowserver;
    std::unique_ptr<Pasteboard> pasteboard;     // with Options::clipboard
    std::unique_ptr<ws::PngSink> png;
    std::unique_ptr<ws::HostSink> live;
};

}  // namespace champagne::services
