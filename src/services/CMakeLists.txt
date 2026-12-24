champagne_layer(services SOURCES
    service.cpp
    services.cpp
    launchd/bootstrap.cpp
    securityd/securityd.cpp
    fsevents/fsevents.cpp
    dock/dock.cpp
    pasteboard/pasteboard.cpp
    asl/asl.cpp
    iokit/iokit.cpp
    windowserver/windowserver.cpp
    windowserver/events.cpp
    windowserver/input.cpp
    windowserver/compositor/png_sink.cpp
    windowserver/compositor/host_sink.cpp
    DEPS champagne_kernel champagne_host champagne_core)
