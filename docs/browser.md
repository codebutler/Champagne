# The browser host

The wasm32 launcher runs in a browser: a 10.6 TextEdit launches in headless Chrome 158 and its first document is pixel-identical to the native build's. This page is how to build and run it, what the pieces are, and what a host has to provide. The WebAssembly tier it runs on is described in [wasm-emitter.md](wasm-emitter.md).

## Run it

```sh
CHAMPAGNE_BROWSER=ON tools/build-node-wasm.sh build-wasm       # also links launcher/champagne-browser.mjs
build/launcher/champagne --pack-root /path/to/root root.img    # the 10.6 system as one file (native build)
node tools/browser/bundle.mjs /path/to/warm/overlay seed.json  # optional: an overlay to start from
                                                               # (tools/make-warm-overlay.sh makes one)

node tools/browser/drive.mjs --build build-wasm --root root.img --seed seed.json --out out \
    -- --idle-exit 3 --screenshot /out/screen.png /Applications/TextEdit.app/Contents/MacOS/TextEdit
```

`drive.mjs` serves the files, starts headless Chrome, runs the guest and writes what it printed and `out/screen.png`. To look at it yourself, serve the same files and open the page:

```sh
node tools/browser/serve.mjs 8517 index.html=tools/browser/index.html worker.js=tools/browser/worker.js \
    sw.js=tools/browser/sw.js launcher=build-wasm/launcher root.img=root.img seed.json=seed.json 'store!=store'
# http://127.0.0.1:8517/index.html?program=/Applications/TextEdit.app/Contents/MacOS/TextEdit&seed=/seed.json
```

## The pieces

| | |
| --- | --- |
| `launcher/champagne-browser.mjs` | The launcher, linked for a worker as an ES module. The same sources as the Node launcher; only the glue differs ([browser.js](../src/host/wasm/browser.js) for [nodefs.js](../src/host/wasm/nodefs.js)). |
| [worker.js](../tools/browser/worker.js) | A module worker that runs the launcher. Its interface is one configuration message in, and `stdout`, `stderr`, `mark` and `exit` messages out. It makes no assumption about the page. |
| [index.html](../tools/browser/index.html) | A minimal page: starts the worker, shows the log and the screenshot. |
| [sw.js](../tools/browser/sw.js) | A service worker that serves the tier's packs from Cache Storage, for a store kept in the browser. |
| [serve.mjs](../tools/browser/serve.mjs) | A static server with what the host needs from one: isolation headers, range requests, validators. |
| [drive.mjs](../tools/browser/drive.mjs), [cdp.mjs](../tools/browser/cdp.mjs) | Run it in headless Chrome over the DevTools protocol and measure. Nothing to install. |

## What the launcher needs from a host

- **A worker.** The launcher's main loop is synchronous: it blocks its thread from start to exit, reads the root image with synchronous range requests, and sleeps with `Atomics.wait` when the guest is idle. A page's main thread can do none of that.
- **Cross-origin isolation.** `Atomics.wait` needs a `SharedArrayBuffer`, so every response carries `Cross-Origin-Opener-Policy: same-origin`, `Cross-Origin-Embedder-Policy: require-corp` and `Cross-Origin-Resource-Policy: same-origin`, the worker and service worker scripts included. The launcher refuses to start otherwise.
- **The root as an image, over HTTP with range requests** (or in pieces kept in the browser: [browser-display.md](browser-display.md#the-root-as-pieces)). `--pack-root` writes the 10.6 system as one file (4.5 GB for 10.6.7). The worker sees it as `/guest` and fetches what the guest reads, a megabyte at a time, keeping the 64 most recent; a TextEdit launch makes about 530 requests. The guest sees exactly what the Node and native builds see of the same image, which a directory served file by file would not give: the Node build takes nanosecond and creation times from the host that a browser has no way to learn.
- **An overlay.** `/overlay` is in memory. `seed` unpacks a bundle into it when it is empty; `persist` keeps it in IndexedDB as one value, read before main and written after exit; sockets and pipes the guest left in it are not kept.
- **The tier's store, optionally.** With `store`, packs are listed, fetched and compiled with `WebAssembly.compileStreaming` before the guest starts, and packs the run produced are saved after it: to the server with `PUT`, or with `storeCache` to Cache Storage, from where the service worker serves them under the same URLs.
- **Volumes, optionally.** With `volumes`, files the page supplies show as disks at `/Volumes/<name>`; the page answers each file call asynchronously while the worker waits ([volumes.md](volumes.md#the-browser-host)).
- **Nothing else.** No JSPI, no threads. Memory grows to about 3.2 GiB for TextEdit, inside the 4 GiB a wasm32 memory can have.

A host other than this page uses `worker.js` as it is, or `champagne-browser.mjs` directly with `Module.champagne` set as `worker.js` sets it.

## What blocking the worker means

The worker reads no message and runs no task between `ready` and `exit`. Output still arrives while it runs (posting does not need the event loop), but:

- Saving new packs and persisting the overlay happen at exit.
- Anything a host wants to tell a running guest has to go through memory it shares with the worker, not through messages.

## Measured in Chrome

Headless Chrome 158 (V8 15.8) on an Apple M1 Pro, warm TextEdit to its first document, driven by `drive.mjs`. Every render compared is pixel-identical to the native build's: 37 launches (Chrome, Node and native) in the session of the first section, 23 and 17 in the older ones. One line per launch is in [browser/results.jsonl](browser/results.jsonl). CPU for Chrome is the renderer process over the launch, which is the worker plus V8's compiler threads, as process CPU is for Node; the worker thread's own CPU time is from the thread clock of trace events at the launcher's marks; wall time is from the worker's start to the first-document mark.

### Where it stands

6 December 2026, `main` `fc9cc28`: six launches of each, interleaved (load 5–10), from an overlay made by `tools/make-warm-overlay.sh` on that build, with stores made afresh and the Chrome profile trained by nine launches. In Chrome the root is in pieces kept in the origin-private file system and a launch makes no request.

| | CPU s | Wall s |
| --- | --- | --- |
| Native | 2.04 [1.88–2.10] | 2.2 |
| Node 26, no store | 9.21 [9.01–9.31] | 8.2 |
| Node, store and the `v8cache` addon | 7.38 [7.09–7.50] | 6.6 |
| **Chrome, the worker thread** (traced) | **5.51 [5.34–5.57]** | **5.54 [5.38–5.60]** |
| Chrome, the renderer process, traced / not | 6.31 / 6.27 | 5.54 / 5.57 |

**A warm TextEdit reaches its first document in Chrome in 5.5 s of worker CPU and 5.5 s of wall time: 2.7 times native's CPU and 2.5 times its wall time.** Chrome's other processes add 0.3 CPU s. Every launch here has 23.6 to 24.1 M dispatcher entries and the document came before the spelling service in all of them.

How it got here from the 7.9 s of the day before (each row measured against its predecessor in one session; the absolute figures come from different sessions and profiles):

| | Chrome worker CPU s | Native CPU s |
| --- | --- | --- |
| 5 December, document first | 7.91 | 3.27 |
| Unicorn's view of guest memory changed in place (#24) | 8.59 → 7.81 | 3.31 → 2.79 |
| Less translation (#29) | 7.52 → 7.27 | 2.79 → 2.39 |
| One LaunchServices session per user (#26, the file system work's) and an overlay made after it | 5.51 | 2.04 |

The last row is the largest, and it is not one change measured alone: the code, the overlay and the training of Chrome's profile (nine launches where the earlier rows had four) all differ from the row above. What the code changed is visible in a launch's processes: before #26 a second, root LaunchServices session ran its own seeder, so a launch had two `lsregister` and two `lssave` processes; now it has one of each, runs 24 M dispatcher entries where it ran 33 to 35 M, and native went from 2.39 to 2.04 CPU s. **An overlay made before #26 is stale on this build**: its database is where LaunchServices no longer looks, everything is registered again, and a launch under Node takes 12.8 CPU s and 49 M dispatcher entries against 9.0 and 23.6 M. Make overlays again with `tools/make-warm-overlay.sh`.

### What remains

A worker profile of such a launch (`drive.mjs --cpu-profile`, [profile-summary.mjs](../tools/browser/profile-summary.mjs); 5.85 s sampled to the worker's exit):

| | s | |
| --- | --- | --- |
| Compiled blocks | 3.04 | The guest's code as the tier compiled it. |
| Translating blocks | 0.81 | 208,000 blocks. Unicorn's own counters give 0.90 s under Node against native's 0.71 s for the same number: an excess of 0.2 s. What the translations are, and which could still be avoided, is in [benchmarks.md](benchmarks.md#findings). |
| The emulated kernel | 0.49 | System calls, Mach messages and files. |
| The interpreter | 0.40 | Blocks not yet hot, and the loop that enters compiled ones. |
| Finding and entering blocks | 0.32 | |
| Runtime helpers | 0.25 | Called from the interpreter 0.13, from compiled blocks 0.12. |
| Idle | 0.24 | Before the guest starts and after it exits. |
| Everything else | 0.28 | JavaScript 0.10, the rest of the launcher 0.09, the screenshot and teardown 0.09. |
| Guest memory map changes in Unicorn | 0.02 | 5 ms of commits against native's 2: no excess left. |

Outside the worker: 0.8 CPU s in the renderer's other threads and 0.3 s in Chrome's other processes. More than half of what is left is the compiled code itself; translation is the only other row above half a second, and its two remaining parts (the same code translated by several processes, and blocks translated although the store has their function) are not cheap.

### The spelling service and the first document

On 5 December a launch had two outcomes, by whether the guest launched `AppleSpell` before the first-document mark. **What decides it is a one-second timer in AppKit, not the scheduler or the clock.**

- When TextEdit's new document turns on continuous spell checking, `-[NSTextView setContinuousSpellCheckingEnabled:]` asks for `_preflightSpellChecker:` to be performed one second later (`performSelector:withObject:afterDelay:inModes:`; the 1.0 is a constant in AppKit). That method launches `AppleSpell` through LaunchServices from the main thread, which waits for it.
- Natively the document's first flush comes 0.3 to 0.4 s after that call, so the document is always first and the service follows 0.6 s later.
- Under wasm the same stretch takes 1.3 to 1.7 s when nothing intervenes. When the run loop comes round after the first second and before the pass that draws the window, the timer's method runs first (1.17 s after the call in the launch traced) and the document waits for the launch; when it does not, the timer fires right after the flush.
- A Mac three or four times slower would do the same. The guest clock is the kernel thread's CPU time, which is the speed the guest really runs at; host load moves the outcome only by making that CPU time longer, and nothing in the scheduler prefers either order.
- The faster the stretch, the rarer the service comes first: 4 of 12 store-backed launches before #29, none of 12 after it, and none of 19 on `fc9cc28` (where the stretch still takes 1.3 to 1.6 s). Without a store it was seen once in nine launches.

### On 5 December

From an overlay whose LaunchServices database is seeded ([wasm-emitter.md](wasm-emitter.md#the-two-regimes)), in two sessions with native launches between the others.

**Four interleaved launches each** (load 6–15, nothing traced):

| | CPU s | Wall s | Other Chrome processes, CPU s |
| --- | --- | --- | --- |
| Native | 3.72 [3.20–3.80] | 4.2 | |
| Node 26, no store | 14.80 [13.22–16.58] | 14.9 | |
| Node, store and the `v8cache` addon | 11.96 [10.96–12.87] | 11.6 | |
| Chrome, no store, fresh profile, root image | 15.54 [14.53–15.88] | 15.26 [14.21–15.90] | 3.6 |
| Chrome, store and code cache, root image | 11.49 [10.19–12.28] | 12.66 [10.47–13.76] | 2.5 |
| Chrome, store and code cache, root in pieces kept in the origin-private file system | 11.11 [10.85–11.81] | 10.26 [10.00–10.92] | 0.5 |

**Three traced launches of each root beside native** (load 5–8):

| | Worker CPU s | Renderer CPU s | Wall s | Other Chrome processes, CPU s |
| --- | --- | --- | --- | --- |
| Native | | 3.27 [3.09–3.45] | 3.6 | |
| Chrome, store and code cache, root image | 8.08 [7.86–8.27] | 9.32 [9.10–9.56] | 9.48 [9.29–9.80] | 1.9 |
| Chrome, store and code cache, root in pieces, cached | 7.91 [7.70–8.53] | 8.88 [8.66–9.51] | 7.94 [7.73–8.57] | 0.3 |

So a warm launch in Chrome, with the packs and the root already in the browser, has two outcomes (the second bullet below):

- **7.9 s of worker CPU and 7.9 s of wall time, 2.4 times native's CPU** (8.9 s and 2.7 times counting V8's compiler threads) and 2.2 times its wall time, when the document appears before the guest launches its spelling service. Native's launches are all of this kind.
- **11.1 s of renderer CPU and 10.3 s of wall time, 3.0 times native's CPU in that session**, when the service is launched first. The only traced launch of this kind, from the root image, had 9.55 s of worker CPU for 11.03 of renderer CPU.

Reading the two sessions together:

- **The slow regime is gone.** Every launch here has 33.3 to 34.7 M dispatcher entries, against 52 to 63 M before the database was seeded.
- **Two outcomes, and they are the same work in a different order.** The guest's launchd starts `AppleSpell` about when the document appears. When that is before the first-document mark the launch counts 34.7 M dispatcher entries and 90,800 blocks from the store; when after, 33.3 M and 82,400, and the mark comes 1 to 1.5 CPU s sooner ([what decides it](#the-spelling-service-and-the-first-document)). All but one of the first session's launches with a store were of the first kind and all of the second session's of the second; that and the load, which native's own figures show, are the difference between the two tables.
- **The root in pieces saves wall time, not worker CPU.** From a root image the worker waits on 468 synchronous range requests for 609 MB, re-reading whatever its 64 MB window dropped: 1.5 s of wall time and 1.5 CPU s in Chrome's network service. From cached pieces ([browser-display.md](browser-display.md#the-root-as-pieces)) a launch makes no request at all, and the first launch on an empty cache fetched 77 MB in 293 requests.
- **Wall time now equals worker CPU.** Nothing the worker does waits on anything.

### What remained on 5 December

`drive.mjs --cpu-profile` records V8's sampling profile of the worker and [profile-summary.mjs](../tools/browser/profile-summary.mjs) puts every sample in one row. A launch from cached pieces (the outcome with 33.3 M entries; 8.11 s to the document, 8.38 s sampled to the worker's exit, 1 ms samples):

| | s | |
| --- | --- | --- |
| Compiled blocks | 3.88 | The guest's code as the tier compiled it. |
| Translating blocks | 1.33 | Each of the launch's 11 processes translates its own blocks before any compiled function can be reused. Sharing translations was measured, before the database was seeded, to save 0.45 to 0.57 s of it ([shared-translations.md](shared-translations.md)). Since: a quarter fewer translations and no TLB scan after each, 1.5 s to 1.1 s by Unicorn's own counters ([benchmarks.md](benchmarks.md#findings)). |
| Guest memory map changes in Unicorn | 0.96 | Every `uc_mem_map`, unmap and protect rebuilds the engine's view of guest memory (`memory_region_transaction_commit`: 0.75 s, most of it `generate_memory_topology` and `phys_page_compact`). Since changed in place: 0.4 s of commits became 0.01 ([benchmarks.md](benchmarks.md#findings)). |
| The emulated kernel | 0.53 | System calls, Mach messages and files, less the memory map changes they cause. |
| The interpreter | 0.45 | Blocks not yet hot, and the loop that enters compiled ones. |
| Finding and entering blocks | 0.43 | |
| Runtime helpers | 0.30 | Called from compiled blocks 0.16, from the interpreter 0.14. |
| Idle | 0.20 | Before the guest starts (0.08, awaiting the packs and the overlay) and after it exits. |
| Everything else | 0.31 | The rest of the launcher 0.12, JavaScript 0.10 (reading pieces 0.07), the screenshot and teardown 0.09. |

Outside the worker: about 1.0 CPU s in the renderer's other threads (V8 loading cached code and compiling what the cache did not hold, and the page) and 0.3 s in Chrome's browser and GPU processes.

Native is the same emulator with a native code generator, and it does all of this in 3.3 CPU s: it too translates blocks, changes the memory map and runs the emulated kernel, so those rows are not all excess, and how much of each is has not been measured. What the rows do show is where a gain could still come from: the compiled blocks' code (3.9 s), translation and memory map changes (2.3 s together, the two with a known shape), and the interpreter, block lookup and helpers (1.2 s).

### Before the database was seeded

The tables below, and the two sections after them, were measured from an overlay with an unseeded LaunchServices database, on a root image. They show what the store and Chrome's code cache each give; their absolute figures are superseded by the ones above.

**Three interleaved launches each, with native and Node in the same session** (load 4–9).

| | CPU s | Wall s | Dispatcher entries |
| --- | --- | --- | --- |
| Native | 4.93 [4.90–5.03] | 5.4 | |
| Node 26 (V8 14.6), no store | 15.21 [15.18–15.57] | 13.9 | 62.6 M |
| Node, store and the `v8cache` addon | 11.87 [11.15–13.08] | 11.3 | 51.9–53.3 M |
| Chrome, store empty, fresh profile | 17.83 [17.68–18.67] | 17.18 [17.00–17.81] | 62.6 M |
| Chrome, store filled, only the launcher's code cached | 15.56 [15.07–16.77] | 15.18 [14.65–16.52] | 63.1 M |
| Chrome, store filled, Chrome's code cache warm | 14.23 [13.21–14.79] | 14.70 [13.76–15.25] | 63.1 M, 63.1 M, 53.3 M |

Chrome's other processes add 2.3 to 3.5 CPU s that Node does not have, most of it the network service delivering 675 MB of the root image in 531 range requests.

**The worker thread's own CPU time**, on a quieter machine, successive launches on one profile (tracing itself costs some):

| Launch | Worker CPU s | Wall s | Renderer CPU s | Code cache hits | Dispatcher entries |
| --- | --- | --- | --- | --- | --- |
| 1: store empty | 14.65 | 16.29 | 17.28 | | 62.6 M |
| 2: store filled | 13.50 | 15.22 | 15.72 | launcher | 63.1 M |
| 3 | 12.81 | 14.42 | 14.61 | launcher, one pack | 63.1 M |
| 4 | 11.50 | 13.08 | 13.16 | launcher, one pack | 53.3 M |
| 5 | 10.44 | 11.81 | 11.96 | launcher, one pack | 51.9 M |
| 6 | 9.94 | 11.23 | 11.34 | launcher, one pack | 51.9 M |
| 8 and 9, after a launch whose worker stayed alive 5 s | 9.73, 10.30 | 11.11, 11.69 | 11.16, 11.73 | all three modules | 51.9 M |

The launches differ by regime as well as by cache ([wasm-emitter.md](wasm-emitter.md#reading-these-numbers)): the last five finished early enough to be in the low one. Launch 7, the one with the lingering worker, was in the high regime with two modules hit: 11.67 s of worker CPU.

### What Chrome's code cache does with the packs

Trace events (`v8.wasm.cachedModule` when V8 hands Chrome code to store, `v8.wasm.moduleCacheHit` when a module is loaded with stored code) show:

- **It serves them.** A pack fetched from the server and compiled with `compileStreaming` is loaded with its cached code on later launches: 7.5 MB of code for the larger pack on the second hit, growing to 11.9 MB over five launches as more of it is optimized. The launcher's own module is cached and hit the same way.
- **The origin must not change.** A server on a different port each run is a different origin and never hits; that cost a round of measurements here.
- **It writes while the worker is blocked.** V8 hands over code at once whenever 1 MB of newly optimized code has accumulated in a module, from its compiler threads: five times for the larger pack in its first launch. The launcher never returning to the worker's event loop does not prevent it.
- **A module that never accumulates 1 MB is only cached once the worker is idle.** The smaller pack was never handed over during a launch that ended at the first document with its worker terminated. When the worker was left alive, V8 handed it over 2 s after the guest stopped, and it hit from then on. A tab that stays open gets this for free.
- **Against the Node addon:** the same picture. The addon's "V8's trigger" mode also caught only the module that reached 1 MB, and its "at exit" mode stands for what the idle timeout gives in a tab. Chrome's cached launches are within about a second of Node's.

### Through a service worker

| Packs come from | V8 hands over code | Later launches hit |
| --- | --- | --- |
| The server, no service worker | yes | yes |
| The server, through a service worker that only forwards the request (`sw.js?mode=network`) | yes | **no**, in four launches |
| Cache Storage, filled by the service worker from the server's response (`sw.js?mode=fill`) | yes | **yes**, from the second launch that was served from Cache Storage, and with the first hand-over only (1.3 MB, not the 5.6 MB reached later) |
| Cache Storage, where the worker put packs it had just compiled (`storeCache`) | yes | **no**, in five launches |

So packs that are shipped, or uploaded and fetched back, keep V8's optimized code between launches. Packs that only ever existed in the browser are stored and reused (97,000 blocks took their function from them, and the launch was about 2 s shorter), but V8 compiles them again every time. Putting a pass-through service worker in front of the store loses the code cache altogether.

## Windows and input

This page shows the screenshot the launcher writes at exit. Live windows and input are in [browser-display.md](browser-display.md).
