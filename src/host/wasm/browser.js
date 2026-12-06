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

  Module.preRun = [function() {
    if (!self.crossOriginIsolated) throw new Error('the page must be cross-origin isolated (COOP and COEP)');
    Object.assign(ENV, champagneHost.env || {});
    FS.mkdir('/out');
    FS.mkdir('/guest.d');
    FS.mkdir('/overlay');
    addRunDependency('champagne-host');
    (async function() {
      var head = await fetch(champagneHost.root, { method: 'HEAD' });
      if (!head.ok) throw new Error('root image: HTTP ' + head.status);
      Module.champagneRoot = champagneRangeFile('/guest.d', 'root.img', champagneHost.root, Number(head.headers.get('Content-Length')));
      FS.symlink('/guest.d/root.img', '/guest');
      var kept = champagneHost.persist ? await champagneKept(false) : null;
      if (kept) champagneUnbundle(kept, '/overlay');
      else if (champagneHost.seed) champagneUnbundle(await (await fetch(champagneHost.seed)).json(), '/overlay');
      if (Module.tierStore) await Module.tierStore.preload(UTF8ToString(_uc_tci_wasm_build() >>> 0));
      champagneHost.post({ type: 'mark', label: 'ready', at: performance.now() });
    })().then(function() { removeRunDependency('champagne-host'); }, function(e) {
      champagneHost.post({ type: 'stderr', text: 'champagne host: ' + champagneError(e) });
      champagneHost.post({ type: 'exit', status: 127, files: {} });
    });
  }];

  // After main: the worker has its event loop back.
  Module.onExit = function(status) {
    var files = {};
    FS.readdir('/out').forEach(function(name) {
      if (name !== '.' && name !== '..') files[name] = FS.readFile('/out/' + name);
    });
    var store = Module.tierStore;
    var last = [store ? store.saved_all() : null];
    if (champagneHost.persist) last.push(champagneKept(true, champagneBundle('/overlay')));
    Promise.all(last).catch(function(e) { champagneHost.post({ type: 'stderr', text: 'champagne host: ' + champagneError(e) }); }).then(function() {
      champagneHost.post({ type: 'exit', status: status, files: files, at: performance.now(), root: Module.champagneRoot,
        store: store ? { packs: store.packs.length, saved: store.saved } : null });
    });
  };
}
