#include "kernel/bsd/vfs/vfs.h"

#include <deque>

#include "core/abi/bsd.h"
#include "core/abi/errno.h"

namespace champagne::kernel::bsd {

using namespace champagne::abi;

namespace {

const char* const kHostDevices[] = {"/dev/null", "/dev/zero", "/dev/random", "/dev/urandom", "/dev/tty"};

std::vector<std::string> split(const std::string& p) {
    std::vector<std::string> out;
    size_t i = 0;
    while (i < p.size()) {
        size_t j = p.find('/', i);
        if (j == std::string::npos) j = p.size();
        if (j > i) out.push_back(p.substr(i, j - i));
        i = j + 1;
    }
    return out;
}

bool all_digits(const std::string& s) {
    if (s.empty()) return false;
    for (char c : s)
        if (c < '0' || c > '9') return false;
    return true;
}

}  // namespace

std::string dirname(const std::string& g) {
    size_t s = g.find_last_of('/');
    if (s == std::string::npos || s == 0) return "/";
    return g.substr(0, s);
}

std::string basename(const std::string& g) {
    if (g == "/") return "/";
    size_t s = g.find_last_of('/');
    return s == std::string::npos ? g : g.substr(s + 1);
}

std::string join(const std::string& dir, const std::string& name) {
    return dir == "/" ? "/" + name : dir + "/" + name;
}

Vfs::Vfs(std::string root, std::string overlay) : root_(std::move(root)), overlay_(std::move(overlay)) {
    while (root_.size() > 1 && root_.back() == '/') root_.pop_back();
    while (overlay_.size() > 1 && overlay_.back() == '/') overlay_.pop_back();
    host::fs::mkdirs(overlay_);
}

bool Vfs::is_host_device(const std::string& g) {
    for (const char* d : kHostDevices)
        if (g == d) return true;
    return false;
}

std::optional<std::string> Vfs::existing(const std::string& g) const {
    if (is_host_device(g)) return g;
    if (deleted_.count(g)) return std::nullopt;
    std::string o = overlay_ + (g == "/" ? "" : g);
    if (host::fs::exists(o)) return o;
    std::string r = root_ + (g == "/" ? "" : g);
    if (host::fs::exists(r)) return r;
    if (g == "/") return root_;
    return std::nullopt;
}

int Vfs::resolve(const std::string& path, const std::string& cwd, bool follow, std::string* out) {
    std::string p = path;
    if (p.empty()) return -kENOENT;
    if (p[0] != '/') p = (cwd == "/" ? "" : cwd) + "/" + p;
    if (p.rfind("/.vol/", 0) == 0) {
        // /.vol/<fsid>/<file id>[/name...]: Carbon's id-based paths
        auto parts = split(p);
        if (parts.size() >= 3 && (all_digits(parts[2]) || parts[2] == "@")) {
            std::string base = "/";
            if (parts[2] != "@") {
                if (int r = vol_path(std::stoull(parts[2]), &base); r < 0) return r;
            }
            p = base;
            for (size_t i = 3; i < parts.size(); i++) p = join(p, parts[i]);
        }
    }
    std::deque<std::string> todo;
    for (auto& c : split(p)) todo.push_back(c);
    std::vector<std::string> cur;
    int hops = 0;
    while (!todo.empty()) {
        std::string c = std::move(todo.front());
        todo.pop_front();
        if (c == ".") continue;
        if (c == "..") {
            if (!cur.empty()) cur.pop_back();
            continue;
        }
        std::string cand;
        for (auto& x : cur) cand += "/" + x;
        cand += "/" + c;
        if (!todo.empty() || follow) {
            auto h = existing(cand);
            if (h && !is_host_device(cand)) {
                host::FileStat st;
                if (host::fs::lstat(*h, &st) == 0 && (st.mode & kS_IFMT) == kS_IFLNK) {
                    if (++hops > 32) return -kELOOP;
                    std::string target;
                    if (int r = host::fs::readlink(*h, &target); r < 0) return r;
                    auto parts = split(target);
                    if (!target.empty() && target[0] == '/') cur.clear();
                    for (auto it = parts.rbegin(); it != parts.rend(); ++it) todo.push_front(*it);
                    continue;
                }
            }
        }
        cur.push_back(std::move(c));
    }
    std::string g;
    for (auto& x : cur) g += "/" + x;
    *out = g.empty() ? "/" : g;
    return 0;
}

std::string Vfs::for_write(const std::string& g) {
    if (is_host_device(g)) return g;
    std::string ov = overlay_ + g;
    deleted_.erase(g);
    if (!host::fs::exists(ov)) {
        host::fs::mkdirs(overlay_ + dirname(g));
        std::string src = root_ + g;
        if (host::fs::exists(src) && !host::fs::is_dir(src)) host::fs::copy_file(src, ov);
    }
    return ov;
}

std::string Vfs::for_create(const std::string& g) {
    deleted_.erase(g);
    host::fs::mkdirs(overlay_ + dirname(g));
    return overlay_ + g;
}

int Vfs::remove(const std::string& g, bool dir) {
    std::string ov = overlay_ + g;
    bool had = false;
    if (host::fs::exists(ov)) {
        int r = dir ? host::fs::rmdir(ov) : host::fs::unlink(ov);
        if (r < 0) return r;
        had = true;
    }
    if (host::fs::exists(root_ + g)) {
        deleted_.insert(g);
        had = true;
    }
    return had ? 0 : -kENOENT;
}

int Vfs::list(const std::string& g, std::vector<std::string>* names) const {
    std::set<std::string> seen;
    bool any = false;
    if (deleted_.count(g)) return -kENOENT;
    for (const std::string& base : {overlay_, root_}) {
        std::string h = base + (g == "/" ? "" : g);
        if (!host::fs::is_dir(h)) continue;
        any = true;
        std::vector<std::string> v;
        host::fs::list_dir(h, &v);
        for (auto& n : v) {
            if (seen.count(n) || deleted_.count(join(g, n))) continue;
            seen.insert(n);
            names->push_back(n);
        }
    }
    return any ? 0 : -kENOTDIR;
}

int Vfs::vol_path(uint64_t id, std::string* out) {
    if (id == 2) {
        *out = "/";
        return 0;
    }
    auto it = vol_cache_.find(id);
    if (it != vol_cache_.end()) {
        *out = it->second;
        return 0;
    }
#if defined(CHAMPAGNE_HOST_MACOS)
    // The host's own volfs resolves ids on the volumes holding the root and
    // the overlay. (A portable metadata store replaces this.)
    for (const std::string& top : {root_, overlay_}) {
        host::FileStat st;
        if (host::fs::stat(top, &st) < 0) continue;
        int fd = host::fs::open("/.vol/" + std::to_string(st.dev) + "/" + std::to_string(id), kO_RDONLY, 0);
        if (fd < 0) continue;
        std::string path = host::fs::fd_path(fd);
        host::fs::close(fd);
        for (const std::string& t2 : {root_, overlay_}) {
            if (path == t2 || path.rfind(t2 + "/", 0) == 0) {
                std::string g = path.size() == t2.size() ? "/" : path.substr(t2.size());
                vol_cache_[id] = g;
                *out = g;
                return 0;
            }
        }
    }
#endif
    return -kENOENT;
}

}  // namespace champagne::kernel::bsd
