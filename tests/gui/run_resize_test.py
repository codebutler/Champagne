#!/usr/bin/env python3
"""Resizing keeps window contents (TextEdit). Growing the window must leave
its top-left part (traffic lights, the Styles and alignment controls, the
start of the ruler) exactly as in an untouched window: AppKit doesn't redraw
it, so the server must keep it. Before the fix, adding an alpha plane
mid-resize threw the backing's pixels away and that part came out blank.

    run_resize_test.py CHAMPAGNE_BINARY

Needs CHAMPAGNE_ROOT; skipped (exit 77) without it.
"""

import os
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
SKIP = 77
APP = '/Applications/TextEdit.app/Contents/MacOS/TextEdit'
# the window is at (90,47); skip its rounded corner (the alpha plane added
# by the resize changes how its transparent pixels composite) and the caret
KEPT = '96,50,300,112'


def run(binary, root, overlay, shot, script):
    env = dict(os.environ, CHAMPAGNE_INPUT=script)
    p = subprocess.run([binary, '--root', root, '--overlay', overlay, '--idle-exit', '3', '--watchdog', '120',
                        '--screenshot', shot, APP], capture_output=True, text=True, env=env, timeout=180)
    if p.returncode != 0 or 'guest fault' in p.stderr:
        print(p.stderr[-3000:])
        return False
    return True


def main(binary):
    root = os.environ.get('CHAMPAGNE_ROOT')
    if not root:
        print('CHAMPAGNE_ROOT is not set: skipping')
        return SKIP
    with tempfile.TemporaryDirectory() as d:
        overlay = os.path.join(d, 'overlay')
        still, resized = os.path.join(d, 'still.png'), os.path.join(d, 'resized.png')
        if not run(binary, root, overlay, still, 'wait 3'):
            return 1
        if not run(binary, root, overlay, resized, 'wait 1; drag 470,437,620,537; wait 1'):
            return 1
        return subprocess.run([sys.executable, os.path.join(HERE, 'compare_png.py'), resized, still,
                               '--only', KEPT]).returncode


if __name__ == '__main__':
    sys.exit(main(sys.argv[1]))
