// Node file system for the wasm32 launcher (tools/build-node-wasm.sh).
//
//   CHAMPAGNE_ROOT      host directory with the 10.6 system, mounted at /guest
//   CHAMPAGNE_OVERLAY   host overlay directory, mounted at /overlay (without
//                       it the overlay is in memory and lost at exit)
//   CHAMPAGNE_OUTPUT    host directory mounted at /out, e.g. for --screenshot
//   CHAMPAGNE_PROFILE   JSON file: linear memory at exit and every read from
//                       the root as [path, offset, bytes]
//
//   CHAMPAGNE_WASM_TIER_STORE  host directory where the WebAssembly tier keeps
//                       the code it compiles, for later launches
//                       (docs/wasm-emitter.md). With
//                       CHAMPAGNE_WASM_TIER_V8CACHE=1 V8's optimized code for
//                       it is kept there too, the way a browser's code cache
//                       would: a measurement aid that uses V8 test natives.
//
// Every other CHAMPAGNE_* variable is passed to the guest-side environment.
if (process.env.CHAMPAGNE_WASM_TIER_STORE) {
  const fs = require('fs'), path = require('path');
  let natives = null;
  if (process.env.CHAMPAGNE_WASM_TIER_V8CACHE) {
    require('v8').setFlagsFromString('--allow-natives-syntax');
    natives = {
      serialize: new Function('module', 'return %SerializeWasmModule(module)'),
      deserialize: new Function('cache', 'wire', 'return %DeserializeWasmModule(cache, wire)'),
    };
  }
  // One directory per build of the tier; a pack is NAME.wasm with NAME.idx,
  // NAME the hash of its module. See Module.tierStore in tci-wasm.inc.c.
  Module.tierStore = {
    dir: null,
    packs: [],
    cached: 0,
    written: 0,
    open(build) {
      this.dir = path.join(process.env.CHAMPAGNE_WASM_TIER_STORE, build);
      fs.mkdirSync(this.dir, { recursive: true });
      this.packs = fs.readdirSync(this.dir).filter((f) => f.endsWith('.idx')).sort()
        .map((f) => ({ name: f.slice(0, -4), module: null }));
      return this.packs.length;
    },
    index(i) {
      return fs.readFileSync(path.join(this.dir, this.packs[i].name + '.idx'));
    },
    module(i, bytes) {
      const pack = this.packs[i];
      if (!pack.module) {
        const file = path.join(this.dir, pack.name);
        const wire = fs.readFileSync(file + '.wasm');
        if (wire.length !== bytes) throw new Error('pack ' + pack.name + ' does not match its index');
        if (natives && fs.existsSync(file + '.v8')) {
          const cache = fs.readFileSync(file + '.v8');
          pack.module = natives.deserialize(
            cache.buffer.slice(cache.byteOffset, cache.byteOffset + cache.length), wire);
          if (pack.module) this.cached++;
        }
        pack.module ||= new WebAssembly.Module(wire);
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
    // The tier dropped its functions to free memory: the modules go too.
    release() {
      this.save();
      for (const pack of this.packs) pack.module = null;
    },
    save() {
      if (!natives) return;
      for (const pack of this.packs) {
        if (!pack.module) continue;
        const cache = natives.serialize(pack.module);
        if (cache) {
          fs.writeFileSync(path.join(this.dir, pack.name + '.v8'), new Uint8Array(cache));
          this.written += cache.byteLength;
        }
      }
    },
    close() {
      this.save();
      if (natives && process.env.CHAMPAGNE_METRICS) {
        console.error(`TIER v8 cache: ${this.cached} packs loaded from it, ${this.written} bytes written`);
      }
    },
  };
  process.on('exit', () => Module.tierStore.close());
}
Module.preRun = [() => {
  if (!process.env.CHAMPAGNE_ROOT) {
    throw new Error('set CHAMPAGNE_ROOT to the host directory holding the 10.6 system');
  }
  FS.mkdir('/guest');
  FS.mount(NODEFS, { root: process.env.CHAMPAGNE_ROOT }, '/guest');
  FS.mkdir('/overlay');
  if (process.env.CHAMPAGNE_OVERLAY) {
    FS.mount(NODEFS, { root: process.env.CHAMPAGNE_OVERLAY }, '/overlay');
  }
  if (process.env.CHAMPAGNE_OUTPUT) {
    FS.mkdir('/out');
    FS.mount(NODEFS, { root: process.env.CHAMPAGNE_OUTPUT }, '/out');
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
