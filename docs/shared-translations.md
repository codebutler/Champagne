# Sharing translations between processes

Every guest process (Task) has its own `UnicornCpu`, and so its own Unicorn
engine. A library block that four processes run is translated four times.

With libraries at fixed addresses ([decision 0010](decisions/0010-pinned-libraries.md)),
one warm TextEdit launch (native, to the first document) made **234,363
translations for 129,028 distinct guest addresses**, across TextEdit, fontd,
fontworker, coreservicesd, lsregister (twice) and lssave. A store shared by
all processes would skip **45 %** of translations. Before pinning, the same
launch had 203K distinct addresses, because each process placed the
libraries differently. Under WebAssembly, translation is about 5 % of CPU
([wasm-attribution.md](wasm-attribution.md)), so sharing is worth **about
2 % of CPU**: roughly 1 s of a 55 s TextEdit launch.

**Not prototyped.** Neither route below fits in a few days for a 2 % win.
The persistent cache in [code-cache.md](https://github.com/codebutler/Champagne/blob/code-cache/docs/code-cache.md)
needs the same machinery as route A, so the two should be built together.

## What ties a translation to one engine

| Tie | Where | Effect |
| --- | --- | --- |
| Translation state | `tcg_exec_init` (`translate-all.c`) gives each `uc` its own `TCGContext`, code buffer, TB hash table (`tb_ctx.htable`) and page descriptors (`l1_map`) | nothing is looked up across engines |
| Physical keys | TBs are hashed and compared by guest *physical* page (`tb_cmp`: `page_addr[0..1]`). Each engine numbers its RAM blocks (`uc_mem_map_ptr`) in its own mapping order | the same library page has different `ram_addr` values in different engines |
| `uc` pointer in code | `gen_tb_start` passes `tcg_ctx->uc` to `check_exit_request`; block and code hooks (`gen_uc_tracecode`) pass `uc` and walk *its* hook lists | host code must be patched, or the hooks identical and `uc` indirect |
| TB pointers in code | `exit_tb` returns its own TB's address; `goto_tb` jumps are patched to the chained TB's code in the same buffer | relocate on copy; unchain (`tb_reset_jump`) |
| Restore data | `encode_search` stores per-instruction data after the code, read by `cpu_restore_state` on a fault | must travel with the code |
| Invalidation | each engine tracks its pages' TBs (`PageDesc` lists) and its own TLB `NOTDIRTY` bits | a write in one process must not drop another's live TBs, but every copy of the code must stay consistent with its own page's bytes |

What does *not* tie code to an engine: the CPU state (`env`) is passed in
a register (`TCG_AREG0`), not embedded. Helper addresses are the same for
every engine in one host process (native) and are table indices (TCI).

## Route A: copy and relocate between engines

On a miss in engine B, look up a process-wide index keyed as in
code-cache.md section 4: address, flags, byte hash. If found, copy that
TB's code and restore data into B's buffer, patch its relocations, fill the
TB fields, and link it with `tb_link_page` as `tb_gen_code` does.

* **Relocations:** the TCG back ends (TCI and AArch64) must record where
  they emitted the `uc` and TB-pointer constants (`tcg_out_movi` with a
  relocation tag) and the `goto_tb` sites. TCI writes 32-bit operands in
  place; AArch64 uses `movz/movk` sequences and literal pools.
* **Hooks:** share only between engines with the same hook configuration.
  That is the default; breakpoints (`CHAMPAGNE_BREAK`) and attribution
  counting are per engine and disable sharing.
* **Cost:** about 3–6 days with tests, and almost all of it is also needed
  for a persistent cache (relocations, restore data, install path). Gain:
  up to 45 % of translation, about 2 % of CPU.

## Route B: one engine for every process

Run all tasks in one `uc` with the guest MMU on: Unicorn's `UC_TLB_CPU`
mode with x86-64 page tables. Champagne would build those tables per task
and switch CR3 on each context switch. TBs are keyed by physical page, so
a library page that is physically shared shares its translations
automatically, as in a real kernel.

* **Needs:**
  * page tables maintained alongside `AddressSpace` (map, unmap, protect,
    copy-on-write);
  * file-backed text pages that are one physical page in every process;
  * faults arriving as #PF with CR2 instead of Unicorn's unmapped/protected
    memory hooks;
  * a TLB and jump-cache flush on every CR3 switch.
* **Also gains:** one code buffer instead of one per process. Under
  WebAssembly that saves linear memory, which is the tighter limit: a warm
  TextEdit launch peaks at about 3 GiB of the 4 GiB.
* **Cost:** two to four weeks, plus risk in fault handling and
  context-switch overhead. Worth reconsidering if linear memory, not CPU,
  becomes the limit.
