// Types for volume-host.mjs: a page's volumes in the browser host
// (docs/volumes.md, "The browser host"). MemoryVolume is the reference for
// what every method must do.

/** An id or a time: either, as the volume prefers. Ids above 2^53 need BigInt. */
export type Int64 = number | bigint;

/** Darwin errno values a volume throws (as `new VolumeError(errno.X)`). */
export declare const errno: {
  readonly EPERM: 1; readonly ENOENT: 2; readonly EIO: 5; readonly EACCES: 13; readonly EEXIST: 17;
  readonly EXDEV: 18; readonly ENOTDIR: 20; readonly EISDIR: 21; readonly EINVAL: 22; readonly ENOSPC: 28;
  readonly EROFS: 30; readonly ENAMETOOLONG: 63; readonly ENOTEMPTY: 66; readonly ENOTSUP: 45; readonly ENOATTR: 93;
};

/** Thrown by a volume to answer a call with an error; any thrown object with a positive `errno` does too. */
export declare class VolumeError extends Error {
  constructor(errno: number, message?: string);
  readonly errno: number;
}

/**
 * A file's or directory's metadata. Times are nanoseconds since 1970
 * (`*Ns`) or milliseconds (`*Ms`, may be fractional); an absent time is the
 * modification time.
 */
export interface Stat {
  /** Stable: kept across renames and edits, by the guest or anyone else, and across sessions. */
  readonly id: Int64;
  /** A directory (when `mode` is absent: 0o040755, else 0o100644). */
  readonly dir?: boolean;
  /** Darwin mode: S_IFREG (0o100000) or S_IFDIR (0o040000) | permission bits. */
  readonly mode?: number;
  /** BSD file flags (UF_HIDDEN, ...). */
  readonly flags?: number;
  /** Bytes (0 for a directory). */
  readonly size?: Int64;
  readonly atimeNs?: Int64; readonly mtimeNs?: Int64; readonly ctimeNs?: Int64; readonly birthtimeNs?: Int64;
  readonly atimeMs?: number; readonly mtimeMs?: number; readonly ctimeMs?: number; readonly birthtimeMs?: number;
}

/** A directory entry: its name (no "/") and its metadata. */
export interface Entry extends Stat {
  readonly name: string;
}

export interface VolumeInfo {
  /** The disk's name: the guest sees /Volumes/<name>. */
  readonly name: string;
  /** Shown as a locked disk (writes still reach the volume, which should refuse them with EROFS). */
  readonly readOnly?: boolean;
  /** 0 or absent: unknown. */
  readonly totalBytes?: number;
  readonly freeBytes?: number;
}

/**
 * What a page implements for each volume. Paths are the volume's: "/" its
 * root, "/a/b" (canonical: no "." or "..", no trailing "/"). Methods may
 * take as long as they need; each call is answered before the next.
 * Refuse with VolumeError (EROFS, EACCES, ENOENT, ...).
 */
export interface Volume {
  info(): Promise<VolumeInfo> | VolumeInfo;
  stat(path: string): Promise<Stat> | Stat;
  /** A directory's entries, without "." and "..". */
  list(dir: string): Promise<readonly Entry[]> | readonly Entry[];
  /** Optional: the guest opens an existing file (for writing when `write`); throw EROFS or EACCES to refuse. */
  open?(path: string, write: boolean): Promise<void> | void;
  /** Up to `length` bytes from `offset` (fewer at the end of the file). */
  read(path: string, offset: number, length: number): Promise<Uint8Array> | Uint8Array;
  /** Returns the bytes written (default: all of them). */
  write(path: string, offset: number, bytes: Uint8Array): Promise<number | void> | number | void;
  truncate(path: string, size: number): Promise<void> | void;
  setTimes(path: string, atimeNs: bigint, mtimeNs: bigint): Promise<void> | void;
  /**
   * Optional: the guest's fsync. Return once all that was written to the file is
   * safe on the disk; throw (ENOSPC, EIO, ...) if it can't be, and the guest gets
   * that error. Without this method the guest's fsync answers at once.
   */
  sync?(path: string): Promise<void> | void;
  /** A new empty file: EEXIST if the name is taken. */
  create(path: string, mode: number): Promise<void> | void;
  mkdir(path: string, mode: number): Promise<void> | void;
  /** A file (EPERM for a directory). */
  remove(path: string): Promise<void> | void;
  /** An empty directory (ENOTEMPTY otherwise). */
  rmdir(path: string): Promise<void> | void;
  /** In one step. Over an existing file, the file at `to` keeps that file's id (a safe save). */
  rename(from: string, to: string): Promise<void> | void;
  /** Swaps two files' contents (data and extended attributes) in one step; each keeps its id. */
  exchange(a: string, b: string): Promise<void> | void;
  /** ENOATTR when absent. com.apple.FinderInfo (32 bytes) and com.apple.ResourceFork included. */
  getxattr(path: string, name: string): Promise<Uint8Array> | Uint8Array;
  setxattr(path: string, name: string, value: Uint8Array): Promise<void> | void;
  listxattr(path: string): Promise<readonly string[]> | readonly string[];
  removexattr(path: string, name: string): Promise<void> | void;
  /** The path of the file with this id, wherever it is now (ENOENT if none). */
  pathOf(id: bigint): Promise<string> | string;
  /** Optional: the directories the guest is looking at now (a hint; no answer). */
  watch?(dirs: readonly string[]): Promise<void> | void;
}

/** What the launcher's configuration takes as `volumes` (champagne-browser.d.mts, worker.js). */
export interface VolumeChannelConfig {
  readonly names: readonly string[];
  readonly port: MessagePort;
  /** Replies: 16 bytes of header, then the largest reply. */
  readonly buffer: SharedArrayBuffer;
  /** The ring of changes the page pushes (notify). */
  readonly changes: SharedArrayBuffer;
  /** How long a request may wait for the page before failing with ETIMEDOUT (default 120000; set it here by hand). */
  readonly timeoutMs?: number;
}

export interface VolumeChannel {
  /** Give to the worker as `volumes`, transferring `transfer`. */
  readonly config: VolumeChannelConfig;
  readonly transfer: readonly Transferable[];
  /** Requests answered so far, by volume and operation (`stat`, `read`, ...). */
  readonly counts: Record<string, Record<string, number>>;
  /**
   * Changes made other than by the guest: the paths of entries created,
   * removed or changed ("/" when unknown). The guest hears of them within
   * about half a second.
   */
  notify(volume: string, paths: readonly string[]): void;
}

/** A channel serving `volumes` ({ name: volume }), for the worker's configuration. */
export declare function createVolumeChannel(
  volumes: Record<string, Volume>,
  options?: { readonly replyBytes?: number; readonly changeBytes?: number },
): VolumeChannel;

/** Answers the worker's requests arriving on `port` (a channel made by hand). */
export declare function serveVolumes(
  port: MessagePort,
  buffer: SharedArrayBuffer,
  volumes: Record<string, Volume>,
): { readonly counts: Record<string, Record<string, number>> };

/** Pushes changes into a channel's ring by hand (`volume`: its index in `names`). */
export declare function pushChanges(changes: SharedArrayBuffer, volume: number, paths: readonly string[]): void;

/** One node of MemoryVolume.snapshot(). */
export interface SnapshotNode {
  readonly id: number;
  readonly dir: boolean;
  readonly size: number;
  /** Extended attribute names. */
  readonly xattrs: readonly string[];
  /** A file under 64 KiB, as UTF-8. */
  readonly text?: string;
}

/**
 * An in-memory volume: for tests, and the reference for the semantics every
 * volume must have (docs/volumes.md). Case-sensitive (the guest folds case
 * itself); ids never reused; rename over a file keeps the destination's id;
 * exchange swaps data, attributes and modification time; every change sets
 * the change time, and data changes the modification time.
 */
export declare class MemoryVolume implements Volume {
  /** files: { "/path": text or bytes }, their directories implied. */
  constructor(name: string, options?: {
    readonly readOnly?: boolean;
    readonly files?: Record<string, string | Uint8Array>;
    readonly firstId?: number;
  });
  readonly name: string;
  readonly readOnly: boolean;
  info(): Promise<VolumeInfo>;
  stat(path: string): Promise<Stat>;
  list(dir: string): Promise<Entry[]>;
  open(path: string, write: boolean): Promise<void>;
  read(path: string, offset: number, length: number): Promise<Uint8Array>;
  write(path: string, offset: number, bytes: Uint8Array): Promise<number>;
  truncate(path: string, size: number): Promise<void>;
  setTimes(path: string, atimeNs: bigint, mtimeNs: bigint): Promise<void>;
  sync(path: string): Promise<void>;
  create(path: string, mode: number): Promise<void>;
  mkdir(path: string, mode: number): Promise<void>;
  remove(path: string): Promise<void>;
  rmdir(path: string): Promise<void>;
  rename(from: string, to: string): Promise<void>;
  exchange(a: string, b: string): Promise<void>;
  getxattr(path: string, name: string): Promise<Uint8Array>;
  setxattr(path: string, name: string, value: Uint8Array): Promise<void>;
  listxattr(path: string): Promise<string[]>;
  removexattr(path: string, name: string): Promise<void>;
  pathOf(id: bigint): Promise<string>;
  /** A change someone other than the guest makes (tests): writes `data` at `path`, making directories as needed. Then call notify. */
  outsideWrite(path: string, data: string | Uint8Array): void;
  /** The tree as plain data, by path. */
  snapshot(): Record<string, SnapshotNode>;
}
