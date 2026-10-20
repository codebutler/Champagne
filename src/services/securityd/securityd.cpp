#include "services/securityd/securityd.h"

#include "core/log.h"
#include "core/util/bytes.h"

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
