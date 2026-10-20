# Optional guest-function overrides, keyed by dylib UUID (see hle.h).
champagne_layer(hle SOURCES hle.cpp DEPS champagne_kernel champagne_host champagne_core)
