// Draws the browser display's windows (display.cpp, browser.js) into
// OffscreenCanvases. An embedder's painter worker imports it, passes it every
// message of the display port, and attaches one canvas per window it shows;
// the main thread never touches the pixels.
//
//   const painter = createPainter({ window: (w) => self.postMessage(w), drawn: (id) => ... });
//   port.onmessage = (event) => painter.message(event.data);
//   painter.attach(id, offscreenCanvas);       // a canvas transferred from the page
//
// Options (all optional):
//   window(info)  each window update without its pixels: { id, x, y, width,
//                 height, level, visible, minimized, alpha, restack, shadow,
//                 framed }
//                 (framed: it carried a frame), so the embedder can place it
//   close(id)     the window is gone
//   drawn(id, width, height)
//                 a frame reached the window's canvas (the canvas's own size)
// Frames are drawn once per task at most: a backlog keeps only the latest.

export function createPainter(options = {}) {
  const windows = new Map();        // id -> { canvas, context, frame }
  let scheduled = false;

  function entry(id) {
    let w = windows.get(id);
    if (!w) windows.set(id, (w = { canvas: null, context: null, frame: null, image: null }));
    return w;
  }
  function draw(id, w) {
    const f = w.frame;
    w.frame = null;
    if (w.canvas.width !== f.width) w.canvas.width = f.width;
    if (w.canvas.height !== f.height) w.canvas.height = f.height;
    if (!w.image || w.image.width !== f.width || w.image.height !== f.height) {
      w.image = new ImageData(f.width, f.height);
    }
    convert(f, w.image.data);
    w.context.putImageData(w.image, 0, 0);
    if (options.drawn) options.drawn(id, f.width, f.height);
  }
  function flush() {
    scheduled = false;
    for (const [id, w] of windows) if (w.frame && w.context) draw(id, w);
  }
  function schedule() {
    if (scheduled) return;
    scheduled = true;
    setTimeout(flush, 0);
  }
  return {
    message(m) {
      if (m.type === 'close') {
        windows.delete(m.id);
        if (options.close) options.close(m.id);
        return;
      }
      if (m.type !== 'window') return;
      const { frame, ...info } = m;
      info.framed = !!frame;
      if (options.window) options.window(info);
      if (!frame) return;
      const w = entry(m.id);
      w.frame = frame;
      if (w.context) schedule();
    },
    attach(id, canvas) {
      const w = entry(id);
      w.canvas = canvas;
      w.context = canvas.getContext('2d', { alpha: true });
      if (w.frame) schedule();
    },
    detach(id) {
      const w = windows.get(id);
      if (w) w.canvas = w.context = null;
    },
  };
}

// Big-endian ARGB words (premultiplied when frame.alpha) to straight RGBA.
export function convert(frame, out) {
  const { width, height, rowbytes, alpha } = frame;
  const src = new Uint32Array(frame.pixels, 0, (rowbytes >> 2) * height);
  const dst = new Uint32Array(out.buffer, out.byteOffset, width * height);
  const stride = rowbytes >> 2;
  for (let y = 0; y < height; y++) {
    let s = y * stride, d = y * width;
    for (let x = 0; x < width; x++, s++, d++) {
      // bytes A R G B, read little-endian: A | R<<8 | G<<16 | B<<24; RGBA is R | G<<8 | B<<16 | A<<24
      const v = src[s];
      dst[d] = (v >>> 8) | (alpha ? v << 24 : 0xff000000);
    }
  }
  if (!alpha) return;
  const bytes = out;
  for (let i = 3; i < bytes.length; i += 4) {
    const a = bytes[i];
    if (a === 255 || a === 0) continue;
    const k = 255 / a;
    bytes[i - 3] = Math.min(255, bytes[i - 3] * k + 0.5);
    bytes[i - 2] = Math.min(255, bytes[i - 2] * k + 0.5);
    bytes[i - 1] = Math.min(255, bytes[i - 1] * k + 0.5);
  }
}
