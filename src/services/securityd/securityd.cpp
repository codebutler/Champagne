#include "services/securityd/securityd.h"

#include "core/log.h"
#include "core/util/bytes.h"
#include "host/host.h"
#include "kernel/bsd/vfs/vfs.h"

namespace champagne::services {

using namespace champagne::abi;

namespace {

constexpr uint32_t kSession = 0x1000;
// initialized | has TTY | has graphics access | root session
constexpr uint32_t kSessionAttrs = 0x8031;

// Head, NDR, RetCode, then rcode (CSSM_RETURN) and the out words.
KMsg ok(const KMsg& m, std::initializer_list<uint32_t> words = {}) {
    Writer w;
    w.u32(0);
    for (auto x : words) w.u32(x);
    return kernel::mach::mig_reply(m, 0, w.buf);
}

}  // namespace

SecurityServer::SecurityServer(kernel::Kernel& k) : Service(k, "securityd") {
    // The notification segment securityd publishes; clients map it read-only
    // and throw if it is missing. Zeros: no producer has written yet.
    std::string g;
    if (k.vfs().resolve("/var/db/mds/messages/se_SecurityMessages", "/", false, &g) == 0 && !k.vfs().exists(g)) {
        std::vector<uint8_t> zeros(0x8000);
        std::string h;
        int r = k.vfs().for_create(g, &h);
        if (r == 0 && (r = host::fs::write_file(h, zeros)) < 0) {
            host::fs::unlink(h);
            k.vfs().not_created(g, r);
        }
        if (r < 0) CHP_WARN("[securityd] cannot make {}: error {}", g, -r);
    }
}

std::optional<KMsg> SecurityServer::handle(KMsg& m) {
    switch (m.id) {
    case 1000:                                      // setup
        return ok(m);
    case 1064:                                      // getSessionInfo(inout sessionId) -> sessionId, attrs
        return ok(m, {kSession, kSessionAttrs});
    case 1089: {                                    // verifyPrivileged2 -> rcode, originPort
        // The reply must be complex and carry a send right to this very port:
        // the client compares it with the server port.
        Writer w;
        w.u32(0);
        return kernel::mach::mig_reply_complex(m, {kernel::mach::port_desc(port_, MACH_MSG_TYPE_PORT_SEND)}, w.buf);
    }
    default:
        CHP_LOG(Securityd, "ucsp message {} -> generic success", m.id);
        if (!m.local) return std::nullopt;
        return ok(m);
    }
}

}  // namespace champagne::services
