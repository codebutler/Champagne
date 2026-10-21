# 0008: The 10.6 system as a root image

**State:** provisional.

`--root` takes either a directory or a **root image**: one read-only file
made with `champagne --pack-root DIR IMAGE`. The VFS reads the system
through a `Layer` (`src/kernel/bsd/vfs/layer.h`): `HostLayer` for a host
directory (the overlay, or a directory root), `RootImage` for an image
(`src/kernel/bsd/vfs/image/`). Kernel code no longer sees host paths for
anything below the overlay.

Why not copy the extracted system onto the host:

* **NTFS can't hold it.** 2,710 of the 10.6.7 names contain `:`, `"`, `*`
  or another character NTFS forbids; 7,305 entries are symlinks, which
  Windows only lets privileged users or developer mode create; Unix modes
  (the execute bit, `0751`, setgid directories) have nowhere to live.
* **Lookups are cheap.** The index (196,630 entries, about 20 MB) is read
  at start and searched in memory; a host directory costs a host `lstat`
  per path component, which is slow on Windows (and slower under
  antivirus scanning).
* **One file is easy to move**, and is the same on every host.

Format: a 4 KB header, 64-byte entries in breadth-first order (every
directory's children consecutive and sorted by ASCII-folded name, so
lookups binary-search and fold case like HFS+), a string pool (names and
link targets), an xattr pool, then file data aligned to 16 bytes. Hard
links share their data. No compression: the image is 5.4 GB for the
4.7 GB system, and file contents are read in place with `pread` on one
shared descriptor (a file opened from the image is a read-only window of
it, `FileDescription::base` and `size`).

Not done: Unicode normalisation in lookups (HFS+ compares decomposed
names; 55 names are not ASCII), and compression (per-chunk, if the size
matters on small disks).

The overlay stays a host directory. On Windows the host layer escapes the
characters NTFS forbids to U+F000 + byte, stores symlinks as small system
files (`!<symlink>` + target), and modes come from the metadata store,
which records them when files are created or copied up.
