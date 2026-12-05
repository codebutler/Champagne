// Replays a warm, chained Unicorn AArch64 code buffer (capture.c) on standalone kwemu:
// no Linux, no Unicorn. Usage: UNKERNEL=checkout [MEM32=1] node replay.mjs KWEMU.wasm jit|decoded X86COUNT [nocheck,dirty]
import { readFileSync } from 'node:fs';
import { loadavg } from 'node:os';
import assert from 'node:assert/strict';
const { JitHost } = await import(process.env.UNKERNEL + '/js/core/jit.ts');

const [wasm, mode, x86count, flag] = process.argv.slice(2);
const man = readFileSync('replay.txt', 'utf8').trim().split('\n').map(l => l.split(' '));
const blob = readFileSync('replay.bin');
const val = k => BigInt(man.find(r => r[0] === k)[1].startsWith('0x') ? man.find(r => r[0] === k)[1] : '0x' + man.find(r => r[0] === k)[1]);
const dec = k => BigInt(man.find(r => r[0] === k)[1]);
const regions = man.filter(r => r[0] === 'region').map(r => ({ name: r[1], addr: BigInt(r[2]), size: Number(r[3]), off: Number(r[4]) }));
const tbs = man.filter(r => r[0] === 'tb').map(r => ({ pc: BigInt('0x' + r[1]), ptr: BigInt(r[2]), size: Number(r[3]), icount: Number(r[4]) }));
const env = val('env'), epilogue = val('epilogue'), ret = val('ret'), until = val('until'), entry = val('entry');
const hCheck = val('helper_check_exit_request'), hLookup = val('helper_lookup_tb_ptr');
const offEip = Number(dec('off_eip')), offRax = Number(dec('off_rax'));
assert.equal(offEip, 128);

let mem;
const host = new JitHost({ enabled: mode !== 'decoded', memory: () => mem, memory64: () => !process.env.MEM32, log: console.error });
const inst = new WebAssembly.Instance(new WebAssembly.Module(readFileSync(wasm)), { unkernel: host.imports() });
const ex = inst.exports; host.attach(ex); mem = ex.memory;
const heap = (Number(ex.__heap_base.value) + 4095) & ~4095;
process.env.MEM32 ? mem.grow(700) : mem.grow(700n);
const cpu = heap, regs = cpu + 9 * 1024 * 1024;
let view = new DataView(mem.buffer), bytes = new Uint8Array(mem.buffer);
const get = p => view.getBigUint64(p, true), put = (p, n) => view.setBigUint64(p, n, true);
ex.kw_cpu_init(BigInt(cpu));
let next = regs + 4096;
const frame = () => { const p = next; next += 4096; return p; };
const pgd = frame();
// Sv48-layout page tables, as the previous probe built them; returns the linear address of va.
const map = (va, perm = 0xen) => {
  let pt = pgd;
  for (let k = 3; k >= 0; --k) {
    const off = pt + Number((va >> BigInt(12 + 9 * k)) & 511n) * 8;
    if (!get(off)) put(off, (BigInt(frame()) >> 12n << 10n) | (k > 0 ? 1n : perm | 0xd1n));
    pt = Number(get(off) >> 10n << 12n);
  }
  return pt + Number(va & 4095n);
};
const poke = (va, data) => { for (let i = 0; i < data.length;) { const p = map(va + BigInt(i)); const n = Math.min(data.length - i, 4096 - (p & 4095)); bytes.set(data.subarray(i, i + n), p); i += n; } };
const poke32 = (va, w) => view.setUint32(map(va), w, true);
const peek64 = va => get(map(va));
for (const r of regions) poke(r.addr, blob.subarray(r.off, r.off + r.size));
// exits of generated code: BRK at the epilogue and at tb_ret_addr
for (const a of [epilogue, ret]) poke32(a, 0xd4200000);
poke32(hCheck, 0xd65f03c0);                       // helper_check_exit_request: RET
poke(hLookup, readFileSync('lookup.text'));       // helper_lookup_tb_ptr: guest A64 stand-in (lookup.c)
// softmmu store helpers (env, addr, val, oi, ra): ldr x9, addend; str/strh/strb x2, [x1, x9]; ret; .quad addend
const addend = (val('ram_host') - val('ram_guest')) & 0xffffffffffffffffn;
for (const [n, op] of [['stq', 0xf8296822], ['stl', 0xb8296822], ['stw', 0x78296822], ['stb', 0x38296822]]) {
  const b = Buffer.alloc(20); b.writeUInt32LE(0x58000069, 0); b.writeUInt32LE(op, 4); b.writeUInt32LE(0xd65f03c0, 8); b.writeBigUInt64LE(addend, 12);
  poke(val('helper_' + n), b);
}
// flag helpers whose results this workload never consumes: mov x0, #0; ret
for (const a of Object.values(JSON.parse(readFileSync('extra.json', 'utf8')))) { poke32(BigInt(a), 0xd2800000); poke32(BigInt(a) + 4n, 0xd65f03c0); }
const TABLE = 0x400000000000n;
const table = new Uint8Array(4098 * 16), tv = new DataView(table.buffer);
for (let i = 0; i < 4096; i++) tv.setBigUint64(i * 16, 0xffffffffffffffffn, true);
for (const t of tbs) { if (t.pc === until) continue; const i = Number(t.pc & 4095n); tv.setBigUint64(i * 16, t.pc, true); tv.setBigUint64(i * 16 + 8, t.ptr, true); }
tv.setBigUint64(4096 * 16 + 8, epilogue, true);
tv.setBigUint64(4097 * 16 + 8, (val('ram_host') - val('ram_guest')) & 0xffffffffffffffffn, true);
poke(TABLE, table);
// Variants of the emitter, applied to the captured buffer (4th argument, comma separated):
//  nocheck: the per-TB helper_check_exit_request call becomes a NOP (an inline check would replace it)
//  dirty:   data pages lose TLB_NOTDIRTY, so stores use the inline fast path instead of the store helper
const opts = new Set((flag || '').split(','));
let nopped = 0, cleaned = 0;
if (opts.has('nocheck')) for (const t of tbs) for (let o = 0; o < t.size; o += 4) {
  const va = t.ptr + BigInt(o), w = view.getUint32(map(va), true);
  if (((w & 0xfc000000) >>> 0) === 0x94000000) {                          // bl
    const d = BigInt.asIntN(28, BigInt(w & 0x03ffffff) << 2n);
    if (va + d === hCheck) { poke32(va, 0xd503201f); nopped++; }
  } else if (((w & 0xff00001f) >>> 0) === 0x5800001e) {                   // ldr x30, literal ; blr x30
    const lit = va + BigInt.asIntN(21, BigInt((w >>> 5) & 0x7ffff) << 2n);
    if (peek64(lit) === hCheck && view.getUint32(map(va + 4n), true) === 0xd63f03c0) { poke32(va + 4n, 0xd503201f); nopped++; }
  }
}
if (opts.has('dirty')) for (const r of regions.filter(r => r.name.startsWith('tlb'))) for (let o = 0; o < r.size; o += 64) {
  const va = r.addr + BigInt(o) + 8n, w = peek64(va);
  if (w !== 0xffffffffffffffffn && (w & ~0xfffn) !== entry && (w & 0x400n)) { put(map(va), w & ~0x400n); cleaned++; }
}
const STACK = 0x500000000000n;
for (let i = 0n; i < 32n; i++) map(STACK + i * 4096n);
const tbAt = pc => tbs.find(t => t.pc === pc);

put(regs + 19 * 8, env); put(regs + 248, STACK + 0x10000n); put(regs + 256, tbAt(entry).ptr);
ex.kw_set_pgd(BigInt(cpu), BigInt(pgd));
const load0 = loadavg()[0], start = process.cpuUsage(), wall = performance.now();
let reentries = 0, runs = 0, event;
for (;;) {
  put(cpu + 24, 1n << 40n);
  event = ex.kw_run(BigInt(cpu), BigInt(regs)); runs++;
  if (event === 0) continue;
  if (event !== 4) break;
  const eip = peek64(env + BigInt(offEip));
  if (eip === until) break;
  const t = tbAt(eip);
  if (!t) break;
  put(regs + 256, t.ptr); reentries++;                 // what cpu_exec does after exit_tb
}
const use = process.cpuUsage(start), elapsed = (performance.now() - wall) / 1000;
const evAddr = get(cpu + 48), pc = get(regs + 256), eip = peek64(env + BigInt(offEip));
assert.equal(event, 4, `event ${event} pc ${pc.toString(16)} addr ${evAddr.toString(16)} eip ${eip.toString(16)}`);
assert.equal(eip, until);
const rax = peek64(env + BigInt(offRax));
assert.equal(rax, dec('result'));
const a64 = Number(get(cpu + 32)), x86 = Number(x86count || 0), cpuS = (use.user + use.system) / 1e6;
console.log(JSON.stringify({ wasm: wasm.replace(/.*\//, ''), mode, opts: flag || '', nopped, cleaned, load: load0, cpu: cpuS, wall: elapsed, a64, x86, a64PerX86: x86 ? +(a64 / x86).toFixed(2) : null,
  nsPerX86: x86 ? +(elapsed * 1e9 / x86).toFixed(2) : null, a64Mips: +(a64 / elapsed / 1e6).toFixed(0), reentries, runs,
  compiled: host.stats.compiled, freed: host.stats.freed, live: host.stats.live, failed: host.stats.failed, compileMs: +host.stats.compileMs.toFixed(1), bytes: host.stats.bytes }));
