// The static server of the browser host: cross-origin isolation headers on
// every response, range requests, validators, and PUT for the tier's store.
//
//   node tools/browser/serve.mjs PORT NAME=PATH...
//
// PATH is a directory served under /NAME/ or a single file served as /NAME.
// A NAME ending in "!" also accepts PUT (the store). "?list" on a directory
// lists it as JSON.
import fs from 'node:fs';
import http from 'node:http';
import path from 'node:path';

const types = { '.html': 'text/html', '.js': 'text/javascript', '.mjs': 'text/javascript', '.wasm': 'application/wasm',
  '.json': 'application/json', '.png': 'image/png' };
const isolation = { 'Cross-Origin-Opener-Policy': 'same-origin', 'Cross-Origin-Embedder-Policy': 'require-corp',
  'Cross-Origin-Resource-Policy': 'same-origin' };

export function serve(port, mounts) {
  const table = mounts.map((mount) => {
    const [name, target] = mount.split('=');
    return { name: name.replace('!', ''), target: path.resolve(target), writable: name.endsWith('!') };
  });
  const server = http.createServer((request, response) => {
    const url = new URL(request.url, 'http://localhost');
    const parts = decodeURIComponent(url.pathname).split('/').filter(Boolean);
    const mount = table.find((m) => m.name === parts[0]);
    const reply = (status, headers = {}, body) => { response.writeHead(status, { ...isolation, ...headers }); response.end(body); };
    if (!mount || parts.includes('..')) return reply(404);
    const file = path.join(mount.target, ...parts.slice(1));
    if (request.method === 'PUT') {
      if (!mount.writable) return reply(405);
      const chunks = [];
      request.on('data', (chunk) => chunks.push(chunk)).on('end', () => {
        fs.mkdirSync(path.dirname(file), { recursive: true });
        fs.writeFileSync(file + '.part', Buffer.concat(chunks));
        fs.renameSync(file + '.part', file);
        reply(204);
      });
      return;
    }
    let stat;
    try { stat = fs.statSync(file); } catch { return reply(404); }
    if (stat.isDirectory()) {
      if (!url.searchParams.has('list')) return reply(404);
      return reply(200, { 'Content-Type': 'application/json', 'Cache-Control': 'no-store' }, JSON.stringify(fs.readdirSync(file)));
    }
    // A validator and "no-cache": the browser keeps the resource and asks whether it changed.
    // A 304 keeps what the browser cached for it, V8's compiled code included; a fresh 200 would not.
    const etag = `"${stat.size}-${Math.trunc(stat.mtimeMs)}"`;
    const headers = { 'Content-Type': types[path.extname(file)] || 'application/octet-stream', 'Accept-Ranges': 'bytes',
      ETag: etag, 'Cache-Control': 'no-cache' };
    if (request.headers['if-none-match'] === etag) return reply(304, headers);
    const range = /^bytes=(\d+)-(\d*)$/.exec(request.headers.range || '');
    if (range) {
      const start = Number(range[1]), end = Math.min(range[2] ? Number(range[2]) : stat.size - 1, stat.size - 1);
      if (start > end) return reply(416, { 'Content-Range': `bytes */${stat.size}` });
      response.writeHead(206, { ...isolation, ...headers, 'Content-Range': `bytes ${start}-${end}/${stat.size}`, 'Content-Length': end - start + 1 });
      return fs.createReadStream(file, { start, end }).pipe(response);
    }
    response.writeHead(200, { ...isolation, ...headers, 'Content-Length': stat.size });
    if (request.method === 'HEAD') return response.end();
    fs.createReadStream(file).pipe(response);
  });
  return new Promise((resolve) => server.listen(port, '127.0.0.1', () => resolve(server)));
}

if (import.meta.url === `file://${process.argv[1]}`) {
  const [port, ...mounts] = process.argv.slice(2);
  if (!port || !mounts.length) {
    console.error('usage: serve.mjs PORT NAME=PATH...');
    process.exit(2);
  }
  await serve(Number(port), mounts);
  console.log(`http://127.0.0.1:${port}/`);
}
