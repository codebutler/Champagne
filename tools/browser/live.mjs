// Drive display.html (live guest windows) in headless Chrome: start a program,
// wait for its windows, send input, take screenshots, end the session.
//
//   node tools/browser/live.mjs --build BUILD --root ROOT.img|ROOT.pieces [--seed OVERLAY.json]
//       [--cache NAME] [--prefetch] [--profile DIR] [--out DIR] [--size WxH] [--port N]
//       --do 'STEP; STEP; ...' -- PROGRAM [ARGS...]
//
// Steps: "window [WxH]" (wait for an ordinary window of at least WxH, default 300x200, that has drawn), "wait S",
// "shot NAME.png", "type TEXT", "key CODE" (a KeyboardEvent.code, e.g. Enter),
// "chord meta+KeyS", "click X,Y", "drag X,Y,X2,Y2", "idle S" (measure the
// renderer's CPU over S seconds), "end" (end the session and wait for the exit).
// Prints one JSON line with the marks, the windows and the measurements.
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { serve } from './serve.mjs';
import { launch, page } from './cdp.mjs';

const here = path.dirname(new URL(import.meta.url).pathname);
const options = { size: '1280x800' };
const argv = process.argv.slice(2);
let rest = [];
for (let i = 0; i < argv.length; i++) {
  if (argv[i] === '--') { rest = argv.slice(i + 1); break; }
  if (argv[i] === '--prefetch') options.prefetch = true;
  else options[argv[i].slice(2)] = argv[++i];
}
const [width, height] = options.size.split('x').map(Number);
const out = options.out || fs.mkdtempSync(path.join(os.tmpdir(), 'champagne-live-'));
fs.mkdirSync(out, { recursive: true });
const pieces = options.root.endsWith('.pieces');
const mounts = ['display.html=' + path.join(here, 'display.html'), 'painter.js=' + path.join(here, 'painter.js'),
  'worker.js=' + path.join(here, 'worker.js'), 'launcher=' + path.join(options.build, 'launcher'),
  (pieces ? 'root.pieces=' : 'root.img=') + options.root];
if (options.seed) mounts.push('seed.json=' + options.seed);
const server = await serve(Number(options.port || 8518), mounts);
const origin = 'http://127.0.0.1:' + server.address().port;
const profile = options.profile || fs.mkdtempSync(path.join(os.tmpdir(), 'champagne-chrome-'));
const browser = await launch(profile, ['--window-size=' + width + ',' + height]);
const tab = await page(browser, origin + '/display.html');
await tab.s('Emulation.setDeviceMetricsOverride', { width, height, deviceScaleFactor: 1, mobile: false });
await tab.evaluate('new Promise((r) => { const w = () => window.champagneLive ? r() : setTimeout(w, 10); w(); })');
const cpu = async () => Object.entries(Object.fromEntries((await browser.send('SystemInfo.getProcessInfo')).processInfo
  .map((p) => [p.type + ' ' + p.id, p.cpuTime]))).filter(([n]) => n.startsWith('renderer')).reduce((a, [, t]) => a + t, 0);
const config = { root: pieces ? '/root.pieces' : '/root.img', rootFormat: pieces ? 'pieces' : undefined,
  rootCache: options.cache || null, seed: options.seed ? '/seed.json' : null, persist: options.persist, arguments: rest };
if (options.prefetch) config.prefetch = JSON.parse(fs.readFileSync(options.prefetch === true ? '' : options.prefetch));
const t0 = Date.now();
await tab.evaluate(`window.champagneDone = champagneLive(${JSON.stringify(config)}); 0`);
const report = { steps: [] };
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
const windows = () => tab.evaluate('[...champagneWindows.values()].map((w) => ({ ...w.info, frames: w.frames }))');
const key = async (code, text, modifiers = 0) => {
  const keyName = text || code;
  await tab.s('Input.dispatchKeyEvent', { type: text ? 'keyDown' : 'rawKeyDown', code, key: keyName, text, modifiers });
  await tab.s('Input.dispatchKeyEvent', { type: 'keyUp', code, key: keyName, modifiers });
};
const mouse = (type, x, y, buttons = 0) => tab.s('Input.dispatchMouseEvent', { type, x, y, button: type === 'mouseMoved' ? (buttons ? 'left' : 'none') : 'left', buttons, clickCount: 1 });
const codeOf = (c) => /[a-z]/i.test(c) ? 'Key' + c.toUpperCase() : /[0-9]/.test(c) ? 'Digit' + c : c === ' ' ? 'Space' : c === '.' ? 'Period' : c === ',' ? 'Comma' : null;
for (const step of (options.do || '').split(';').map((s) => s.trim()).filter(Boolean)) {
  const [verb, ...args] = step.split(' '), arg = args.join(' ');
  const at = Date.now() - t0;
  if (verb === 'window') {
    for (;;) {
      const ws = await windows();
      const [mw, mh] = (arg || '300x200').split('x').map(Number);
      if (ws.some((w) => w.visible && w.frames > 0 && w.width >= mw && w.height >= mh && w.level === 0)) break;
      if (await tab.evaluate('document.getElementById("status").textContent.startsWith("Exited")')) {
        console.error(JSON.stringify(await tab.evaluate('champagneDone')).slice(0, 4000));
        throw new Error('exited before a window');
      }
      await sleep(250);
    }
    report.window_ms = Date.now() - t0;
  } else if (verb === 'wait') await sleep(Number(arg) * 1000);
  else if (verb === 'shot') {
    const { data } = await tab.s('Page.captureScreenshot', { format: 'png' });
    fs.writeFileSync(path.join(out, arg), Buffer.from(data, 'base64'));
  } else if (verb === 'type') {
    for (const c of arg) await key(codeOf(c), c, c !== c.toLowerCase() ? 8 : 0);
  } else if (verb === 'key') await key(arg, arg === 'Enter' ? '\r' : undefined);
  else if (verb === 'chord') {
    const parts = arg.split('+'), code = parts.pop();
    const m = parts.reduce((a, p) => a | ({ alt: 1, ctrl: 2, meta: 4, shift: 8 })[p], 0);
    await key(code, undefined, m);
  } else if (verb === 'click') {
    const [x, y] = arg.split(',').map(Number);
    await mouse('mouseMoved', x, y); await mouse('mousePressed', x, y, 1); await mouse('mouseReleased', x, y);
  } else if (verb === 'drag') {
    const [x, y, x2, y2] = arg.split(',').map(Number);
    await mouse('mouseMoved', x, y); await mouse('mousePressed', x, y, 1);
    for (let i = 1; i <= 10; i++) { await mouse('mouseMoved', x + (x2 - x) * i / 10, y + (y2 - y) * i / 10, 1); await sleep(50); }
    await mouse('mouseReleased', x2, y2);
  } else if (verb === 'idle') {
    const before = await cpu(); await sleep(Number(arg) * 1000);
    report.idle_cpu_percent = +(100 * (await cpu() - before) / Number(arg)).toFixed(1);
  } else if (verb === 'end') {
    const ended = Date.now();
    await tab.evaluate('champagneEnd()');
    const result = await tab.evaluate('champagneDone.then((r) => ({ status: r.status, marks: r.marks, overlay: r.overlay, root: r.root, stderr: r.stderr.slice(-20) }))');
    report.end_ms = Date.now() - ended;
    report.result = result;
  }
  report.steps.push([at, step]);
}
report.windows = await windows().catch(() => []);
await browser.close();
server.close();
fs.writeFileSync(path.join(out, 'live.json'), JSON.stringify(report, null, 1));
console.log(JSON.stringify(report));
process.exit(0);
