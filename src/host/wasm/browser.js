// Browser host of the wasm32 launcher: the part linked into
// launcher/champagne-browser.mjs. The launcher runs in a worker and blocks
// it until the guest exits, so everything it needs asynchronously is
// prepared before main. Module.champagne is the worker's configuration
// (tools/browser/worker.js documents it) plus post(message), which sends
// the worker's messages. Nothing here knows about a page.
//
// The launcher is run with --root /guest --overlay /overlay; /out is in
// memory and its files come back with the exit message.
var champagneHost = Module.champagne;

// Volumes the page supplies (docs/volumes.md): config.volumes is
// { names: [...], port: MessagePort, buffer: SharedArrayBuffer, changes:
// SharedArrayBuffer (the ring of changes the page pushes) }. A call
// posts { type: 'volume', volume, request, data } on the port and sleeps
// on the buffer's first word until the page has written the reply:
// word 1 the result, word 2 the reply's length, its bytes from offset 16.
// The worker reads no message meanwhile, so the reply can only come
// through the buffer.
if (champagneHost && champagneHost.volumes) (function(cfg) {
  var words = new Int32Array(cfg.buffer, 0, 4), bytes = new Uint8Array(cfg.buffer, 16), last = new Uint8Array(0);
  Module.champagneVolumes = {
    count: function() { return cfg.names.length; },
    capacity: function() { return bytes.length; },
    reply: function() { return last; },
    call: function(index, request, data) {
      Atomics.store(words, 0, 0);
      cfg.port.postMessage({ type: 'volume', volume: cfg.names[index], request: request, data: data }, data ? [data.buffer] : []);
      var deadline = performance.now() + (cfg.timeoutMs || 120000);
      while (Atomics.load(words, 0) === 0) {
        if (Atomics.wait(words, 0, 0, 1000) === 'timed-out' && performance.now() > deadline) {
          last = new Uint8Array(0);
          return -60;                                   // ETIMEDOUT: the page never answered
        }
      }
      last = bytes.slice(0, Math.min(words[2], bytes.length));
      return words[1];
    },
    // The guest looks at these directories: a hint for the page (no reply).
    watch: function(index, dirs) {
      cfg.port.postMessage({ type: 'volume-watch', volume: cfg.names[index], dirs: dirs });
    },
    // Paths the page pushed for volume `index` since the last call.
    changes: function(index) {
      drain();
      var p = pending[index] || [];
      pending[index] = [];
      return p;
    },
  };
  // The page pushes changes into a ring of its own (volume-host.mjs's
  // notify): words [write, read, lost], records from offset 16 of
  // u16 volume, u16 length, the UTF-8 path, wrapping around.
  var pending = [], ring = cfg.changes ? new Int32Array(cfg.changes, 0, 4) : null;
  var ringBytes = cfg.changes ? new Uint8Array(cfg.changes, 16) : null, decoder = new TextDecoder();
  function drain() {
    if (!ring) return;
    if (Atomics.exchange(ring, 2, 0)) {         // the ring overflowed: everything may have changed
      for (var v = 0; v < cfg.names.length; v++) (pending[v] = pending[v] || []).push('/');
    }
    var w = Atomics.load(ring, 0) >>> 0, r = ring[1] >>> 0, cap = ringBytes.length;
    var byte = function(i) { return ringBytes[(i >>> 0) % cap]; };
    while (r !== w) {
      var vol = byte(r) | byte(r + 1) << 8, len = byte(r + 2) | byte(r + 3) << 8, b = new Uint8Array(len);
      for (var i = 0; i < len; i++) b[i] = byte(r + 4 + i);
      (pending[vol] = pending[vol] || []).push(decoder.decode(b));
      r = (r + 4 + len) >>> 0;
    }
    Atomics.store(ring, 1, r | 0);
  }
})(champagneHost.volumes);

// One file whose contents are fetched in ranges, synchronously (a worker may),
// with the most recently used megabytes kept.
function champagneRangeFile(directory, name, url, size) {
  var BLOCK = 1 << 20, KEEP = 64, blocks = new Map(), fetched = { requests: 0, bytes: 0 };
  function range(start, end) {
    var xhr = new XMLHttpRequest();
    xhr.open('GET', url, false);
    xhr.responseType = 'arraybuffer';
    xhr.setRequestHeader('Range', 'bytes=' + start + '-' + end);
    xhr.send();
    if (xhr.status !== 206) throw new FS.ErrnoError(29);       // EIO: the server must honour ranges
    fetched.requests++;
    fetched.bytes += end - start + 1;
    return new Uint8Array(xhr.response);
  }
  function block(n) {
    var data = blocks.get(n);
    if (data) {
      blocks.delete(n);         // to the young end
    } else {
      data = range(n * BLOCK, Math.min(size, (n + 1) * BLOCK) - 1);
      if (blocks.size >= KEEP) blocks.delete(blocks.keys().next().value);
    }
    blocks.set(n, data);
    return data;
  }
  var node = FS.createFile(directory, name, {}, true, false);
  Object.defineProperty(node, 'usedBytes', { get: function() { return size; } });
  node.stream_ops = Object.assign({}, node.stream_ops, {
    read: function(stream, buffer, offset, length, position) {
      if (position >= size) return 0;
      length = Math.min(length, size - position);
      if (length >= 4 * BLOCK) {        // a library being mapped: not worth caching
        buffer.set(range(position, position + length - 1), offset);
        return length;
      }
      for (var done = 0; done < length;) {
        var at = position + done, data = block(Math.floor(at / BLOCK)), from = at % BLOCK;
        var n = Math.min(length - done, data.length - from);
        buffer.set(data.subarray(from, from + n), offset + done);
        done += n;
      }
      return length;
    },
    write: function() { throw new FS.ErrnoError(69); },         // EROFS
  });
  return fetched;
}

// A root image packed in pieces (tools/browser/pack-image.mjs): a 64-byte
// header ("CHPIECE1", u32 piece size, u32 piece count, u64 image size), then
// a table of (u64 offset, u32 length) per piece, then each piece as a zlib
// stream. A piece is fetched (with its neighbours that are missing too) when
// first read, and kept in the origin-private file system under `cache`, so
// later runs, and runs offline, read it locally. Without that file system (or
// when another tab holds the cache) pieces are kept in memory only.
async function champagnePieceImage(url, cache) {
  var head = new DataView(await (await fetch(url, { headers: { Range: 'bytes=0-63' } })).arrayBuffer());
  var magic = String.fromCharCode.apply(null, new Uint8Array(head.buffer, 0, 8));
  if (magic !== 'CHPIECE1') throw new Error('root: not a piece image');
  var pieceSize = head.getUint32(8, true), count = head.getUint32(12, true), size = Number(head.getBigUint64(16, true));
  if (pieceSize < 4096 || pieceSize > (16 << 20) || count !== Math.ceil(size / pieceSize)) throw new Error('root: damaged piece image header');
  var tableBytes = new Uint8Array(await (await fetch(url, { headers: { Range: 'bytes=64-' + (64 + count * 12 - 1) } })).arrayBuffer());
  var table = new DataView(tableBytes.buffer);
  function where(k) { return Number(table.getBigUint64(k * 12, true)); }
  function clen(k) { return table.getUint32(k * 12 + 8, true); }
  function plen(k) { return Math.min(pieceSize, size - k * pieceSize); }
  // The inflate buffer at its largest now: growing wasm memory while the
  // guest reads would detach the view of it the file system handed us.
  var largest = 0;
  for (var c = 0; c < count; c++) largest = Math.max(largest, clen(c));
  if (largest > 2 * pieceSize + 4096 || !_champagne_piece_buffer(largest, pieceSize)) throw new Error('root: damaged piece table');

  // The local store: `data` holds pieces appended as they arrive, `index` the
  // data offset + 1 of each piece (0: not here).
  var data = null, index = null, offsets = new Float64Array(count), dataEnd = 0, unflushed = 0;
  if (cache && self.navigator && navigator.storage && navigator.storage.getDirectory) {
    try {
      var dir = await (await navigator.storage.getDirectory()).getDirectoryHandle(cache, { create: true });
      data = await (await dir.getFileHandle('data', { create: true })).createSyncAccessHandle();
      index = await (await dir.getFileHandle('index', { create: true })).createSyncAccessHandle();
      if (index.getSize() === count * 8) index.read(new Uint8Array(offsets.buffer), { at: 0 });
      else { index.truncate(0); index.write(new Uint8Array(offsets.buffer), { at: 0 }); }
      dataEnd = data.getSize();
      for (var i = 0; i < count; i++) if (offsets[i] - 1 + plen(i) > dataEnd) offsets[i] = 0;   // torn writes
    } catch (e) {
      if (data) data.close();
      if (index) index.close();
      data = index = null;
      champagneHost.post({ type: 'stderr', text: 'champagne host: root pieces kept in memory (' + e + ')' });
    }
  }
  var memory = new Map(), KEEP = data ? 32 : 4096;      // pieces in memory: a cache, or the whole store
  var stats = { requests: 0, bytes: 0, pieces: 0, local: 0, size: size, pieceSize: pieceSize, count: count };

  function inflate(compressed, k) {
    var n = plen(k), at = _champagne_piece_buffer(compressed.length, n) >>> 0;
    if (!at) throw new Error('root: piece ' + k + ' is damaged');
    HEAPU8.set(compressed, at);
    if (_champagne_piece_inflate(compressed.length, n) !== 0) throw new Error('root: piece ' + k + ' is damaged');
    return HEAPU8.slice(at + compressed.length, at + compressed.length + n);
  }
  function remember(k, bytes) {
    if (memory.size >= KEEP) memory.delete(memory.keys().next().value);
    memory.set(k, bytes);
  }
  function store(k, bytes) {
    stats.pieces++;
    if (data && !offsets[k]) {
      data.write(bytes, { at: dataEnd });
      offsets[k] = dataEnd + 1;
      dataEnd += bytes.length;
      index.write(new Uint8Array(offsets.buffer, k * 8, 8), { at: k * 8 });
      if (++unflushed >= 64) flush();
    }
    remember(k, bytes);
  }
  function flush() {
    if (!data || !unflushed) return;
    data.flush();
    index.flush();
    unflushed = 0;
  }
  // Fetches pieces first..last (all missing) in one request.
  function fetchSync(first, last) {
    var from = where(first), to = where(last) + clen(last) - 1;
    var xhr = new XMLHttpRequest();
    xhr.open('GET', url, false);
    xhr.responseType = 'arraybuffer';
    xhr.setRequestHeader('Range', 'bytes=' + from + '-' + to);
    xhr.send();
    if (xhr.status !== 206) throw new FS.ErrnoError(29);       // EIO: the server must honour ranges
    stats.requests++;
    stats.bytes += to - from + 1;
    var all = new Uint8Array(xhr.response);
    for (var k = first; k <= last; k++) store(k, inflate(all.subarray(where(k) - from, where(k) - from + clen(k)), k));
  }
  var touched = new Set();
  function piece(k) {
    touched.add(k);
    var bytes = memory.get(k);
    if (bytes) {
      memory.delete(k);
      memory.set(k, bytes);
      return bytes;
    }
    if (offsets[k]) {
      bytes = new Uint8Array(plen(k));
      data.read(bytes, { at: offsets[k] - 1 });
      stats.local++;
      remember(k, bytes);
      return bytes;
    }
    fetchSync(k, k);
    return memory.get(k);
  }
  // Fetches the missing pieces of first..last, each run of them in one request.
  function fill(first, last) {
    for (var k = first; k <= last; k++) {
      if (offsets[k] || memory.has(k)) continue;
      var end = k;
      while (end < last && end - k < 63 && !offsets[end + 1] && !memory.has(end + 1)) end++;
      fetchSync(k, end);
      k = end;
    }
  }
  return {
    size: size,
    stats: stats,
    flush: flush,
    have: function(k) { return !!offsets[k] || memory.has(k); },
    // The pieces this run read, in order: a prefetch list for the next.
    touched: function() { return Array.from(touched).sort(function(a, b) { return a - b; }); },
    // Reads into buffer[offset..]; returns the number of bytes read.
    read: function(buffer, offset, length, position) {
      if (position >= size) return 0;
      length = Math.min(length, size - position);
      var first = Math.floor(position / pieceSize), last = Math.floor((position + length - 1) / pieceSize);
      if (last > first) fill(first, last);
      for (var done = 0; done < length;) {
        var at = position + done, k = Math.floor(at / pieceSize), bytes = piece(k), from = at - k * pieceSize;
        if (!buffer.byteLength && buffer.buffer !== HEAP8.buffer) buffer = HEAP8;       // memory grew: the new view
        var n = Math.min(length - done, bytes.length - from);
        buffer.set(bytes.subarray(from, from + n), offset + done);
        done += n;
      }
      return length;
    },
    // Fetches the listed pieces (all of them when `list` is null) that are not
    // here yet, several requests at a time; progress(done, total) after each.
    prefetch: async function(list, progress) {
      var want = [];
      for (var k = 0; k < count; k++) if ((!list || list.has(k)) && !offsets[k] && !memory.has(k)) want.push(k);
      var runs = [];
      for (var i = 0; i < want.length;) {
        var j = i;
        while (j + 1 < want.length && want[j + 1] === want[j] + 1 && j - i < 63) j++;
        runs.push([want[i], want[j]]);
        i = j + 1;
      }
      var done = 0, next = 0;
      async function lane() {
        while (next < runs.length) {
          var run = runs[next++], from = where(run[0]), to = where(run[1]) + clen(run[1]) - 1;
          var response = await fetch(url, { headers: { Range: 'bytes=' + from + '-' + to } });
          if (response.status !== 206) throw new Error('root: HTTP ' + response.status);
          var all = new Uint8Array(await response.arrayBuffer());
          stats.requests++;
          stats.bytes += all.length;
          for (var k = run[0]; k <= run[1]; k++) store(k, inflate(all.subarray(where(k) - from, where(k) - from + clen(k)), k));
          done += run[1] - run[0] + 1;
          if (progress) progress(done, want.length);
        }
      }
      await Promise.all([lane(), lane(), lane(), lane(), lane(), lane()]);
      flush();
      return want.length;
    },
    close: function() {
      flush();
      if (data) { data.close(); index.close(); }
    },
  };
}

// A read-only file in the guest file system backed by a piece image.
function champagnePieceFile(directory, name, image) {
  var node = FS.createFile(directory, name, {}, true, false);
  Object.defineProperty(node, 'usedBytes', { get: function() { return image.size; } });
  node.stream_ops = Object.assign({}, node.stream_ops, {
    read: function(stream, buffer, offset, length, position) { return image.read(buffer, offset, length, position); },
    write: function() { throw new FS.ErrnoError(69); },         // EROFS
  });
}

// The overlay's changes, for an embedder that keeps them itself (persist:
// 'embedder'). The worker can't run asynchronous storage while the guest
// runs, so the overlay is in memory and every couple of seconds (and at exit)
// what changed in it since is posted as { type: 'overlay', changes }: each
// change { path, kind: 'file' | 'dir' | 'link' | 'delete', mode, mtime, data
// (a Uint8Array, files), target (links) }, parents before children,
// deletions last. Paths are relative to the overlay, with a leading '/'. The
// same list, given back as config.overlay, restores it before the guest runs.
var champagneOverlay = (function() {
  var known = new Map(), lastScan = 0;
  function key(node) { return node.mode + ':' + node.mtime + ':' + node.ctime + ':' + (FS.isFile(node.mode) ? node.usedBytes : ''); }
  function walk(path, node, seen, changes) {
    for (var name in node.contents) {
      var child = node.contents[name], at = path + '/' + name, k = key(child);
      seen.add(at);
      if (known.get(at) !== k) {
        known.set(at, k);
        var change = { path: at, mode: child.mode & 4095, mtime: child.mtime };
        if (FS.isDir(child.mode)) change.kind = 'dir';
        else if (FS.isLink(child.mode)) { change.kind = 'link'; change.target = child.link; }
        else { change.kind = 'file'; change.data = FS.readFile('/overlay' + at); }
        changes.push(change);
      }
      if (FS.isDir(child.mode)) walk(at, child, seen, changes);
    }
  }
  return {
    restore: function(changes) {
      changes.forEach(function(c) {
        var path = '/overlay' + c.path;
        if (c.kind === 'delete') { try { FS.isDir(FS.stat(path).mode) ? FS.rmdir(path) : FS.unlink(path); } catch (e) {} return; }
        if (c.kind === 'dir') { FS.mkdirTree(path); }
        else if (c.kind === 'link') { try { FS.unlink(path); } catch (e) {} FS.symlink(c.target, path); return; }
        else FS.writeFile(path, c.data);
        FS.chmod(path, c.mode);
        FS.utime(path, c.mtime, c.mtime);
      });
    },
    // What changed since the last scan (the first scan only learns the state).
    scan: function(report) {
      var changes = [], seen = new Set();
      walk('', FS.lookupPath('/overlay').node, seen, changes);
      known.forEach(function(_, path) {
        if (!seen.has(path)) { known.delete(path); changes.push({ path: path, kind: 'delete' }); }
      });
      return report ? changes : [];
    },
    // Posts the changes, at most every `ms` milliseconds (always with ms 0).
    tick: function(ms) {
      var now = performance.now();
      if (now - lastScan < ms) return;
      lastScan = now;
      var changes = this.scan(true);
      if (!changes.length) return;
      changes.sort(function(a, b) { return (a.kind === 'delete') - (b.kind === 'delete'); });
      var transfer = [];
      changes.forEach(function(c) { if (c.data) transfer.push(c.data.buffer); });
      champagneHost.post({ type: 'overlay', changes: changes }, transfer);
    },
  };
})();

// The display (display.cpp): config.display is { port, input, width, height }.
// Window updates go to `port` (or with post() when there is none) as
//   { type: 'window', id, x, y, width, height, level, visible, alpha, restack,
//     shadow: { std, density, dx, dy }, frame?: { width, height, rowbytes,
//     alpha, pixels } }
//   { type: 'close', id }
// in guest display coordinates (top-left origin); pixels are big-endian ARGB
// words, alpha-premultiplied when frame.alpha (display-painter.mjs draws them).
// `input` is the SharedArrayBuffer of an input ring (input-ring.mjs).
var champagneDisplay = (function() {
  var cfg = champagneHost && champagneHost.display, words = null, records = null, capacity = 0;
  if (cfg && cfg.input) {
    words = new Int32Array(cfg.input, 0, 16);
    capacity = words[3];
    records = new Float64Array(cfg.input, 64, capacity * 8);
  }
  function send(message, transfer) {
    if (cfg.port) cfg.port.postMessage(message, transfer || []);
    else champagneHost.post(message, transfer);
  }
  return {
    present: function() { return !!cfg; },
    width: function() { return cfg.width | 0; },
    height: function() { return cfg.height | 0; },
    update: function(id, x, y, width, height, level, visible, alpha, restack, sstd, sdensity, sdx, sdy,
                      frame, length, rowbytes, fwidth, fheight, falpha, minimized) {
      var message = { type: 'window', id: id >>> 0, x: x, y: y, width: width, height: height, level: level,
        visible: !!visible, minimized: !!minimized, alpha: alpha, restack: restack, shadow: { std: sstd, density: sdensity, dx: sdx, dy: sdy } };
      length >>>= 0;
      if (!length) return send(message);
      frame >>>= 0;
      var pixels = HEAPU8.slice(frame, frame + length).buffer;
      message.frame = { width: fwidth, height: fheight, rowbytes: rowbytes >>> 0, alpha: !!falpha, pixels: pixels };
      send(message, [pixels]);
    },
    close: function(id) { send({ type: 'close', id: id >>> 0 }); },
    // On the kernel's thread, often: input records, and the overlay's changes.
    take: function(out, max) {
      if (champagneHost.persist === 'embedder') champagneOverlay.tick(2000);
      if (!words) return 0;
      Atomics.store(words, 0, 0);                               // the idle wait sleeps again
      var head = Atomics.load(words, 1), tail = words[2], n = Math.min(head - tail, max);
      out >>>= 0;
      for (var i = 0; i < n; i++) {
        var slot = ((tail + i) % capacity) * 8;
        HEAPF64.set(records.subarray(slot, slot + 8), out / 8 + i * 8);
      }
      Atomics.store(words, 2, tail + n);
      return n;
    },
  };
})();

// The tier's store (Module.tierStore in tci-wasm.inc.c): packs are .wasm
// resources compiled by streaming before the guest starts, so that the
// browser's code cache keeps their optimized code; new packs are saved
// when the worker gets its event loop back, at exit.
function champagneStore(prefix, inCache) {
  var saving = [];
  function name(bytes) {
    var a = 0x811c9dc5, b = 0x01000193;
    for (var i = 0; i < bytes.length; i++) {
      a = Math.imul(a ^ bytes[i], 0x01000193);
      b = Math.imul(b + bytes[i], 0x85ebca6b) ^ (b >>> 13);
    }
    return ('0000000' + (a >>> 0).toString(16)).slice(-8) + ('0000000' + (b >>> 0).toString(16)).slice(-8) +
      bytes.length.toString(16);
  }
  return {
    build: null,
    packs: [],
    cached: 0,
    saved: 0,
    open: function(build) {
      if (build !== this.build) {
        this.build = build;
        this.packs = [];
      }
      return this.packs.length;
    },
    index: function(i) { return this.packs[i].index; },
    module: function(i, bytes) {
      if (this.packs[i].bytes !== bytes) throw new Error('pack ' + this.packs[i].name + ' does not match its index');
      return this.packs[i].module;
    },
    put: function(wasm, index) {
      var url = prefix + this.build + '/' + name(wasm), self = this;
      var save = function(suffix, body, type) {
        if (!inCache) return fetch(url + suffix, { method: 'PUT', body: body });
        return caches.open('champagne-tier').then(function(cache) {
          return cache.put(url + suffix, new Response(body, { headers: { 'Content-Type': type, 'Content-Length': String(body.length) } }));
        });
      };
      // The index last: it is what the next run lists.
      saving.push(save('.wasm', wasm, 'application/wasm').then(function() {
        return save('.idx', index, 'application/octet-stream');
      }).then(function() { self.saved++; }));
    },
    saved_all: function() { return Promise.all(saving); },
    preload: async function(build) {
      this.open(build);
      var names;
      if (inCache) {
        var keys = await (await caches.open('champagne-tier')).keys();
        names = keys.map(function(request) { return new URL(request.url).pathname.split('/').pop(); });
      } else {
        var listing = await fetch(prefix + build + '/?list');
        names = listing.ok ? await listing.json() : [];
      }
      names = names.filter(function(n) { return n.endsWith('.idx'); }).sort();
      this.packs = await Promise.all(names.map(async function(file) {
        var url = prefix + build + '/' + file.slice(0, -4);
        var index = new Uint8Array(await (await fetch(url + '.idx')).arrayBuffer());
        var response = await fetch(url + '.wasm');
        var bytes = Number(response.headers.get('Content-Length'));
        return { name: file.slice(0, -4), index: index, bytes: bytes, module: await WebAssembly.compileStreaming(response) };
      }));
    },
  };
}

// An overlay bundle: [[path, mode, mtime ms, contents | {link} | null for a directory], ...],
// parents first. Contents are base64 in a bundle file (tools/browser/bundle.mjs) and bytes
// in IndexedDB.
function champagneUnbundle(entries, under) {
  entries.forEach(function(entry) {
    var path = under + entry[0], data = entry[3];
    if (data === null) {
      FS.mkdirTree(path);
    } else if (typeof data === 'object' && typeof data.link === 'string') {
      FS.symlink(data.link, path);
      return;
    } else {
      if (typeof data === 'string') {
        var text = atob(data);
        data = new Uint8Array(text.length);
        for (var i = 0; i < text.length; i++) data[i] = text.charCodeAt(i);
      }
      FS.writeFile(path, data);
    }
    FS.chmod(path, entry[1]);
    FS.utime(path, entry[2], entry[2]);
  });
}

// The directories, files and links under a directory, as a bundle. Sockets and pipes the guest
// left behind are not kept.
function champagneBundle(under) {
  var entries = [];
  (function walk(at) {
    FS.readdir(under + at).sort().forEach(function(name) {
      if (name === '.' || name === '..') return;
      var path = at + '/' + name, stat = FS.lstat(under + path), entry = [path, stat.mode & 4095, stat.mtime.getTime()];
      if (FS.isLink(stat.mode)) entries.push(entry.concat([{ link: FS.readlink(under + path) }]));
      else if (FS.isDir(stat.mode)) { entries.push(entry.concat([null])); walk(path); }
      else if (FS.isFile(stat.mode)) entries.push(entry.concat([FS.readFile(under + path)]));
    });
  })('');
  return entries;
}

// One value in IndexedDB: the overlay between runs.
function champagneKept(write, value) {
  return new Promise(function(resolve, reject) {
    var open = indexedDB.open('champagne', 1);
    open.onupgradeneeded = function() { open.result.createObjectStore('kept'); };
    open.onerror = function() { reject(open.error); };
    open.onsuccess = function() {
      var transaction = open.result.transaction('kept', write ? 'readwrite' : 'readonly'), store = transaction.objectStore('kept');
      var request = write ? store.put(value, 'overlay') : store.get('overlay');
      transaction.oncomplete = function() { open.result.close(); resolve(request.result); };
      transaction.onerror = transaction.onabort = function() { reject(transaction.error); };
    };
  });
}

function champagneError(e) {
  return e && (e.stack || e.message || (e.errno !== undefined ? 'errno ' + e.errno : JSON.stringify(e))) || String(e);
}

if (champagneHost) {
  var champagneLine = function(type) {
    return function(text) {
      if (type === 'stderr' && text.startsWith('METRIC ')) {
        var label = text.split(' ')[1];
        performance.mark('champagne-' + label);
        champagneHost.post({ type: 'mark', label: label, at: performance.now() });
      }
      champagneHost.post({ type: type, text: text });
    };
  };
  Module.print = champagneLine('stdout');
  Module.printErr = champagneLine('stderr');
  if (champagneHost.store) Module.tierStore = champagneStore(champagneHost.store, champagneHost.storeCache);
  // Fetch the root's pieces for offline use, then stop (preRun posts the exit).
  if (champagneHost.prefetchOnly) Module.noInitialRun = true;

  Module.preRun = [function() {
    if (!self.crossOriginIsolated) throw new Error('the page must be cross-origin isolated (COOP and COEP)');
    Object.assign(ENV, champagneHost.env || {});
    FS.mkdir('/out');
    FS.mkdir('/guest.d');
    FS.mkdir('/overlay');
    addRunDependency('champagne-host');
    if (champagneHost.display && champagneHost.display.input) {
      // Input wakes the kernel's idle wait (host::poll's Atomics.wait).
      Module.champagneIdleWord = new Int32Array(champagneHost.display.input, 0, 1);
    }
    (async function() {
      if (champagneHost.rootFormat === 'pieces') {
        var image = await champagnePieceImage(champagneHost.root, champagneHost.rootCache || null);
        Module.champagneRoot = image.stats;
        Module.champagneImage = image;
        champagnePieceFile('/guest.d', 'root.img', image);
        if (champagneHost.prefetch !== undefined) {
          var want = champagneHost.prefetch === null ? null : new Set(champagneHost.prefetch);
          var fetched = await image.prefetch(want, function(done, total) {
            champagneHost.post({ type: 'progress', done: done, total: total });
          });
          champagneHost.post({ type: 'mark', label: 'prefetched', at: performance.now(), pieces: fetched });
        }
        if (champagneHost.prefetchOnly) {
          image.close();
          champagneHost.post({ type: 'exit', status: 0, files: {}, at: performance.now(), root: image.stats });
          return;
        }
      } else {
        var head = await fetch(champagneHost.root, { method: 'HEAD' });
        if (!head.ok) throw new Error('root image: HTTP ' + head.status);
        Module.champagneRoot = champagneRangeFile('/guest.d', 'root.img', champagneHost.root, Number(head.headers.get('Content-Length')));
      }
      FS.symlink('/guest.d/root.img', '/guest');
      if (champagneHost.persist === 'embedder') {
        // The embedder keeps the overlay: what it gives back is not a change; a seed is.
        if (champagneHost.overlay && champagneHost.overlay.length) {
          champagneOverlay.restore(champagneHost.overlay);
          champagneOverlay.scan(false);
        } else if (champagneHost.seed) {
          champagneUnbundle(await (await fetch(champagneHost.seed)).json(), '/overlay');
        }
      } else {
        var kept = champagneHost.persist ? await champagneKept(false) : null;
        if (kept) champagneUnbundle(kept, '/overlay');
        else if (champagneHost.seed) champagneUnbundle(await (await fetch(champagneHost.seed)).json(), '/overlay');
      }
      if (Module.tierStore) await Module.tierStore.preload(UTF8ToString(_uc_tci_wasm_build() >>> 0));
      champagneHost.post({ type: 'mark', label: 'ready', at: performance.now() });
    })().then(function() { removeRunDependency('champagne-host'); }, function(e) {
      champagneHost.post({ type: 'stderr', text: 'champagne host: ' + champagneError(e) });
      champagneHost.post({ type: 'exit', status: 127, files: {} });
    });
  }];

  // After main: the worker has its event loop back.
  Module.onExit = function(status) {
    if (champagneHost.persist === 'embedder') champagneOverlay.tick(0);
    if (Module.champagneImage) {
      Module.champagneImage.close();
      Module.champagneRoot = Object.assign({ touched: Module.champagneImage.touched() }, Module.champagneImage.stats);
    }
    var files = {};
    FS.readdir('/out').forEach(function(name) {
      if (name !== '.' && name !== '..') files[name] = FS.readFile('/out/' + name);
    });
    var store = Module.tierStore;
    var last = [store ? store.saved_all() : null];
    if (champagneHost.persist === true) last.push(champagneKept(true, champagneBundle('/overlay')));
    Promise.all(last).catch(function(e) { champagneHost.post({ type: 'stderr', text: 'champagne host: ' + champagneError(e) }); }).then(function() {
      champagneHost.post({ type: 'exit', status: status, files: files, at: performance.now(), root: Module.champagneRoot,
        store: store ? { packs: store.packs.length, saved: store.saved } : null });
    });
  };
}
