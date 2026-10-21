# 0002: Unicorn

**State:** provisional (vendoring); **open** (licence).

Unicorn 2.1.4 is a git submodule (`third_party/unicorn`), built with only
the x86 target. `-DCHAMPAGNE_SYSTEM_UNICORN=ON` links an installed copy
through pkg-config instead. Pinning keeps behaviour reproducible (the trap
ABI depends on details such as the `syscall` hook running before `rip`
advances) and lets us patch Unicorn if profiling calls for it.

**Patches.** `third_party/patches/unicorn/*.patch` are applied to the
submodule at configure time (idempotently; the submodule then shows as
modified). They remove per-access overheads that made writes take
Unicorn's slow path; see [status.md](../status.md#performance).

**Licence.** Unicorn is GPLv2 only, so distributed builds that link it are
GPLv2 as a whole. Champagne's own code is LGPL-2.1-or-later
([0009](0009-licence.md)), which can be combined with it. The emulation
backend stays replaceable (it sits behind `cpu::Backend`, and only
`src/cpu/unicorn/` includes Unicorn), so builds with another translator
could be LGPL.
