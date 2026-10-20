#include "services/iokit/iokit.h"

#include <algorithm>
#include <cstring>
#include <format>
#include <regex>

#include "core/log.h"
#include "core/util/bytes.h"

namespace champagne::services {

using namespace champagne::abi;
using kernel::mach::Descriptor;
using kernel::mach::mig_reply;
using kernel::mach::mig_reply_complex;
using kernel::mach::port_desc;

namespace {

constexpr int32_t kIOReturnNotFound = int32_t(0xe00002f0);
constexpr int32_t kIOReturnUnsupported = int32_t(0xe00002c7);
constexpr int32_t kIOReturnBadArgument = int32_t(0xe00002c2);
constexpr uint32_t kIORegistryIterateRecursively = 1, kIORegistryIterateParents = 2;

// MIG arguments after the NDR record, read in order. Variable-length strings
// are {offset, count, chars padded to 4}; the arguments after them move.
class Args {
public:
    explicit Args(const KMsg& m) : p_(args(m)), n_(args_size(m)) {}
    uint32_t u32() {
        uint32_t v = off_ + 4 <= n_ ? load_le32(p_ + off_) : 0;
        off_ += 4;
        return v;
    }
    std::string str() {
        off_ += 4;                                  // offset (always 0)
        uint32_t cnt = u32();
        std::string s;
        if (off_ < n_) {
            const char* c = reinterpret_cast<const char*>(p_ + off_);
            s.assign(c, strnlen(c, std::min<size_t>(cnt, n_ - off_)));
        }
        off_ += (size_t(cnt) + 3) & ~size_t(3);
        return s;
    }

private:
    const uint8_t* p_;
    size_t n_;
    size_t off_ = 0;
};

// A MIG variable-length string out: offset, count (with the NUL), chars.
std::vector<uint8_t> string_out(const std::string& s) {
    Writer w;
    w.u32(0).u32(uint32_t(s.size() + 1)).cstr(s).align(4);
    return w.buf;
}

std::string escape(const std::string& s) {
    std::string out;
    for (char c : s) {
        if (c == '&') out += "&amp;";
        else if (c == '<') out += "&lt;";
        else if (c == '>') out += "&gt;";
        else out += c;
    }
    return out;
}

std::string base64(const std::vector<uint8_t>& d) {
    static const char* t = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    for (size_t i = 0; i < d.size(); i += 3) {
        uint32_t v = uint32_t(d[i]) << 16 | (i + 1 < d.size() ? uint32_t(d[i + 1]) << 8 : 0) |
                     (i + 2 < d.size() ? d[i + 2] : 0);
        out += t[v >> 18 & 63];
        out += t[v >> 12 & 63];
        out += i + 1 < d.size() ? t[v >> 6 & 63] : '=';
        out += i + 2 < d.size() ? t[v & 63] : '=';
    }
    return out;
}

// IOCFUnserialize's XML: what IORegistryEntryCreateCFProperty parses.
std::string serialize(const IoKit::Value& v) {
    if (auto* s = std::get_if<std::string>(&v)) return "<string>" + escape(*s) + "</string>";
    if (auto* n = std::get_if<uint64_t>(&v)) return std::format("<integer size=\"64\">0x{:x}</integer>", *n);
    if (auto* d = std::get_if<std::vector<uint8_t>>(&v)) return "<data>" + base64(*d) + "</data>";
    return std::get<bool>(v) ? "<true/>" : "<false/>";
}

std::vector<uint8_t> xml_bytes(const std::string& s) {
    std::vector<uint8_t> v(s.begin(), s.end());
    v.push_back(0);
    return v;
}

std::vector<uint8_t> cdata(const std::string& s) {
    std::vector<uint8_t> v(s.begin(), s.end());
    v.push_back(0);
    return v;
}

}  // namespace

IoKit::IoKit(kernel::Kernel& k) : Service(k, "iokit") {
    k.set_io_master_port(port_);
    superclass_ = {
        {"IORegistryEntry", "OSObject"},
        {"IOService", "IORegistryEntry"},
        {"IOPlatformExpertDevice", "IOService"},
        {"IOResources", "IOService"},
        {"IOPMrootDomain", "IOService"},
        {"IOUserClient", "IOService"},
        {"RootDomainUserClient", "IOUserClient"},
        {"IOUserIterator", "OSObject"},
        {"IOUserNotification", "OSObject"},
        {"IOServiceUserNotification", "IOUserNotification"},
        {"IOServiceMessageUserNotification", "IOUserNotification"},
    };
    // A Mac with no devices: the platform expert, IOResources and the power
    // root domain (IORegisterForSystemPower needs it).
    root_ = entry(nullptr, "IORegistryEntry", "Root");
    root_->properties["IOKitBuildVersion"] = std::string("Darwin Kernel Version 10.8.0");
    platform_ = entry(root_, "IOPlatformExpertDevice", "iMac11,1");
    platform_->properties["model"] = cdata("iMac11,1");
    platform_->properties["compatible"] = cdata("iMac11,1");
    platform_->properties["manufacturer"] = cdata("Apple Inc.");
    platform_->properties["IOPlatformUUID"] = std::string("43484D50-4147-4E45-0000-000000000001");
    platform_->properties["IOPlatformSerialNumber"] = std::string("CHAMPAGNE01");
    entry(root_, "IOResources", "IOResources");
    entry(platform_, "IOPMrootDomain", "IOPMrootDomain");
}

IoKit::Object* IoKit::make(Object::Kind kind, const std::string& cls) {
    auto o = std::make_unique<Object>();
    o->kind = kind;
    o->cls = cls;
    o->port = extra_port("iokit:" + cls);
    Object* p = o.get();
    by_port_[p->port.get()] = p;
    objects_.push_back(std::move(o));
    return p;
}

IoKit::Object* IoKit::entry(Object* parent, const std::string& cls, const std::string& name) {
    Object* o = make(Object::Kind::Entry, cls);
    o->name = name;
    o->id = next_id_++;
    o->parent = parent;
    if (parent) parent->children.push_back(o);
    return o;
}

IoKit::Object* IoKit::iterator(std::vector<Object*> items) {
    Object* o = make(Object::Kind::Iterator, "IOUserIterator");
    o->items = std::move(items);
    return o;
}

IoKit::Object* IoKit::target(const KMsg& m) {
    auto it = by_port_.find(m.remote.port.get());
    return it == by_port_.end() ? nullptr : it->second;
}

std::vector<IoKit::Object*> IoKit::all_entries() const {
    std::vector<Object*> out;
    std::vector<Object*> todo{root_};
    while (!todo.empty()) {
        Object* o = todo.back();
        todo.pop_back();
        out.push_back(o);
        for (auto it = o->children.rbegin(); it != o->children.rend(); ++it) todo.push_back(*it);
    }
    return out;
}

bool IoKit::conforms(const std::string& cls, const std::string& to) const {
    for (std::string c = cls; !c.empty();) {
        if (c == to) return true;
        auto it = superclass_.find(c);
        c = it == superclass_.end() ? "" : it->second;
    }
    return false;
}

// Matching dictionaries arrive serialized (IOCFSerialize XML). Only the keys
// that can match something here count; any other key matches nothing.
bool IoKit::matches(const Object* o, const std::string& matching) const {
    if (o->kind != Object::Kind::Entry || !conforms(o->cls, "IOService")) return false;
    static const std::regex key(R"(<key>([^<]*)</key>\s*(<string[^>]*>([^<]*)</string>|<array[^>]*>(.*?)</array>|<[^>]*>))");
    static const std::regex item(R"(<string[^>]*>([^<]*)</string>)");
    bool any = false;
    for (std::sregex_iterator it(matching.begin(), matching.end(), key), end; it != end; ++it) {
        std::string k = (*it)[1], v = (*it)[3];
        std::vector<std::string> values;
        if ((*it)[3].matched) values.push_back(v);
        std::string arr = (*it)[4];
        for (std::sregex_iterator j(arr.begin(), arr.end(), item); j != std::sregex_iterator(); ++j)
            values.push_back((*j)[1]);
        any = true;
        if (k == "IOProviderClass") {
            if (values.empty() || !conforms(o->cls, values[0])) return false;
        } else if (k == "IONameMatch") {
            if (std::find(values.begin(), values.end(), o->name) == values.end()) return false;
        } else if (k == "IOMatchCategory") {
        } else {
            return false;
        }
    }
    return any;
}

IoKit::Object* IoKit::from_path(const std::string& path) {
    std::string plane, rest = path;
    if (size_t c = path.find(':'); c != std::string::npos) {
        plane = path.substr(0, c);
        rest = path.substr(c + 1);
    }
    while (!rest.empty() && rest.back() == '/') rest.pop_back();
    if (rest.empty()) return plane == "IODeviceTree" ? platform_ : root_;
    // Planes aren't modelled: the entry named by the last component, wherever it is
    // ("IOPower:/IOPowerConnection/IOPMrootDomain").
    std::string last = rest.substr(rest.rfind('/') + 1);
    for (Object* o : all_entries())
        if (o->name == last) return o;
    return nullptr;
}

std::string IoKit::path_of(const Object* o, const std::string& plane) const {
    std::string p;
    for (const Object* e = o; e && e != root_; e = e->parent) p = "/" + e->name + p;
    return (plane.empty() ? "IOService" : plane) + ":" + (p.empty() ? "/" : p);
}

std::optional<KMsg> IoKit::handle(KMsg& m) {
    if (!m.local) return std::nullopt;
    Object* o = target(m);
    Args a(m);
    auto object_out = [&](Object* r) {
        return mig_reply_complex(m, {port_desc(r ? r->port : nullptr, MACH_MSG_TYPE_PORT_SEND)});
    };
    auto words = [&](std::initializer_list<uint32_t> v) {
        Writer w;
        for (uint32_t x : v) w.u32(x);
        return mig_reply(m, 0, w.buf);
    };
    auto ool_out = [&](std::vector<uint8_t> data) {
        Descriptor d;
        d.kind = Descriptor::Kind::Ool;
        uint32_t n = uint32_t(data.size());
        d.data = std::move(data);
        Writer w;
        w.u32(n);
        return mig_reply_complex(m, {std::move(d)}, w.buf);
    };
    auto properties_xml = [](const Object* e) {
        std::string x = "<dict>";
        for (auto& [k, v] : e->properties) x += "<key>" + escape(k) + "</key>" + serialize(v);
        return x + "</dict>";
    };
    bool is_entry = o && o->kind == Object::Kind::Entry;
    CHP_LOG(IoKit, "{} on {}", m.id, o ? o->cls + (o->name.empty() ? "" : " " + o->name) : std::string("master"));

    switch (m.id) {
    case 2800:                                      // io_object_get_class
        if (!o) return mig_reply(m, kIOReturnBadArgument);
        return mig_reply(m, 0, string_out(o->cls));
    case 2801:                                      // io_object_conforms_to(className) -> conforms
        return words({o && conforms(o->cls, a.str()) ? 1u : 0u});
    case 2802: {                                    // io_iterator_next -> object
        if (!o) return mig_reply(m, kIOReturnBadArgument);
        Object* r = o->next < o->items.size() ? o->items[o->next++] : nullptr;
        return object_out(r);
    }
    case 2803:                                      // io_iterator_reset
        if (o) o->next = 0;
        return mig_reply(m, 0);
    case 2804: {                                    // io_service_get_matching_services(matching) -> iterator
        std::string matching = a.str();
        std::vector<Object*> found;
        for (Object* e : all_entries())
            if (matches(e, matching)) found.push_back(e);
        CHP_LOG(IoKit, "matching {} -> {} found", matching, found.size());
        return object_out(iterator(std::move(found)));
    }
    case 2857: {                                    // io_service_get_matching_services_ool(OOL matching) -> result, iterator
        std::string matching;
        if (!m.descs.empty()) matching.assign(m.descs[0].data.begin(), m.descs[0].data.end());
        std::vector<Object*> found;
        for (Object* e : all_entries())
            if (matches(e, matching)) found.push_back(e);
        CHP_LOG(IoKit, "matching {} -> {} found", matching, found.size());
        Writer w;
        w.u32(0);
        return mig_reply_complex(m, {port_desc(iterator(std::move(found))->port, MACH_MSG_TYPE_PORT_SEND)}, w.buf);
    }
    case 2805: {                                    // io_registry_entry_get_property(name) -> OOL
        std::string name = a.str();
        if (!is_entry) return mig_reply(m, kIOReturnBadArgument);
        auto it = o->properties.find(name);
        CHP_LOG(IoKit, "property {} of {}: {}", name, o->name, it == o->properties.end() ? "none" : "found");
        if (it == o->properties.end()) return mig_reply(m, kIOReturnNotFound);
        return ool_out(xml_bytes(serialize(it->second)));
    }
    case 2855: {                                    // ..._get_property_recursively(plane, name, options) -> OOL
        a.str();
        std::string name = a.str();
        uint32_t options = a.u32();
        if (!is_entry) return mig_reply(m, kIOReturnBadArgument);
        std::vector<Object*> order{o};
        if (options & kIORegistryIterateRecursively) {
            if (options & kIORegistryIterateParents) {
                for (Object* p = o->parent; p; p = p->parent) order.push_back(p);
            } else {
                for (Object* e : all_entries())
                    for (Object* p = e->parent; p; p = p->parent)
                        if (p == o) order.push_back(e);
            }
        }
        for (Object* e : order)
            if (auto it = e->properties.find(name); it != e->properties.end())
                return ool_out(xml_bytes(serialize(it->second)));
        return mig_reply(m, kIOReturnNotFound);
    }
    case 2811:                                      // io_registry_entry_get_properties -> OOL
        if (!is_entry) return mig_reply(m, kIOReturnBadArgument);
        return ool_out(xml_bytes(properties_xml(o)));
    case 2812: {                                    // ..._get_property_bytes(name, inout dataCnt) -> dataCnt, data
        std::string name = a.str();
        uint32_t max = a.u32();
        if (!is_entry) return mig_reply(m, kIOReturnBadArgument);
        auto it = o->properties.find(name);
        if (it == o->properties.end()) return mig_reply(m, kIOReturnNotFound);
        std::vector<uint8_t> bytes;
        if (auto* s = std::get_if<std::string>(&it->second)) bytes = cdata(*s);
        else if (auto* d = std::get_if<std::vector<uint8_t>>(&it->second)) bytes = *d;
        else if (auto* n = std::get_if<uint64_t>(&it->second)) bytes.assign(reinterpret_cast<const uint8_t*>(n), reinterpret_cast<const uint8_t*>(n) + 8);
        else return mig_reply(m, kIOReturnUnsupported);
        if (bytes.size() > max) return mig_reply(m, int32_t(0xe00002e8));     // kIOReturnNoSpace
        Writer w;
        w.u32(uint32_t(bytes.size())).bytes(bytes).align(4);
        return mig_reply(m, 0, w.buf);
    }
    case 2806: {                                    // io_registry_create_iterator(plane, options) -> iterator
        a.str();
        uint32_t options = a.u32();
        std::vector<Object*> items;
        if (options & kIORegistryIterateRecursively) {
            items = all_entries();
            items.erase(items.begin());             // not the root itself
        } else {
            items = root_->children;
        }
        return object_out(iterator(std::move(items)));
    }
    case 2833: {                                    // io_registry_entry_create_iterator(plane, options) -> iterator
        a.str();
        uint32_t options = a.u32();
        if (!is_entry) return mig_reply(m, kIOReturnBadArgument);
        std::vector<Object*> items;
        if (options & kIORegistryIterateParents) {
            for (Object* p = o->parent; p; p = p->parent) {
                items.push_back(p);
                if (!(options & kIORegistryIterateRecursively)) break;
            }
        } else if (options & kIORegistryIterateRecursively) {
            for (Object* e : all_entries())
                for (Object* p = e->parent; p; p = p->parent)
                    if (p == o) items.push_back(e);
        } else {
            items = o->children;
        }
        return object_out(iterator(std::move(items)));
    }
    case 2807:                                      // io_registry_iterator_enter_entry
    case 2808:                                      // io_registry_iterator_exit_entry
        return mig_reply(m, 0);
    case 2809: {                                    // io_registry_entry_from_path(path) -> entry
        std::string path = a.str();
        Object* r = from_path(path);
        CHP_LOG(IoKit, "from_path {} -> {}", path, r ? r->name : "none");
        return object_out(r);
    }
    case 2827:                                      // io_registry_get_root_entry -> root
        return object_out(root_);
    case 2810:                                      // io_registry_entry_get_name -> name
    case 2843:                                      // ..._get_name_in_plane(plane) -> name
        if (!is_entry) return mig_reply(m, kIOReturnBadArgument);
        return mig_reply(m, 0, string_out(o->name));
    case 2826: {                                    // io_registry_entry_get_path(plane) -> path
        std::string plane = a.str();
        if (!is_entry) return mig_reply(m, kIOReturnBadArgument);
        return mig_reply(m, 0, string_out(path_of(o, plane)));
    }
    case 2854:                                      // ..._get_location_in_plane
        return mig_reply(m, kIOReturnNotFound);
    case 2813:                                      // io_registry_entry_get_child_iterator(plane) -> iterator
        if (!is_entry) return mig_reply(m, kIOReturnBadArgument);
        return object_out(iterator(o->children));
    case 2814:                                      // io_registry_entry_get_parent_iterator(plane) -> iterator
        if (!is_entry) return mig_reply(m, kIOReturnBadArgument);
        return object_out(iterator(o->parent ? std::vector<Object*>{o->parent} : std::vector<Object*>{}));
    case 2829:                                      // io_registry_entry_in_plane -> inPlane
    case 2834:                                      // io_iterator_is_valid -> is_valid
    case 2830:                                      // io_object_get_retain_count -> count
        return words({1});
    case 2831:                                      // io_service_get_busy_state -> busyState
        return words({0});
    case 2856: {                                    // io_service_get_state -> u64 state
        Writer w;
        w.u64(0);
        return mig_reply(m, 0, w.buf);
    }
    case 2871: {                                    // io_registry_entry_get_registry_entry_id -> u64
        Writer w;
        w.u64(is_entry ? o->id : 0);
        return mig_reply(m, 0, w.buf);
    }
    case 2832:                                      // io_service_wait_quiet
    case 2842:                                      // io_service_request_probe
    case 2816:                                      // io_service_close
    case 2820:                                      // io_connect_add_client
    case 2867:                                      // io_connect_set_notification_port
        return mig_reply(m, 0);
    case 2844:                                      // io_service_match_property_table(matching) -> matches
        return words({o && matches(o, a.str()) ? 1u : 0u});
    case 2858: {                                    // ..._match_property_table_ool(OOL) -> result, matches
        std::string matching;
        if (!m.descs.empty()) matching.assign(m.descs[0].data.begin(), m.descs[0].data.end());
        return words({0, o && matches(o, matching) ? 1u : 0u});
    }
    case 2860: {                                    // io_object_get_superclass(name) -> superclass
        auto it = superclass_.find(a.str());
        if (it == superclass_.end()) return mig_reply(m, kIOReturnNotFound);
        return mig_reply(m, 0, string_out(it->second));
    }
    case 2861:                                      // io_object_get_bundle_identifier(name) -> bundle id
        return mig_reply(m, 0, string_out("com.apple.kernel"));
    case 2862: {                                    // io_service_open_extended(task, type, ndr, props) -> result, connection
        Writer w;
        if (!is_entry || o->cls != "IOPMrootDomain") {
            CHP_LOG(IoKit, "open {}: no user client", o ? o->cls : "?");
            w.u32(uint32_t(kIOReturnUnsupported));
            return mig_reply_complex(m, {port_desc(nullptr, MACH_MSG_TYPE_PORT_SEND)}, w.buf);
        }
        Object* c = make(Object::Kind::Connect, "RootDomainUserClient");
        c->service = o;
        w.u32(0);
        return mig_reply_complex(m, {port_desc(c->port, MACH_MSG_TYPE_PORT_SEND)}, w.buf);
    }
    case 2817:                                      // io_connect_get_service -> service
        return object_out(o ? o->service : nullptr);
    case 2821:                                      // io_connect_set_properties -> result
    case 2828:                                      // io_registry_entry_set_properties -> result
        return words({uint32_t(kIOReturnUnsupported)});
    case 2868: {                                    // io_service_add_notification(type, matching, wake, ref) -> notification
        std::string type = a.str(), matching = a.str();
        // the client arms the notification by iterating what matches already
        std::vector<Object*> found;
        for (Object* e : all_entries())
            if (matches(e, matching)) found.push_back(e);
        CHP_LOG(IoKit, "notification {} for {} -> {} now", type, matching, found.size());
        Object* n = iterator(std::move(found));
        n->kind = Object::Kind::Notification;
        n->cls = "IOServiceUserNotification";
        return object_out(n);
    }
    case 2870: {                                    // ..._add_notification_ool(type, OOL matching, wake, ref) -> result, notification
        std::string type = a.str();
        std::string matching;
        for (auto& d : m.descs)
            if (d.kind == Descriptor::Kind::Ool) matching.assign(d.data.begin(), d.data.end());
        std::vector<Object*> found;
        for (Object* e : all_entries())
            if (matches(e, matching)) found.push_back(e);
        Object* n = iterator(std::move(found));
        n->kind = Object::Kind::Notification;
        n->cls = "IOServiceUserNotification";
        Writer w;
        w.u32(0);
        return mig_reply_complex(m, {port_desc(n->port, MACH_MSG_TYPE_PORT_SEND)}, w.buf);
    }
    case 2869: {                                    // io_service_add_interest_notification(type, wake, ref) -> notification
        if (!is_entry) return mig_reply(m, kIOReturnBadArgument);
        Object* n = make(Object::Kind::Notification, "IOServiceMessageUserNotification");
        n->service = o;
        return object_out(n);
    }
    case 2839:                                      // io_catalog_get_gen_count -> genCount
        return words({0});
    default:
        // user-client methods, memory mapping, the kext catalog: no drivers here
        CHP_LOG(IoKit, "unsupported routine {}", m.id);
        return mig_reply(m, kIOReturnUnsupported);
    }
}

}  // namespace champagne::services
