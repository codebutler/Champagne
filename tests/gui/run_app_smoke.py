#!/usr/bin/env python3
"""Smoke test: each app reaches a document-sized window and exits cleanly
when idle (no guest fault).

    run_app_smoke.py CHAMPAGNE_BINARY

Needs CHAMPAGNE_ROOT; skipped (exit 77) without it.
"""

import os
import subprocess
import sys
import tempfile

SKIP = 77
APPS = ['Stickies', 'Font Book', 'Dictionary', 'Calculator']


def main(binary):
    root = os.environ.get('CHAMPAGNE_ROOT')
    if not root:
        print('CHAMPAGNE_ROOT is not set: skipping')
        return SKIP
    failures = 0
    with tempfile.TemporaryDirectory() as d:
        for app in APPS:
            p = subprocess.run([binary, '--root', root, '--overlay', os.path.join(d, 'overlay'), '--idle-exit', '3',
                                '--watchdog', '120', f'/Applications/{app}.app/Contents/MacOS/{app}'],
                               capture_output=True, text=True, timeout=180)
            ok = p.returncode == 0 and 'first document window' in p.stderr and 'guest fault' not in p.stderr
            print(f'{"ok  " if ok else "FAIL"} {app}')
            if not ok:
                failures += 1
                print(p.stderr[-3000:])
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1]))
