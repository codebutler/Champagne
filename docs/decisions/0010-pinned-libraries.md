# 0010: Libraries at fixed addresses

**State:** provisional.

Every dylib and bundle is mapped at an address fixed by its canonical
guest path, the same in every process, app and run
(`src/kernel/vm/library_placement.h`; `CHAMPAGNE_PIN=off` restores
first-fit).

Why: translated code embeds absolute guest addresses, so it can be reused
only where the library sits at the same address. 10.6's x86-64 dylibs have
`__TEXT` at 0, and without a dyld shared cache dyld reserves each one with
`vm_allocate(VM_FLAGS_ANYWHERE)`. Answered first-fit, every program got its
own layout: of the 95 libraries TextEdit and Calculator share, only dyld
was at the same address in both, and within one TextEdit launch the
processes (TextEdit, fontd, coreservicesd, ...) disagreed too. With fixed
addresses a TextEdit launch's 234 K translations fall on 129 K distinct
addresses, which is what a translation store shared between processes, or
a persistent one, needs ([code-cache.md](https://github.com/codebutler/Champagne/blob/code-cache/docs/code-cache.md)).

How:

* **Recognising the reservation.** dyld preads the image's Mach-O header
  and then reserves exactly the extent of its segments. A `pread` that
  returns a 64-bit `MH_DYLIB` or `MH_BUNDLE` header records the file and that
  extent on the task; the next `vm_allocate(ANYWHERE)` of exactly that size
  goes to the pinned address. Any other allocation is untouched, and a
  stale record only ever matches an allocation of the same size.
* **The address.** A 64-bit FNV-1a hash of the canonical path (symlinks
  resolved, so `AppKit.framework/AppKit` and `Versions/C/AppKit` agree)
  picks a page in 16–80 TiB: far above first-fit allocation (from 4 GiB)
  and below the stacks and dyld. Any page, not an aligned slot: the low
  address bits index Unicorn's TLB and jump cache, and images that all
  started on the same alignment would compete for the same entries. The
  1,761 dylibs and bundles in 10.6.7 span 542 MiB of the 64 TiB.
* **Collisions and fallbacks.** A range already taken moves on by 64 MiB
  and a page until one is free, so two images that overlap in one process
  still load, deterministically for a given load order. Headers that don't parse from
  what was read, or a full region, fall back to first-fit.
* **What doesn't change.** dyld still rebases `__DATA` for the slide; code
  is position-independent. The executable (non-PIE, 0x100000000), dyld
  (0x7fff5fc00000) and the commpage were already fixed.

Why not a build-time table: a hash needs no tooling, works for any root
(another 10.6.x build, app-private frameworks, plug-ins loaded later) and
gives the same answer every time; collisions are rare and only cost the
colliding image its usual address. Why not a real dyld shared cache: it
would also cut dyld's own work (8 % of TextEdit's instructions), but it
needs `shared_region_map_np`, a cache file of several hundred MB built from
the root, and changes to the root image; it remains an option.
