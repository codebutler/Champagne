// Volumes a browser page supplies (host::embedder_volumes): every call is a
// request the worker posts to the page, then blocks on (Atomics.wait) until
// the page has written the reply into shared memory. The wire format is in
// docs/volumes.md; the worker's half is Module.champagneVolumes
// (browser.js), the page's src/host/wasm/volume-host.mjs.
#include <emscripten.h>

#include <cstring>
#include <format>

#include "core/abi/bsd.h"
#include "core/abi/errno.h"
#include "host/host.h"

namespace champagne::host {

namespace {

using namespace champagne::abi;

// How many volumes the page offers (0 under Node, or with none configured).
EM_JS(int, js_volume_count, (), { return Module.champagneVolumes ? Module.champagneVolumes.count() : 0; });

// Sends request `json` (with `len` bytes of data) to volume `vol`; returns
// the result word. The reply's bytes wait for js_volume_reply.
// (Pointers above 2 GiB arrive negative: hence >>> 0.)
EM_JS(int, js_volume_call, (int vol, const char* json, const uint8_t* data, int len), {
    data >>>= 0;
    return Module.champagneVolumes.call(vol, JSON.parse(UTF8ToString(json >>> 0)), len ? HEAPU8.slice(data, data + len) : null);
});

// Copies up to `cap` bytes of the last reply to `dst`; returns its length.
EM_JS(int, js_volume_reply, (uint8_t* dst, int cap), {
    var r = Module.champagneVolumes.reply();
    var n = Math.min(r.length, cap);
    HEAPU8.set(r.subarray(0, n), dst >>> 0);
    return r.length;
});

// The most a reply carries (the shared buffer less its header).
EM_JS(int, js_volume_capacity, (), { return Module.champagneVolumes.capacity(); });

// Tells the page which directories the guest looks at (a JSON array; no reply).
EM_JS(void, js_volume_watch, (int vol, const char* json), {
    Module.champagneVolumes.watch(vol, JSON.parse(UTF8ToString(json >>> 0)));
});

// Changes the page pushed for volume `vol`: a JSON array of paths, copied
// to `dst` once its length (returned by the first call with dst 0) is known.
EM_JS(int, js_volume_changes, (int vol, uint8_t* dst, int cap), {
    if (!dst) {
        var paths = Module.champagneVolumes.changes(vol);
        Module.champagneVolumeChanges = paths.length ? new TextEncoder().encode(JSON.stringify(paths)) : null;
        return Module.champagneVolumeChanges ? Module.champagneVolumeChanges.length : 0;
    }
    var b = Module.champagneVolumeChanges;
    HEAPU8.set(b.subarray(0, Math.min(b.length, cap)), dst >>> 0);
    return b.length;
});

std::string quoted(const std::string& s) {
    std::string out = "\"";
    for (unsigned char c : s) {
        if (c == '"' || c == '\\') out += '\\', out += char(c);
        else if (c < 0x20) out += std::format("\\u{:04x}", c);
        else out += char(c);
    }
    return out + "\"";
}

int64_t le64(const uint8_t* p) {
    uint64_t v = 0;
    for (int i = 7; i >= 0; i--) v = v << 8 | p[i];
    return int64_t(v);
}
uint32_t le32(const uint8_t* p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; }

constexpr size_t kStatSize = 56;

void parse_stat(const uint8_t* p, VolumeStat* st) {
    st->id = uint64_t(le64(p));
    st->mode = le32(p + 8);
    st->flags = le32(p + 12);
    st->size = le64(p + 16);
    st->atime_ns = le64(p + 24);
    st->mtime_ns = le64(p + 32);
    st->ctime_ns = le64(p + 40);
    st->birthtime_ns = le64(p + 48);
}

class JsVolume final : public Volume {
public:
    explicit JsVolume(int index) : index_(index), cap_(size_t(js_volume_capacity())) {}

    VolumeInfo info() override {
        VolumeInfo v;
        std::vector<uint8_t> r;
        if (call(R"({"op":"info"})", &r) < 0) return v;
        // {"name": ..., "readOnly": ..., "totalBytes": ..., "freeBytes": ...}, flat
        std::string j(r.begin(), r.end());
        v.name = string_field(j, "name");
        v.read_only = j.find("\"readOnly\":true") != std::string::npos;
        v.total_bytes = uint64_t(std::strtoull(number_field(j, "totalBytes").c_str(), nullptr, 10));
        v.free_bytes = uint64_t(std::strtoull(number_field(j, "freeBytes").c_str(), nullptr, 10));
        syncs_ = j.find("\"syncs\":true") != std::string::npos;
        return v;
    }

    int stat(const std::string& path, VolumeStat* st) override {
        std::vector<uint8_t> r;
        int res = call(req("stat", path), &r);
        if (res < 0) return res;
        if (r.size() < kStatSize) return -kEIO;
        parse_stat(r.data(), st);
        return 0;
    }

    int list(const std::string& dir, std::vector<VolumeEntry>* entries) override {
        // Replies hold as many entries as fit; the first word says if more follow.
        for (size_t start = 0;;) {
            std::vector<uint8_t> r;
            int n = call(req("list", dir, std::format(",\"start\":{}", start)), &r);
            if (n < 0) return n;
            if (r.size() < 4) return -kEIO;
            size_t p = 4;
            for (int i = 0; i < n; i++) {
                if (p + 2 > r.size()) return -kEIO;
                size_t len = size_t(r[p] | r[p + 1] << 8);
                if (p + 2 + len + kStatSize > r.size()) return -kEIO;
                VolumeEntry e{std::string(reinterpret_cast<const char*>(&r[p + 2]), len), {}};
                parse_stat(&r[p + 2 + len], &e.st);
                entries->push_back(std::move(e));
                p += 2 + len + kStatSize;
            }
            start += size_t(n);
            if (!le32(r.data()) || n == 0) return 0;
        }
    }

    int open(const std::string& path, bool write) override {
        return call(req("open", path, write ? ",\"write\":true" : ""), nullptr);
    }

    int64_t read(const std::string& path, int64_t offset, void* buf, size_t n) override {
        auto* out = static_cast<uint8_t*>(buf);
        size_t got = 0;
        while (got < n) {
            size_t want = std::min(n - got, cap_);
            std::vector<uint8_t> r;
            int res = call(req("read", path, std::format(",\"offset\":\"{}\",\"length\":{}", offset + int64_t(got), want)), &r);
            if (res < 0) return got ? int64_t(got) : res;
            size_t k = std::min({size_t(res), r.size(), want});
            std::memcpy(out + got, r.data(), k);
            got += k;
            if (k < want) break;
        }
        return int64_t(got);
    }

    int64_t write(const std::string& path, int64_t offset, const void* buf, size_t n) override {
        return call(req("write", path, std::format(",\"offset\":\"{}\"", offset)), nullptr, static_cast<const uint8_t*>(buf), n);
    }

    int truncate(const std::string& path, int64_t size) override {
        return call(req("truncate", path, std::format(",\"size\":\"{}\"", size)), nullptr);
    }

    int set_times(const std::string& path, int64_t atime_ns, int64_t mtime_ns) override {
        return call(req("setTimes", path, std::format(",\"atime\":\"{}\",\"mtime\":\"{}\"", atime_ns, mtime_ns)), nullptr);
    }

    // Asked only of a page that says it can: one that can't would answer
    // ENOTSUP, which the guest couldn't tell from a disk that can't.
    int sync(const std::string& path) override { return syncs_ ? call(req("sync", path), nullptr) : 0; }

    int create(const std::string& path, uint32_t mode) override {
        return call(req("create", path, std::format(",\"mode\":{}", mode)), nullptr);
    }
    int mkdir(const std::string& path, uint32_t mode) override {
        return call(req("mkdir", path, std::format(",\"mode\":{}", mode)), nullptr);
    }
    int remove(const std::string& path) override { return call(req("remove", path), nullptr); }
    int rmdir(const std::string& path) override { return call(req("rmdir", path), nullptr); }
    int rename(const std::string& from, const std::string& to) override {
        return call(req("rename", from, ",\"to\":" + quoted(to)), nullptr);
    }
    int exchange(const std::string& a, const std::string& b) override {
        return call(req("exchange", a, ",\"to\":" + quoted(b)), nullptr);
    }

    int getxattr(const std::string& path, const std::string& name, std::vector<uint8_t>* value) override {
        // The result is the value's whole length; each reply carries a piece.
        value->clear();
        for (;;) {
            std::vector<uint8_t> r;
            int total = call(req("getxattr", path, std::format(",\"name\":{},\"offset\":\"{}\"", quoted(name), value->size())), &r);
            if (total < 0) return total;
            value->insert(value->end(), r.begin(), r.end());
            if (value->size() >= size_t(total) || r.empty()) {
                value->resize(size_t(total));
                return 0;
            }
        }
    }
    int setxattr(const std::string& path, const std::string& name, std::span<const uint8_t> value) override {
        return call(req("setxattr", path, ",\"name\":" + quoted(name)), nullptr, value.data(), value.size());
    }
    int listxattr(const std::string& path, std::vector<std::string>* names) override {
        std::vector<uint8_t> r;
        int res = call(req("listxattr", path), &r);
        if (res < 0) return res;
        size_t i = 0;
        while (i < r.size()) {
            size_t e = i;
            while (e < r.size() && r[e]) e++;
            if (e > i) names->emplace_back(reinterpret_cast<const char*>(&r[i]), e - i);
            i = e + 1;
        }
        return 0;
    }
    int removexattr(const std::string& path, const std::string& name) override {
        return call(req("removexattr", path, ",\"name\":" + quoted(name)), nullptr);
    }

    void watch(const std::vector<std::string>& dirs) override {
        std::string j = "[";
        for (auto& d : dirs) j += (j.size() > 1 ? "," : "") + quoted(d);
        js_volume_watch(index_, (j + "]").c_str());
    }

    std::vector<std::string> changes() override {
        int n = js_volume_changes(index_, nullptr, 0);
        if (n <= 0) return {};
        std::string j(size_t(n), '\0');
        js_volume_changes(index_, reinterpret_cast<uint8_t*>(j.data()), n);
        // a JSON array of strings
        std::vector<std::string> out;
        for (size_t i = 0; i < j.size(); i++) {
            if (j[i] != '"') continue;
            std::string p;
            for (i++; i < j.size() && j[i] != '"'; i++) {
                if (j[i] == '\\' && i + 1 < j.size()) {
                    char e = j[++i];
                    if (e == 'u' && i + 4 < j.size()) {
                        p += char(std::strtol(j.substr(i + 1, 4).c_str(), nullptr, 16));   // (controls only: JSON.stringify keeps the rest)
                        i += 4;
                    } else {
                        p += e == 'n' ? '\n' : e == 't' ? '\t' : e;
                    }
                } else {
                    p += j[i];
                }
            }
            out.push_back(std::move(p));
        }
        return out;
    }

    int path_of(uint64_t id, std::string* path) override {
        std::vector<uint8_t> r;
        int res = call(std::format(R"({{"op":"pathOf","id":"{}"}})", id), &r);
        if (res < 0) return res;
        path->assign(r.begin(), r.end());
        return 0;
    }

private:
    static std::string req(const char* op, const std::string& path, const std::string& more = "") {
        return std::format(R"({{"op":"{}","path":{}{}}})", op, quoted(path), more);
    }
    int call(const std::string& json, std::vector<uint8_t>* reply, const uint8_t* data = nullptr, size_t len = 0) {
        int r = js_volume_call(index_, json.c_str(), data, int(len));
        if (reply) {
            reply->resize(cap_);
            int n = js_volume_reply(reply->data(), int(cap_));
            reply->resize(std::min(size_t(n), cap_));
        }
        return r;
    }
    static std::string string_field(const std::string& j, const char* key) {
        size_t k = j.find(std::format("\"{}\":\"", key));
        if (k == std::string::npos) return "";
        std::string out;
        for (size_t i = k + std::strlen(key) + 4; i < j.size() && j[i] != '"'; i++) {
            if (j[i] == '\\' && i + 1 < j.size()) i++;
            out += j[i];
        }
        return out;
    }
    static std::string number_field(const std::string& j, const char* key) {
        size_t k = j.find(std::format("\"{}\":", key));
        if (k == std::string::npos) return "0";
        size_t i = k + std::strlen(key) + 3;
        size_t e = j.find_first_not_of("0123456789", i);
        return j.substr(i, e - i);
    }

    int index_;
    size_t cap_;
    bool syncs_ = false;            // info: the page's volume has a sync method
};

}  // namespace

std::vector<std::shared_ptr<Volume>> embedder_volumes() {
    std::vector<std::shared_ptr<Volume>> v;
    for (int i = 0, n = js_volume_count(); i < n; i++) v.push_back(std::make_shared<JsVolume>(i));
    return v;
}

}  // namespace champagne::host
