// Runs one fixture module and prints CPU and wall seconds of its timed run as JSON.
//   CJS=./loop-NAME.cjs [TIER=n] node fixture.mjs loop|pingpong
//   CJS=./replay-NAME.cjs [TIER=n] node fixture.mjs replay
// TIER=n turns the WebAssembly tier on (a block is compiled at its nth entry).
import { createRequire } from 'node:module';
import { loadavg } from 'node:os';
import { resolve } from 'node:path';
import assert from 'node:assert/strict';
import { writeFileSync } from 'node:fs';
// DUMP=prefix writes every module the tier compiles to prefix-N.wasm
let dumped = 0;
const hooks = process.env.DUMP ? { onTierModule: code => writeFileSync(`${process.env.DUMP}-${dumped++}.wasm`, code) } : {};
const mod = await createRequire(import.meta.url)(resolve(process.env.CJS))(hooks);
const test = process.argv[2], tier = Number(process.env.TIER || 0);
if (tier) mod._uc_tci_wasm_tier(tier);
if (process.env.OPTIONS) mod._uc_tci_wasm_options(Number(process.env.OPTIONS));   // 1 chain, 2 inline checks, 4 inline TLB
// replay: 20 rounds of work.c retire 34,648,306 x86 instructions and return this value in rax
const rounds = 20, expect = 12312740113461239478n;
const looping = test === 'loop' || test === 'pingpong';
assert.equal(looping ? mod._prepare(test === 'pingpong' ? 1 : 0) : mod._prepare(rounds), 0);
const load = loadavg()[0], c = process.cpuUsage(), t = performance.now();
assert.equal(mod._runloop(), 0);
const u = process.cpuUsage(c), wall = (performance.now() - t) / 1000;
if (looping) assert.equal(mod._verify(), 0);
else assert.equal((BigInt(mod._result_hi() >>> 0) << 32n) | BigInt(mod._result_lo() >>> 0), expect);
const stat = i => mod._uc_tci_wasm_stat(i);
const stats = tier ? { options: Number(process.env.OPTIONS ?? 7), compiled: stat(0), rejected: stat(1), entries: stat(2), modules: stat(3), bytes: stat(4), emitMs: stat(5) / 1000, installMs: stat(6) / 1000 } : {};
console.log(JSON.stringify({ test, tier, ...stats, load, cpu: (u.user + u.system) / 1e6, wall }));
