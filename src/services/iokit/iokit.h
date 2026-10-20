// IOKit: the master port (host_get_io_master) and a small registry, enough
// for clients that look things up and register for notifications. There are
// no drivers: user clients answer kIOReturnUnsupported and notifications
// never fire.
#pragma once

#include <map>
#include <memory>
#include <string>
#include <variant>
#include <vector>

#include "services/service.h"

namespace champagne::services {

class IoKit final : public Service {
public:
    explicit IoKit(kernel::Kernel& k);

    // A property value: string, number, data or boolean.
    using Value = std::variant<std::string, uint64_t, std::vector<uint8_t>, bool>;

    // Every IOKit object a client can hold is a port.
    struct Object {
        enum class Kind { Entry, Iterator, Connect, Notification } kind = Kind::Entry;
        std::string cls;                        // IOKit class name
        PortRef port;
        // entries
        std::string name;
        uint64_t id = 0;
        Object* parent = nullptr;
        std::vector<Object*> children;
        std::map<std::string, Value> properties;
        // iterators
        std::vector<Object*> items;
        size_t next = 0;
        // user clients
        Object* service = nullptr;
    };

protected:
    std::optional<KMsg> handle(KMsg& m) override;

private:
    Object* entry(Object* parent, const std::string& cls, const std::string& name);
    Object* make(Object::Kind kind, const std::string& cls);
    Object* iterator(std::vector<Object*> items);
    Object* target(const KMsg& m);
    Object* from_path(const std::string& path);
    std::string path_of(const Object* o, const std::string& plane) const;
    bool conforms(const std::string& cls, const std::string& to) const;
    bool matches(const Object* o, const std::string& matching) const;
    std::vector<Object*> all_entries() const;

    std::vector<std::unique_ptr<Object>> objects_;
    std::map<const kernel::mach::Port*, Object*> by_port_;
    std::map<std::string, std::string> superclass_;
    Object* root_ = nullptr;
    Object* platform_ = nullptr;
    uint64_t next_id_ = 0x100000100;
};

}  // namespace champagne::services
