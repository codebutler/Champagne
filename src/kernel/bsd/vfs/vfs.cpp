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

namespace {
std::string trimmed(std::string p) {
    while (p.size() > 1 && p.back() == '/') p.pop_back();
    return p;
}
bool at_or_under(const std::string& p, const std::string& dir) {
    return p == dir || (p.size() > dir.size() && p.compare(0, dir.size(), dir) == 0 && p[dir.size()] == '/');
}
}  // namespace

Vfs::Vfs(std::string root, std::string overlay, User user)
    : root_(trimmed(std::move(root))),
      overlay_(trimmed(std::move(overlay))),
      user_(std::move(user)),
      meta_((host::fs::mkdirs(overlay_), overlay_ + "/" + kMetaFile)) {}

bool Vfs::is_host_device(const std::string& g) {
    for (const char* d : kHostDevices)
        if (g == d) return true;
    return false;
}

std::optional<std::string> Vfs::existing(const std::string& g) const {
    if (is_host_device(g)) return g;
    if (meta_.whited_out(g)) return std::nullopt;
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
    meta_.restore(g);
    if (!host::fs::exists(ov)) {
        host::fs::mkdirs(overlay_ + dirname(g));
        std::string src = root_ + g;
        if (host::fs::exists(src) && !host::fs::is_dir(src)) host::fs::copy_file(src, ov);
    }
    return ov;
}

std::string Vfs::for_create(const std::string& g) {
    meta_.restore(g);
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
    if (host::fs::exists(root_ + g) && !meta_.whited_out(g)) {
        had = true;
        meta_.removed(g);
        meta_.white_out(g);
    } else if (had) {
        meta_.removed(g);
    }
    return had ? 0 : -kENOENT;
}

int Vfs::rename(const std::string& from, const std::string& to) {
    auto fh = existing(from);
    if (!fh) return -kENOENT;
    bool dir = host::fs::is_dir(*fh);
    std::string src;
    if (dir) {
        // a directory that exists only below must move as a whole: copy it up first
        src = overlay_ + from;
        if (!host::fs::exists(src)) {
            host::fs::mkdirs(src);
            std::vector<std::string> names;
            list(from, &names);
            for (auto& n : names) {
                std::string child = join(from, n);
                if (auto ch = existing(child); ch && !host::fs::is_dir(*ch)) for_write(child);
                else if (ch) host::fs::mkdirs(overlay_ + child);   // TODO: deeper trees
            }
        }
    } else {
        src = for_write(from);
    }
    std::string dst = for_create(to);
    if (dir && host::fs::is_dir(dst)) host::fs::rmdir(dst);
    if (int r = host::fs::rename(src, dst); r < 0) return r;
    meta_.renamed(from, to);
    if (host::fs::exists(root_ + from)) meta_.white_out(from);
    return 0;
}

void Vfs::created(const std::string& g, uint32_t uid, uint32_t gid) { meta_.set_owner(g, uid, gid); }

void Vfs::adjust(const std::string& g, host::FileStat* st) {
    st->ino = meta_.id_for(g);
    MetaStore::Owner o = meta_.owner(g);
    // Without a record: the user's home and files only in the overlay belong
    // to the user; the 10.6 system is root's (admin's under /Applications
    // and /Library), as on a real installation.
    uint32_t uid, gid;
    bool overlay_only = !host::fs::exists(root_ + g);
    if (at_or_under(g, user_.home) || (overlay_only && !at_or_under(g, "/private"))) {
        uid = user_.uid;
        gid = user_.gid;
    } else {
        uid = 0;
        gid = at_or_under(g, "/Applications") || at_or_under(g, "/Library") ? 80 : 0;
    }
    st->uid = o.uid.value_or(uid);
    st->gid = o.gid.value_or(gid);
    if (o.mode) st->mode = (st->mode & kS_IFMT) | *o.mode;
}

int Vfs::stat(const std::string& g, host::FileStat* st) {
    auto h = existing(g);
    if (!h) return -kENOENT;
    if (int r = is_host_device(g) ? host::fs::stat(*h, st) : host::fs::lstat(*h, st); r < 0) return r;
    adjust(g, st);
    return 0;
}

int Vfs::list(const std::string& g, std::vector<std::string>* names) const {
    std::set<std::string> seen;
    bool any = false;
    if (meta_.whited_out(g)) return -kENOENT;
    for (const std::string& base : {overlay_, root_}) {
        std::string h = base + (g == "/" ? "" : g);
        if (!host::fs::is_dir(h)) continue;
        any = true;
        std::vector<std::string> v;
        host::fs::list_dir(h, &v);
        for (auto& n : v) {
            if (g == "/" && base == overlay_ && n.rfind(kMetaFile, 0) == 0) continue;
            if (seen.count(n) || meta_.whited_out(join(g, n))) continue;
            seen.insert(n);
            names->push_back(n);
        }
    }
    return any ? 0 : -kENOTDIR;
}

int Vfs::vol_path(uint64_t id, std::string* out) {
    auto p = meta_.path_for(id);
    if (!p || !existing(*p)) return -kENOENT;
    *out = *p;
    return 0;
}

}  // namespace champagne::kernel::bsd
