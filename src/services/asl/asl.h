// com.apple.system.logger, syslogd's ASL Mach port: shows what clients log.
// Guest log messages are the best first stop when a program aborts.
#pragma once

#include "services/service.h"

namespace champagne::services {

class Logger final : public Service {
public:
    explicit Logger(kernel::Kernel& k) : Service(k, "syslogd") {}

protected:
    std::optional<KMsg> handle(KMsg& m) override;
};

}  // namespace champagne::services
