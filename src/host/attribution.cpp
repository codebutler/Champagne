#include "core/attribution.h"
#include "host/host.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#ifndef __EMSCRIPTEN__
#include <thread>
#endif
#ifdef __EMSCRIPTEN__
#include <emscripten.h>
EM_JS(double, process_cpu, (), {
    const usage = process.cpuUsage();
    return (usage.user + usage.system) / 1e6;
});
EM_JS(double, thread_cpu_seconds, (), {
    const usage = process.threadCpuUsage();
    return (usage.user + usage.system) / 1e6;
});
EM_JS(void, pause_node, (int ms), {
    Atomics.wait(new Int32Array(new SharedArrayBuffer(4)), 0, 0, ms);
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
void pause_host(long milliseconds) {
#ifdef __EMSCRIPTEN__
    pause_node(milliseconds);
#else
    std::this_thread::sleep_for(std::chrono::milliseconds(milliseconds));
#endif
}
#ifdef __EMSCRIPTEN__
// Diagnostic clock for a Node isolate. Runnable work advances by host
// execution time. A genuine no-runnable-thread poll advances by elapsed time.
static double idle_off_cpu;
bool progress_clock_enabled() {
    static const bool enabled = std::getenv("CHAMPAGNE_PROGRESS_CLOCK") != nullptr;
    return enabled;
}
uint64_t progress_clock_ns() {
    static const double initial_cpu = thread_cpu_seconds();
    static const uint64_t initial_stamp = host::monotonic_ns();
    return initial_stamp + uint64_t((thread_cpu_seconds() - initial_cpu + idle_off_cpu) * 1e9);
}
#endif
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
#ifdef __EMSCRIPTEN__
    if (progress_clock_enabled()) {
        thread_cpu_ = thread_cpu_seconds();
        wall_ = profile_clock();
    }
#endif
    if (enabled()) {
        cpu_ = process_cpu();
        wall_ = profile_clock();
    }
}
IdleSample::~IdleSample() {
#ifdef __EMSCRIPTEN__
    if (progress_clock_enabled()) {
        const double off_cpu = (profile_clock() - wall_) - (thread_cpu_seconds() - thread_cpu_);
        idle_off_cpu += std::max(0.0, off_cpu);
    }
#endif
    if (enabled()) {
        idle_cpu += process_cpu() - cpu_;
        idle_wall += profile_clock() - wall_;
    }
}
} // namespace champagne::attribution
