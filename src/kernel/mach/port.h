// Mach ports, port sets and kernel messages.
//
// This header is part of the kernel's public interface: host services
// (src/services) create ports, receive KMsgs and send replies with it.
#pragma once

#include <cstdint>
#include <deque>
#include <memory>
#include <string>
#include <variant>
#include <vector>

#include "core/abi/mach.h"
#include "kernel/sched/wait.h"

namespace champagne::kernel {
class Task;
class Thread;
namespace vm {
class MemObject;
}
}  // namespace champagne::kernel

namespace champagne::kernel::mach {

class Port;
class PortSet;
struct KMsg;
using PortRef = std::shared_ptr<Port>;

// Something outside guest tasks that receives a port's messages: a host
// service, or a kernel object's MIG server.
class Receiver {
public:
    virtual ~Receiver() = default;
    virtual void receive(KMsg&& msg) = 0;
};

// Kernel objects named by ports.
struct Semaphore {
    int32_t value = 0;
    WaitQueue waiters;
};
struct MkTimer {
    uint64_t deadline = 0;          // 0: not armed
    uint64_t callout = 0;           // kernel callout id
};
struct MemoryEntry {
    std::shared_ptr<vm::MemObject> obj;
    uint64_t offset = 0, size = 0;
};
struct TaskObj { Task* task; };
struct ThreadObj { Thread* thread; };
struct HostObj {};
struct ClockObj {};

using KObject = std::variant<std::monostate, TaskObj, ThreadObj, HostObj, ClockObj,
                             std::shared_ptr<Semaphore>, std::shared_ptr<MkTimer>,
                             std::shared_ptr<MemoryEntry>>;

struct PortRight {
    PortRef port;
    uint32_t type = 0;              // MACH_MSG_TYPE_PORT_{SEND,SEND_ONCE,RECEIVE}
    explicit operator bool() const { return static_cast<bool>(port); }
};

struct Descriptor {
    enum class Kind { Port, Ool, OolPorts } kind = Kind::Port;
    PortRight right;                        // Port
    std::vector<uint8_t> data;              // Ool
    std::vector<PortRef> ports;             // OolPorts (null entries allowed)
    uint32_t ports_type = 0;                // OolPorts: right type for every entry
};

struct Credentials {
    uint32_t uid = 0, gid = 0, pid = 0;     // root, pid 0: the kernel and host services
};

struct KMsg {
    int32_t id = 0;
    PortRight remote;                       // destination
    PortRight local;                        // reply port
    std::vector<Descriptor> descs;
    std::vector<uint8_t> body;              // inline data after the descriptors
    Credentials sender;
    Task* sender_task = nullptr;            // for kernel MIG servers; null from services

    bool complex() const { return !descs.empty(); }
    uint32_t size() const;                  // header + descriptors + body as the receiver sees it
};

class Port : public std::enable_shared_from_this<Port> {
public:
    explicit Port(std::string label = {});
    ~Port();
    Port(const Port&) = delete;

    uint64_t id() const { return id_; }
    const std::string& label() const { return label_; }

    // Exactly one of: a guest task holds the receive right, a Receiver gets
    // messages, or a kernel object's MIG server answers them.
    Task* receiver_task = nullptr;
    Receiver* receiver = nullptr;
    KObject kobj;

    std::deque<KMsg> queue;
    std::vector<PortSet*> sets;             // a port may be in several sets
    WaitQueue waitq;                        // receivers waiting on this port
    bool dead = false;
    uint32_t seqno = 0;
    uint32_t send_rights = 0;               // outstanding send rights (approximate)

    bool is_kobject() const { return !std::holds_alternative<std::monostate>(kobj); }
    // Queues a message and wakes receivers (here and in every set).
    void enqueue(KMsg&& m);
    void leave_all_sets();
    // Marks the port dead and destroys queued messages.
    void destroy();

private:
    uint64_t id_;
    std::string label_;
};

class PortSet {
public:
    PortSet();
    ~PortSet();
    std::vector<Port*> members;
    WaitQueue waitq;
    uint64_t id() const { return id_; }
    // A member with a message, or nullptr.
    Port* ready() const;
    void add(Port* p);
    void remove(Port* p);

private:
    uint64_t id_;
};

// Destroys a message's rights: send-once rights in it (its reply port above
// all) get a send-once notification, so clients don't wait forever.
void destroy_message(KMsg&& m);
// Delivers to a port: queue, Receiver or kernel MIG server.
void deliver(KMsg&& m);

// Builds a MIG reply: NDR, return code, payload.
KMsg mig_reply(const KMsg& req, int32_t ret, const std::vector<uint8_t>& payload = {});
// A complex MIG reply: descriptors, then NDR + payload when payload is not empty.
KMsg mig_reply_complex(const KMsg& req, std::vector<Descriptor> descs,
                       const std::vector<uint8_t>& payload = {});
Descriptor port_desc(PortRef p, uint32_t type);

}  // namespace champagne::kernel::mach
