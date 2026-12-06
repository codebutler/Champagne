#include "kernel/bsd/vfs/vfs.h"

#include <algorithm>
#include <deque>
#include <stdexcept>

#include "core/abi/bsd.h"
#include "core/abi/errno.h"
#include "kernel/bsd/vfs/fold.h"
#include "kernel/bsd/vfs/image/root_image.h"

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

namespace {
std::unique_ptr<Layer> open_root(const std::string& root, bool* image) {
    *image = false;
    if (host::fs::is_dir(root)) return std::make_unique<HostLayer>(root);
    std::string error = root + ": no such directory or root image";
    if (RootImage::is_image(root)) {
        if (auto img = RootImage::open(root, &error)) {
            *image = true;
            return img;
        }
    }
    throw std::runtime_error(error);
}
}  // namespace

Vfs::Vfs(std::string root, std::string overlay, User user)
    : overlay_(trimmed(std::move(overlay))),
      user_(std::move(user)),
      upper_(overlay_),
      root_(open_root(trimmed(std::move(root)), &root_image_)),
      meta_((host::fs::mkdirs(overlay_), overlay_ + "/" + kMetaFile)) {}

Vfs::~Vfs() = default;

bool Vfs::is_host_device(const std::string& g) {
    for (const char* d : kHostDevices)
        if (g == d) return true;
    return false;
}

const Vfs::UpperEntry& Vfs::upper_entry(const std::string& g) const {
    if (auto it = upper_cache_.find(g); it != upper_cache_.end()) return it->second;
    UpperEntry e;
    bool below_absent = false;
    for (std::string d = dirname(g); d != "/"; d = dirname(d))
        if (auto it = upper_cache_.find(d); it != upper_cache_.end()) {
            below_absent = !it->second.exists;
            break;
        }
    host::FileStat st;
    if (!below_absent && upper_.lstat(g, &st) == 0) {
        e.exists = true;
        e.link = (st.mode & kS_IFMT) == kS_IFLNK;
        if (e.link) upper_.readlink(g, &e.target);
    } else if (std::string d = dirname(g); !below_absent && d != "/" && !upper_cache_.count(d)) {
        upper_entry(d);         // so that g's siblings need no host call
    }
    return upper_cache_.emplace(g, std::move(e)).first->second;
}

const Layer* Vfs::layer_of(const std::string& g) const {
    if (meta_.whited_out(g)) return nullptr;
    if (in_overlay(g)) return &upper_;
    if (root_->exists(g) || g == "/") return root_.get();
    return nullptr;
}

bool Vfs::exists(const std::string& g) const { return is_host_device(g) || layer_of(g); }

int Vfs::lstat(const std::string& g, host::FileStat* st) const {
    if (is_host_device(g)) return host::fs::stat(g, st);
    const Layer* l = layer_of(g);
    return l ? l->lstat(g, st) : -kENOENT;
}

bool Vfs::is_dir(const std::string& g) const {
    host::FileStat st;
    return !is_host_device(g) && lstat(g, &st) == 0 && (st.mode & kS_IFMT) == kS_IFDIR;
}

int Vfs::readlink(const std::string& g, std::string* target) const {
    const Layer* l = layer_of(g);
    if (l == &upper_) {
        const UpperEntry& e = upper_entry(g);
        if (!e.link) return -kEINVAL;
        *target = e.target;
        return 0;
    }
    return l ? l->readlink(g, target) : -kENOENT;
}

int Vfs::read_file(const std::string& g, std::vector<uint8_t>* data) const {
    const Layer* l = layer_of(g);
    return l ? l->read_file(g, data) : -kENOENT;
}

int Vfs::open(const std::string& g, OpenFile* f) const {
    const Layer* l = layer_of(g);
    return l ? l->open(g, f) : -kENOENT;
}

int Vfs::getxattr(const std::string& g, const std::string& name, std::vector<uint8_t>* value) const {
    if (auto v = meta_.xattr(g, name)) {
        *value = std::move(*v);
        return 0;
    }
    const Layer* l = layer_of(g);
    return l ? l->getxattr(g, name, value) : -kENOENT;
}

int Vfs::listxattr(const std::string& g, std::vector<std::string>* names) const {
    *names = meta_.xattr_names(g);
    const Layer* l = layer_of(g);
    if (!l) return -kENOENT;
    std::vector<std::string> own;
    l->listxattr(g, &own);
    for (auto& n : own)
        if (std::find(names->begin(), names->end(), n) == names->end()) names->push_back(n);
    return 0;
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
        std::string dir;
        for (auto& x : cur) dir += "/" + x;
        c = spell(dir.empty() ? "/" : dir, c);
        std::string cand = dir + "/" + c;
        if (!todo.empty() || follow) {
            const Layer* l = is_host_device(cand) ? nullptr : layer_of(cand);
            bool link = false;
            std::string target;
            if (l == &upper_) {
                const UpperEntry& e = upper_entry(cand);
                link = e.link;
                target = e.target;
            } else if (l) {
                host::FileStat st;
                link = l->lstat(cand, &st) == 0 && (st.mode & kS_IFMT) == kS_IFLNK;
                if (link)
                    if (int r = l->readlink(cand, &target); r < 0) return r;
            }
            if (link) {
                if (++hops > 32) return -kELOOP;
                auto parts = split(target);
                if (!target.empty() && target[0] == '/') cur.clear();
                for (auto it = parts.rbegin(); it != parts.rend(); ++it) todo.push_front(*it);
                continue;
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
    std::string ov = upper_.host_path(g);
    upper_cache_.clear();
    bool hidden = meta_.whited_out(g);
    meta_.restore(g);
    if (hidden) names_changed(dirname(g));
    if (!upper_.exists(g)) {
        host::fs::mkdirs(upper_.host_path(dirname(g)));
        host::FileStat st;
        if (!hidden && root_->lstat(g, &st) == 0 && (st.mode & kS_IFMT) == kS_IFREG) {
            root_->copy_out(g, ov);
            if (!meta_.owner(g).mode) meta_.set_mode(g, st.mode & 07777);     // the overlay may not keep it
        }
    }
    return ov;
}

std::string Vfs::for_create(const std::string& g) {
    upper_cache_.clear();
    names_changed(dirname(g));
    meta_.restore(g);
    host::fs::mkdirs(upper_.host_path(dirname(g)));
    return upper_.host_path(g);
}

int Vfs::remove(const std::string& g, bool dir) {
    std::string ov = upper_.host_path(g);
    upper_cache_.clear();
    names_changed(dirname(g));
    if (dir) subtree_changed(g);
    bool had = false;
    if (upper_.exists(g)) {
        int r = dir ? host::fs::rmdir(ov) : host::fs::unlink(ov);
        if (r < 0) return r;
        had = true;
    }
    if (root_->exists(g) && !meta_.whited_out(g)) {
        had = true;
        meta_.removed(g);
        meta_.white_out(g);
    } else if (had) {
        meta_.removed(g);
    }
    return had ? 0 : -kENOENT;
}

int Vfs::rename(const std::string& from, const std::string& to) {
    if (!layer_of(from)) return -kENOENT;
    upper_cache_.clear();
    names_changed(dirname(from));
    names_changed(dirname(to));
    subtree_changed(from);
    subtree_changed(to);
    bool dir = is_dir(from);
    std::string src;
    if (dir) {
        // a directory that exists only below must move as a whole: copy it up first
        src = upper_.host_path(from);
        if (!upper_.exists(from)) {
            host::fs::mkdirs(src);
            std::vector<std::string> names;
            list(from, &names);
            for (auto& n : names) {
                std::string child = join(from, n);
                if (!exists(child)) continue;
                if (!is_dir(child)) for_write(child);
                else host::fs::mkdirs(upper_.host_path(child));   // TODO: deeper trees
            }
        }
    } else {
        src = for_write(from);
    }
    std::string dst = for_create(to);
    // over an empty directory (not the same one spelled differently)
    if (dir && host::fs::is_dir(dst) && fold_name(from) != fold_name(to)) host::fs::rmdir(dst);
    if (int r = host::fs::rename(src, dst); r < 0) return r;
    meta_.renamed(from, to);
    if (root_->exists(from)) meta_.white_out(from);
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
    bool overlay_only = !root_->exists(g);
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
    if (int r = lstat(g, st); r < 0) return r;
    adjust(g, st);
    return 0;
}

int Vfs::list(const std::string& g, std::vector<std::string>* names) const {
    std::set<std::string> seen;            // folded: a name in the overlay hides the root's in any case
    bool any = false;
    if (meta_.whited_out(g)) return -kENOENT;
    for (const Layer* l : {static_cast<const Layer*>(&upper_), static_cast<const Layer*>(root_.get())}) {
        std::vector<std::string> v;
        if ((l == &upper_ && !in_overlay(g)) || l->list(g, &v) < 0) continue;
        any = true;
        for (auto& n : v) {
            if (g == "/" && l == &upper_ && n.rfind(kMetaFile, 0) == 0) continue;
            if (meta_.whited_out(join(g, n)) || !seen.insert(fold_name(n)).second) continue;
            names->push_back(n);
        }
    }
    return any ? 0 : -kENOTDIR;
}

std::string Vfs::spell(const std::string& dir, const std::string& name) const {
    auto it = folded_.find(dir);
    if (it == folded_.end()) {
        std::unordered_map<std::string, std::string> names;
        std::vector<std::string> v;
        if (!is_host_device(dir) && list(dir, &v) == 0)
            for (auto& n : v)
                if (!names.emplace(fold_name(n), n).second) names.emplace("\1" + n, n);
        it = folded_.emplace(dir, std::move(names)).first;
    }
    const auto& names = it->second;
    auto f = names.find(fold_name(name));
    if (f == names.end() || f->second == name) return name;
    return names.count("\1" + name) ? name : f->second;     // an exact match wins
}

void Vfs::names_changed(const std::string& dir) const { folded_.erase(dir); }

void Vfs::subtree_changed(const std::string& dir) const {
    for (auto it = folded_.begin(); it != folded_.end();)
        it = at_or_under(it->first, dir) ? folded_.erase(it) : std::next(it);
}

int Vfs::vol_path(uint64_t id, std::string* out) {
    auto p = meta_.path_for(id);
    if (!p || !exists(*p)) return -kENOENT;
    *out = *p;
    return 0;
}

}  // namespace champagne::kernel::bsd
