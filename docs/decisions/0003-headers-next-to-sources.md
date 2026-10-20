# 0003: Headers next to sources

**State:** provisional (the hand-off's layout suggested `include/champagne/`
mirroring `src/`).

Every library is internal to one executable, so a separate public include
tree only adds friction: two places to edit, and nothing outside uses it.
Headers sit next to their sources and are included relative to `src/`
(`#include "kernel/mach/port.h"`). Layering is enforced by
`tools/check_layers.py` (run as a test) instead of by include paths. If a
library is ever consumed from outside, its public headers can move then.
