#!/usr/bin/env python3
"""Scrolling and hover in Font Book, checked by self-consistency (no
reference image, so the installed fonts don't matter):

* scrolling the font list down and back up, and moving the pointer over the
  traffic lights and away again, must leave the screen pixel-identical to an
  untouched run (ScrollWindowRegion moves pixels correctly; tracking areas
  send matching entered/exited events);
* with the pointer over the traffic lights, they must look different (their
  rollover symbols draw).

    run_scroll_hover_test.py CHAMPAGNE_BINARY

Needs CHAMPAGNE_ROOT; skipped (exit 77) without it.
"""

import os
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
SKIP = 77
APP = '/Applications/Font Book.app/Contents/MacOS/Font Book'


def run(binary, root, overlay, shot, script):
    env = dict(os.environ, CHAMPAGNE_INPUT=script)
    p = subprocess.run([binary, '--root', root, '--overlay', overlay, '--idle-exit', '3', '--watchdog', '120',
                        '--screenshot', shot, APP], capture_output=True, text=True, env=env, timeout=180)
    if p.returncode != 0 or 'guest fault' in p.stderr:
        print(p.stderr[-3000:])
        return False
    return True


def same(a, b, *extra):
    return subprocess.run([sys.executable, os.path.join(HERE, 'compare_png.py'), a, b, *extra]).returncode == 0


def main(binary):
    root = os.environ.get('CHAMPAGNE_ROOT')
    if not root:
        print('CHAMPAGNE_ROOT is not set: skipping')
        return SKIP
    with tempfile.TemporaryDirectory() as d:
        overlay = os.path.join(d, 'overlay')
        shots = {k: os.path.join(d, k + '.png') for k in ('still', 'roundtrip', 'hover')}
        ok = run(binary, root, overlay, shots['still'], 'wait 1; move 300,300; wait 1')
        ok &= run(binary, root, overlay, shots['roundtrip'],
                  # wheel steps are exact (dragging the scroller rounds, so it doesn't return exactly)
                  'wait 1; wheel 260,250,-3; wheel 260,250,-3; wheel 260,250,6; move 30,12; move 300,300; wait 1')
        ok &= run(binary, root, overlay, shots['hover'], 'wait 1; move 30,12; wait 1')
        if not ok:
            return 1
        print('round trip vs untouched:')
        if not same(shots['roundtrip'], shots['still']):
            return 1
        print('hover vs untouched (must differ):')
        if same(shots['hover'], shots['still']):
            print('FAIL: the traffic lights did not change under the pointer')
            return 1
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1]))
