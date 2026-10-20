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

**Licence (open).** Unicorn is GPLv2, so distributed builds that link it are
GPL. Options: accept GPL for the project; or keep the emulation backend
replaceable (it already sits behind `cpu::Backend`, and only
`src/cpu/unicorn/` includes Unicorn) and ship non-GPL builds with another
translator. To be decided before any release.
