#!/usr/bin/env python3
"""Minimizing and restoring a window through the Dock service: TextEdit's
yellow button, then Window > Minimize (cmd-M); each time the host asks for
the window back (as clicking its Dock tile does) and it comes back.

    run_minimize_test.py CHAMPAGNE_BINARY

Needs CHAMPAGNE_ROOT; skipped (exit 77) without it.
"""

import os
import re
import subprocess
import sys
import tempfile

SKIP = 77
# The untitled document's minimize button, in global display points (the
# window opens at the same place every time).
BUTTON = '125,58'


def main(binary):
    root = os.environ.get('CHAMPAGNE_ROOT')
    if not root:
        print('CHAMPAGNE_ROOT is not set: skipping')
        return SKIP
    script = f'gclick {BUTTON}; wait 2; restore; wait 2; chord cmd+m; wait 2; restore; wait 2'
    with tempfile.TemporaryDirectory() as d:
        env = dict(os.environ, CHAMPAGNE_INPUT=script, CHAMPAGNE_LOG='ws,dock')
        p = subprocess.run([binary, '--root', root, '--overlay', os.path.join(d, 'overlay'), '--idle-exit', '4',
                            '--watchdog', '180', '/Applications/TextEdit.app/Contents/MacOS/TextEdit'],
                           capture_output=True, text=True, timeout=300, env=env)
    log = p.stderr
    # The events that matter, in order, for the document window.
    events = re.findall(r'window (\d+):? (minimized|ordered out|ordered in|restore asked)', log)
    doc = next((w for w, e in events if e == 'minimized'), None)
    seq = [e for w, e in events if w == doc]
    want = ['minimized', 'ordered out', 'restore asked', 'ordered in'] * 2
    # Keep only the events after the window first came in.
    if 'minimized' in seq:
        seq = seq[seq.index('minimized'):]
    ok = p.returncode == 0 and doc is not None and seq == want and 'minimize failed' not in log
    print(f'{"ok  " if ok else "FAIL"} minimize and restore (window {doc}: {seq})')
    if not ok:
        print(log[-3000:])
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1]))
