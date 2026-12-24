#include "kernel/bsd/vfs/meta/meta_store.h"

#include <cstdlib>

#include "core/abi/bsd.h"
#include "core/abi/errno.h"
#include "core/log.h"
#include "host/host.h"

namespace champagne::kernel::bsd {

namespace {

std::string escape(const std::string& s) {
    std::string o;
    for (char c : s) {
        if (c == '\\') o += "\\\\";
        else if (c == '\t') o += "\\t";
        else if (c == '\n') o += "\\n";
        else o += c;
    }
    return o;
}

std::string unescape(const std::string& s) {
    std::string o;
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '\\' && i + 1 < s.size()) {
            char n = s[++i];
            o += n == 't' ? '\t' : n == 'n' ? '\n' : n;
        } else {
            o += s[i];
        }
    }
    return o;
}

std::string hex(const std::vector<uint8_t>& v) {
    static const char* d = "0123456789abcdef";
    std::string o;
    for (uint8_t b : v) {
        o += d[b >> 4];
        o += d[b & 15];
    }
    return o;
}

std::vector<uint8_t> unhex(const std::string& s) {
    std::vector<uint8_t> v;
    for (size_t i = 0; i + 1 < s.size(); i += 2) v.push_back(uint8_t(std::strtoul(s.substr(i, 2).c_str(), nullptr, 16)));
    return v;
}

std::string opt(const std::optional<uint32_t>& v, int base = 10) {
    if (!v) return "-";
    char buf[16];
    std::snprintf(buf, sizeof buf, base == 8 ? "%o" : "%u", *v);
    return buf;
}

std::optional<uint32_t> parse_opt(const std::string& s, int base = 10) {
    if (s == "-" || s.empty()) return std::nullopt;
    return uint32_t(std::strtoul(s.c_str(), nullptr, base));
}

bool under(const std::string& path, const std::string& dir) {
    return path.size() > dir.size() && path.compare(0, dir.size(), dir) == 0 && path[dir.size()] == '/';
}

std::string moved(const std::string& path, const std::string& from, const std::string& to) {
    return to + path.substr(from.size());
}

}  // namespace

MetaStore::MetaStore(std::string file) : file_(std::move(file)) { load(); }

MetaStore::~MetaStore() {
    if (!owed_.empty()) put(owed_);
    if (fd_ >= 0) host::fs::close(fd_);
}

void MetaStore::load() {
    std::vector<uint8_t> data;
    if (host::fs::read_file(file_, &data) < 0) return;
    std::string text(data.begin(), data.end());
    size_t pos = 0;
    while (pos < text.size()) {
        size_t end = text.find('\n', pos);
        if (end == std::string::npos) {
            torn_ = int64_t(pos);                     // a torn last line: ignored, and cut off before the next one
            torn_end_ = int64_t(text.size());
            break;
        }
        std::string line = text.substr(pos, end - pos);
        pos = end + 1;
        std::vector<std::string> f;
        size_t i = 0;
        while (i <= line.size()) {
            size_t t = line.find('\t', i);
            if (t == std::string::npos) t = line.size();
            f.push_back(line.substr(i, t - i));
            i = t + 1;
        }
        if (f.empty()) continue;
        records_++;
        const std::string& k = f[0];
        if (k == "I" && f.size() == 3) {
            uint64_t id = std::strtoull(f[1].c_str(), nullptr, 10);
            std::string p = unescape(f[2]);
            if (auto old = ids_.find(p); old != ids_.end()) paths_.erase(old->second);
            ids_[p] = id;
            paths_[id] = p;
            next_id_ = std::max(next_id_, id + 1);
        } else if (k == "R" && f.size() == 3) {
            std::string from = unescape(f[1]), to = unescape(f[2]);
            // replay without logging
            std::vector<std::pair<std::string, uint64_t>> moves;
            for (auto& [p, id] : ids_)
                if (p == from || under(p, from)) moves.emplace_back(p, id);
            for (auto& [p, id] : moves) {
                ids_.erase(p);
                std::string np = moved(p, from, to);
                ids_[np] = id;
                paths_[id] = np;
            }
            std::map<std::string, Owner> o2;
            for (auto& [p, o] : owners_) o2[(p == from || under(p, from)) ? moved(p, from, to) : p] = o;
            owners_ = std::move(o2);
            std::map<std::string, std::map<std::string, std::vector<uint8_t>>> x2;
            for (auto& [p, x] : xattrs_) x2[(p == from || under(p, from)) ? moved(p, from, to) : p] = x;
            xattrs_ = std::move(x2);
        } else if (k == "D" && f.size() == 2) {
            std::string g = unescape(f[1]);
            if (auto it = ids_.find(g); it != ids_.end()) {
                paths_.erase(it->second);
                ids_.erase(it);
            }
            owners_.erase(g);
            xattrs_.erase(g);
        } else if (k == "O" && f.size() == 5) {
            Owner& o = owners_[unescape(f[1])];
            if (auto v = parse_opt(f[2])) o.uid = v;
            if (auto v = parse_opt(f[3])) o.gid = v;
            if (auto v = parse_opt(f[4], 8)) o.mode = v;
        } else if (k == "X" && f.size() == 4) {
            xattrs_[unescape(f[1])][unescape(f[2])] = unhex(f[3]);
        } else if (k == "W" && f.size() == 2) {
            whiteouts_[fold_name(unescape(f[1]))] = unescape(f[1]);
        } else if (k == "w" && f.size() == 2) {
            whiteouts_.erase(fold_name(unescape(f[1])));
        } else if (k == "x" && f.size() == 3) {
            auto it = xattrs_.find(unescape(f[1]));
            if (it != xattrs_.end()) it->second.erase(unescape(f[2]));
        }
    }
    size_t live = ids_.size() + owners_.size() + xattrs_.size() + whiteouts_.size();
    if (records_ > 1000 && records_ > 4 * live) compact();
}

void MetaStore::compact() {
    std::string out;
    for (auto& [p, id] : ids_) out += "I\t" + std::to_string(id) + "\t" + escape(p) + "\n";
    for (auto& [p, o] : owners_) out += "O\t" + escape(p) + "\t" + opt(o.uid) + "\t" + opt(o.gid) + "\t" + opt(o.mode, 8) + "\n";
    for (auto& [p, xs] : xattrs_)
        for (auto& [n, v] : xs) out += "X\t" + escape(p) + "\t" + escape(n) + "\t" + hex(v) + "\n";
    for (auto& [k, p] : whiteouts_) out += "W\t" + escape(p) + "\n";
    std::string tmp = file_ + ".new";
    if (host::fs::write_file(tmp, std::span(reinterpret_cast<const uint8_t*>(out.data()), out.size())) < 0 ||
        host::fs::rename(tmp, file_) < 0) {
        host::fs::unlink(tmp);
        return;
    }
    torn_ = -1;
    records_ = ids_.size() + owners_.size() + xattrs_.size();
}

int MetaStore::open_log() {
    if (fd_ < 0) {
        int fd = host::fs::open(file_, abi::kO_WRONLY | abi::kO_APPEND | abi::kO_CREAT, 0644);
        if (fd < 0) return fd;
        fd_ = fd;
    }
    if (torn_ >= 0) {
        host::FileStat st;
        if (int r = host::fs::fstat(fd_, &st); r < 0) return r;
        if (st.size == torn_end_)           // (another session may have gone on with it)
            if (int r = host::fs::ftruncate(fd_, torn_); r < 0) return r;
        torn_ = -1;
    }
    return 0;
}

// All of `text`, or nothing: half a line would take the next one with it.
int MetaStore::put(const std::string& text) {
    int r = open_log();
    host::FileStat st;
    if (r == 0) r = host::fs::fstat(fd_, &st);
    for (size_t done = 0; r == 0 && done < text.size();) {
        int64_t n = host::fs::write(fd_, text.data() + done, text.size() - done);
        if (n > 0) {
            done += size_t(n);
            continue;
        }
        r = n < 0 ? int(n) : -abi::kEIO;
        if (done) cut(st.size, st.size + int64_t(done));
    }
    if (r == 0) end_ = st.size + int64_t(text.size());
    if (r < 0 && r != told_) CHP_WARN("[vfs] cannot write the metadata store {}: error {}", file_, -r);
    told_ = r;
    return r;
}

// Takes away the end of the file, now or before the next record. Not when
// another session has written after it.
void MetaStore::cut(int64_t at, int64_t end) {
    host::FileStat st;
    if (host::fs::fstat(fd_, &st) == 0 && st.size != end) return;
    if (host::fs::ftruncate(fd_, at) == 0) return;
    torn_ = at;
    torn_end_ = end;
}

int MetaStore::append(const std::string& line) {
    if (!owed_.empty()) {
        if (int r = put(owed_); r < 0) return r;
        owed_.clear();
    }
    if (int r = put(line + "\n"); r < 0) return r;
    records_++;
    return 0;
}

void MetaStore::owe(const std::string& line) {
    if (append(line) < 0) owed_ += line + "\n";
}

uint64_t MetaStore::id_for(const std::string& g) {
    if (g == "/") return kRootId;
    auto it = ids_.find(g);
    if (it != ids_.end()) return it->second;
    uint64_t id = next_id_++;
    ids_[g] = id;
    paths_[id] = g;
    owe("I\t" + std::to_string(id) + "\t" + escape(g));
    return id;
}

std::optional<std::string> MetaStore::path_for(uint64_t id) const {
    if (id == kRootId) return "/";
    auto it = paths_.find(id);
    if (it == paths_.end()) return std::nullopt;
    return it->second;
}

int MetaStore::rename(const std::string& from, const std::string& to, bool hide, const std::function<int()>& move) {
    if (from == to) return move();
    // the destination's old entries die with it
    std::string text = "D\t" + escape(to) + "\nR\t" + escape(from) + "\t" + escape(to);
    hide = hide && !whited_out(from);
    if (hide) text += "\nW\t" + escape(from);
    if (int r = append(text); r < 0) return r;
    if (int r = move(); r < 0) {
        // nothing was written since: these records are the file's last
        cut(end_ - int64_t(text.size()) - 1, end_);
        return r;
    }
    if (hide) whiteouts_.emplace(fold_name(from), from);
    drop(to);
    std::vector<std::pair<std::string, uint64_t>> moves;
    for (auto& [p, id] : ids_)
        if (p == from || under(p, from)) moves.emplace_back(p, id);
    for (auto& [p, id] : moves) {
        ids_.erase(p);
        std::string np = moved(p, from, to);
        ids_[np] = id;
        paths_[id] = np;
    }
    std::map<std::string, Owner> o2;
    for (auto& [p, o] : owners_) o2[(p == from || under(p, from)) ? moved(p, from, to) : p] = o;
    owners_ = std::move(o2);
    std::map<std::string, std::map<std::string, std::vector<uint8_t>>> x2;
    for (auto& [p, x] : xattrs_) x2[(p == from || under(p, from)) ? moved(p, from, to) : p] = x;
    xattrs_ = std::move(x2);
    return 0;
}

bool MetaStore::drop(const std::string& g) {
    bool any = false;
    if (auto it = ids_.find(g); it != ids_.end()) {
        paths_.erase(it->second);
        ids_.erase(it);
        any = true;
    }
    any |= owners_.erase(g) > 0;
    any |= xattrs_.erase(g) > 0;
    return any;
}

void MetaStore::removed(const std::string& g) {
    if (drop(g)) owe("D\t" + escape(g));
}

MetaStore::Owner MetaStore::owner(const std::string& g) const {
    auto it = owners_.find(g);
    return it == owners_.end() ? Owner{} : it->second;
}

int MetaStore::set_owner(const std::string& g, std::optional<uint32_t> uid, std::optional<uint32_t> gid) {
    if (int r = append("O\t" + escape(g) + "\t" + opt(uid) + "\t" + opt(gid) + "\t-"); r < 0) return r;
    Owner& o = owners_[g];
    if (uid) o.uid = uid;
    if (gid) o.gid = gid;
    return 0;
}

int MetaStore::set_mode(const std::string& g, uint32_t mode) {
    if (int r = append("O\t" + escape(g) + "\t-\t-\t" + opt(mode & 07777, 8)); r < 0) return r;
    owners_[g].mode = mode & 07777;
    return 0;
}

std::optional<std::vector<uint8_t>> MetaStore::xattr(const std::string& g, const std::string& name) const {
    auto it = xattrs_.find(g);
    if (it == xattrs_.end()) return std::nullopt;
    auto v = it->second.find(name);
    if (v == it->second.end()) return std::nullopt;
    return v->second;
}

std::vector<std::string> MetaStore::xattr_names(const std::string& g) const {
    std::vector<std::string> out;
    auto it = xattrs_.find(g);
    if (it != xattrs_.end())
        for (auto& [n, v] : it->second) out.push_back(n);
    return out;
}

int MetaStore::set_xattr(const std::string& g, const std::string& name, std::vector<uint8_t> value) {
    if (int r = append("X\t" + escape(g) + "\t" + escape(name) + "\t" + hex(value)); r < 0) return r;
    xattrs_[g][name] = std::move(value);
    return 0;
}

int MetaStore::white_out(const std::string& g) {
    if (whited_out(g)) return 0;
    if (int r = append("W\t" + escape(g)); r < 0) return r;
    whiteouts_.emplace(fold_name(g), g);
    return 0;
}

void MetaStore::must_white_out(const std::string& g) {
    if (whiteouts_.emplace(fold_name(g), g).second) owe("W\t" + escape(g));
}

void MetaStore::must_restore(const std::string& g) {
    if (whiteouts_.erase(fold_name(g))) owe("w\t" + escape(g));
}

int MetaStore::restore(const std::string& g) {
    if (!whited_out(g)) return 0;
    if (int r = append("w\t" + escape(g)); r < 0) return r;
    whiteouts_.erase(fold_name(g));
    return 0;
}

int MetaStore::remove_xattr(const std::string& g, const std::string& name) {
    auto it = xattrs_.find(g);
    if (it == xattrs_.end() || !it->second.count(name)) return -abi::kENOATTR;
    if (int r = append("x\t" + escape(g) + "\t" + escape(name)); r < 0) return r;
    it->second.erase(name);
    return 0;
}

}  // namespace champagne::kernel::bsd
