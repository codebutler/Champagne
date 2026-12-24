// champagne: run a Mac OS X 10.6 x86-64 program.
//
//   champagne --root ROOT [--overlay DIR] [--volume NAME=DIR[:ro]]... [--uid N] [--screenshot PNG]
//             [--window [--name NAME] [--app-id ID]] [--clipboard] PROGRAM [ARGS...]
//   champagne --pack-root DIR IMAGE
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <format>
#include <string>
#include <vector>

#include "hle/hle.h"
#include "host/host.h"
#include "kernel/bsd/vfs/image/root_image.h"
#include "kernel/bsd/vfs/vfs.h"
#include "kernel/kernel.h"
#include "services/services.h"

using namespace champagne;

namespace {

void usage() {
    std::fprintf(stderr,
                 "usage: champagne --root ROOT [--overlay DIR] [--volume NAME=DIR[:ro]]... [--uid N]\n"
                 "                 [--idle-exit S] [--watchdog S] [--screenshot PNG]\n"
                 "                 [--window [--name NAME] [--app-id ID]] [--clipboard] PROGRAM [ARGS...]\n"
                 "       champagne --pack-root DIR IMAGE\n"
                 "\n"
                 "  --root ROOT       the Mac OS X 10.6 system (read-only): a directory or a root image\n"
                 "  --overlay DIR     writable layer above it (default ~/.champagne/overlay)\n"
                 "  --volume NAME=DIR[:ro]  a host directory as the disk /Volumes/NAME (:ro locked)\n"
                 "  --uid N           the user to run as (default 501; 0 for root)\n"
                 "  --idle-exit S     exit after S seconds under 5%% CPU\n"
                 "  --watchdog S      dump every thread and exit after S seconds\n"
                 "  --window          show the program's windows on the desktop\n"
                 "  --name NAME       what the desktop calls them (default: the program's file name)\n"
                 "  --app-id ID       the desktop entry they belong to (Linux)\n"
                 "  --clipboard       copy and paste, text shared with the desktop's clipboard (Linux)\n"
                 "  --pack-root DIR IMAGE   pack an extracted 10.6 system into a root image\n"
                 "\n"
                 "environment: CHAMPAGNE_LOG=cat,... (sys msg mig asl boot task thread ws wsall file vm attr\n"
                 "             sock sysctl securityd sched cpu mach all), CHAMPAGNE_TRACE=1,\n"
                 "             CHAMPAGNE_SLICE=ms, CHAMPAGNE_STALL=ms, CHAMPAGNE_HLE=off|-name,...,\n"
                 "             CHAMPAGNE_BUDGET=off|block|instruction, CHAMPAGNE_CLOCK=wall|progress,\n"
                 "             CHAMPAGNE_PIN=off\n");
}

// Gives the guest the host's time zone, and a login user: passwd/group
// entries and a home folder.
void prepare_overlay(kernel::bsd::Vfs& vfs, uint32_t uid, const std::string& user, const std::string& home) {
    const std::string& overlay = vfs.overlay();
    std::string tz = host::timezone_name();
    std::string localtime = overlay + "/private/etc/localtime";
    if (!tz.empty() && !host::fs::exists(localtime) && vfs.exists("/usr/share/zoneinfo/" + tz)) {
        host::fs::mkdirs(overlay + "/private/etc");
        host::fs::symlink("/usr/share/zoneinfo/" + tz, localtime);
        vfs.overlay_changed();
    }
    if (!uid) return;
    struct File {
        const char* name;
        std::string line;
    };
    const File files[] = {
        {"passwd", std::format("{}:*:{}:20:Alpine:{}:/bin/bash\n", user, uid, home)},
        {"master.passwd", std::format("{}:*:{}:20::0:0:Alpine:{}:/bin/bash\n", user, uid, home)},
        {"group", ""},
    };
    for (const auto& f : files) {
        std::string dst = overlay + "/private/etc/" + f.name;
        if (host::fs::exists(dst)) continue;
        std::vector<uint8_t> data;
        if (vfs.read_file(std::string("/private/etc/") + f.name, &data) < 0) continue;
        std::string text(data.begin(), data.end());
        if (f.line.empty()) {
            auto pos = text.find("\nstaff:*:20:root\n");
            if (pos != std::string::npos) text.replace(pos, 17, "\nstaff:*:20:root," + user + "\n");
        } else {
            text += f.line;
        }
        host::fs::mkdirs(overlay + "/private/etc");
        host::fs::write_file(dst, std::span(reinterpret_cast<const uint8_t*>(text.data()), text.size()));
    }
    for (const char* d : {"Library/Preferences", "Documents", "Desktop"}) host::fs::mkdirs(overlay + home + "/" + d);
    vfs.overlay_changed();
}

int pack_root(const std::string& src, const std::string& out) {
    std::string error;
    uint64_t t0 = host::monotonic_ns();
    int r = kernel::bsd::write_root_image(src, out, &error, [](const std::string& line) {
        std::fprintf(stderr, "[pack] %s\n", line.c_str());
    });
    if (r < 0) {
        std::fprintf(stderr, "champagne: %s\n", error.c_str());
        return 1;
    }
    std::fprintf(stderr, "[pack] done in %.1fs\n", double(host::monotonic_ns() - t0) / 1e9);
    return 0;
}

double env_double(const char* name, double def) {
    std::string v = host::getenv(name);
    return v.empty() ? def : std::atof(v.c_str());
}

}  // namespace

int main(int argc, char** argv) {
#ifdef CHAMPAGNE_ATTRIBUTION
    host::attribution::mark("main");
#endif
    kernel::Config cfg;
    std::vector<std::string> volume_specs;
    std::string screenshot;
    bool window = false, clipboard = false;
    host::DisplayOptions display_options;
    int i = 1;
    for (; i < argc; i++) {
        std::string a = argv[i];
        auto value = [&]() -> std::string {
            if (i + 1 >= argc) {
                usage();
                std::exit(2);
            }
            return argv[++i];
        };
        if (a == "--root") cfg.root = value();
        else if (a == "--overlay") cfg.overlay = value();
        else if (a == "--volume") volume_specs.push_back(value());
        else if (a == "--uid") cfg.uid = uint32_t(std::atoi(value().c_str()));
        else if (a == "--idle-exit") cfg.idle_exit_s = std::atof(value().c_str());
        else if (a == "--watchdog") cfg.watchdog_s = std::atof(value().c_str());
        else if (a == "--screenshot") screenshot = value();
        else if (a == "--window") window = true;
        else if (a == "--clipboard") clipboard = true;
        else if (a == "--name") display_options.name = value();
        else if (a == "--app-id") display_options.app_id = value();
        else if (a == "--pack-root") {
            std::string src = value();
            return pack_root(src, value());
        }
        else if (a == "-h" || a == "--help") {
            usage();
            return 0;
        } else if (a.rfind("--", 0) == 0) {
            std::fprintf(stderr, "unknown option %s\n", a.c_str());
            usage();
            return 2;
        } else {
            break;
        }
    }
    if (cfg.root.empty() || i >= argc) {
        usage();
        return 2;
    }
    if (cfg.overlay.empty()) cfg.overlay = host::home_dir() + "/.champagne/overlay";
    for (auto& spec : volume_specs) {
        size_t eq = spec.find('=');
        std::string name = spec.substr(0, eq == std::string::npos ? 0 : eq), dir = eq == std::string::npos ? "" : spec.substr(eq + 1);
        bool ro = dir.size() > 3 && dir.ends_with(":ro");
        if (ro) dir.resize(dir.size() - 3);
        // the ids rename-overs swapped live beside the metadata store
        host::fs::mkdirs(cfg.overlay);
        auto vol = name.empty() ? nullptr
                                : host::directory_volume(name, dir, ro, cfg.overlay + "/" + kernel::bsd::Vfs::kMetaFile + ".volume-" + name);
        if (!vol) {
            std::fprintf(stderr, "--volume %s: expected NAME=DIR with DIR a directory\n", spec.c_str());
            return 2;
        }
        cfg.volumes.push_back(std::move(vol));
    }
    for (auto& vol : host::embedder_volumes()) cfg.volumes.push_back(std::move(vol));
    if (!cfg.idle_exit_s) cfg.idle_exit_s = env_double("CHAMPAGNE_IDLE_EXIT", 0);
    if (!cfg.watchdog_s) cfg.watchdog_s = env_double("CHAMPAGNE_WATCHDOG", 0);
    cfg.slice_ns = uint64_t(env_double("CHAMPAGNE_SLICE", 20) * 1e6);
    cfg.stall_ns = uint64_t(env_double("CHAMPAGNE_STALL", 200) * 1e6);
    // Guest time follows emulated progress by default only under
    // WebAssembly: there the interpreter runs the guest 10-30 times slower
    // than hardware on one thread the host often deschedules, so wall time
    // overstates progress and expires guest timeouts written for real
    // machines (ATS's 3 s font-folder wait). Natively the guest runs near
    // hardware speed and its time must track the user's: live input, caret
    // blinks, animations, timeouts against real servers.
    cfg.pin_libraries = host::getenv("CHAMPAGNE_PIN") != "off";
    cfg.account_idle = !host::getenv("CHAMPAGNE_BENCH").empty();
    std::string clock = host::getenv("CHAMPAGNE_CLOCK");
#ifdef __EMSCRIPTEN__
    cfg.progress_clock = clock != "wall";
#else
    cfg.progress_clock = clock == "progress";
#endif
    if (!clock.empty() && clock != "wall" && clock != "progress") {
        std::fprintf(stderr, "champagne: CHAMPAGNE_CLOCK=%s: expected wall or progress\n", clock.c_str());
        return 2;
    }
    if (!cfg.uid) {
        cfg.user = "root";
        cfg.home = "/var/root";
    }
    std::string program = argv[i];
    std::vector<std::string> args(argv + i, argv + argc);
    std::vector<std::string> env = {
        "HOME=" + cfg.home,
        "USER=" + cfg.user,
        "PATH=/usr/bin:/bin:/usr/sbin:/sbin",
        "TMPDIR=/tmp/",
        "LANG=en_US.UTF-8",
        std::format("__CF_USER_TEXT_ENCODING={:#x}:0:0", cfg.uid),
    };
    std::unique_ptr<host::Display> display;
    if (window) {
        if (display_options.name.empty()) display_options.name = program.substr(program.rfind('/') + 1);
        display = host::create_display(display_options);
        if (!display) {
            std::fprintf(stderr, "champagne: --window: there is no display to show windows on\n");
            return 2;
        }
    }
    uint64_t t0 = host::monotonic_ns();
    auto session = [&]() -> int {
        try {
            kernel::Kernel k(cfg, cpu::create_backend());
            prepare_overlay(k.vfs(), cfg.uid, cfg.user, cfg.home);
            services::Options so;
            so.screenshot = screenshot;
            so.display = display.get();
            so.clipboard = clipboard;
            services::Services svc(k, so);
            hle::install(k);
            kernel::SpawnOptions o;
            o.uid = cfg.uid;
            k.spawn(program, args, env, o);
            int c = k.run();
#ifdef CHAMPAGNE_ATTRIBUTION
            host::attribution::mark("completed");
#endif
            svc.finish();
            return c;
        } catch (const std::exception& e) {
            std::fprintf(stderr, "champagne: %s\n", e.what());
            return 1;
        }
    };
    // With live windows the host UI owns the main thread and the kernel runs on another.
    int code = display ? display->run(session) : session();
    std::fflush(stdout);
    std::fprintf(stderr, "[champagne] exit %d after %.2fs\n", code, double(host::monotonic_ns() - t0) / 1e9);
    return code;
}
