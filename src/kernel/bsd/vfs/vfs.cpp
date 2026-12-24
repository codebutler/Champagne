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
    if (in_overlay(g)) return &upper_;
    if (g == "/" || (root_->exists(g) && !meta_.whited_out(g))) return root_.get();
    return nullptr;
}

bool Vfs::exists(const std::string& g) const {
    if (Mount* m = mount_of(g)) {
        host::VolumeStat v;
        return m->stat(m->rel(g), &v) == 0;
    }
    return is_host_device(g) || layer_of(g) || g == "/Volumes";
}

int Vfs::lstat(const std::string& g, host::FileStat* st) const {
    if (is_host_device(g)) return host::fs::stat(g, st);
    if (Mount* m = mount_of(g)) {
        host::VolumeStat v;
        if (int r = m->stat(m->rel(g), &v); r < 0) return r;
        *st = const_cast<Vfs*>(this)->host_stat(*m, v);
        return 0;
    }
    const Layer* l = layer_of(g);
    if (!l && g == "/Volumes") {                // the root has none: an empty one
        *st = {};
        st->mode = kS_IFDIR | 01777;
        st->nlink = 2;
        return 0;
    }
    return l ? l->lstat(g, st) : -kENOENT;
}

bool Vfs::is_dir(const std::string& g) const {
    host::FileStat st;
    return !is_host_device(g) && lstat(g, &st) == 0 && (st.mode & kS_IFMT) == kS_IFDIR;
}

int Vfs::readlink(const std::string& g, std::string* target) const {
    if (on_volume(g)) return exists(g) ? -kEINVAL : -kENOENT;     // volumes have no links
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
    if (Mount* m = mount_of(g)) {
        host::VolumeStat v;
        if (int r = m->stat(m->rel(g), &v); r < 0) return r;
        if ((v.mode & kS_IFMT) == kS_IFDIR) return -kEISDIR;
        VolumeFile f{const_cast<Vfs*>(this), m->vol, m->rel(g), g};
        data->resize(size_t(v.size));
        int64_t n = const_cast<Vfs*>(this)->pread(f, data->data(), data->size(), 0);
        if (n < 0) return int(n);
        data->resize(size_t(n));
        return 0;
    }
    const Layer* l = layer_of(g);
    return l ? l->read_file(g, data) : -kENOENT;
}

int Vfs::open(const std::string& g, OpenFile* f) const {
    if (on_volume(g)) return -kEINVAL;          // open_volume_file
    const Layer* l = layer_of(g);
    return l ? l->open(g, f) : -kENOENT;
}

int Vfs::getxattr(const std::string& g, const std::string& name, std::vector<uint8_t>* value) const {
    if (Mount* m = mount_of(g)) return m->vol->getxattr(m->rel(g), name, value);
    if (auto v = meta_.xattr(g, name)) {
        *value = std::move(*v);
        return 0;
    }
    const Layer* l = layer_of(g);
    return l ? l->getxattr(g, name, value) : -kENOENT;
}

int Vfs::listxattr(const std::string& g, std::vector<std::string>* names) const {
    if (Mount* m = mount_of(g)) return m->vol->listxattr(m->rel(g), names);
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
            int32_t dev = all_digits(parts[1]) && parts[1].size() < 11 ? int32_t(std::stoll(parts[1])) : kRootDev;
            std::string base = "/";
            for (auto& m : mounts_)
                if (m->dev == dev) base = m->point;
            if (parts[2] != "@") {
                if (int r = vol_path(dev, std::stoull(parts[2]), &base); r < 0) return r;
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
        if (mount_of(dir)) {                    // a volume: no links; spelled at the end
            cur.push_back(std::move(c));
            continue;
        }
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
    if (Mount* m = mount_of(g)) g = spell_volume(*m, g);
    *out = g.empty() ? "/" : g;
    return 0;
}

int Vfs::for_write(const std::string& g, std::string* host) {
    *host = g;
    if (is_host_device(g)) return 0;
    *host = upper_.host_path(g);
    upper_cache_.clear();
    if (!upper_.exists(g)) {
        if (int r = host::fs::mkdirs(upper_.host_path(dirname(g))); r < 0) return r;
        host::FileStat st;
        if (!meta_.whited_out(g) && root_->lstat(g, &st) == 0 && (st.mode & kS_IFMT) == kS_IFREG) {
            // Under another name until it is whole (one that list() leaves out):
            // half a copy would hide the root's file for good.
            std::string tmp = upper_.host_path("/") + "/" + kMetaFile + ".copy";
            host::fs::unlink(tmp);
            int r = root_->copy_out(g, tmp);
            if (r == 0 && !meta_.owner(g).mode) r = meta_.set_mode(g, st.mode & 07777);     // the overlay may not keep it
            if (r == 0) r = host::fs::rename(tmp, *host);
            if (r < 0) {
                host::fs::unlink(tmp);
                return r;
            }
        }
    }
    return 0;
}

int Vfs::for_create(const std::string& g, std::string* host) {
    *host = upper_.host_path(g);
    upper_cache_.clear();
    names_changed(dirname(g));
    return host::fs::mkdirs(upper_.host_path(dirname(g)));
}

int Vfs::remove(const std::string& g, bool dir) {
    FsChange c{FsChange::Removed, g, "", dir};
    if (!watchers_.empty() || !vnodes_.empty()) {
        c.dev = fs_info(g).dev;
        c.id = exists(g) ? file_id(g) : 0;
    }
    int r = remove_entry(g, dir);
    if (r == 0) changed(std::move(c));
    return r;
}

int Vfs::remove_entry(const std::string& g, bool dir) {
    if (Mount* m = mount_of(g)) {
        if (g == m->point) return -kEBUSY;
        m->changed();
        int r = dir ? m->vol->rmdir(m->rel(g)) : m->vol->remove(m->rel(g));
        if (r == 0) gone(g);
        return r;
    }
    for (auto& m : mounts_)
        if (g == "/Volumes" || at_or_under(m->point, g)) return -kEBUSY;
    std::string ov = upper_.host_path(g);
    upper_cache_.clear();
    names_changed(dirname(g));
    if (dir) subtree_changed(g);
    // The root's copy is hidden first: if that can't be written down, it would
    // come back at the next start, so the file stays.
    bool below = root_->exists(g) && !meta_.whited_out(g), had = below;
    if (below)
        if (int r = meta_.white_out(g); r < 0) return r;
    if (upper_.exists(g)) {
        if (int r = dir ? host::fs::rmdir(ov) : host::fs::unlink(ov); r < 0) {
            if (below) meta_.must_restore(g);
            return r;
        }
        had = true;
    }
    if (had) meta_.removed(g);
    return had ? 0 : -kENOENT;
}

int Vfs::rename(const std::string& from, const std::string& to) {
    FsChange c{FsChange::Renamed, to, from};
    if ((!watchers_.empty() || !vnodes_.empty()) && exists(from)) {
        c.dir = is_dir(from);
        c.dev = fs_info(from).dev;
        c.id = file_id(from);
    }
    int r = rename_entry(from, to);
    if (r == 0) changed(std::move(c));
    return r;
}

int Vfs::rename_entry(const std::string& from, const std::string& to) {
    for (auto& m : mounts_)
        if (at_or_under(m->point, from) || at_or_under(m->point, to)) return -kEBUSY;
    Mount* mf = mount_of(from);
    Mount* mt = mount_of(to);
    if (mf || mt) {
        if (mf != mt) return -kEXDEV;
        mf->changed();
        // over an existing file this is the safe save: the volume keeps the
        // destination's id
        if (int r = mf->vol->rename(mf->rel(from), mf->rel(to)); r < 0) return r;
        moved(from, to);
        return 0;
    }
    if (!layer_of(from)) return -kENOENT;
    upper_cache_.clear();
    names_changed(dirname(from));
    names_changed(dirname(to));
    subtree_changed(from);
    subtree_changed(to);
    bool dir = is_dir(from);
    std::string src = upper_.host_path(from), dst;
    // it moves as a whole: what exists only below is copied up first
    if (int r = dir ? copy_tree_up(from) : for_write(from, &src); r < 0) return r;
    if (int r = for_create(to, &dst); r < 0) return r;
    auto move = [&] {
        int r = host::fs::rename(src, dst);
        host::FileStat st;
        // over an empty directory (not the same one spelled differently), where
        // the host doesn't
        if (r == 0 || !dir || fold_name(from) == fold_name(to) || host::fs::lstat(dst, &st) < 0 ||
            (st.mode & kS_IFMT) != kS_IFDIR || host::fs::rmdir(dst) < 0)
            return r;
        if (r = host::fs::rename(src, dst); r < 0) host::fs::mkdir(dst, st.mode & 07777);
        return r;
    };
    // the one below `from`, if any, is hidden by the same record
    return meta_.rename(from, to, root_->exists(from), move);
}

int Vfs::copy_tree_up(const std::string& dir) {
    if (int r = host::fs::mkdirs(upper_.host_path(dir)); r < 0) return r;
    if (!root_->exists(dir) || meta_.whited_out(dir)) return 0;
    // What can't be listed must not be lost: the root's is hidden once this
    // has moved, so it is asked by itself (list() takes what it gets).
    std::vector<std::string> names;
    if (int r = root_->list(dir, &names); r < 0 && r != -kENOTDIR) return r;
    names.clear();
    if (int r = list(dir, &names); r < 0) return r;
    for (auto& n : names) {
        std::string child = join(dir, n), at = upper_.host_path(child), target;
        host::FileStat st;
        int r = lstat(child, &st);
        if (r == -kENOENT) continue;
        if (r < 0) return r;
        if ((st.mode & kS_IFMT) == kS_IFDIR) r = copy_tree_up(child);
        else if ((st.mode & kS_IFMT) == kS_IFREG) r = for_write(child, &at);
        else if ((st.mode & kS_IFMT) == kS_IFLNK && !upper_.exists(child) && (r = readlink(child, &target)) == 0)
            r = host::fs::symlink(target, at);
        if (r < 0) return r;
    }
    return 0;
}

int Vfs::created(const std::string& g, uint32_t uid, uint32_t gid, std::optional<uint32_t> mode) {
    if (!on_volume(g)) {
        int r = meta_.set_owner(g, uid, gid);
        if (r == 0 && mode) r = meta_.set_mode(g, *mode);
        if (r < 0) {
            std::string ov = upper_.host_path(g);
            if (is_dir(g)) host::fs::rmdir(ov);
            else host::fs::unlink(ov);
            meta_.removed(g);
            return not_created(g, r);
        }
    }
    changed(g, FsChange::Created);
    return 0;
}

int Vfs::not_created(const std::string& g, int r) {
    upper_cache_.clear();
    names_changed(dirname(g));
    return r;
}

int Vfs::watch(std::function<void(const FsChange&)> fn) {
    watchers_.emplace_back(next_watch_, std::move(fn));
    return next_watch_++;
}

void Vfs::unwatch(int handle) {
    std::erase_if(watchers_, [handle](auto& w) { return w.first == handle; });
}

void Vfs::changed(FsChange c) {
    if ((watchers_.empty() && vnodes_.empty()) || c.path.empty()) return;
    if (!c.dev) c.dev = fs_info(c.path).dev;
    if (!vnodes_.empty()) notify_vnodes(c);
    auto watchers = watchers_;          // a watcher may watch or unwatch
    for (auto& [h, fn] : watchers) fn(c);
}

void Vfs::changed(const std::string& g, uint32_t what) {
    if (watchers_.empty() && vnodes_.empty()) return;
    changed(FsChange{what, g, "", is_dir(g)});
}

int Vfs::watch_vnode(int32_t dev, uint64_t id, std::function<bool(uint32_t)> fn, std::string path) {
    vnodes_.push_back({next_watch_, dev, id, std::move(fn), std::move(path)});
    return next_watch_++;
}

void Vfs::unwatch_vnode(int handle) {
    std::erase_if(vnodes_, [handle](const VnodeWatch& w) { return w.handle == handle; });
}

void Vfs::notify_vnodes(const FsChange& c) {
    // What each watched vnode hears: the entry itself, and the directories
    // an entry appeared in or left.
    std::vector<std::pair<std::pair<int32_t, uint64_t>, uint32_t>> notes;
    uint32_t own = (c.what & FsChange::Removed ? kNOTE_DELETE : 0) | (c.what & FsChange::Renamed ? kNOTE_RENAME : 0) |
                   (c.what & FsChange::Data ? kNOTE_WRITE : 0) | (c.what & FsChange::Extended ? kNOTE_EXTEND : 0) |
                   (c.what & FsChange::Attrib ? kNOTE_ATTRIB : 0) | (c.what & FsChange::Link ? kNOTE_LINK : 0);
    if (own) {
        uint64_t id = c.id ? c.id : exists(c.path) ? file_id(c.path) : 0;
        if (id) notes.push_back({{c.dev, id}, own});
    }
    if (c.what & (FsChange::Created | FsChange::Removed | FsChange::Renamed)) {
        uint32_t dirnotes = kNOTE_WRITE | (c.dir ? kNOTE_LINK : 0);
        for (const std::string* p : {&c.path, &c.from}) {
            if (p->empty() || *p == "/") continue;
            std::string d = dirname(*p);
            if (exists(d)) notes.push_back({{fs_info(d).dev, file_id(d)}, dirnotes});
        }
    }
    auto watches = vnodes_;
    std::vector<int> dead;
    for (auto& w : watches)
        for (auto& [key, bits] : notes)
            if (key.first == w.dev && key.second == w.id && !w.fn(bits)) dead.push_back(w.handle);
    for (int h : dead) unwatch_vnode(h);
}

void Vfs::adjust(const std::string& g, host::FileStat* st) {
    if (on_volume(g)) return;                   // stat answered for it already
    st->dev = uint64_t(kRootDev);
    st->ino = meta_.id_for(g);
    MetaStore::Owner o = meta_.owner(g);
    // Without a record: the user's home and files only in the overlay belong
    // to the user; the 10.6 system is root's (admin's under /Applications
    // and /Library), as on a real installation.
    uint32_t uid, gid;
    bool overlay_only = !root_->exists(g) || meta_.whited_out(g);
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

uint64_t Vfs::file_id(const std::string& g) {
    if (Mount* m = mount_of(g)) {
        host::VolumeStat v;
        return m->stat(m->rel(g), &v) == 0 ? m->guest_id(v.id) : 0;
    }
    return meta_.id_for(g);
}

int Vfs::list(const std::string& g, std::vector<std::string>* names) const {
    if (Mount* m = mount_of(g)) {
        std::string rel = m->rel(g);
        std::vector<host::VolumeEntry> entries;
        if (int r = m->vol->list(rel, &entries); r < 0) return r;
        m->listed[rel] = host::monotonic_ns();
        for (auto& e : entries) {
            m->remember(rel == "/" ? "/" + e.name : rel + "/" + e.name, e.st);
            names->push_back(std::move(e.name));
        }
        return 0;
    }
    std::set<std::string> seen;            // folded: a name in the overlay hides the root's in any case
    bool any = g == "/Volumes";
    if (any)
        for (auto& m : mounts_) {
            names->push_back(m->info.name);
            seen.insert(fold_name(m->info.name));
        }
    bool gone = meta_.whited_out(g);
    for (const Layer* l : {static_cast<const Layer*>(&upper_), static_cast<const Layer*>(root_.get())}) {
        std::vector<std::string> v;
        if ((l == &upper_ ? !in_overlay(g) : gone) || l->list(g, &v) < 0) continue;
        any = true;
        for (auto& n : v) {
            if (g == "/" && l == &upper_ && n.rfind(kMetaFile, 0) == 0) continue;
            if (l != &upper_ && meta_.whited_out(join(g, n))) continue;
            if (!seen.insert(fold_name(n)).second) continue;
            names->push_back(n);
        }
    }
    return any ? 0 : gone && !in_overlay(g) ? -kENOENT : -kENOTDIR;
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

int Vfs::mkdir(const std::string& g, uint32_t mode, uint32_t uid, uint32_t gid) {
    if (exists(g)) return -kEEXIST;
    if (!is_dir(dirname(g))) return exists(dirname(g)) ? -kENOTDIR : -kENOENT;
    if (Mount* m = mount_of(g)) {
        m->changed();
        int r = m->vol->mkdir(m->rel(g), mode & 07777);
        if (r == 0) changed(FsChange{FsChange::Created, g, "", true});
        return r;
    }
    std::string h;
    if (int r = for_create(g, &h); r < 0) return r;
    if (int r = host::fs::mkdir(h, 0755); r < 0) return not_created(g, r);
    return created(g, uid, gid, mode & 07777);
}

int Vfs::truncate(const std::string& g, int64_t size) {
    int r;
    if (Mount* m = mount_of(g)) {
        host::VolumeStat v;
        if (int e = m->stat(m->rel(g), &v); e < 0) return e;
        if ((v.mode & kS_IFMT) == kS_IFDIR) return -kEISDIR;
        m->changed();
        r = m->vol->truncate(m->rel(g), size);
    } else {
        std::string h;
        r = for_write(g, &h);
        if (r == 0) r = host::fs::truncate(h, size);
    }
    if (r == 0) changed(g, FsChange::Data | FsChange::Attrib);
    return r;
}

int Vfs::set_times(const std::string& g, int64_t atime_ns, int64_t mtime_ns) {
    int r;
    if (Mount* m = mount_of(g)) {
        m->changed();
        r = m->vol->set_times(m->rel(g), atime_ns, mtime_ns);
    } else {
        std::string h;
        r = for_write(g, &h);
        if (r == 0) r = host::fs::utimes(h, atime_ns, mtime_ns);
    }
    changed(g, FsChange::Attrib);       // (the system's own times may not be settable: changed anyway)
    return r;
}

int Vfs::setxattr(const std::string& g, const std::string& name, std::vector<uint8_t> value) {
    int r = 0;
    if (Mount* m = mount_of(g)) r = m->vol->setxattr(m->rel(g), name, value);
    else r = meta_.set_xattr(g, name, std::move(value));
    if (r == 0) changed(g, FsChange::Attrib);
    return r;
}

int Vfs::removexattr(const std::string& g, const std::string& name) {
    int r;
    if (Mount* m = mount_of(g)) r = m->vol->removexattr(m->rel(g), name);
    else r = meta_.remove_xattr(g, name);
    if (r == 0) changed(g, FsChange::Attrib);
    return r;
}

int Vfs::exchange(const std::string& a, const std::string& b) {
    Mount* ma = mount_of(a);
    if (ma != mount_of(b)) return -kEXDEV;
    if (ma) {
        ma->changed();
        int r = ma->vol->exchange(ma->rel(a), ma->rel(b));
        if (r == 0) {
            changed(a, FsChange::Data | FsChange::Attrib);
            changed(b, FsChange::Data | FsChange::Attrib);
        }
        return r;
    }
    // The overlay: swap the two host files. Ids, owners and attributes are
    // kept by path, so each path keeps its own.
    host::FileStat sa, sb;
    if (int r = lstat(a, &sa); r < 0) return r;
    if (int r = lstat(b, &sb); r < 0) return r;
    if ((sa.mode & kS_IFMT) != kS_IFREG || (sb.mode & kS_IFMT) != kS_IFREG) return -kEINVAL;
    std::string ha, hb;
    if (int r = for_write(a, &ha); r < 0) return r;
    if (int r = for_write(b, &hb); r < 0) return r;
    std::string tmp = ha + ".champagne-exchange";
    if (int r = host::fs::rename(ha, tmp); r < 0) return r;
    if (int r = host::fs::rename(hb, ha); r < 0) {
        host::fs::rename(tmp, ha);
        return r;
    }
    int r = host::fs::rename(tmp, hb);
    upper_cache_.clear();
    if (r == 0) {
        changed(a, FsChange::Data | FsChange::Attrib);
        changed(b, FsChange::Data | FsChange::Attrib);
    }
    return r;
}

int Vfs::vol_path(uint64_t id, std::string* out) {
    auto p = meta_.path_for(id);
    if (!p || !exists(*p)) return -kENOENT;
    *out = *p;
    return 0;
}

}  // namespace champagne::kernel::bsd
