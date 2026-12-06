// Types for input-ring.mjs.
export declare const MOUSE: 1, KEY: 2, SCROLL: 3, END: 4, RESTORE: 5;
export declare const LEFT_DOWN: 1, LEFT_UP: 2, RIGHT_DOWN: 3, RIGHT_UP: 4, MOVED: 5, LEFT_DRAGGED: 6, RIGHT_DRAGGED: 7;
export declare const SHIFT: 0x20000, CONTROL: 0x40000, OPTION: 0x80000, COMMAND: 0x100000, CAPS_LOCK: 0x10000;
export interface InputRing {
  readonly buffer: SharedArrayBuffer;
  /** Records the ring had no room for. */
  readonly dropped: number;
  mouse(etype: number, x: number, y: number, clicks?: number, flags?: number): boolean;
  key(keycode: number, ch: number, down: boolean, flags?: number): boolean;
  scroll(x: number, y: number, dy: number, dx: number, py: number, px: number, continuous?: boolean): boolean;
  end(): boolean;
  /** Asks for a minimized window back (its update said minimized), as its Dock tile does. */
  restore(id: number): boolean;
}
export declare function createInputRing(capacity?: number): InputRing;
export declare function inputRing(buffer: SharedArrayBuffer): InputRing;
