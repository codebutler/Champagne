// Just enough securityd (Security's "ucsp" MIG subsystem, base 1000) for
// clients to learn their security session: one console session. The real
// securityd needs IOKit and root-only keychain files.
#pragma once

#include "services/service.h"

namespace champagne::services {

class SecurityServer final : public Service {
public:
    explicit SecurityServer(kernel::Kernel& k) : Service(k, "securityd") {}

protected:
    std::optional<KMsg> handle(KMsg& m) override;
};

}  // namespace champagne::services
