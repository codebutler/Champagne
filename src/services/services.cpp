#include "services/services.h"

#include <cstdio>

namespace champagne::services {

Services::Services(kernel::Kernel& k, const Options& o) {
    bootstrap = std::make_unique<Bootstrap>(k);
    k.set_bootstrap_port(bootstrap->port());
    securityd = std::make_unique<SecurityServer>(k);
    bootstrap->register_name("com.apple.SecurityServer", securityd->port());
    fsevents = std::make_unique<FsEvents>(k);
    bootstrap->register_name("com.apple.FSEvents", fsevents->port());
    logger = std::make_unique<Logger>(k);
    bootstrap->register_name("com.apple.system.logger", logger->port());
    iokit = std::make_unique<IoKit>(k);
    if (o.display) {
        auto [w, h] = o.display->size();
        windowserver = std::make_unique<ws::WindowServer>(k, w, h);
    } else {
        windowserver = std::make_unique<ws::WindowServer>(k);
    }
    for (const char* n : {"com.apple.windowserver", "com.apple.windowserver.active", "com.apple.windowserver.session"})
        bootstrap->register_name(n, windowserver->port());
    dock = std::make_unique<Dock>(k, *windowserver);
    bootstrap->register_name("com.apple.dock.server", dock->port());
    if (o.display && o.display->shares_clipboard())
        pasteboard = std::make_unique<Pasteboard>(
            k, *bootstrap, [display = o.display](std::string text) { display->copied(std::move(text)); });
    else if (!host::getenv("CHAMPAGNE_CLIPBOARD").empty())
        pasteboard = std::make_unique<Pasteboard>(k, *bootstrap, [](const std::string& text) {
            std::fprintf(stderr, "[clipboard] %s\n", text.c_str());
        });
    if (pasteboard) windowserver->set_paste([this](std::string text) { pasteboard->paste(std::move(text)); });
    if (!o.screenshot.empty()) {
        png = std::make_unique<ws::PngSink>(*windowserver, o.screenshot);
        windowserver->add_sink(png.get());
        ws::PngSink* p = png.get();
        k.add_poller([p] {
            p->write();
            return false;
        });
    }
    if (o.display) {
        live = std::make_unique<ws::HostSink>(k, *windowserver, *o.display, pasteboard.get());
        windowserver->add_sink(live.get());
    }
}

Services::~Services() = default;

void Services::finish() {
    if (png) png->write();
}

}  // namespace champagne::services
