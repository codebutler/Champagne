#include "core/attribution.h"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#ifdef __EMSCRIPTEN__
#include <emscripten.h>
EM_JS(double, process_cpu, (), {
    const usage = process.cpuUsage();
    return (usage.user + usage.system) / 1e6;
});
EM_JS(double, profile_clock, (), { return Number(process.hrtime.bigint()) / 1e9; });
#else
static double process_cpu() { return double(std::clock()) / CLOCKS_PER_SEC; }
static double profile_clock() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
#endif
namespace champagne::attribution {
static double idle_cpu, idle_wall;
bool enabled() {
    static const bool on = std::getenv("CHAMPAGNE_METRICS") != nullptr;
    return on;
}
void mark(const char* label) {
    if (enabled())
        std::fprintf(stderr, "METRIC %s %.6f %.6f %.6f %.6f\n", label, process_cpu(), profile_clock(), idle_cpu,
                     idle_wall);
}
IdleSample::IdleSample() {
    if (enabled()) {
        cpu_ = process_cpu();
        wall_ = profile_clock();
    }
}
IdleSample::~IdleSample() {
    if (enabled()) {
        idle_cpu += process_cpu() - cpu_;
        idle_wall += profile_clock() - wall_;
    }
}
} // namespace champagne::attribution
