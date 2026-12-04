#pragma once
#include <cstdint>
namespace champagne::attribution {
bool enabled();
void mark(const char* label);
void pause_host(long milliseconds);
#ifdef __EMSCRIPTEN__
bool progress_clock_enabled();
uint64_t progress_clock_ns();
#endif
class IdleSample {
    double cpu_ = 0, wall_ = 0;
#ifdef __EMSCRIPTEN__
    double thread_cpu_ = 0;
#endif

  public:
    IdleSample();
    ~IdleSample();
};
} // namespace champagne::attribution
