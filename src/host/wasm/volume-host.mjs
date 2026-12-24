// The page's half of volumes in the browser host (docs/volumes.md): a page
// that has files to show the guest as a disk implements a small async
// interface per volume, and this module answers the worker's requests with
// it. The worker blocks until each answer is in shared memory, so the page
// may take its time (OPFS, IndexedDB, the network), but must answer.
//
//   import { createVolumeChannel, MemoryVolume } from './volume-host.mjs';
//   const { config, transfer } = createVolumeChannel({ Work: new MemoryVolume('Work') });
//   worker.postMessage({ ...launcherConfig, volumes: config }, transfer);
//
// A volume is any object with these async methods (paths are the volume's:
// "/" its root, "/a/b"; ids and times may be numbers or BigInts):
//
//   info()                       -> { name, readOnly?, totalBytes?, freeBytes? }
//   stat(path)                   -> Stat
//   list(dir)                    -> [{ name, ...Stat }]
//   open(path, write)            optional: throw EROFS / EACCES to refuse
//   read(path, offset, length)   -> Uint8Array (shorter at the end of the file)
//   write(path, offset, bytes)   -> bytes written (default: all)
//   truncate(path, size)  setTimes(path, atimeNs, mtimeNs)
//   sync(path)                   optional: return once all that was written to the file is safe
//                                on the disk, or throw. Without it, the guest's fsync answers at once.
//   create(path, mode)    mkdir(path, mode)    remove(path)    rmdir(path)
//   rename(from, to)             over an existing file, `to` keeps that file's id
//   exchange(a, b)               swap contents; each keeps its id
//   getxattr(path, name) -> Uint8Array   setxattr(path, name, bytes)
//   listxattr(path) -> [names]           removexattr(path, name)
//   pathOf(id)                   -> path of the file with that id, wherever it is now
//   watch(dirs)                  optional: the directories the guest looks at now
//
// Changes made other than by the guest (another tab, the network, the user
// in the page): call the channel's notify(volume, paths) with the paths of
// the entries created, removed or changed ("/" when it can't tell which).
// The guest hears of them within about half a second.
//
// Stat: { id, dir?: boolean, mode?: number, flags?: number, size,
//         atimeNs?, mtimeNs?, ctimeNs?, birthtimeNs? }  (or the same in *Ms)
// Errors: throw new VolumeError(errno) (Darwin numbers, below) or any object
// with an `errno`; anything else answers EIO.

export const errno = { EPERM: 1, ENOENT: 2, EIO: 5, EACCES: 13, EEXIST: 17, EXDEV: 18, ENOTDIR: 20, EISDIR: 21,
  EINVAL: 22, ENOSPC: 28, EROFS: 30, ENAMETOOLONG: 63, ENOTEMPTY: 66, ENOTSUP: 45, ENOATTR: 93 };

export class VolumeError extends Error {
  constructor(code, message) {
    super(message || 'volume error ' + code);
    this.errno = code;
  }
}

const HEADER = 16, STAT = 56;
const encoder = new TextEncoder();

function ns(st, name) {
  if (st[name + 'Ns'] !== undefined) return BigInt(st[name + 'Ns']);
  if (st[name + 'Ms'] !== undefined) return BigInt(Math.round(Number(st[name + 'Ms']) * 1e6));
  return 0n;
}

function putStat(view, at, st) {
  const mode = st.mode ?? (st.dir ? 0o040755 : 0o100644);
  const mtime = ns(st, 'mtime');
  view.setBigUint64(at, BigInt(st.id), true);
  view.setUint32(at + 8, mode, true);
  view.setUint32(at + 12, st.flags || 0, true);
  view.setBigInt64(at + 16, BigInt(st.size || 0), true);
  view.setBigInt64(at + 24, ns(st, 'atime') || mtime, true);
  view.setBigInt64(at + 32, mtime, true);
  view.setBigInt64(at + 40, ns(st, 'ctime') || mtime, true);
  view.setBigInt64(at + 48, ns(st, 'birthtime') || mtime, true);
}

// One request: [result, reply bytes].
async function answer(volume, request, data, capacity) {
  const { op, path } = request;
  switch (op) {
    case 'info': {
      const i = await volume.info();
      return [0, encoder.encode(JSON.stringify({ name: String(i.name), readOnly: !!i.readOnly,
        totalBytes: Math.max(0, Math.floor(Number(i.totalBytes || 0))), freeBytes: Math.max(0, Math.floor(Number(i.freeBytes || 0))),
        syncs: typeof volume.sync === 'function' }))];
    }
    case 'stat': {
      const out = new Uint8Array(STAT);
      putStat(new DataView(out.buffer), 0, await volume.stat(path));
      return [0, out];
    }
    case 'list': {
      // As many entries as fit, from `start`; the first word says whether more follow.
      const entries = await volume.list(path), start = request.start || 0;
      const out = new Uint8Array(capacity), view = new DataView(out.buffer);
      let at = 4, i = start;
      for (; i < entries.length; i++) {
        const name = encoder.encode(entries[i].name);
        if (at + 2 + name.length + STAT > capacity) break;
        view.setUint16(at, name.length, true);
        out.set(name, at + 2);
        putStat(view, at + 2 + name.length, entries[i]);
        at += 2 + name.length + STAT;
      }
      view.setUint32(0, i < entries.length ? 1 : 0, true);
      return [i - start, out.subarray(0, at)];
    }
    case 'open':
      if (volume.open) await volume.open(path, !!request.write);
      return [0, null];
    case 'read': {
      const bytes = await volume.read(path, Number(request.offset), Math.min(request.length, capacity));
      return [bytes.length, bytes];
    }
    case 'write': {
      const n = await volume.write(path, Number(request.offset), data || new Uint8Array(0));
      return [n ?? (data ? data.length : 0), null];
    }
    case 'truncate': await volume.truncate(path, Number(request.size)); return [0, null];
    case 'setTimes': await volume.setTimes(path, BigInt(request.atime), BigInt(request.mtime)); return [0, null];
    case 'sync': await volume.sync(path); return [0, null];
    case 'create': await volume.create(path, request.mode); return [0, null];
    case 'mkdir': await volume.mkdir(path, request.mode); return [0, null];
    case 'remove': await volume.remove(path); return [0, null];
    case 'rmdir': await volume.rmdir(path); return [0, null];
    case 'rename': await volume.rename(path, request.to); return [0, null];
    case 'exchange': await volume.exchange(path, request.to); return [0, null];
    case 'getxattr': {
      const value = await volume.getxattr(path, request.name), offset = Number(request.offset || 0);
      return [value.length, value.subarray(offset, offset + capacity)];
    }
    case 'setxattr': await volume.setxattr(path, request.name, data || new Uint8Array(0)); return [0, null];
    case 'listxattr': return [0, encoder.encode((await volume.listxattr(path)).map((n) => n + '\0').join(''))];
    case 'removexattr': await volume.removexattr(path, request.name); return [0, null];
    case 'pathOf': return [0, encoder.encode(await volume.pathOf(BigInt(request.id)))];
    default: throw new VolumeError(errno.ENOTSUP, 'unknown request ' + op);
  }
}

// Answers the requests that arrive on `port` with `volumes` ({ name: volume }).
// Returns { counts }: requests answered so far, by volume and operation.
export function serveVolumes(port, buffer, volumes) {
  const words = new Int32Array(buffer, 0, 4), out = new Uint8Array(buffer, HEADER);
  const counts = {};
  let queue = Promise.resolve();
  port.onmessage = ({ data: message }) => {
    if (message && message.type === 'volume-watch') {
      const volume = volumes[message.volume];
      if (volume && volume.watch) Promise.resolve(volume.watch(message.dirs)).catch((e) => console.error('volume watch', e));
      return;
    }
    if (!message || message.type !== 'volume') return;
    const c = counts[message.volume] ||= {};
    c[message.request.op] = (c[message.request.op] || 0) + 1;
    queue = queue.then(async () => {
      let result, reply = null;
      try {
        const volume = volumes[message.volume];
        if (!volume) throw new VolumeError(errno.ENOENT, 'no volume ' + message.volume);
        [result, reply] = await answer(volume, message.request, message.data, out.length);
      } catch (error) {
        result = -(Number.isInteger(error && error.errno) && error.errno > 0 ? error.errno : errno.EIO);
        if (!(error instanceof VolumeError) && !(error && error.errno)) console.error('volume', message.request, error);
      }
      const n = reply ? Math.min(reply.length, out.length) : 0;
      if (n) out.set(reply.subarray(0, n));
      words[1] = result;
      words[2] = n;
      Atomics.store(words, 0, 1);
      Atomics.notify(words, 0);
    });
  };
  return { counts };
}

// A channel for the worker's configuration: { config, transfer, counts,
// notify }, with config = { names, port, buffer, changes } as worker.js
// expects in `volumes`, and notify(volume, paths) to push changes made by
// others.
export function createVolumeChannel(volumes, { replyBytes = 1 << 20, changeBytes = 1 << 16 } = {}) {
  const buffer = new SharedArrayBuffer(HEADER + replyBytes);
  const changes = new SharedArrayBuffer(HEADER + changeBytes);
  const channel = new MessageChannel();
  const { counts } = serveVolumes(channel.port1, buffer, volumes);
  const names = Object.keys(volumes);
  return { config: { names, port: channel.port2, buffer, changes }, transfer: [channel.port2], counts,
    notify: (volume, paths) => pushChanges(changes, names.indexOf(volume), paths) };
}

// The ring the worker drains (browser.js): words [write, read, lost], then
// records of u16 volume index, u16 length and the UTF-8 path, wrapping.
export function pushChanges(changes, volume, paths) {
  if (volume < 0) throw new Error('no such volume');
  const words = new Int32Array(changes, 0, 4), bytes = new Uint8Array(changes, HEADER), cap = bytes.length;
  for (const path of paths) {
    const p = encoder.encode(path), need = 4 + p.length;
    const w = Atomics.load(words, 0) >>> 0, r = Atomics.load(words, 1) >>> 0;
    if (p.length > 0xFFFF || cap - ((w - r) >>> 0) < need) {
      Atomics.store(words, 2, 1);               // full: the worker rescans everything
      continue;
    }
    const rec = [volume & 0xFF, volume >> 8, p.length & 0xFF, p.length >> 8, ...p];
    for (let i = 0; i < rec.length; i++) bytes[((w + i) >>> 0) % cap] = rec[i];
    Atomics.store(words, 0, (w + need) | 0);
  }
}

// ---- an in-memory volume: for tests, and the reference for the semantics ----------------

export class MemoryVolume {
  // files: { '/path': string | Uint8Array }, directories implied; or none.
  constructor(name, { readOnly = false, files = {}, firstId = 100 } = {}) {
    this.name = name;
    this.readOnly = readOnly;
    this.nextId = firstId;
    this.nodes = new Map([['/', this.#node(true)]]);
    for (const [p, data] of Object.entries(files)) {
      const parts = p.split('/').filter(Boolean);
      for (let i = 1; i < parts.length; i++) {
        const d = '/' + parts.slice(0, i).join('/');
        if (!this.nodes.has(d)) this.nodes.set(d, this.#node(true));
      }
      const n = this.#node(false);
      n.data = typeof data === 'string' ? encoder.encode(data) : data;
      this.nodes.set(p, n);
    }
  }
  #node(dir) {
    const now = BigInt(Date.now()) * 1000000n;
    return { id: this.nextId++, dir, data: new Uint8Array(0), xattrs: new Map(), atimeNs: now, mtimeNs: now, ctimeNs: now, birthtimeNs: now };
  }
  #get(p) {
    const n = this.nodes.get(p);
    if (!n) throw new VolumeError(errno.ENOENT);
    return n;
  }
  #writable() { if (this.readOnly) throw new VolumeError(errno.EROFS); }
  #parent(p) {
    const d = p.slice(0, p.lastIndexOf('/')) || '/';
    const n = this.nodes.get(d);
    if (!n) throw new VolumeError(errno.ENOENT);
    if (!n.dir) throw new VolumeError(errno.ENOTDIR);
  }
  #stat(n) {
    return { id: n.id, dir: n.dir, size: n.data.length, atimeNs: n.atimeNs, mtimeNs: n.mtimeNs, ctimeNs: n.ctimeNs, birthtimeNs: n.birthtimeNs };
  }
  #changed(n, data) {
    const now = BigInt(Date.now()) * 1000000n;
    n.ctimeNs = now;
    if (data) n.mtimeNs = now;
  }
  #move(from, to) {
    for (const [p, n] of [...this.nodes]) {
      if (p === from || p.startsWith(from + '/')) {
        this.nodes.delete(p);
        this.nodes.set(to + p.slice(from.length), n);
      }
    }
  }

  async info() { return { name: this.name, readOnly: this.readOnly, totalBytes: 1 << 30, freeBytes: 1 << 29 }; }
  async stat(p) { return this.#stat(this.#get(p)); }
  async list(dir) {
    if (!this.#get(dir).dir) throw new VolumeError(errno.ENOTDIR);
    const prefix = dir === '/' ? '/' : dir + '/';
    return [...this.nodes].filter(([p]) => p !== dir && p.startsWith(prefix) && !p.slice(prefix.length).includes('/'))
      .map(([p, n]) => ({ name: p.slice(prefix.length), ...this.#stat(n) }));
  }
  async open(p, write) {
    const n = this.#get(p);
    if (write) this.#writable();
    if (write && n.dir) throw new VolumeError(errno.EISDIR);
  }
  async read(p, offset, length) { return this.#get(p).data.slice(offset, offset + length); }
  async write(p, offset, bytes) {
    this.#writable();
    const n = this.#get(p);
    if (n.data.length < offset + bytes.length) {
      const grown = new Uint8Array(offset + bytes.length);
      grown.set(n.data);
      n.data = grown;
    }
    n.data.set(bytes, offset);
    this.#changed(n, true);
    return bytes.length;
  }
  async truncate(p, size) {
    this.#writable();
    const n = this.#get(p), d = new Uint8Array(size);
    d.set(n.data.subarray(0, size));
    n.data = d;
    this.#changed(n, true);
  }
  async setTimes(p, atimeNs, mtimeNs) {
    this.#writable();
    const n = this.#get(p);
    n.atimeNs = atimeNs;
    n.mtimeNs = mtimeNs;
    this.#changed(n, false);
  }
  async sync(p) { this.#get(p); }               // (memory: there is no disk)
  async create(p, mode) {
    this.#writable();
    this.#parent(p);
    if (this.nodes.has(p)) throw new VolumeError(errno.EEXIST);
    this.nodes.set(p, this.#node(false));
  }
  async mkdir(p, mode) {
    this.#writable();
    this.#parent(p);
    if (this.nodes.has(p)) throw new VolumeError(errno.EEXIST);
    this.nodes.set(p, this.#node(true));
  }
  async remove(p) {
    this.#writable();
    if (p === '/') throw new VolumeError(errno.EPERM);
    if (this.#get(p).dir) throw new VolumeError(errno.EPERM);
    this.nodes.delete(p);
  }
  async rmdir(p) {
    this.#writable();
    if (p === '/') throw new VolumeError(errno.EPERM);
    if (!this.#get(p).dir) throw new VolumeError(errno.ENOTDIR);
    if ((await this.list(p)).length) throw new VolumeError(errno.ENOTEMPTY);
    this.nodes.delete(p);
  }
  async rename(from, to) {
    this.#writable();
    if (from === '/' || to === '/' || to.startsWith(from + '/')) throw new VolumeError(errno.EINVAL);
    const n = this.#get(from);
    this.#parent(to);
    const old = this.nodes.get(to);
    if (old && old.dir !== n.dir) throw new VolumeError(old.dir ? errno.EISDIR : errno.ENOTDIR);
    if (old && old.dir && (await this.list(to)).length) throw new VolumeError(errno.ENOTEMPTY);
    if (old) this.nodes.delete(to);
    this.#move(from, to);
    if (old && !old.dir) n.id = old.id;         // a safe save: the destination keeps its identity
  }
  async exchange(a, b) {
    this.#writable();
    const x = this.#get(a), y = this.#get(b);
    if (x.dir || y.dir) throw new VolumeError(errno.EINVAL);
    [x.data, y.data] = [y.data, x.data];
    [x.xattrs, y.xattrs] = [y.xattrs, x.xattrs];
    [x.mtimeNs, y.mtimeNs] = [y.mtimeNs, x.mtimeNs];
    this.#changed(x, false);
    this.#changed(y, false);
  }
  async getxattr(p, name) {
    const v = this.#get(p).xattrs.get(name);
    if (!v) throw new VolumeError(errno.ENOATTR);
    return v;
  }
  async setxattr(p, name, bytes) {
    this.#writable();
    const n = this.#get(p);
    n.xattrs.set(name, bytes.slice());
    this.#changed(n, false);
  }
  async listxattr(p) { return [...this.#get(p).xattrs.keys()]; }
  async removexattr(p, name) {
    this.#writable();
    if (!this.#get(p).xattrs.delete(name)) throw new VolumeError(errno.ENOATTR);
  }
  async pathOf(id) {
    for (const [p, n] of this.nodes) if (BigInt(n.id) === BigInt(id)) return p;
    throw new VolumeError(errno.ENOENT);
  }

  // A change someone other than the guest makes (tests): writes `data`
  // at `path`, making the file and its directories as needed. The page then
  // calls the channel's notify.
  outsideWrite(path, data) {
    const parts = path.split('/').filter(Boolean);
    for (let i = 1; i < parts.length; i++) {
      const d = '/' + parts.slice(0, i).join('/');
      if (!this.nodes.has(d)) this.nodes.set(d, this.#node(true));
    }
    let n = this.nodes.get(path);
    if (!n) this.nodes.set(path, n = this.#node(false));
    n.data = typeof data === 'string' ? encoder.encode(data) : data;
    this.#changed(n, true);
  }

  // The tree as plain data: { path: { id, dir, size, text?, xattrs: [names] } }.
  snapshot() {
    const out = {};
    for (const [p, n] of this.nodes) {
      out[p] = { id: n.id, dir: n.dir, size: n.data.length, xattrs: [...n.xattrs.keys()] };
      if (!n.dir && n.data.length < 65536) out[p].text = new TextDecoder().decode(n.data);
    }
    return out;
  }
}
