// Node file system for the wasm32 launcher (tools/build-node-wasm.sh).
//
//   CHAMPAGNE_ROOT      host directory with the 10.6 system, mounted at /guest,
//                       or a root image, which /guest then names
//   CHAMPAGNE_OVERLAY   host overlay directory, mounted at /overlay (without
//                       it the overlay is in memory and lost at exit)
//   CHAMPAGNE_OUTPUT    host directory mounted at /out, e.g. for --screenshot
//   --volume NAME=DIR   (a launcher option) host directory DIR is mounted at
//                       the same path
//   CHAMPAGNE_PROFILE   JSON file: linear memory at exit and every read from
//                       the root as [path, offset, bytes]
//
//   CHAMPAGNE_WASM_TIER_STORE  host directory where the WebAssembly tier keeps
//                       the code it compiles, for later launches
//                       (docs/wasm-emitter.md)
//   CHAMPAGNE_WASM_TIER_V8CACHE  path of the v8cache addon
//                       (tools/v8cache): the store's modules are
//                       then compiled before the guest starts, through V8's
//                       streaming API with the optimized code V8 serialized
//                       for them in an earlier run, as a browser's code
//                       cache does. A measurement aid. The code kept is what
//                       V8 last asked the embedder to cache; with
//                       CHAMPAGNE_WASM_TIER_V8CACHE_WHEN=exit, all of it at
//                       exit.
//
// Every other CHAMPAGNE_* variable is passed to the guest-side environment.
if (process.env.CHAMPAGNE_WASM_TIER_STORE) {
  const fs = require('fs'), path = require('path');
  const v8cache = process.env.CHAMPAGNE_WASM_TIER_V8CACHE ? require(process.env.CHAMPAGNE_WASM_TIER_V8CACHE) : null;
  // One directory per build of the tier; a pack is NAME.wasm with NAME.idx,
  // NAME a hash of the module. See Module.tierStore in tci-wasm.inc.c.
  Module.tierStore = {
    dir: null,
    packs: [],
    cached: 0,
    written: 0,
    open(build) {
      const dir = path.join(process.env.CHAMPAGNE_WASM_TIER_STORE, build);
      if (dir !== this.dir) {
        this.dir = dir;
        fs.mkdirSync(dir, { recursive: true });
        this.packs = fs.readdirSync(dir).filter((f) => f.endsWith('.idx')).sort()
          .map((f) => ({ name: f.slice(0, -4), module: null }));
      }
      return this.packs.length;
    },
    index(i) {
      return fs.readFileSync(path.join(this.dir, this.packs[i].name + '.idx'));
    },
    module(i, bytes) {
      const pack = this.packs[i];
      if (!pack.module) {
        const wire = fs.readFileSync(path.join(this.dir, pack.name + '.wasm'));
        if (wire.length !== bytes) throw new Error('pack ' + pack.name + ' does not match its index');
        pack.module = new WebAssembly.Module(wire);
      }
      return pack.module;
    },
    put(wasm, index) {
      const name = require('crypto').createHash('sha256').update(wasm).digest('hex').slice(0, 24);
      const file = path.join(this.dir, name);
      fs.writeFileSync(file + '.wasm', wasm);
      fs.writeFileSync(file + '.idx.tmp', index);
      fs.renameSync(file + '.idx.tmp', file + '.idx');      // the index last: it is what open() lists
    },
    // With the addon: compile every pack before the guest starts, as a page
    // would with compileStreaming(fetch(url)), each with V8's code for it.
    async preload(build) {
      this.open(build);
      v8cache.install();
      await Promise.all(this.packs.map(async (pack) => {
        const file = path.join(this.dir, pack.name);
        pack.url = 'file://' + file + '.wasm';
        const source = { wire: fs.readFileSync(file + '.wasm'), url: pack.url };
        if (fs.existsSync(file + '.v8')) source.cache = fs.readFileSync(file + '.v8');
        pack.module = await WebAssembly.compileStreaming(source);
        if (source.used) this.cached++;
      }));
    },
    save() {
      if (!v8cache) return;
      for (const pack of this.packs) {
        // What V8 last asked to have cached, as a browser keeps it; with =exit,
        // everything optimized by the end of the run.
        const code = pack.module && (process.env.CHAMPAGNE_WASM_TIER_V8CACHE_WHEN === 'exit'
          ? v8cache.serialize(pack.module) : pack.url && v8cache.latest(pack.url));
        if (code) {
          fs.writeFileSync(path.join(this.dir, pack.name + '.v8'), new Uint8Array(code));
          this.written += code.byteLength;
        }
      }
    },
    close() {
      this.save();
      if (v8cache && process.env.CHAMPAGNE_METRICS) {
        console.error(`TIER v8 cache: ${this.cached} of ${this.packs.length} packs loaded with cached code, ` +
          `${this.written} bytes of code written`);
      }
    },
  };
  process.on('exit', () => Module.tierStore.close());
}
Module.preRun = [() => {
  if (!process.env.CHAMPAGNE_ROOT) {
    throw new Error('set CHAMPAGNE_ROOT to the host directory holding the 10.6 system');
  }
  const root = process.env.CHAMPAGNE_ROOT;
  if (require('fs').statSync(root).isFile()) {
    // A root image: its directory is mounted, and /guest names the image.
    FS.mkdir('/guest.d');
    FS.mount(NODEFS, { root: require('path').dirname(root) }, '/guest.d');
    FS.symlink('/guest.d/' + require('path').basename(root), '/guest');
  } else {
    FS.mkdir('/guest');
    FS.mount(NODEFS, { root }, '/guest');
  }
  FS.mkdir('/overlay');
  if (process.env.CHAMPAGNE_OVERLAY) {
    FS.mount(NODEFS, { root: process.env.CHAMPAGNE_OVERLAY }, '/overlay');
  }
  if (process.env.CHAMPAGNE_OUTPUT) {
    FS.mkdir('/out');
    FS.mount(NODEFS, { root: process.env.CHAMPAGNE_OUTPUT }, '/out');
  }
  // --volume NAME=DIR[:ro]: the host directory DIR, at the same path
  const argv = process.argv;
  for (let i = 0; i + 1 < argv.length; i++) {
    if (argv[i] !== '--volume') continue;
    const dir = argv[i + 1].slice(argv[i + 1].indexOf('=') + 1).replace(/:ro$/, '');
    if (!dir.startsWith('/') || !require('fs').statSync(dir, { throwIfNoEntry: false })?.isDirectory()) continue;
    FS.mkdirTree(dir);
    FS.mount(NODEFS, { root: dir }, dir);
  }
  if (process.env.CHAMPAGNE_PROFILE) {
    const reads = [];
    const read = NODEFS.stream_ops.read;
    NODEFS.stream_ops.read = function(stream, buffer, offset, length, position) {
      const n = read.call(this, stream, buffer, offset, length, position);
      if (n > 0 && stream.path.startsWith('/guest/')) {
        reads.push([stream.path.slice(6), position, n]);
      }
      return n;
    };
    process.on('exit', () => {
      require('fs').writeFileSync(process.env.CHAMPAGNE_PROFILE,
        JSON.stringify({ linearBytes: HEAPU8.byteLength, reads }));
    });
  }
  for (const [name, value] of Object.entries(process.env)) {
    if (name.startsWith('CHAMPAGNE_')) ENV[name] = value;
  }
}];
if (process.env.CHAMPAGNE_WASM_TIER_STORE && process.env.CHAMPAGNE_WASM_TIER_V8CACHE) {
  Module.preRun.push(() => {
    addRunDependency('tier-packs');
    Module.tierStore.preload(UTF8ToString(_uc_tci_wasm_build() >>> 0))
      .catch((e) => console.error('tier store: ' + e))
      .finally(() => removeRunDependency('tier-packs'));
  });
}
