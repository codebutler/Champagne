// The kernel's MIG servers: requests to task, thread, host, clock and
// semaphore ports, answered synchronously.
#pragma once

#include "kernel/mach/port.h"

namespace champagne::kernel::mach::mig {

// Serves a request sent to a kernel object port and delivers the reply.
void serve(KMsg&& req);

}  // namespace champagne::kernel::mach::mig
