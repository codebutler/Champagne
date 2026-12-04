// The guest overlay is ephemeral. An explicit output directory receives PNGs.
Module.preRun = [() => {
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
  for (const name of ['CHAMPAGNE_LOG','CHAMPAGNE_TRACE','CHAMPAGNE_INPUT','CHAMPAGNE_BUDGET','CHAMPAGNE_COUNTS','CHAMPAGNE_BLOCKS','CHAMPAGNE_FIRST_DOCUMENT','CHAMPAGNE_METRICS','CHAMPAGNE_FONT_TRACE','CHAMPAGNE_FONT_PAUSE_NTH','CHAMPAGNE_FONT_PAUSE_MS','CHAMPAGNE_PROGRESS_CLOCK']) {
    if (process.env[name]) ENV[name] = process.env[name];
  }
}];
