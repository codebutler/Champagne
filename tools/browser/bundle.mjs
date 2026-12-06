// Bundle an overlay directory for the browser host, which unpacks it into an empty overlay.
//
//   node tools/browser/bundle.mjs DIR OUT.json
//
// [[path, mode, mtime in ms, contents in base64 | {link} | null for a directory], ...], parents first.
import fs from 'node:fs';
import path from 'node:path';

const [dir, out] = process.argv.slice(2);
if (!dir || !out) {
  console.error('usage: bundle.mjs DIR OUT.json');
  process.exit(2);
}
const entries = [];
(function walk(at, name) {
  for (const child of fs.readdirSync(at).sort()) {
    const file = path.join(at, child), stat = fs.lstatSync(file), entry = [name + '/' + child, stat.mode & 0o7777, stat.mtime.getTime()];
    if (stat.isSymbolicLink()) entries.push([...entry, { link: fs.readlinkSync(file) }]);
    else if (stat.isDirectory()) { entries.push([...entry, null]); walk(file, entry[0]); }
    else if (stat.isFile()) entries.push([...entry, fs.readFileSync(file).toString('base64')]);
  }
})(path.resolve(dir), '');
fs.writeFileSync(out, JSON.stringify(entries));
console.error(`${entries.length} entries, ${fs.statSync(out).size} bytes`);
