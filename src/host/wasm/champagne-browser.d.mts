// Types for champagne-browser.mjs, the launcher for a module worker
// (src/host/wasm/browser.js documents every field; docs/browser.md the API).


/** One change of the overlay (persist: "embedder"); paths start with "/". */
export type OverlayChange =
  | { readonly path: string; readonly kind: "file"; readonly mode: number; readonly mtime: number; readonly data: Uint8Array }
  | { readonly path: string; readonly kind: "dir"; readonly mode: number; readonly mtime: number }
  | { readonly path: string; readonly kind: "link"; readonly mode: number; readonly mtime: number; readonly target: string }
  | { readonly path: string; readonly kind: "delete" };

export interface RootStats {
  readonly requests: number;
  readonly bytes: number;
  readonly pieces?: number;
  readonly local?: number;
  /** A piece image: every piece the run read, ascending (a prefetch list). */
  readonly touched?: readonly number[];
}

/** What the launcher posts with `post`. */
export type HostMessage =
  | { readonly type: "stdout" | "stderr"; readonly text: string }
  | { readonly type: "mark"; readonly label: string; readonly at: number; readonly pieces?: number }
  | { readonly type: "progress"; readonly done: number; readonly total: number }
  | { readonly type: "overlay"; readonly changes: readonly OverlayChange[] }
  | {
      readonly type: "exit";
      readonly status: number;
      readonly files: Record<string, Uint8Array>;
      readonly at?: number;
      readonly root?: RootStats;
    };

export interface DisplayConfig {
  /** Where window updates go (display-painter.mjs reads them). */
  readonly port?: MessagePort;
  /** An input ring's buffer (input-ring.mjs). */
  readonly input?: SharedArrayBuffer;
  /** The guest display's size in points. */
  readonly width: number;
  readonly height: number;
}

/** What the launcher accepts as `volumes` (browser.js); a VolumeChannelConfig is one. */
export interface LauncherVolumes {
  /** The volumes' names, in the order their indexes refer to. */
  readonly names: readonly string[];
  /** Where requests go (the page's serveVolumes answers). */
  readonly port: MessagePort;
  /** Replies: 16 bytes of header, then the largest reply. */
  readonly buffer: SharedArrayBuffer;
  /** The ring of changes the page pushes (notify); without it, none reach the guest. */
  readonly changes?: SharedArrayBuffer;
  /** How long a request may wait for the page before failing with ETIMEDOUT (default 120000). */
  readonly timeoutMs?: number;
}

export interface HostConfig {
  /** The root image's URL: a packed image (`champagne --pack-root`), or a piece image with rootFormat "pieces". */
  readonly root: string;
  readonly rootFormat?: "pieces";
  /** A piece image: the origin-private directory its pieces are kept in. */
  readonly rootCache?: string | null;
  /** A piece image: pieces to fetch before the guest starts (null: all of them). */
  readonly prefetch?: readonly number[] | null;
  /** Fetch the pieces (prefetch) and stop, without running the guest. */
  readonly prefetchOnly?: boolean;
  /** An overlay bundle (tools/browser/bundle.mjs) unpacked into an empty overlay. */
  readonly seed?: string | null;
  /** true: the overlay as one bundle in IndexedDB, saved at exit; "embedder": overlay messages, and `overlay` restores it. */
  readonly persist?: boolean | "embedder";
  readonly overlay?: readonly OverlayChange[];
  readonly env?: Record<string, string>;
  /** Disks the page supplies, at /Volumes/<name>: volume-host.mjs's createVolumeChannel's `config` (transfer its port). */
  readonly volumes?: LauncherVolumes;
  /** The tier's store of compiled code (a URL prefix), in Cache Storage with storeCache. */
  readonly store?: string | null;
  readonly storeCache?: boolean;
  readonly display?: DisplayConfig;
  post(message: HostMessage, transfer?: Transferable[]): void;
}

export interface LauncherOptions {
  readonly champagne: HostConfig;
  readonly arguments: readonly string[];
  locateFile?(path: string, prefix: string): string;
}

declare function createChampagne(options: LauncherOptions): Promise<unknown>;
export default createChampagne;
