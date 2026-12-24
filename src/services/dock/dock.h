// com.apple.dock.server, answered natively in place of 10.6's Dock as far as
// applications ask it to minimize and restore windows (docs/dock.md). There
// is no Dock to show: the embedder shows a minimized window as its own
// minimized window, and asks for it back.
//
// AppKit (HIServices' CoreDock client) registers a client port at launch
// (DSRegisterClient). The yellow button and Window > Minimize send
// DSMinimizeWindowWithTitle and wait up to two seconds for the Dock's
// TransactionComplete on that port; only then does AppKit order the window
// out. The Dock's tile click is SelectWindow to the client, which answers
// with DSRestoreWindowWithOrder; TransactionComplete then has AppKit order
// the window back in.
#pragma once

#include <map>

#include "services/service.h"
#include "services/windowserver/windowserver.h"

namespace champagne::services {

class Dock final : public Service {
public:
    Dock(kernel::Kernel& k, ws::WindowServer& ws);
    // Asks the window's application to restore it (a click on its Dock tile).
    void restore(uint32_t wid);
    // Asks an application for one of its windows (a pick in its Dock menu).
    void select(uint64_t psn, uint32_t wid);

protected:
    std::optional<KMsg> handle(KMsg& m) override;

private:
    void transaction_complete(const PortRef& client, uint32_t wid, uint32_t transaction, bool minimized);

    ws::WindowServer& ws_;
    std::map<uint64_t, PortRef> clients_;     // psn -> the application's DockClientDefs port
    std::map<uint32_t, uint64_t> minimized_;  // wid -> its application's psn
};

}  // namespace champagne::services
