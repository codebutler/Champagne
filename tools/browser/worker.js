// The module worker of the browser host: runs the launcher (launcher/champagne-browser.mjs)
// with the configuration the page sends, and relays what it reports. See src/host/wasm/browser.js.
import createChampagne from '/launcher/champagne-browser.mjs';

self.onmessage = (event) => {
  const config = event.data;
  const post = (message) => {
    const transfer = message.files ? Object.values(message.files).map((bytes) => bytes.buffer) : [];
    self.postMessage(message, transfer);
  };
  post({ type: 'mark', label: 'start', at: performance.now() });
  createChampagne({ champagne: { ...config, post }, arguments: config.arguments }).catch((error) => {
    if (error && error.name === 'ExitStatus') return;
    post({ type: 'stderr', text: 'champagne host: ' + (error && error.stack || error) });
    post({ type: 'exit', status: 126, files: {} });
  });
};
