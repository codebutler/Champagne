champagne_layer(cpu SOURCES
    backend.cpp
    unicorn/unicorn_cpu.cpp
    DEPS champagne_core)
target_link_libraries(champagne_cpu PRIVATE champagne_unicorn)
if(CHAMPAGNE_ATTRIBUTION)
    target_sources(champagne_cpu PRIVATE unicorn/attribution.cpp)
endif()
