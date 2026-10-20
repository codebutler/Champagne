// A task's port name space.
#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <unordered_map>

#include "kernel/mach/port.h"

namespace champagne::kernel::mach {

struct Entry {
    PortRef port;
    std::shared_ptr<PortSet> pset;
    bool recv = false;
    uint32_t srefs = 0;
    uint32_t sorefs = 0;
    bool dead_name = false;
    bool empty() const { return !recv && !srefs && !sorefs && !pset && !dead_name; }
};

class IpcSpace {
public:
    explicit IpcSpace(Task* owner) : owner_(owner) {}
    ~IpcSpace();

    // Gives the task a right; returns its name (an existing name for the
    // same port is reused). Null ports give MACH_PORT_NULL.
    uint32_t insert(const PortRef& p, uint32_t type, uint32_t want_name = 0);
    // Takes a right out by name with a message disposition. nullopt: the
    // name doesn't hold the needed right. A null name gives an empty right.
    std::optional<PortRight> copyin(uint32_t name, uint32_t disposition);

    Entry* lookup(uint32_t name);
    uint32_t name_of(const Port* p) const;
    uint32_t new_name();
    uint32_t new_receive(PortRef* out, const std::string& label);
    uint32_t new_port_set();
    uint32_t new_dead_name();
    void drop_if_empty(uint32_t name);
    void erase(uint32_t name);
    void rename(uint32_t from, uint32_t to);
    std::unordered_map<uint32_t, Entry>& entries() { return names_; }

    // The receive source for a name: a port with a receive right, or a port set.
    struct Source {
        Port* port = nullptr;
        PortSet* set = nullptr;
        explicit operator bool() const { return port || set; }
        Port* ready() const;
        WaitQueue* waitq() const;
    };
    Source source(uint32_t name);

    // The task is gone: kill its receive rights, fire its send-once rights.
    void destroy_all();

private:
    Task* owner_;
    std::unordered_map<uint32_t, Entry> names_;
    std::unordered_map<const Port*, uint32_t> byport_;
    uint32_t next_ = 1;
};

}  // namespace champagne::kernel::mach
