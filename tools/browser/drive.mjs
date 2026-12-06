// Run the browser host once in headless Chrome and report what it measured.
//
//   node tools/browser/drive.mjs --build BUILD --root ROOT.img|ROOT.pieces [--root-cache NAME]
//       [--seed OVERLAY.json] [--store DIR]
//       [--store-cache | --service-worker network|fill] [--persist] [--profile DIR] [--out DIR] [--env NAME=VALUE]... [--trace]
//       [--chrome-flag FLAG]... [--linger MS] [--keep-worker] [--port N] [--cpu-profile FILE]
//       -- LAUNCHER ARGUMENTS
//
// --linger keeps the page open after the guest exits, and --keep-worker its worker with it:
// what a tab left open would give V8 time to cache. --cpu-profile writes V8's sampling profile of
// the worker (a .cpuprofile, 1 ms samples); it implies --keep-worker and costs some CPU itself.
//
// BUILD is a tools/build-node-wasm.sh build made with CHAMPAGNE_BROWSER=ON. The profile directory
// is Chrome's; keep it between runs for its caches (V8's code cache among them). Prints one JSON
// line: the marks the launcher made (ms on the worker's clock), the CPU time of the page's renderer
// process over the run, and with --trace the worker thread's CPU time at each mark and V8's wasm
// caching events. Chrome is driven over its DevTools protocol directly (cdp.mjs), nothing to install.
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { serve } from './serve.mjs';
import { launch, page, trace } from './cdp.mjs';

const here = path.dirname(new URL(import.meta.url).pathname);
const options = { env: {}, flags: [], linger: 0 };
const argv = process.argv.slice(2);
let rest = [];
for (let i = 0; i < argv.length; i++) {
  const a = argv[i], value = () => argv[++i];
  if (a === '--') { rest = argv.slice(i + 1); break; }
  else if (a === '--env') { const [name, ...v] = value().split('='); options.env[name] = v.join('='); }
  else if (a === '--chrome-flag') options.flags.push(value());
  else if (a === '--trace' || a === '--store-cache' || a === '--persist' || a === '--keep-worker') options[a.slice(2)] = true;
  else if (a.startsWith('--')) options[a.slice(2)] = value();
}
if (!options.build || !options.root || !rest.length) {
  console.error('usage: drive.mjs --build BUILD --root ROOT.img [options] -- LAUNCHER ARGUMENTS');
  process.exit(2);
}
const profile = options.profile || fs.mkdtempSync(path.join(os.tmpdir(), 'champagne-chrome-'));
// A root packed in pieces (pack-image.mjs) is fetched a piece at a time and, with --root-cache,
// kept in the origin-private file system under that name.
const pieces = options.root.endsWith('.pieces');
const mounts = ['index.html=' + path.join(here, 'index.html'), 'worker.js=' + path.join(here, 'worker.js'),
  'sw.js=' + path.join(here, 'sw.js'), 'launcher=' + path.join(options.build, 'launcher'),
  (pieces ? 'root.pieces=' : 'root.img=') + options.root];
if (options.seed) mounts.push('seed.json=' + options.seed);
mounts.push('volume-host.mjs=' + path.join(here, '../../src/host/wasm/volume-host.mjs'));
if (options.store) { fs.mkdirSync(options.store, { recursive: true }); mounts.push('store!=' + options.store); }
// One port for every run: the origin is part of what the browser's caches are keyed on.
const server = await serve(Number(options.port || 8517), mounts);
const origin = 'http://127.0.0.1:' + server.address().port;

const browser = await launch(profile, options.flags);
const version = await browser.send('Browser.getVersion');
const cpu = async () => Object.fromEntries((await browser.send('SystemInfo.getProcessInfo')).processInfo.map((p) => [p.type + ' ' + p.id, p.cpuTime]));
const config = { arguments: rest, env: options.env, root: pieces ? '/root.pieces' : '/root.img',
  rootFormat: pieces ? 'pieces' : undefined, rootCache: options['root-cache'] || null, seed: options.seed ? '/seed.json' : null, persist: !!options.persist,
  store: options.store || options['store-cache'] ? '/store/' : null, storeCache: !!options['store-cache'],
  serviceWorker: options['service-worker'] || !!options['store-cache'],
  keepWorker: !!options['keep-worker'] || !!options['cpu-profile'],
  // --volumes FILE: { NAME: { files: { '/path': 'text' }, readOnly } }, in-memory disks; their
  // final trees are written to OUT/volumes.json
  volumes: options.volumes ? JSON.parse(fs.readFileSync(options.volumes, 'utf8')) : undefined };

async function run() {
  const tab = await page(browser, origin + '/index.html');
  await tab.evaluate('new Promise((resolve) => { const wait = () => window.champagneStart ? resolve() : setTimeout(wait, 10); wait(); })');
  // Profile the worker: have it wait at its start, turn the profiler on, let it go.
  let worker = null;
  if (options['cpu-profile']) {
    browser.on(async (message) => {
      if (message.method !== 'Target.attachedToTarget' || message.sessionId !== tab.sessionId) return;
      const session = message.params.sessionId;
      if (message.params.targetInfo.type === 'worker' && !worker) {
        worker = session;
        await browser.send('Profiler.enable', {}, session);
        await browser.send('Profiler.setSamplingInterval', { interval: 1000 }, session);
        await browser.send('Profiler.start', {}, session);
      }
      await browser.send('Runtime.runIfWaitingForDebugger', {}, session);
    });
    await tab.s('Target.setAutoAttach', { autoAttach: true, waitForDebuggerOnStart: true, flatten: true });
  }
  const before = await cpu(), started = performance.now();
  const result = await tab.evaluate(`champagneStart(${JSON.stringify(config)}).then((r) => {
    const files = {};
    for (const [name, bytes] of Object.entries(r.files || {})) {
      let text = ''; for (let i = 0; i < bytes.length; i += 32768) text += String.fromCharCode(...bytes.subarray(i, i + 32768));
      files[name] = btoa(text);
    }
    return { ...r, files };
  })`);
  const wall = performance.now() - started, after = await cpu();
  if (worker) {
    const { profile } = await browser.send('Profiler.stop', {}, worker);
    fs.writeFileSync(options['cpu-profile'], JSON.stringify(profile));
  }
  // The page's renderer is the process that worked.
  const deltas = Object.entries(after).map(([name, t]) => [name, t - (before[name] || 0)]).sort((a, b) => b[1] - a[1]);
  if (Number(options.linger)) await new Promise((resolve) => setTimeout(resolve, Number(options.linger)));
  return { result, wall, processes: Object.fromEntries(deltas.filter(([, t]) => t > 0.05).map(([n, t]) => [n, +t.toFixed(3)])) };
}

let traced = null, out;
if (options.trace) {
  traced = await trace(browser, ['v8.wasm', 'v8', 'devtools.timeline', 'disabled-by-default-devtools.timeline', 'blink.user_timing', 'toplevel'], run);
  out = traced.result;
} else {
  out = await run();
}
await browser.close();
server.close();

const { result, wall, processes } = out;
const summary = { chrome: version.product, v8: version.jsVersion, status: result.status, marks: {}, wall_ms: Math.round(wall),
  renderer_cpu_s: Object.entries(processes).find(([name]) => name.startsWith('renderer'))?.[1], processes,
  root: result.root, store: result.store, tier: (result.stderr || []).filter((line) => line.startsWith('TIER')) };
for (const [label, at] of Object.entries(result.marks || {})) summary.marks[label] = Math.round(at);
if (traced) {
  const events = traced.events;
  // The worker's thread: the one the launcher's marks are on. Thread time (tts) is its CPU clock.
  const marks = events.filter((e) => e.cat && e.cat.includes('blink.user_timing') && String(e.name).startsWith('champagne-'));
  const tid = marks[0]?.tid, pid = marks[0]?.pid;
  const onThread = events.filter((e) => e.tid === tid && e.pid === pid && e.tts !== undefined);
  const first = onThread.reduce((least, e) => Math.min(least, e.tts), Infinity);
  summary.worker_cpu_s = Object.fromEntries(marks.filter((e) => e.tts !== undefined).map((e) => [e.name.replace('champagne-', ''), +((e.tts - first) / 1e6).toFixed(3)]));
  const t0 = events.reduce((least, e) => (e.ts ? Math.min(least, e.ts) : least), Infinity);
  summary.wasm_cache = events.filter((e) => /v8\.wasm\.(cachedModule|moduleCacheHit|moduleCacheInvalid|compiledModule|streamFromResponseCallback)$/.test(e.name))
    .map((e) => {
      const data = e.args?.data || e.args || {}, size = data.producedCacheSize ?? data.consumedCacheSize ?? data.producedCachedSize;
      const url = data.url || data.URL;
      return `${e.name.replace('v8.wasm.', '')}@${((e.ts - t0) / 1e6).toFixed(1)}` + (url ? ' ' + url.split('/').pop().slice(0, 14) : '') + (size ? ' ' + size : '') + (process.env.DRIVE_DEBUG ? ' ' + JSON.stringify(e.args) : '');
    });
  summary.wasm_compile = {};
  for (const e of events) if (/^wasm\.(Deserialize|TopTierCompilation|BaselineCompilation|CompileLazy|SyncCompile|StartStreamingCompilation)$/.test(e.name)) summary.wasm_compile[e.name.slice(5)] = (summary.wasm_compile[e.name.slice(5)] || 0) + 1;
}
if (options.out) {
  fs.mkdirSync(options.out, { recursive: true });
  for (const [name, base64] of Object.entries(result.files || {})) fs.writeFileSync(path.join(options.out, name), Buffer.from(base64, 'base64'));
  fs.writeFileSync(path.join(options.out, 'stdout'), (result.stdout || []).join('\n') + '\n');
  fs.writeFileSync(path.join(options.out, 'stderr'), (result.stderr || []).join('\n') + '\n');
  fs.writeFileSync(path.join(options.out, 'result.json'), JSON.stringify(summary, null, 1));
  if (result.volumes) fs.writeFileSync(path.join(options.out, 'volumes.json'), JSON.stringify(result.volumes, null, 1));
}
console.log(JSON.stringify(summary));
process.exit(result.status === 0 ? 0 : 1);
