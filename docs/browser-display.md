# Live windows in a browser

The browser build of the launcher (`launcher/champagne-browser.mjs`, built with
`CHAMPAGNE_BROWSER=ON tools/build-node-wasm.sh`) runs in a module worker and
blocks that worker in the kernel loop until the guest exits. With `--window`
and a `display` in its configuration it shows guest windows live: the same
`host::Display` the macOS and Windows hosts implement (`src/host/wasm/display.cpp`),
with the embedder doing what those hosts' UI threads do.

```
page ── input ring (SharedArrayBuffer) ──────────────► launcher worker
  ▲                                                       │ window updates
  │ window info, "drawn"                                  ▼ (MessagePort)
  └────────────────────────────────────────────── painter worker ── OffscreenCanvas per window
```

* **Out: window updates.** Each `WindowServer` update (geometry, level,
  visibility, alpha, stacking, and a new frame when the window flushed) is
  posted to `display.port`. A worker may post while it runs, so updates leave
  as they happen. `display-painter.mjs` is the receiving half: an embedder's
  painter worker gives it every message and one `OffscreenCanvas` per window,
  and it draws the newest frame of each window once per task. Pixels never go
  through the page's main thread (a main-thread `putImageData` per frame is
  what stalls a page).
* **In: input.** The worker can't receive messages while the kernel runs, so
  input goes through a ring in a `SharedArrayBuffer` (`input-ring.mjs`). Each
  push wakes the kernel's idle wait (`host::poll` waits on the ring's first
  word), and `Display::pump`, which `HostSink`'s poller calls on the kernel's
  thread, takes the records. An idle guest uses no CPU and still reacts at
  once.
* **Minimized windows.** A window the guest minimized (its yellow button,
  Window > Minimize) is ordered out with `minimized: true` in its update;
  the embedder shows it as its own minimized window. `ring.restore(id)` asks
  for it back, as clicking its Dock tile does: the application restores it
  and orders it in again (`docs/dock.md`).
* **Ending.** `ring.end()` asks the kernel to stop (`Kernel::request_stop`);
  the launcher exits within a time slice, so its exit work (the tier's store,
  the overlay's last changes) runs.

## Configuration

`createChampagne({ champagne, arguments })`; `champagne-browser.d.mts` types
every field. For live windows:

```js
import createChampagne from './champagne-browser.mjs';
createChampagne({
  champagne: {
    root: '/root.pieces', rootFormat: 'pieces', rootCache: 'champagne-root',
    persist: 'embedder', overlay: savedChanges,
    display: { port, input: ring.buffer, width: 1280, height: 778 },
    post: (message, transfer) => self.postMessage(message, transfer),
  },
  arguments: ['--root', '/guest', '--overlay', '/overlay', '--window', '/Applications/TextEdit.app/Contents/MacOS/TextEdit'],
});
```

Guest coordinates are display points with (0, 0) at the top-left; the
embedder maps them to its own. Window levels are the guest's: 24 is the menu
bar, 101 pop-up menus, 3 floating panels, 0 ordinary windows.

## The root as pieces

A packed root image is 4.7 GB, and a launch of TextEdit, Calculator or
Stickies reads about 215 MiB of it (227 MiB for all three together,
December 2026). `tools/browser/pack-image.mjs` packs it in 256 KiB pieces,
each a zlib stream (tinf inflates them in the worker; zlib itself clashes
with a symbol of Unicorn's), with a table of their offsets in front. The host
reads a piece when the guest first touches it, fetching runs of missing
neighbours in one range request, and keeps every piece it fetched in the
origin-private file system (`rootCache`), so later launches, and launches
offline, read them locally. `prefetch` lists pieces to fetch several at a
time before the guest starts (the pieces a launch is known to read), and
`prefetchOnly` fetches them and exits (for an "available offline" download
with `prefetch: null`).

Measured on the same three launches: 1,153 pieces, 288 MiB inflated, 102 MiB
fetched (64 KiB pieces would fetch 88 MiB in 3,960 requests; 1 MiB pieces 146
MiB).

## The overlay

The worker can't run asynchronous storage (IndexedDB, OPFS writes) while the
guest runs, and IDBFS saves only at exit, so a closed tab would lose
everything. With `persist: 'embedder'` the overlay is in memory and every two
seconds (and at exit) the host posts `{ type: 'overlay', changes }`: every file,
directory and link that changed since the last report, with contents, and
the paths that went away. The embedder stores them as it likes, and gives
the accumulated list back as `overlay` on the next launch.

## Trying it

```bash
CHAMPAGNE_BROWSER=ON tools/build-node-wasm.sh build-wasm
node tools/browser/pack-image.mjs root.img root.pieces
node tools/browser/bundle.mjs warm-overlay seed.json
node tools/browser/live.mjs --build build-wasm --root root.pieces --cache champagne-root --seed seed.json \
    --do 'window; shot a.png; type Hello; wait 2; shot b.png; idle 10; end' \
    -- /Applications/TextEdit.app/Contents/MacOS/TextEdit
```

`live.mjs` drives `display.html` in headless Chrome: it waits for a window,
types, clicks and drags with real input events, takes screenshots, measures
the renderer's CPU while idle, and ends the session.
