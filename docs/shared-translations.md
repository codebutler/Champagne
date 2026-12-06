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

**Measured again on the WebAssembly build** (below): what sharing could save
is about half a CPU second of a launch, not the 1.6 s that the time spent in
`tb_gen_code` suggests.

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

## What sharing would save under WebAssembly, measured

A scratch build timed every call of `tb_gen_code` and looked each finished
block up in a process-wide set keyed like the tier's share table (address,
`cs_base`, flags, translation flags, guest bytes). Warm TextEdit to its first
document under Node, on the tree of
[#14](https://github.com/codebutler/Champagne/pull/14), three launches:

| | Blocks | In `tb_gen_code` | Of that, translating |
| --- | --- | --- | --- |
| Every translation | 269,000–307,000 | 1.45–1.64 s | 1.10–1.24 s |
| Repeats of a block some engine translated before | 139,000–171,000 | 0.71–0.87 s | 0.55–0.67 s |
| Repeats first translated by *another* engine | 107,000–133,000 | | 0.42–0.52 s |

"Translating" is from `tcg_func_start` to the end of `encode_search`: what a
copy would skip. The rest of `tb_gen_code` (the page lookup, allocating the
block, linking it into its page, the tree insert) a copy still pays. Over
half of all translations are repeats, as the study above found natively.

Against that, a copy costs: the key for every translation, 40 ms a launch;
copying the bytecode and restore data of every repeat and visiting each of
its ops to relocate it, 25 ms; and keeping one copy of every distinct
translation, because the engines that made them (`lsregister`, `lssave`)
exit within seconds: 45–55 MB of bytecode in a linear memory that is already
at 3.1 of 4 GiB.

**So route A is worth 0.45 to 0.57 CPU s of a launch of 11 to 16 s, for about
50 MB.** It was not built: the gain is a third of what was assumed, the
change is in the function #14 is also changing, and a larger prize in the
same launch is not in the emulator at all
([the two regimes](wasm-emitter.md#the-two-regimes): the guest cleans its
LaunchServices database three or four times, 2.2 s of guest CPU for
`lsregister` alone).

If it is built, the order would be: a compare-only mode first (translate
normally, also make the relocated copy, compare bytecode, restore data and
block fields over every translation of TextEdit and Calculator, warm and
cold), relocating by position (the `exit_tb` operand, the `goto_tb` slot
address, the engine-pointer loads feeding `check_exit_request` and
`uc_tracecode`) and never by value, with any other host pointer making a
block unshareable; then the install path.
