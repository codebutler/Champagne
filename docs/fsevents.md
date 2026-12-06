# File-system change notifications

On 10.6, applications learn about file changes in two ways, and Champagne
answers both from one source:

* **`kqueue` vnode events** (`EVFILT_VNODE`) on an open file or directory.
* **FSEvents** (`FSEventStreamCreate` in CarbonCore). The Open and Save
  panels watch `/` this way, fontd watches the font folders, and the
  Finder watches the folders it shows. On 10.6 these streams are served by
  `fseventsd`, the `com.apple.FSEvents` Mach service. Champagne answers
  that service natively.

![TextEdit's Open panel listing a file another guest process created while it was open](fsevents/open-panel.png)

## Where changes come from

The VFS reports every change to the namespace as an `FsChange`
([vfs.h](../src/kernel/bsd/vfs/vfs.h)). Each one carries what happened
(created, removed, renamed, data, extended, attributes, link count), the
path (the old one too for a rename), whether it is a directory, and its
file system and file id when known.

* **The VFS's own calls:** create (`created`), `mkdir`, `remove`, `rename`,
  `exchangedata`, `truncate`, `utimes`, `setxattr` and `removexattr`, on the
  overlay and on volumes.
* **The file calls:** a write through a descriptor (`write`, `pwrite`,
  `writev`, `ftruncate`, `open` with `O_TRUNC`), `chmod`, `chown` and
  `link`.

Consumers register with `Vfs::watch`. With none, a change costs one check.

## kqueue

`EV_ADD` of an `EVFILT_VNODE` knote resolves its descriptor to a file
system and file id (`Vfs::watch_vnode`). Watches are by id, not path, so a
watch follows its file through renames, including a safe save on a
volume, which keeps the destination's id. A change notifies:

| On the entry | `NOTE_DELETE` (removed), `NOTE_RENAME`, `NOTE_WRITE` (data), `NOTE_EXTEND` (grew), `NOTE_ATTRIB` (mode, owner, times, extended attributes), `NOTE_LINK` (hard link) |
| --- | --- |
| On its directory (both directories for a rename) | `NOTE_WRITE` when an entry is created, removed or renamed; `NOTE_LINK` too when that entry is a directory |

`NOTE_EXTEND` needs the file's size before and after a write, which is
only read while some vnode watch exists. Fired bits accumulate until
reported; `EV_CLEAR`, `EV_ONESHOT` and `EV_DISPATCH` clear them.
`NOTE_REVOKE` never fires.

## The FSEvents service

[fsevents.cpp](../src/services/fsevents/fsevents.cpp) speaks the two MIG
interfaces of CarbonCore's FSEvents client, decoded from its
disassembly. Replies are the request's ID plus 100.

| ID | Routine | Request | Reply |
| --- | --- | --- | --- |
| 66000 | `f2d_register_rpc` | Port: the stream's callback port. Out of line: the paths' offsets (`int32`), the paths (a blob of NUL-terminated strings). Inline after NDR: `dev`, number of paths, both counts, latency (µs), create flags, `since` | Complex, one port descriptor (send right): the stream's handle |
| 66001 | `f2d_flush_rpc` | (to the handle) | NDR, return code, `uint64` current event id |
| 66002 | `f2d_get_server_uuid_rpc` | NDR, `int32` | NDR, return code, 36-byte UUID string |
| 66003 | `f2d_get_current_event_id_rpc` | | NDR, return code, `uint64` |
| 66006 | `f2d_unregister_rpc` | (to the handle) | NDR, return code |
| 66004, 66005 | per-device history (last event before a time, purge) | | `MIG_BAD_ID`: there is no history |
| 67000 | `callback_rpc`, sent to the stream's port | Out of line: path offsets (`int32`), event flags (`int32`), event ids (`uint64`), paths (blob). Inline after NDR: number of paths, the three counts, the blob's size | (none) |

How the service behaves:

* **Events name directories.** As on 10.6, each event is the directory an
  entry changed in, with a trailing `/` and flags 0. A client re-lists it.
  A rename reports both directories.
* **Coalescing.** Each stream collects changed directories under its
  paths and sends them after its latency. With `NoDefer`, the first change
  after a quiet period goes at once.
* **Paths** are resolved through the VFS when a stream registers (`/tmp`,
  any case). A stream made relative to a device gets paths relative to that
  file system's mount point.
* **Event ids** start from the clock in microseconds, so they keep growing
  across sessions. The server UUID is new each session, so a client never
  takes ids stored by an earlier session for history this one has.
* **No history.** A stream that asks for events since an earlier id gets
  `MustScanSubDirs` for each of its paths, then `HistoryDone`.
* **Streams of a client that has gone** (its port dead) are dropped.

## Not done

* **`/dev/fsevents`.** coreservicesd opens it directly; it doesn't exist,
  so coreservicesd's own watching gets nothing. The real `fseventsd` would
  read this device; Champagne doesn't run `fseventsd` (it also waits for
  DiskArbitration and keeps logs in each volume's `.fseventsd`).
* **Changes made outside the guest** to the overlay or the 10.6 system
  are not seen. Volumes report theirs ([volumes.md](volumes.md#changes-made-by-others)).
* **10.7's per-file events** (`kFSEventStreamCreateFlagFileEvents`) don't
  exist on 10.6 and aren't produced.

## Tests

* **Unit tests** at the VFS level, natively and under Node:
  `vfs_reports_guest_changes` (overlay and volume) and `vfs_vnode_watches`
  (each note, on the entry and its directory, following a rename).
* **In the guest**, with the guest's Python 2.6 (`select.kqueue`, and
  PyObjC's FSEvents): append gives `WRITE|EXTEND`, chmod `ATTRIB`, create
  and rename give `WRITE` on the directory, mkdir `WRITE|LINK`, rename
  `RENAME`, remove `DELETE`. A stream on a directory hears a file created
  in a subdirectory by another thread. Python 2.6's `kqueue.control` packs a
  change list of more than one event wrongly, so register one at a time.
* **The Open panel:** while TextEdit's panel shows Documents, another
  guest process creates a file there. The panel is sent
  `/Users/alpine/Documents/` and re-lists it (`tests/gui/run_fsevents_test.py`,
  ctest `gui_fsevents`). With `volume`, the panel shows a volume and the
  host writes a file into its directory (`gui_fsevents_volume`).
