// Attribution probes (CHAMPAGNE_ATTRIBUTION builds only): see host.h.
#include "host/host.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <thread>

#ifdef __EMSCRIPTEN__
#include <emscripten.h>

// Under Node: the process's CPU time. A browser has no such clock for a
// worker, so marks there carry elapsed time; tools/browser/drive.mjs takes
// CPU time from the browser itself.
EM_JS(double, process_cpu, (), {
    if (typeof process === 'undefined' || !process.cpuUsage) return performance.now() / 1e3;
    const usage = process.cpuUsage();
    return (usage.user + usage.system) / 1e6;
});
EM_JS(void, pause_node, (int ms), { Atomics.wait(new Int32Array(new SharedArrayBuffer(4)), 0, 0, ms); });
// The clock Node's own timestamps use, to line marks up with V8 profiles.
EM_JS(double, profile_clock, (), {
    if (typeof process === 'undefined' || !process.hrtime) return (performance.timeOrigin + performance.now()) / 1e3;
    return Number(process.hrtime.bigint()) / 1e9;
});
#else
static double process_cpu() { return double(std::clock()) / CLOCKS_PER_SEC; }
static double profile_clock() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
#endif

namespace champagne::host::attribution {
namespace {
double idle_cpu, idle_wall;
void (*mark_report)(const char*);
bool enabled() {
    static const bool on = std::getenv("CHAMPAGNE_METRICS") != nullptr;
    return on;
}
}  // namespace

void pause(long milliseconds) {
#ifdef __EMSCRIPTEN__
    pause_node(int(milliseconds));
#else
    std::this_thread::sleep_for(std::chrono::milliseconds(milliseconds));
#endif
}

void mark(const char* label) {
    if (!enabled()) return;
    std::fprintf(stderr, "METRIC %s %.6f %.6f %.6f %.6f\n", label, process_cpu(), profile_clock(), idle_cpu,
                 idle_wall);
    if (mark_report) mark_report(label);
}

void on_mark(void (*report)(const char* label)) { mark_report = report; }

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

}  // namespace champagne::host::attribution
