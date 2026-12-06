// A service worker for the browser host. It answers requests for the tier's packs (/store/...):
//
//   sw.js              from Cache Storage, where the worker saved them (storeCache in worker.js)
//   sw.js?mode=network by fetching them, unchanged: a service worker merely in the way
//   sw.js?mode=fill    from Cache Storage, which it fills from the network on a miss
//
// The modes exist to find out which of these keeps V8's code cache working (docs/browser.md).
const mode = new URL(self.location).searchParams.get('mode') || 'cache';
self.addEventListener('install', () => self.skipWaiting());
self.addEventListener('activate', (event) => event.waitUntil(self.clients.claim()));
self.addEventListener('fetch', (event) => {
  const url = new URL(event.request.url);
  if (!url.pathname.startsWith('/store/') || event.request.method !== 'GET' || url.search) return;
  if (mode === 'network') return event.respondWith(fetch(event.request));
  event.respondWith(caches.open('champagne-tier').then(async (cache) => {
    const hit = await cache.match(event.request);
    if (hit || mode !== 'fill') return hit || new Response(null, { status: 404 });
    const response = await fetch(event.request);
    if (response.ok) await cache.put(event.request, response.clone());
    return response;
  }));
});
