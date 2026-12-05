// Runs one fixture module and prints CPU and wall seconds of its timed run as JSON.
//   CJS=./loop-NAME.cjs [TIER=n] node fixture.mjs loop
//   CJS=./replay-NAME.cjs [TIER=n] node fixture.mjs replay
// TIER=n turns the WebAssembly tier on (a block is compiled at its nth entry).
import { createRequire } from 'node:module';
import { loadavg } from 'node:os';
import { resolve } from 'node:path';
import assert from 'node:assert/strict';
const mod = await createRequire(import.meta.url)(resolve(process.env.CJS))();
const test = process.argv[2], tier = Number(process.env.TIER || 0);
if (tier) mod._uc_tci_wasm_tier(tier);
// replay: 20 rounds of work.c retire 34,648,306 x86 instructions and return this value in rax
const rounds = 20, expect = 12312740113461239478n;
assert.equal(test === 'loop' ? mod._prepare() : mod._prepare(rounds), 0);
const load = loadavg()[0], c = process.cpuUsage(), t = performance.now();
assert.equal(mod._runloop(), 0);
const u = process.cpuUsage(c), wall = (performance.now() - t) / 1000;
if (test === 'loop') assert.equal(mod._verify(), 0);
else assert.equal((BigInt(mod._result_hi() >>> 0) << 32n) | BigInt(mod._result_lo() >>> 0), expect);
const stats = tier ? { compiled: mod._uc_tci_wasm_stat(0), rejected: mod._uc_tci_wasm_stat(1), entries: mod._uc_tci_wasm_stat(2) } : {};
console.log(JSON.stringify({ test, tier, ...stats, load, cpu: (u.user + u.system) / 1e6, wall }));
