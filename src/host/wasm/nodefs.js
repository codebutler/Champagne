// Node file system for the wasm32 launcher (tools/build-node-wasm.sh).
//
//   CHAMPAGNE_ROOT      host directory with the 10.6 system, mounted at /guest
//   CHAMPAGNE_OVERLAY   host overlay directory, mounted at /overlay (without
//                       it the overlay is in memory and lost at exit)
//   CHAMPAGNE_OUTPUT    host directory mounted at /out, e.g. for --screenshot
//   CHAMPAGNE_PROFILE   JSON file: linear memory at exit and every read from
//                       the root as [path, offset, bytes]
//
// Every other CHAMPAGNE_* variable is passed to the guest-side environment.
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
