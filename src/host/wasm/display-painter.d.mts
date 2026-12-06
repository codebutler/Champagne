// Types for display-painter.mjs.
export interface WindowShadow {
  readonly std: number;
  readonly density: number;
  readonly dx: number;
  readonly dy: number;
}
export interface WindowFrame {
  readonly width: number;
  readonly height: number;
  readonly rowbytes: number;
  readonly alpha: boolean;
  readonly pixels: ArrayBuffer;
}
/** A window update, in guest display points (top-left origin). */
export interface WindowInfo {
  readonly type: "window";
  readonly id: number;
  readonly x: number;
  readonly y: number;
  readonly width: number;
  readonly height: number;
  /** The guest's CGWindowLevel: 0 normal, 3 floating, 8 modal panel, 24 the menu bar, 101 pop-up menus. */
  readonly level: number;
  readonly visible: boolean;
  /** Not visible because it is minimized (in the Dock): the embedder shows it minimized, and asks for it back with the input ring's restore(id). */
  readonly minimized: boolean;
  readonly alpha: number;
  /** 1: to the front, -1: to the back, 0: unchanged. */
  readonly restack: number;
  readonly shadow: WindowShadow;
  /** Whether this update carried a frame. */
  readonly framed: boolean;
}
export type DisplayMessage =
  | (Omit<WindowInfo, "framed"> & { readonly frame?: WindowFrame })
  | { readonly type: "close"; readonly id: number };
export interface PainterOptions {
  window?(info: WindowInfo): void;
  close?(id: number): void;
  drawn?(id: number, width: number, height: number): void;
}
export interface Painter {
  message(message: DisplayMessage): void;
  attach(id: number, canvas: OffscreenCanvas): void;
  detach(id: number): void;
}
export declare function createPainter(options?: PainterOptions): Painter;
export declare function convert(frame: WindowFrame, out: Uint8ClampedArray): void;
