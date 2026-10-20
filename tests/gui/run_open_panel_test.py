#!/usr/bin/env python3
"""Preview's File > Open... shows the open panel. The panel registers for
system power notifications through IOKit (IORegisterForSystemPower); without
an IOKit registry that returned no notification port and DesktopServices
crashed on it.

    run_open_panel_test.py CHAMPAGNE_BINARY

The panel's Open button pulses (AppKit's heartbeat thread redraws it about
30 times a second), so the session never goes idle: the watchdog ends it,
and the test checks that the panel drew and nothing faulted. Needs
CHAMPAGNE_ROOT; skipped (exit 77) without it.
"""

import os
import subprocess
import sys
import tempfile

SKIP = 77
APP = '/Applications/Preview.app/Contents/MacOS/Preview'
# Preview opens with only its menu bar: File, then Open...
SCRIPT = 'wait 1; gclick 140,11; wait 2; gclick 165,54; wait 4'


def main(binary):
    root = os.environ.get('CHAMPAGNE_ROOT')
    if not root:
        print('CHAMPAGNE_ROOT is not set: skipping')
        return SKIP
    with tempfile.TemporaryDirectory() as d:
        env = dict(os.environ, CHAMPAGNE_INPUT=SCRIPT)
        p = subprocess.run([binary, '--root', root, '--overlay', os.path.join(d, 'overlay'), '--idle-exit', '4',
                            '--watchdog', '30', APP], capture_output=True, text=True, env=env, timeout=120)
        ok = 'first document window' in p.stderr and 'guest fault' not in p.stderr and p.returncode in (0, 124)
        if not ok:
            print(p.stderr[-3000:])
            return 1
        print('ok: the open panel drew')
        return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1]))
