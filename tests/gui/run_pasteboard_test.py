#!/usr/bin/env python3
"""The pasteboard and the host's clipboard (docs/pasteboard.md): TextEdit
copies what was typed, the host's text is pasted over it, and copying that
gives it back. Once the host's clipboard has no text, what the guest has from
before is not pasted either.

    run_pasteboard_test.py CHAMPAGNE_BINARY

Needs CHAMPAGNE_ROOT; skipped (exit 77) without it.
"""

import os
import subprocess
import sys
import tempfile

SKIP = 77
TYPED = 'From the guest'
GIVEN = 'Grüße aus Zürich'
# The spares of 10.6's tools start five and seven seconds after the
# application has the pasteboard.
SCRIPT = (f'type {TYPED}; chord cmd+a; chord cmd+c; wait 20; '
          f'paste {GIVEN}; wait 15; chord cmd+a; chord cmd+v; wait 2; chord cmd+a; chord cmd+c; wait 20; '
          'paste; wait 15; key 124; chord cmd+v; wait 2; type !; chord cmd+a; chord cmd+c; wait 20')


def main(binary):
    root = os.environ.get('CHAMPAGNE_ROOT')
    if not root:
        print('CHAMPAGNE_ROOT is not set: skipping')
        return SKIP
    with tempfile.TemporaryDirectory() as d:
        env = dict(os.environ, CHAMPAGNE_INPUT=SCRIPT, CHAMPAGNE_LOG='pasteboard')
        p = subprocess.run([binary, '--root', root, '--overlay', os.path.join(d, 'overlay'), '--idle-exit', '8',
                            '--watchdog', '300', '--clipboard', '/Applications/TextEdit.app/Contents/MacOS/TextEdit'],
                           capture_output=True, text=True, errors='replace', timeout=420, env=env)
    copied = [line.removeprefix('[clipboard] ') for line in p.stderr.splitlines() if line.startswith('[clipboard] ')]
    ok = p.returncode == 0 and copied == [TYPED, GIVEN, GIVEN + '!']
    print(f'{"ok  " if ok else "FAIL"} copy and paste (copied: {copied})')
    if not ok:
        print(p.stderr[-3000:])
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1]))
