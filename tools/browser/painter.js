// The painter worker of display.html: draws the launcher's windows into the
// canvases the page transfers, and tells the page where each window is.
import { createPainter } from '/launcher/display-painter.mjs';

let painter;
self.onmessage = ({ data }) => {
  if (data.type === 'port') {
    painter = createPainter({
      window: (info) => self.postMessage({ type: 'window', info }),
      close: (id) => self.postMessage({ type: 'close', id }),
      drawn: (id, width, height) => self.postMessage({ type: 'drawn', id, width, height }),
    });
    data.port.onmessage = (event) => painter.message(event.data);
  } else if (data.type === 'attach') {
    painter.attach(data.id, data.canvas);
  } else if (data.type === 'detach') {
    painter.detach(data.id);
  }
};
