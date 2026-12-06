// A service worker for the browser host: serves the tier's packs from Cache Storage,
// where the worker saved them (storeCache in src/host/wasm/browser.js), under /store/.
self.addEventListener('install', () => self.skipWaiting());
self.addEventListener('activate', (event) => event.waitUntil(self.clients.claim()));
self.addEventListener('fetch', (event) => {
  const url = new URL(event.request.url);
  if (!url.pathname.startsWith('/store/') || event.request.method !== 'GET') return;
  event.respondWith(caches.open('champagne-tier').then((cache) => cache.match(event.request)).then((hit) => hit || new Response(null, { status: 404 })));
});
