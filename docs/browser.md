# The browser host

The wasm32 launcher runs in a browser: a 10.6 TextEdit launches in headless Chrome 158 and its first document is pixel-identical to the native build's. This page is how to build and run it, what the pieces are, and what a host has to provide. The WebAssembly tier it runs on is described in [wasm-emitter.md](wasm-emitter.md).

## Run it

```sh
CHAMPAGNE_BROWSER=ON tools/build-node-wasm.sh build-wasm       # also links launcher/champagne-browser.mjs
build/launcher/champagne --pack-root /path/to/root root.img    # the 10.6 system as one file (native build)
node tools/browser/bundle.mjs /path/to/warm/overlay seed.json  # optional: an overlay to start from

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

## Not here yet

Windows and input: the page shows the screenshot the launcher writes at exit, nothing live.
