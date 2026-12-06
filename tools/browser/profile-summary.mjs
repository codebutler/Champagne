// Summarise a worker CPU profile from drive.mjs --cpu-profile: where a launch's time went.
//
//   node tools/browser/profile-summary.mjs FILE.cpuprofile [TOP]
//
// Samples are a millisecond apart on the worker's clock, so a wait inside a synchronous
// request counts as time in the function that made it. Needs a build with function names
// (CHAMPAGNE_ATTRIBUTION=ON). The first table puts every sample in exactly one row: by its
// innermost frame for compiled blocks, the interpreter and idling, otherwise by the nearest
// enclosing frame that one of the rows names.
import fs from 'node:fs';

const [file, top = '12'] = process.argv.slice(2);
if (!file) {
  console.error('usage: profile-summary.mjs FILE.cpuprofile [TOP]');
  process.exit(2);
}
const profile = JSON.parse(fs.readFileSync(file, 'utf8'));
const nodes = new Map(profile.nodes.map((node) => [node.id, node])), parent = new Map();
for (const node of profile.nodes) for (const child of node.children || []) parent.set(child, node.id);
const self = new Map();
profile.samples.forEach((id, i) => self.set(id, (self.get(id) || 0) + profile.timeDeltas[i]));

const launcher = (url) => /champagne(-browser)?\.wasm$/.test(url);
const where = (frame) => {
  if (launcher(frame.url)) return 'launcher';
  if (frame.url.endsWith('.wasm') || frame.url.startsWith('wasm://')) return 'compiled blocks';
  if (frame.functionName === '(idle)') return 'idle';
  if (frame.functionName === '(garbage collector)') return 'garbage collector';
  return 'JavaScript';
};
const pack = (frame) => where(frame) === 'compiled blocks';
const enclosing = [             // [row, test on a frame], tried on each frame from the innermost outwards
  ['translating blocks', (f) => f.functionName.startsWith('tb_gen_code')],
  ['guest memory map changes in Unicorn', (f) => /^(uc_mem_(map|unmap|protect)|memory_region_transaction_commit|memory_unmap)/.test(f.functionName)],
  ['after the guest: screenshot and teardown', (f) => /::~(Kernel|Task|UnicornCpu)\(|write_png|PngSink/.test(f.functionName)],
  ['the emulated kernel: system calls, Mach messages, files', (f) => /hook_syscall|adapter_helper_syscall/.test(f.functionName)],
  ['runtime helpers called from compiled blocks', pack],
  ['runtime helpers called from the interpreter', (f) => f.functionName.startsWith('tcg_qemu_tb_exec')],
  ['finding and entering blocks', (f) => /^(vm_start|cpu_exec)/.test(f.functionName)],
];
const row = (id) => {
  const inner = nodes.get(id).callFrame;
  if (inner.functionName === '(idle)') return 'idle (waiting)';
  if (pack(inner)) return 'compiled blocks';
  if (inner.functionName.startsWith('tcg_qemu_tb_exec')) return 'the interpreter';
  for (let at = id; at !== undefined; at = parent.get(at)) {
    const frame = nodes.get(at).callFrame;
    for (const [label, test] of enclosing) if (test(frame)) return label;
  }
  return where(inner) === 'launcher' ? 'the rest of the launcher' : 'JavaScript and the rest';
};
const modules = new Map(), functions = new Map(), rows = new Map();
let total = 0;
for (const [id, time] of self) {
  const frame = nodes.get(id).callFrame, module = where(frame);
  total += time;
  modules.set(module, (modules.get(module) || 0) + time);
  if (module === 'launcher' || module === 'JavaScript') {
    const key = (module === 'JavaScript' ? 'js: ' : '') + (frame.functionName || '(anonymous)');
    functions.set(key, (functions.get(key) || 0) + time);
  }
  const label = row(id);
  rows.set(label, (rows.get(label) || 0) + time);
}
const seconds = (time) => (time / 1e6).toFixed(2).padStart(7);
console.log(`${seconds(total)} s sampled`);
for (const [label, time] of [...rows].sort((a, b) => b[1] - a[1])) console.log(`${seconds(time)}  ${label}`);
console.log('\nby module:');
for (const [module, time] of [...modules].sort((a, b) => b[1] - a[1])) console.log(`${seconds(time)}  ${module}`);
console.log('\nfunctions, by their own time:');
for (const [name, time] of [...functions].sort((a, b) => b[1] - a[1]).slice(0, Number(top))) console.log(`${seconds(time)}  ${name.slice(0, 90)}`);
