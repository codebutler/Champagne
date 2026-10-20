find_package(ZLIB REQUIRED)
set(_host_sources posix/posix.cpp png.cpp)
champagne_layer(host SOURCES ${_host_sources} DEPS champagne_core)
target_link_libraries(champagne_host PRIVATE ZLIB::ZLIB)
