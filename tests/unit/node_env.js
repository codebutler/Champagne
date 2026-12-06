// Under Node: show CHAMPAGNE_ROOT (a directory, or the directory of a root
// image) at the same path, so the tests that need the 10.6 system run.
Module.preRun = [() => {
  const root = process.env.CHAMPAGNE_ROOT;
  if (!root) return;
  const dir = require('fs').statSync(root).isDirectory() ? root : require('path').dirname(root);
  FS.mkdirTree(dir);
  FS.mount(NODEFS, { root: dir }, dir);
  ENV.CHAMPAGNE_ROOT = root;
}];
