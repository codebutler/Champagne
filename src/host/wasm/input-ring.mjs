// The browser display's input ring (display.cpp, browser.js): an embedder
// writes host input into it from any thread, and the launcher's worker takes
// it on the kernel's thread, even while the guest is idle (pushing wakes the
// kernel's idle wait). A SharedArrayBuffer, so the page must be cross-origin
// isolated.
//
//   const ring = createInputRing();
//   worker.postMessage({ ..., display: { port, input: ring.buffer, width, height } });
//   ring.mouse(1, x, y, 1, 0);                 // a left button down at (x, y)
//
// Layout: Int32 words [0] wake (1: input waiting), [1] head (records written),
// [2] tail (records taken), [3] capacity; from byte 64, records of 8 doubles:
// [type, ...arguments]. Coordinates are in guest display points.

export const MOUSE = 1, KEY = 2, SCROLL = 3, END = 4, RESTORE = 5;

// CGEventType values for mouse(): the guest's own.
export const LEFT_DOWN = 1, LEFT_UP = 2, RIGHT_DOWN = 3, RIGHT_UP = 4, MOVED = 5, LEFT_DRAGGED = 6,
  RIGHT_DRAGGED = 7;
// CGEventFlags for flags arguments.
export const SHIFT = 0x20000, CONTROL = 0x40000, OPTION = 0x80000, COMMAND = 0x100000, CAPS_LOCK = 0x10000;

export function createInputRing(capacity = 1024) {
  const buffer = new SharedArrayBuffer(64 + capacity * 64);
  new Int32Array(buffer, 0, 16)[3] = capacity;
  return inputRing(buffer);
}

// The producer side of an existing ring's buffer.
export function inputRing(buffer) {
  const words = new Int32Array(buffer, 0, 16), capacity = words[3];
  const records = new Float64Array(buffer, 64, capacity * 8);
  let dropped = 0;
  function push(type, a = 0, b = 0, c = 0, d = 0, e = 0, f = 0, g = 0) {
    const head = Atomics.load(words, 1);
    if (head - Atomics.load(words, 2) >= capacity) {
      dropped++;                // the guest is not taking input: keep what it has
      return false;
    }
    records.set([type, a, b, c, d, e, f, g], (head % capacity) * 8);
    Atomics.store(words, 1, head + 1);
    Atomics.store(words, 0, 1);
    Atomics.notify(words, 0);
    return true;
  }
  return {
    buffer,
    get dropped() { return dropped; },
    // etype: a CGEventType (LEFT_DOWN ...); clicks: the click count.
    mouse: (etype, x, y, clicks = 0, flags = 0) => push(MOUSE, etype, x, y, clicks, flags),
    // keycode: a Mac virtual key code; ch: the character typed (0 for none).
    key: (keycode, ch, down, flags = 0) => push(KEY, keycode, ch, down ? 1 : 0, flags),
    // Deltas in lines (positive: up / left) and in pixels.
    scroll: (x, y, dy, dx, py, px, continuous = false) => push(SCROLL, x, y, dy, dx, py, px, continuous ? 1 : 0),
    // Ends the session: the launcher exits soon after (its guest programs are stopped).
    end: () => push(END),
    // A minimized window back (a window update said minimized), as its Dock tile does.
    restore: (id) => push(RESTORE, id),
  };
}
