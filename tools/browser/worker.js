// The worker of the browser host: a module worker that runs the launcher and nothing else.
// It knows nothing of the page that made it. The protocol is its messages:
//
// In, once: the configuration.
//   { launcher:  URL of champagne-browser.mjs (default: launcher/champagne-browser.mjs beside this file)
//     arguments: the launcher's command line, e.g. ['--root', '/guest', '--overlay', '/overlay', PROGRAM]
//     root:      URL of a root image; the launcher sees it as /guest
//     seed:      URL of an overlay bundle (bundle.mjs) to start an empty overlay from, or null
//     persist:   true to keep the overlay (/overlay) in IndexedDB between runs
//     env:       { NAME: value }, the CHAMPAGNE_* variables of the run
//     store:     URL prefix of the WebAssembly tier's store, or null
//     storeCache: true if the store's packs are kept in Cache Storage and served by a service worker
//     volumes:   disks the page supplies, or absent: { names, port, buffer } from volume-host.mjs's
//                createVolumeChannel (the port transferred); the guest sees /Volumes/NAME (docs/volumes.md) }
//
// Out:
//   { type: 'stdout' | 'stderr', text }     one line of the launcher's output
//   { type: 'mark', label, at }             'start', 'ready' (about to run main), then the launcher's
//                                           own marks; `at` is performance.now() in this worker
//   { type: 'exit', status, files, ... }    the guest has exited; files are those written under /out
//                                           ({ name: Uint8Array }, transferred)
//
// The launcher blocks this worker from 'ready' to 'exit': no message is read in between.
// See src/host/wasm/browser.js for what happens inside, docs/browser.md for the rest.
self.onmessage = async (event) => {
  const config = event.data;
  const post = (message, transfer) => {
    if (!transfer) transfer = message.files ? Object.values(message.files).map((bytes) => bytes.buffer) : [];
    self.postMessage(message, transfer);
  };
  post({ type: 'mark', label: 'start', at: performance.now() });
  try {
    const { default: createChampagne } = await import(config.launcher || new URL('launcher/champagne-browser.mjs', import.meta.url).href);
    await createChampagne({ champagne: { ...config, post }, arguments: config.arguments });
  } catch (error) {
    if (error && error.name === 'ExitStatus') return;
    post({ type: 'stderr', text: 'champagne host: ' + (error && error.stack || error) });
    post({ type: 'exit', status: 126, files: {} });
  }
};
