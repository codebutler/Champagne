// Pack a root image (champagne --pack-root) in compressed pieces for the
// browser host, which fetches only the pieces a run reads (rootFormat:
// 'pieces' in src/host/wasm/browser.js, docs/browser.md).
//
//   node tools/browser/pack-image.mjs ROOT.img OUT.pieces [--piece BYTES] [--level 0-9]
//
// Format: a 64-byte header ("CHPIECE1", u32 piece size, u32 piece count, u64
// image size, then zeros), a table of (u64 offset, u32 length) per piece,
// then each piece as a zlib stream; little-endian. Deterministic: the same
// image and options give the same bytes.
import fs from 'node:fs';
import zlib from 'node:zlib';

const argv = process.argv.slice(2), options = { piece: 262144, level: 9 };
const files = [];
for (let i = 0; i < argv.length; i++) {
  if (argv[i].startsWith('--')) options[argv[i].slice(2)] = Number(argv[++i]);
  else files.push(argv[i]);
}
const [input, output] = files;
if (!input || !output) {
  console.error('usage: pack-image.mjs ROOT.img OUT.pieces [--piece BYTES] [--level 0-9]');
  process.exit(2);
}
const size = fs.statSync(input).size, piece = options.piece, count = Math.ceil(size / piece);
const src = fs.openSync(input, 'r'), out = fs.openSync(output + '.part', 'w');
const table = Buffer.alloc(count * 12), buffer = Buffer.alloc(piece);
let at = 64 + table.length;
const started = Date.now();
for (let k = 0; k < count; k++) {
  const n = fs.readSync(src, buffer, 0, Math.min(piece, size - k * piece), k * piece);
  const z = zlib.deflateSync(buffer.subarray(0, n), { level: options.level });
  fs.writeSync(out, z, 0, z.length, at);
  table.writeBigUInt64LE(BigInt(at), k * 12);
  table.writeUInt32LE(z.length, k * 12 + 8);
  at += z.length;
  if (k % 2000 === 0) process.stderr.write(`\r${k}/${count} pieces, ${(at / 2 ** 20).toFixed(0)} MiB`);
}
const header = Buffer.alloc(64);
header.write('CHPIECE1', 0, 'latin1');
header.writeUInt32LE(piece, 8);
header.writeUInt32LE(count, 12);
header.writeBigUInt64LE(BigInt(size), 16);
fs.writeSync(out, header, 0, 64, 0);
fs.writeSync(out, table, 0, table.length, 64);
fs.closeSync(out);
fs.renameSync(output + '.part', output);
console.error(`\r${count} pieces of ${piece} bytes: ${size} -> ${at} bytes in ${((Date.now() - started) / 1000).toFixed(0)} s`);
