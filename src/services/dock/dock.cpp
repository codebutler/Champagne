#include "services/dock/dock.h"

#include <format>

#include "core/abi/mach.h"
#include "core/log.h"
#include "core/util/bytes.h"

namespace champagne::services {

namespace {

// HIServices' DockServerDefs (client to Dock, simpleroutines) and
// DockClientDefs (Dock to client, subsystem 97000).
enum : int32_t {
    kMinimize = 96507,          // psn, wid, title length, transaction; the title (OOL)
    kRestore = 96509,           // psn, wid, order, relative window, transaction
    kRegisterClient = 96519,    // psn; the client's port
    kSelectWindow = 97000,      // wid
    kTransactionComplete = 97003,   // wid, transaction, 1 if minimized (0: restored)
};

uint32_t le32(const uint8_t* p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; }
// A ProcessSerialNumber: high word, then low word.
uint64_t psn_at(const uint8_t* p) { return uint64_t(le32(p)) << 32 | le32(p + 4); }

}  // namespace

Dock::Dock(kernel::Kernel& k, ws::WindowServer& ws) : Service(k, "dock"), ws_(ws) {
    ws.set_dock_restore([this](uint32_t wid) { restore(wid); });
    ws.set_dock_select([this](uint64_t psn, uint32_t wid) { select(psn, wid); });
}

void Dock::transaction_complete(const PortRef& client, uint32_t wid, uint32_t transaction, bool minimized) {
    if (!client || client->dead) return;
    KMsg r;
    r.id = kTransactionComplete;
    r.remote = kernel::mach::PortRight{client, abi::MACH_MSG_TYPE_COPY_SEND};
    Writer b;
    b.bytes(abi::kNdrRecord, 8).u32(wid).u32(transaction).u32(minimized ? 1 : 0);
    r.body = std::move(b.buf);
    kernel::mach::deliver(std::move(r));
}

void Dock::restore(uint32_t wid) {
    if (auto w = minimized_.find(wid); w != minimized_.end()) select(w->second, wid);
}

void Dock::select(uint64_t psn, uint32_t wid) {
    auto c = clients_.find(psn);
    if (c == clients_.end() || !c->second || c->second->dead) return;
    KMsg r;
    r.id = kSelectWindow;
    r.remote = kernel::mach::PortRight{c->second, abi::MACH_MSG_TYPE_COPY_SEND};
    Writer b;
    b.bytes(abi::kNdrRecord, 8).u32(wid);
    r.body = std::move(b.buf);
    CHP_LOG(Dock, "[dock] select window {}", wid);
    kernel::mach::deliver(std::move(r));
}

std::optional<KMsg> Dock::handle(KMsg& m) {
    const uint8_t* a = args(m);
    const size_t n = args_size(m);
    if (m.id == kRegisterClient && m.descs.size() == 1 && n >= 8) {
        clients_[psn_at(a)] = m.descs[0].right.port;
        CHP_LOG(Dock, "[dock] pid {} registers", m.sender.pid);
    } else if (m.id == kMinimize && n >= 20) {
        uint64_t psn = psn_at(a);
        uint32_t wid = le32(a + 8);
        auto c = clients_.find(psn);
        CHP_LOG(Dock, "[dock] pid {} minimizes window {}", m.sender.pid, wid);
        if (c != clients_.end()) {
            minimized_[wid] = psn;
            ws_.set_minimized(wid, true);
            transaction_complete(c->second, wid, le32(a + 16), true);
        }
    } else if (m.id == kRestore && n >= 24) {
        uint32_t wid = le32(a + 8);
        auto c = clients_.find(psn_at(a));
        CHP_LOG(Dock, "[dock] pid {} restores window {}", m.sender.pid, wid);
        minimized_.erase(wid);
        if (c != clients_.end()) transaction_complete(c->second, wid, le32(a + 20), false);
    } else {
        // Tile pictures, titles, preferences: there is no Dock to show them.
        // A routine left unanswered fails, as with no Dock at all.
        CHP_LOG(Dock, "[dock] pid {}: request {} not answered", m.sender.pid, m.id);
    }
    if (!m.local) return std::nullopt;
    return kernel::mach::mig_reply(m, 0);
}

}  // namespace champagne::services
