#include "core/util/plist.h"

#include <cctype>
#include <cstdlib>
#include <cstring>

namespace champagne::plist {

const Dict* Value::dict() const {
    auto* p = std::get_if<std::shared_ptr<Dict>>(&v);
    return p ? p->get() : nullptr;
}
const Array* Value::array() const {
    auto* p = std::get_if<std::shared_ptr<Array>>(&v);
    return p ? p->get() : nullptr;
}
const std::string* Value::string() const { return std::get_if<std::string>(&v); }
std::optional<bool> Value::boolean() const {
    if (auto* b = std::get_if<bool>(&v)) return *b;
    return std::nullopt;
}
std::optional<int64_t> Value::integer() const {
    if (auto* i = std::get_if<int64_t>(&v)) return *i;
    return std::nullopt;
}
const Value* Value::get(const std::string& key) const {
    const Dict* d = dict();
    if (!d) return nullptr;
    auto it = d->find(key);
    return it == d->end() ? nullptr : &it->second;
}

namespace {

// ---- XML ------------------------------------------------------------------------

class Xml {
public:
    explicit Xml(std::string_view s) : s_(s) {}

    std::optional<Value> document() {
        while (skip_ws(), pos_ < s_.size()) {
            if (s_.compare(pos_, 5, "<?xml") == 0 || s_.compare(pos_, 9, "<!DOCTYPE") == 0) {
                pos_ = s_.find('>', pos_);
                if (pos_ == std::string_view::npos) return std::nullopt;
                pos_++;
                continue;
            }
            if (s_.compare(pos_, 4, "<!--") == 0) {
                skip_comment();
                continue;
            }
            if (s_.compare(pos_, 6, "<plist") == 0) {
                pos_ = s_.find('>', pos_);
                if (pos_ == std::string_view::npos) return std::nullopt;
                pos_++;
                return value();
            }
            return value();
        }
        return std::nullopt;
    }

private:
    void skip_ws() {
        while (pos_ < s_.size() && std::isspace(static_cast<unsigned char>(s_[pos_]))) pos_++;
    }
    // Space and comments (a dict or array may end with comments).
    void skip_ws_and_comments() {
        for (skip_ws(); s_.compare(pos_, 4, "<!--") == 0; skip_ws()) skip_comment();
    }
    void skip_comment() {
        size_t e = s_.find("-->", pos_);
        pos_ = e == std::string_view::npos ? s_.size() : e + 3;
    }
    // Reads "<name ...>" or "<name/>", returns the name; *empty for self-closing.
    std::optional<std::string> open_tag(bool* empty) {
        for (;;) {
            skip_ws();
            if (s_.compare(pos_, 4, "<!--") == 0) {
                skip_comment();
                continue;
            }
            break;
        }
        if (pos_ >= s_.size() || s_[pos_] != '<') return std::nullopt;
        size_t e = s_.find('>', pos_);
        if (e == std::string_view::npos) return std::nullopt;
        std::string_view inner = s_.substr(pos_ + 1, e - pos_ - 1);
        pos_ = e + 1;
        *empty = !inner.empty() && inner.back() == '/';
        if (*empty) inner.remove_suffix(1);
        size_t sp = inner.find_first_of(" \t\r\n");
        return std::string(inner.substr(0, sp));
    }
    std::string text_until(const std::string& close) {
        size_t e = s_.find(close, pos_);
        if (e == std::string_view::npos) e = s_.size();
        std::string t(s_.substr(pos_, e - pos_));
        pos_ = std::min(s_.size(), e + close.size());
        return unescape(t);
    }
    static std::string unescape(const std::string& t) {
        std::string out;
        for (size_t i = 0; i < t.size(); i++) {
            if (t[i] != '&') {
                out += t[i];
                continue;
            }
            size_t e = t.find(';', i);
            if (e == std::string::npos) {
                out += t[i];
                continue;
            }
            std::string ent = t.substr(i + 1, e - i - 1);
            if (ent == "lt") out += '<';
            else if (ent == "gt") out += '>';
            else if (ent == "amp") out += '&';
            else if (ent == "quot") out += '"';
            else if (ent == "apos") out += '\'';
            else if (!ent.empty() && ent[0] == '#') {
                unsigned long c = ent.size() > 1 && ent[1] == 'x' ? std::strtoul(ent.c_str() + 2, nullptr, 16)
                                                                 : std::strtoul(ent.c_str() + 1, nullptr, 10);
                if (c < 0x80) out += char(c);
                else if (c < 0x800) out += char(0xC0 | (c >> 6)), out += char(0x80 | (c & 0x3F));
                else out += char(0xE0 | (c >> 12)), out += char(0x80 | ((c >> 6) & 0x3F)), out += char(0x80 | (c & 0x3F));
            }
            i = e;
        }
        return out;
    }
    std::optional<Value> value() {
        bool empty = false;
        auto tag = open_tag(&empty);
        if (!tag) return std::nullopt;
        Value v;
        const std::string& t = *tag;
        if (t == "dict") {
            auto d = std::make_shared<Dict>();
            if (!empty) {
                for (;;) {
                    skip_ws_and_comments();
                    if (s_.compare(pos_, 7, "</dict>") == 0) {
                        pos_ += 7;
                        break;
                    }
                    bool e2 = false;
                    auto k = open_tag(&e2);
                    if (!k || *k != "key") return std::nullopt;
                    std::string key = e2 ? "" : text_until("</key>");
                    auto val = value();
                    if (!val) return std::nullopt;
                    (*d)[key] = std::move(*val);
                }
            }
            v.v = d;
        } else if (t == "array") {
            auto a = std::make_shared<Array>();
            if (!empty) {
                for (;;) {
                    skip_ws_and_comments();
                    if (s_.compare(pos_, 8, "</array>") == 0) {
                        pos_ += 8;
                        break;
                    }
                    auto val = value();
                    if (!val) return std::nullopt;
                    a->push_back(std::move(*val));
                }
            }
            v.v = a;
        } else if (t == "string") {
            v.v = empty ? std::string() : text_until("</string>");
        } else if (t == "integer") {
            v.v = int64_t(std::strtoll(text_until("</integer>").c_str(), nullptr, 0));
        } else if (t == "real") {
            v.v = std::strtod(text_until("</real>").c_str(), nullptr);
        } else if (t == "true") {
            v.v = true;
            if (!empty) text_until("</true>");
        } else if (t == "false") {
            v.v = false;
            if (!empty) text_until("</false>");
        } else if (t == "data") {
            std::string b64 = empty ? "" : text_until("</data>");
            v.v = decode_base64(b64);
        } else if (t == "date") {
            v.v = empty ? std::string() : text_until("</date>");
        } else {
            return std::nullopt;
        }
        return v;
    }
    static std::vector<uint8_t> decode_base64(const std::string& s) {
        std::vector<uint8_t> out;
        uint32_t acc = 0;
        int bits = 0;
        for (char c : s) {
            int d;
            if (c >= 'A' && c <= 'Z') d = c - 'A';
            else if (c >= 'a' && c <= 'z') d = c - 'a' + 26;
            else if (c >= '0' && c <= '9') d = c - '0' + 52;
            else if (c == '+') d = 62;
            else if (c == '/') d = 63;
            else continue;
            acc = (acc << 6) | uint32_t(d);
            bits += 6;
            if (bits >= 8) {
                bits -= 8;
                out.push_back(uint8_t(acc >> bits));
            }
        }
        return out;
    }

    std::string_view s_;
    size_t pos_ = 0;
};

// ---- binary -------------------------------------------------------------------------

class Binary {
public:
    explicit Binary(std::span<const uint8_t> d) : d_(d) {}

    std::optional<Value> document() {
        if (d_.size() < 40 || std::memcmp(d_.data(), "bplist00", 8) != 0) return std::nullopt;
        const uint8_t* t = d_.data() + d_.size() - 32;
        off_size_ = t[6];
        ref_size_ = t[7];
        nobjects_ = be(t + 8, 8);
        top_ = be(t + 16, 8);
        table_ = be(t + 24, 8);
        if (table_ + nobjects_ * off_size_ > d_.size()) return std::nullopt;
        return object(top_, 0);
    }

private:
    uint64_t be(const uint8_t* p, size_t n) const {
        uint64_t v = 0;
        for (size_t i = 0; i < n; i++) v = (v << 8) | p[i];
        return v;
    }
    std::optional<uint64_t> offset_of(uint64_t ref) const {
        if (ref >= nobjects_) return std::nullopt;
        return be(d_.data() + table_ + ref * off_size_, off_size_);
    }
    // Length of a container/string object: the low nibble, or an int object after it.
    bool length(uint64_t& pos, uint8_t marker, uint64_t* len) const {
        *len = marker & 0xF;
        pos++;
        if (*len == 0xF) {
            if (pos >= d_.size()) return false;
            uint8_t im = d_[pos];
            size_t n = size_t(1) << (im & 0xF);
            if (pos + 1 + n > d_.size()) return false;
            *len = be(&d_[pos + 1], n);
            pos += 1 + n;
        }
        return true;
    }
    std::optional<Value> object(uint64_t ref, int depth) const {
        if (depth > 64) return std::nullopt;
        auto o = offset_of(ref);
        if (!o || *o >= d_.size()) return std::nullopt;
        uint64_t pos = *o;
        uint8_t m = d_[pos];
        Value v;
        switch (m >> 4) {
        case 0x0:
            if (m == 0x08) v.v = false;
            else if (m == 0x09) v.v = true;
            return v;
        case 0x1: {
            size_t n = size_t(1) << (m & 0xF);
            if (pos + 1 + n > d_.size()) return std::nullopt;
            v.v = int64_t(be(&d_[pos + 1], n));
            return v;
        }
        case 0x2: {
            size_t n = size_t(1) << (m & 0xF);
            if (pos + 1 + n > d_.size()) return std::nullopt;
            uint64_t bits = be(&d_[pos + 1], n);
            if (n == 4) {
                float f;
                uint32_t b = uint32_t(bits);
                std::memcpy(&f, &b, 4);
                v.v = double(f);
            } else {
                double dd;
                std::memcpy(&dd, &bits, 8);
                v.v = dd;
            }
            return v;
        }
        case 0x3:
            v.v = std::string("date");
            return v;
        case 0x4: {
            uint64_t len;
            if (!length(pos, m, &len) || pos + len > d_.size()) return std::nullopt;
            v.v = std::vector<uint8_t>(d_.begin() + long(pos), d_.begin() + long(pos + len));
            return v;
        }
        case 0x5: {
            uint64_t len;
            if (!length(pos, m, &len) || pos + len > d_.size()) return std::nullopt;
            v.v = std::string(reinterpret_cast<const char*>(&d_[pos]), len);
            return v;
        }
        case 0x6: {
            uint64_t len;
            if (!length(pos, m, &len) || pos + 2 * len > d_.size()) return std::nullopt;
            std::string s;                  // UTF-16BE -> UTF-8 (BMP)
            for (uint64_t i = 0; i < len; i++) {
                uint32_t c = uint32_t(d_[pos + 2 * i]) << 8 | d_[pos + 2 * i + 1];
                if (c < 0x80) s += char(c);
                else if (c < 0x800) s += char(0xC0 | (c >> 6)), s += char(0x80 | (c & 0x3F));
                else s += char(0xE0 | (c >> 12)), s += char(0x80 | ((c >> 6) & 0x3F)), s += char(0x80 | (c & 0x3F));
            }
            v.v = s;
            return v;
        }
        case 0xA: {
            uint64_t len;
            if (!length(pos, m, &len) || pos + len * ref_size_ > d_.size()) return std::nullopt;
            auto a = std::make_shared<Array>();
            for (uint64_t i = 0; i < len; i++) {
                auto e = object(be(&d_[pos + i * ref_size_], ref_size_), depth + 1);
                if (!e) return std::nullopt;
                a->push_back(std::move(*e));
            }
            v.v = a;
            return v;
        }
        case 0xD: {
            uint64_t len;
            if (!length(pos, m, &len) || pos + 2 * len * ref_size_ > d_.size()) return std::nullopt;
            auto d = std::make_shared<Dict>();
            for (uint64_t i = 0; i < len; i++) {
                auto k = object(be(&d_[pos + i * ref_size_], ref_size_), depth + 1);
                auto val = object(be(&d_[pos + (len + i) * ref_size_], ref_size_), depth + 1);
                if (!k || !val || !k->string()) return std::nullopt;
                (*d)[*k->string()] = std::move(*val);
            }
            v.v = d;
            return v;
        }
        default:
            return std::nullopt;
        }
    }

    std::span<const uint8_t> d_;
    uint64_t off_size_ = 0, ref_size_ = 0, nobjects_ = 0, top_ = 0, table_ = 0;
};

}  // namespace

std::optional<Value> parse(std::span<const uint8_t> data) {
    if (data.size() >= 8 && std::memcmp(data.data(), "bplist00", 8) == 0) return Binary(data).document();
    return Xml(std::string_view(reinterpret_cast<const char*>(data.data()), data.size())).document();
}

}  // namespace champagne::plist
