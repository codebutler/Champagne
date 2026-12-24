# Volumes

An embedder can show the guest its own files as a disk: one volume per file
tree, at `/Volumes/<name>`, next to the 10.6 system and its overlay. The
Finder, the Open and Save panels and every Unix call see it as a separate
HFS+ disk. The embedder decides what may be written: it answers `EROFS` or
`EACCES` for anything it refuses.

![TextEdit's Open panel with a volume named Work under Devices](volumes/open-panel.png)

The embedder supplies the files through a **volume**: `host::Volume` in
[host.h](../src/host/host.h) for a native embedder, or a JavaScript object
on the page for the browser host ([below](#the-browser-host)). Two come with
Champagne:

* **A host directory**, natively and under Node: `--volume NAME=DIR[:ro]`
  (`:ro` locks it), or `host::directory_volume`.
* **An in-memory tree** on a page: `MemoryVolume` in
  [volume-host.mjs](../src/host/wasm/volume-host.mjs), for tests and as the
  reference for what a volume must do.

## What a volume does

Paths are the volume's own: `/` is its root and `/Letters/Draft.rtf` a file
in it. Each call returns 0 (or a count) or a negative Darwin errno.

| Call | What it does |
| --- | --- |
| `info` | The disk's name; read-only (shown as locked); total and free bytes, if known |
| `stat` | File id, mode (`S_IFREG` or `S_IFDIR` and permissions), BSD flags, size, and access, modification, change and creation times in nanoseconds, each its own (the guest sees all four, to the nanosecond, in `stat`, `getattrlist` and the Finder) |
| `list` | A directory's entries, each with its `stat` |
| `open` | The guest opens an existing file, for reading or writing: the volume may refuse with `EROFS` or `EACCES`. Nothing is held open |
| `read`, `write` | A range of a file |
| `truncate`, `set_times` | |
| `sync` | (Optional.) The guest's `fsync`, `fdatasync` or `fcntl(F_FULLFSYNC)` of a file, or `msync` of a shared mapping of it: answer once all that was written to it is safe on the disk, or with the error, which the guest gets. A volume without it answers at once |
| `create`, `mkdir` | A new empty file (`EEXIST` if the name is taken), a new directory |
| `remove`, `rmdir` | A file, an empty directory |
| `rename` | In one step. Over an existing file, the file at the destination **keeps the replaced file's id** |
| `exchange` | Swaps the contents (data and extended attributes) of two files in one step; each keeps its id |
| `getxattr`, `setxattr`, `listxattr`, `removexattr` | Extended attributes, including `com.apple.FinderInfo` and `com.apple.ResourceFork`; `ENOATTR` when absent |
| `path_of` | The path of the file with a given id, wherever it is now |
| `watch` | (Optional.) The directories the guest is looking at now: a hint |
| `changes` | (Optional.) The paths of entries someone other than the guest created, removed or changed since the last call |

**File ids** must be stable. A file keeps its id across renames and edits,
whether the guest makes them or someone else does, and across sessions. No
other file gets the id while this one exists. Carbon's FSRefs, aliases and
`/.vol/<fsid>/<id>` paths name files by id, so they survive a file being
moved outside the guest only if its id does.

The rules for `rename` and `exchange` make **saving keep a document's
identity**. Under Champagne, 10.6's TextEdit saves an open document by
writing a copy to `.TemporaryItems/folders.501/TemporaryItems` at the top
of the same disk, then renaming the copy over the original; it doesn't use
`exchangedata`, though the volume advertises it. A plain rename would give
the saved file the copy's id. Here it keeps the original's, so a reference
to the document still finds it after a save. `exchangedata`
(`FSExchangeObjects`) is one `exchange` call.

So the guest writes into the embedder's tree: documents, and also
`.TemporaryItems` (left behind, as macOS leaves it on other disks) and
`.Trashes/501` (the Open and Save panels make it when they show the disk).

Calls come from the kernel's thread, one at a time.

## What the kernel adds

* **Names compare ignoring case and keep their spelling**, as on HFS+, even
  when the volume's own storage is case-sensitive. A lookup that exists as
  given costs one `stat`. A name in another case costs a `list` of each
  directory down to it. The same rules hold on the 10.6 system and the
  overlay.
* **Ids fit the guest's 32 bits.** The volume's root is id 2, as on HFS+.
  Ids from 16 up to `0xFFFF0000` are used as they are. Others are given one
  from the top of the range for the session, so they are stable only within
  it. Volumes should keep to that range: inode numbers usually do.
* **Each volume is its own file system**, with its own `st_dev` and fsid
  (`0x0E000003` for the first, then up). It shows in `statfs`, `getfsstat`,
  `df` and `getattrlist`'s volume attributes, with its name, mount point,
  size and `MNT_RDONLY` when locked. `rename`, `link` and `exchangedata`
  between file systems answer `EXDEV`. A volume holds files and folders, not
  symbolic or hard links. Files on it belong to the login user, as on an
  external disk set to ignore ownership; `chmod` and `chown` are accepted
  and not kept.
* **Fewer calls.** A volume's answers are reused for up to a second. A
  lookup, a `stat` and a `getattrlist` of the same file cost one call. A
  directory listing serves the `stat` of every entry, for `getdirentries`
  and `getdirentriesattr`. Any change the guest makes on the volume drops
  them. Changes made by others show within a second.
* **Open files follow renames.** A descriptor names a file by its path, and
  the kernel updates that path when the guest renames the file or a
  directory above it. A file renamed by someone else while open reads as
  missing until reopened.

## Changes made by others

A volume tells the guest what others changed, and the guest hears of it as
it hears of its own changes ([fsevents.md](fsevents.md)): `kqueue` vnode
events, and FSEvents streams such as those of the Open and Save panels and
the Finder.

* **Polled on the kernel's thread.** Twice a second the kernel calls
  `changes()` and gets the paths of entries others created, removed or
  changed. `/` means the volume can't tell which: rescan it. A volume with
  its own watcher queues what it hears until then, so a volume never calls
  into the kernel from another thread.
* **Each path is reported as an outside change.** The kernel drops the
  volume's cached answers, then sends the path through the same channel as
  the guest's own changes. It is reported as created if the kernel hadn't
  seen it, changed if it had, and removed if it is gone, with the id the
  kernel last saw.
* **Watch hints.** When the set changes, `watch(dirs)` gives the volume
  the directories the guest is looking at: those it listed in the last
  minute, and those holding files it watches with `kqueue`. A volume
  that watches everything can ignore this.

The host-directory volume compares the watched directories' listings at
each `changes()` call (names, inodes, modes, sizes, modification times).
Changes the guest made through the volume update what it compares with, so
they aren't reported back. This works the same on every host, Node
included: a Node watcher's callbacks couldn't run while the launcher blocks
its thread. A directory nobody is looking at costs nothing, and the guest
hears of a change in one it shows within about half a second.

In the browser, a page pushes changes with its channel's
`notify(volume, paths)` ([below](#the-browser-host)).

![The Open panel showing a file the page wrote and pushed while it was open](volumes/pushed-change.png)

## The host-directory volume

`host::directory_volume(name, dir, read_only, state)` works over the host
layer's file calls, so it runs the same on macOS, Linux, Windows and Node.

* **File ids** are the host's inode numbers. Under Node they come from
  Node's own `stat`, not Emscripten's node numbers.
  * A rename over a file, or an exchange, swaps the two inodes' ids. The
    swaps form a permutation, so no two files ever share an id, even when
    the host reuses a freed inode.
  * The swaps are kept in `state`; the launcher uses
    `<overlay>/.champagne-meta.volume-<name>`. Without that file, ids fall
    back to plain inode numbers.
  * `ls -i` on the host therefore shows the guest's id for a file only until
    the guest first saves it.
* **Exchange** is one step: `renamex_np(RENAME_SWAP)` on macOS and
  `renameat2(RENAME_EXCHANGE)` on Linux. On a file system without it, it is
  three renames.
* **Several mounts in one tree.** The directory may have other disks mounted
  in it, or other directories of the same disk (bind mounts, as a sandbox
  makes them). The host doesn't rename between two mounts, not even on one disk
  (`EXDEV`), but the guest sees a single disk. TextEdit would be unable to save,
  as its `.TemporaryItems` is at the top. So what it moves is copied:
  * The copy is made beside its destination (`.champagne-copy-…`), with
    attributes, mode and times, synced, and renamed into place. Only then does
    the original go. Until the rename, whatever fails (a full disk, say) leaves
    both files as they were, and the guest gets the error.
  * An exchange copies both files first, and then puts the copies in place.
  * On a disk without extended attributes a file loses those, as one written
    there would. One with a resource fork is refused (`ENOTSUP`).
  * A directory is copied with everything in it, symbolic links too, before the
    copy gets its name. The original goes only if it is still what was
    copied. If someone else changed it meanwhile, the guest gets `EBUSY`, or
    both are there. What is in it keeps its ids. This takes as long as the
    copy does, and the guest waits. One that holds a mount, a device or a
    socket is refused (`EXDEV`), as between two disks.
  * A crash can leave a copy. It is never the only one while it is named
    `.champagne-copy-<time>-<n>`: the guest isn't shown it, and it is removed
    once it is a day old, when the guest lists the directory. In an exchange a
    copy is the only one for a moment. It is `.champagne-exchange-…` then,
    which is shown and never removed.
  * Two disks may use the same inode number. A file that isn't on the disk of
    the top gets an id made of its inode number and the path its disk begins at.
* **Extended attributes** are the host's. On a host without them, such as
  Node's file systems or a Linux file system without user attributes, they
  go in AppleDouble files (`._name`) beside each file. The layout is
  macOS's: header, Finder info entry with an `ATTR` block, then the resource
  fork. It was compared byte for byte with one `ditto --sequesterRsrc`
  wrote. The volume doesn't list those files.
* **Symbolic links** in the directory are neither followed nor listed.
  Every directory on a path is checked to be a real one (each check is
  trusted for a second), and files are opened with `O_NOFOLLOW`, so the
  guest reaches nothing outside the tree.
* **Descriptors.** The volume keeps up to eight host descriptors open
  between reads and writes. One is dropped when the guest renames or
  removes its file, or when a `stat` finds the file replaced by another
  inode.
* **Times** are the host's, all four to the nanosecond where the host
  keeps them. A host without creation times (some Linux file systems)
  gets its change time as the creation time. Under Node, times the guest
  sets keep only milliseconds: Node's `utimes` takes seconds as a double.
* **Modes.** New files are created owner-writable whatever mode the guest
  asks (a guest may create a file with mode 0 and write it).
* **`path_of`** checks the last path it saw the inode at, then searches the
  tree breadth first, up to 200,000 entries.

## The browser host

A page shows its files to the guest by implementing one async object per
volume and handing the worker a channel to them:

```js
import { createVolumeChannel, MemoryVolume } from './volume-host.mjs';

const { config, transfer } = createVolumeChannel({ Work: myVolume });
worker.postMessage({ ...launcherConfig, volumes: config }, transfer);
```

`myVolume` has async methods named as in the table above (`setTimes`,
`pathOf` in JavaScript case). When something else changes the page's
files, it calls the channel's `notify('Work', ['/Letters/Draft.rtf'])`. An
optional `watch(dirs)` method hears which directories the guest is looking
at. It returns plain values: a stat is
`{ id, dir, size, mtimeNs, ... }` (numbers or BigInts, or `*Ms` in
milliseconds), and file data is a `Uint8Array`. To refuse a call, throw
`new VolumeError(errno.EROFS)` (Darwin numbers, exported). The page may take
as long as it needs, such as for OPFS, IndexedDB or the network, but it must
answer. [volume-host.mjs](../src/host/wasm/volume-host.mjs) documents every
method, and `MemoryVolume` implements them all.

### The wire format

The guest's calls are synchronous; the page's are not. The launcher runs
in a worker that it blocks from start to exit ([browser.md](browser.md)), so
the worker can't receive a message while it waits. Every call therefore
crosses as one request message and one reply in shared memory.

* **Channel.** A `MessagePort` and a `SharedArrayBuffer` of 16 bytes plus
  the largest reply (1 MiB by default). The worker's configuration carries
  them as `volumes: { names, port, buffer }`.
* **Request.** The worker sets word 0 of the buffer (an `Int32Array`) to 0.
  Then it posts `{ type: 'volume', volume, request, data }` on the port, and
  sleeps with `Atomics.wait` until word 0 changes.
  * `request` is a plain object: `{ op, path, ... }`.
  * `data` is a `Uint8Array` (transferred) for `write` and `setxattr`, else
    `null`.
* **Reply.** The page writes the result to word 1 (≥ 0, or a negative
  errno) and the reply's length to word 2. It puts the reply's bytes at
  offset 16, then stores 1 in word 0 and calls `Atomics.notify`.
  * If the page hasn't answered after two minutes, the call fails with
    `ETIMEDOUT`.

Numbers that may exceed 2^53 (offsets, sizes, times, ids) travel in
requests as decimal strings, and in replies as 64-bit little-endian words. A
stat record is 56 bytes:

| Offset | Field |
| --- | --- |
| 0 | id, u64 |
| 8 | mode, u32 |
| 12 | flags, u32 |
| 16 | size, i64 |
| 24, 32, 40, 48 | access, modification, change and creation times, i64 nanoseconds since 1970 |

| `op` | Request fields | Result | Reply |
| --- | --- | --- | --- |
| `info` | | 0 | JSON `{ name, readOnly, totalBytes, freeBytes, syncs }` |
| `stat` | `path` | 0 | a stat record |
| `list` | `path`, `start` | entries in this reply | u32 1 if more follow, then per entry: u16 name length, the UTF-8 name, a stat record. Repeated with `start` advanced until no more follow |
| `open` | `path`, `write` | 0 | |
| `read` | `path`, `offset`, `length` (≤ the reply size) | bytes read | the bytes |
| `write` | `path`, `offset`; data | bytes written | |
| `truncate` | `path`, `size` | 0 | |
| `setTimes` | `path`, `atime`, `mtime` | 0 | |
| `sync` | `path` | 0 | (sent only when `info` said `syncs`: the page's volume has the method) |
| `create`, `mkdir` | `path`, `mode` | 0 | |
| `remove`, `rmdir` | `path` | 0 | |
| `rename`, `exchange` | `path`, `to` | 0 | |
| `getxattr` | `path`, `name`, `offset` | the value's whole length | the value from `offset`, as much as fits (asked again until all is read) |
| `setxattr` | `path`, `name`; data | 0 | |
| `listxattr` | `path` | 0 | names, each followed by a NUL |
| `removexattr` | `path`, `name` | 0 | |
| `pathOf` | `id` | 0 | the path, UTF-8 |

**Changes the page pushes** travel the other way without a round trip, in
a second `SharedArrayBuffer` (`volumes.changes` in the configuration, 64
KiB by default):

* **Ring.** Words 0, 1 and 2 are the write offset, the read offset and a
  "lost" flag. Records start at byte 16, wrapping around: u16 volume index,
  u16 length, then the UTF-8 path.
* **Writing.** The page writes a record, then advances the write offset.
  When a record doesn't fit, it sets the lost flag instead. The worker then
  reports `/` for every volume: rescan everything.
* **Reading.** The worker drains the ring when the kernel polls, twice a
  second.
* **Watch hints** go from the worker to the page as a message on the port:
  `{ type: 'volume-watch', volume, dirs }`. There is no reply.

The worker's half is `Module.champagneVolumes` in
[browser.js](../src/host/wasm/browser.js) and `JsVolume` in
[volume.cpp](../src/host/wasm/volume.cpp). The page's half is
`serveVolumes` in volume-host.mjs.

`tools/browser/drive.mjs --volumes FILE` runs the guest with in-memory
volumes made from `FILE`. The file holds
`{ NAME: { files: { "/path": "text" }, readOnly, later: [{ after: ms, path, text }] } }`.
`later` lists files someone else writes during the run; each is pushed
with `notify`. The final trees, with their ids, are written to
`OUT/volumes.json`.
