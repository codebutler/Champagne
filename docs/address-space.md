# The guest address space

Darwin x86-64 programs expect these fixed ranges:

| Range | What |
|---|---|
| `0` – `0x100000000` | `__PAGEZERO` (4 GB, no access), from the executable's first segment |
| `0x100000000` + | the executable (non-PIE in 10.6), then allocations "anywhere" |
| `0x100000000000` – `0x500000000000` | dylibs and bundles, each at a fixed address ([decision 0010](decisions/0010-pinned-libraries.md)) |
| `0x7FFF5F400000` – `0x7FFF5FC00000` | the main thread's stack (8 MB), below dyld |
| `0x7FFF5FC00000` | dyld (its `__TEXT` vmaddr) |
| `0x7FFFFFE00000` – `0x7FFFFFE02000` | the commpage (2 MB reserved, two pages used) |

Allocation policy (`AddressSpace::find_free`): anywhere means the first free,
aligned range at or above `0x100000000` (or the caller's hint, if higher),
skipping reservations, up to `0x7FFFFFE00000`. Pthread and workqueue stacks
use the same search with a hint of `0xB0000000`, which in practice places
them above 4 GB as well. WindowServer surfaces are mapped from
`0x200000000` up.

## Under emulation

The guest address space is entirely Unicorn's: host memory sits anywhere,
and `uc_mem_map_ptr` maps it at the guest address. Nothing needs reserving.

## Under a native backend (not written yet)

Guest memory must sit at the guest's own addresses in the host process, so
these ranges have to be reserved before the host maps anything there:

* **Linux x86-64**: the default executable base and the mmap area are far
  from these ranges; reserve them with `MAP_FIXED_NOREPLACE` at startup.
* **Windows x64**: the default executable base `0x140000000` collides with
  "anywhere" allocations from `0x100000000`. Like Wine, a preloader (or a
  relinked launcher at a different base) must reserve the ranges first.
* **macOS x86-64** (Intel Macs): the host's own `__PAGEZERO` covers the low
  4 GB and the launcher loads at `0x100000000`; the launcher would need a
  different base address and a smaller `__PAGEZERO`.

`src/host/reserve/` is where this will live.
