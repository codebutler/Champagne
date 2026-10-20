# CGS protocol research harness (10.6.7 x86_64)

How the 10.6 WindowServer protocol in `../cgs-protocol-10.6.md` was mapped:
CoreGraphics' own MIG client stubs (`__CGS*`) were run against its server stubs
(`__X*`) in Unicorn, without dyld, so every request and reply layout comes from
the real code.

Set `SL_ROOT` to an extracted 10.6.7 root (`usermode/x64/tools/make_root.sh`)
and run with the repo's venv (`unicorn`, `capstone`).

| file | what it does |
|---|---|
| `h64.py` | standalone loader: maps a dylib at a slide, applies rebase/bind/lazy-bind, turns imports into Python stubs, can hook internal functions |
| `ana64.py` | runs client↔server stub pairs: `ana64.py ALL` or `ana64.py Name …`; writes `layouts.json` / `layouts.txt` |
| `manual.py` | the same with explicit small counts, for routines whose array counts must be small |
| `gen_templates.py` | `layouts.json` → `cgs_routines.py` (reply sizes, descriptor and out-argument offsets) |
| `t_templates.py` | checks that template replies are accepted by every client stub |
| `win/t_lock.py` | runs the real `__CGSLockWindow` / `__CGSUnlockWindow` against hand-built window records |
| `ev/t_ev.py` | runs the real `CGEventCreateFromDataAndSource` / `CGEventCreateData` on worked event datagrams |
| `subsys.txt` | all 509 routine ids → server stub, argument count, maximum reply |
| `id_map_10.5_to_10.6.txt` | the 222 routines renumbered, added or removed since 10.5 |
| `appkit_imports.txt`, `hitoolbox_imports.txt`, `appkit_mig.txt` | CGS functions AppKit/HIToolbox import, and the routine ids reachable from each |
| `cgs_routines.py` | the generated table (also in the prototype as `usermode/x64/cgs_routines64.py`) |

Not kept: the 59 MB CoreGraphics disassembly and the helpers that only read it.
`usermode/x64/tools/dis64.py ROOT BINARY SYMBOL` disassembles any function instead.
