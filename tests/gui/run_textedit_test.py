#!/usr/bin/env python3
"""TextEdit end to end (milestone M4): launch, type, compare the screen
with the reference image (ignoring the blinking caret).

    run_textedit_test.py CHAMPAGNE_BINARY

Needs CHAMPAGNE_ROOT; skipped (exit 77) without it.
"""

import os
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
SKIP = 77
TEXT = 'Hello, Snow Leopard! The quick brown fox.'
CARET = '320,120,340,142'           # where the caret blinks after the text


def main(binary):
    root = os.environ.get('CHAMPAGNE_ROOT')
    if not root:
        print('CHAMPAGNE_ROOT is not set: skipping')
        return SKIP
    with tempfile.TemporaryDirectory() as d:
        shot = os.path.join(d, 'textedit.png')
        env = dict(os.environ, CHAMPAGNE_INPUT=f'type {TEXT}')
        p = subprocess.run([binary, '--root', root, '--overlay', os.path.join(d, 'overlay'), '--idle-exit', '3',
                            '--watchdog', '120', '--screenshot', shot,
                            '/Applications/TextEdit.app/Contents/MacOS/TextEdit'],
                           capture_output=True, text=True, env=env, timeout=180)
        for line in p.stderr.splitlines():
            if line.startswith('[champagne]'):
                print(line)
        if p.returncode != 0 or not os.path.exists(shot):
            print(p.stderr[-3000:])
            return 1
        r = subprocess.run([sys.executable, os.path.join(HERE, 'compare_png.py'), shot,
                            os.path.join(HERE, 'reference', 'textedit-10.6-typed.png'), '--ignore', CARET])
        return r.returncode


if __name__ == '__main__':
    sys.exit(main(sys.argv[1]))
