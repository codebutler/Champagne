// Hosts without a display layer yet.
#include "host/host.h"

namespace champagne::host {

std::unique_ptr<Display> create_display(const DisplayOptions&) { return nullptr; }

}  // namespace champagne::host
