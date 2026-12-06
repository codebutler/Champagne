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
- **The root as an image, over HTTP with range requests.** `--pack-root` writes the 10.6 system as one file (4.5 GB for 10.6.7). The worker sees it as `/guest` and fetches what the guest reads, a megabyte at a time, keeping the 64 most recent; a TextEdit launch makes about 530 requests. The guest sees exactly what the Node and native builds see of the same image, which a directory served file by file would not give: the Node build takes nanosecond and creation times from the host that a browser has no way to learn.
- **An overlay.** `/overlay` is in memory. `seed` unpacks a bundle into it when it is empty; `persist` keeps it in IndexedDB as one value, read before main and written after exit; sockets and pipes the guest left in it are not kept.
- **The tier's store, optionally.** With `store`, packs are listed, fetched and compiled with `WebAssembly.compileStreaming` before the guest starts, and packs the run produced are saved after it: to the server with `PUT`, or with `storeCache` to Cache Storage, from where the service worker serves them under the same URLs.
- **Nothing else.** No JSPI, no threads. Memory grows to about 3.2 GiB for TextEdit, inside the 4 GiB a wasm32 memory can have.

A host other than this page uses `worker.js` as it is, or `champagne-browser.mjs` directly with `Module.champagne` set as `worker.js` sets it.

## What blocking the worker means

The worker reads no message and runs no task between `ready` and `exit`. Output still arrives while it runs (posting does not need the event loop), but:

- Saving new packs and persisting the overlay happen at exit.
- Anything a host wants to tell a running guest has to go through memory it shares with the worker, not through messages.

## Measured in Chrome

Headless Chrome 158 (V8 15.8) on an Apple M1 Pro, warm TextEdit to its first document on a root image, driven by `drive.mjs`. Every render compared, 17 launches across all the configurations below, is pixel-identical to the native build's. One line per launch is in [browser/results.jsonl](browser/results.jsonl).

**Three interleaved launches each, with native and Node in the same session** (load 4–9). CPU for Chrome is the renderer process over the launch, which is the worker plus V8's compiler threads, as process CPU is for Node; wall time is from the worker's start to the first-document mark.

| | CPU s | Wall s | Dispatcher entries |
| --- | --- | --- | --- |
| Native | 4.93 [4.90–5.03] | 5.4 | |
| Node 26 (V8 14.6), no store | 15.21 [15.18–15.57] | 13.9 | 62.6 M |
| Node, store and the `v8cache` addon | 11.87 [11.15–13.08] | 11.3 | 51.9–53.3 M |
| Chrome, store empty, fresh profile | 17.83 [17.68–18.67] | 17.18 [17.00–17.81] | 62.6 M |
| Chrome, store filled, only the launcher's code cached | 15.56 [15.07–16.77] | 15.18 [14.65–16.52] | 63.1 M |
| Chrome, store filled, Chrome's code cache warm | 14.23 [13.21–14.79] | 14.70 [13.76–15.25] | 63.1 M, 63.1 M, 53.3 M |

Chrome's other processes add 2.3 to 3.5 CPU s that Node does not have, most of it the network service delivering 675 MB of the root image in 531 range requests.

**The worker thread's own CPU time**, from the thread clock of trace events at the launcher's marks, on a quieter machine, successive launches on one profile (tracing itself costs some):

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

## Not here yet

Windows and input: the page shows the screenshot the launcher writes at exit, nothing live.
