// A minimal Chrome DevTools Protocol client: launches Chrome headless and talks to it over its WebSocket.
import { spawn } from 'node:child_process';
import fs from 'node:fs';
import path from 'node:path';
export const CHROME = process.env.CHROME || '/Applications/Google Chrome.app/Contents/MacOS/Google Chrome';
export async function launch(profile, flags = []) {
  fs.mkdirSync(profile, { recursive: true });
  try { fs.unlinkSync(path.join(profile, 'DevToolsActivePort')); } catch {}
  const child = spawn(CHROME, ['--headless=new', '--remote-debugging-port=0', '--user-data-dir=' + profile, '--no-first-run', '--no-default-browser-check',
    '--enable-unsafe-swiftshader', '--no-sandbox', '--disable-extensions', '--disable-background-networking', ...flags, 'about:blank'], { stdio: 'ignore' });
  let port, wsPath;
  for (let i = 0; i < 200 && !port; i++) {
    await new Promise((r) => setTimeout(r, 50));
    try { [port, wsPath] = fs.readFileSync(path.join(profile, 'DevToolsActivePort'), 'utf8').trim().split('\n'); } catch {}
  }
  if (!port) throw new Error('Chrome did not start');
  const ws = new WebSocket(`ws://127.0.0.1:${port}${wsPath}`);
  await new Promise((resolve, reject) => { ws.onopen = resolve; ws.onerror = reject; });
  let next = 1; const pending = new Map(), listeners = [];
  ws.onmessage = (m) => {
    const msg = JSON.parse(m.data);
    if (msg.id) { const p = pending.get(msg.id); pending.delete(msg.id); msg.error ? p.reject(new Error(msg.error.message)) : p.resolve(msg.result); }
    else for (const l of listeners) l(msg);
  };
  const send = (method, params = {}, sessionId) => new Promise((resolve, reject) => { const id = next++; pending.set(id, { resolve, reject }); ws.send(JSON.stringify({ id, method, params, sessionId })); });
  const on = (l) => listeners.push(l);
  const close = async () => { try { await send('Browser.close'); } catch {} await new Promise((r) => child.once('exit', r)); };
  return { send, on, close, child };
}
// Open a page; returns its session and helpers.
export async function page(browser, url) {
  const { targetId } = await browser.send('Target.createTarget', { url: 'about:blank' });
  const { sessionId } = await browser.send('Target.attachToTarget', { targetId, flatten: true });
  const s = (method, params) => browser.send(method, params, sessionId);
  await s('Page.enable'); await s('Runtime.enable');
  const logs = [];
  browser.on((m) => { if (m.sessionId === sessionId && m.method === 'Runtime.consoleAPICalled') logs.push(m.params.args.map((a) => a.value ?? a.description).join(' ')); });
  await s('Page.navigate', { url });
  const evaluate = async (expression) => (await s('Runtime.evaluate', { expression, awaitPromise: true, returnByValue: true })).result.value;
  return { s, evaluate, logs, sessionId, targetId };
}
// Record a trace around fn(); returns the events.
export async function trace(browser, categories, fn) {
  const events = [];
  const done = new Promise((resolve) => browser.on((m) => { if (m.method === 'Tracing.dataCollected') events.push(...m.params.value); if (m.method === 'Tracing.tracingComplete') resolve(); }));
  await browser.send('Tracing.start', { traceConfig: { includedCategories: categories }, transferMode: 'ReportEvents' });
  const result = await fn();
  await browser.send('Tracing.end'); await done;
  return { events, result };
}
