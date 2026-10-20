#!/usr/bin/env python3
"""Several applications in one session (milestone: launching apps).

1. A shell opens TextEdit, then Calculator, through LaunchServices (launchd's
   spawn). A click on TextEdit's window brings it forward; quitting it brings
   Calculator back, and the session lives on while Calculator runs.
2. The Finder starts (launchd's kickstart), opens a window, shows
   Applications, and a double click there launches Calculator.

    run_multitask_test.py CHAMPAGNE_BINARY

Needs CHAMPAGNE_ROOT; skipped (exit 77) without it.
"""

import os
import subprocess
import sys
import tempfile

SKIP = 77


def run(binary, root, overlay, argv, script, watchdog):
    env = dict(os.environ, CHAMPAGNE_INPUT=script, CHAMPAGNE_LOG='ws')
    p = subprocess.run([binary, '--root', root, '--overlay', overlay, '--idle-exit', '8', '--watchdog', str(watchdog)]
                       + argv, capture_output=True, text=True, env=env, timeout=watchdog + 60)
    return p.returncode, p.stderr


def in_order(log, lines):
    pos = 0
    for line in lines:
        pos = log.find(line, pos)
        if pos < 0:
            return line
        pos += len(line)
    return None


def main(binary):
    root = os.environ.get('CHAMPAGNE_ROOT')
    if not root:
        print('CHAMPAGNE_ROOT is not set: skipping')
        return SKIP
    failures = 0
    with tempfile.TemporaryDirectory() as d:
        # 1. switch between two applications, quit one
        code, log = run(binary, root, os.path.join(d, 'o1'),
                        ['/bin/sh', '-c', 'open /Applications/TextEdit.app; sleep 4; open /Applications/Calculator.app'],
                        'wait 9; gclick 300,300; wait 2; gclick 83,11; wait 2; gclick 110,196; wait 4', 120)
        missing = in_order(log, ['spawning [0x0-0x1001].com.apple.TextEdit', 'activating com.apple.calculator',
                                 'deactivating com.apple.calculator', 'activating com.apple.textedit',
                                 '(com.apple.textedit) closed', 'activating com.apple.calculator'])
        ok = code == 0 and not missing and 'guest fault' not in log
        print(f'{"ok  " if ok else "FAIL"} two applications: switch and quit' + (f' (missing: {missing})' if missing else ''))
        if not ok:
            failures += 1
            print(log[-3000:])

        # 2. launch an application from the Finder
        code, log = run(binary, root, os.path.join(d, 'o2'), ['/usr/bin/open', '/System/Library/CoreServices/Finder.app'],
                        'wait 4; gclick 129,11; wait 2; gclick 170,34; wait 8; gclick 203,289; wait 10; '
                        'gdclick 523,195; wait 10', 150)
        missing = in_order(log, ['kickstarting com.apple.Finder', 'spawning [0x0-0x2002].com.apple.calculator',
                                 'activating com.apple.calculator'])
        ok = code == 0 and not missing and 'guest fault' not in log
        print(f'{"ok  " if ok else "FAIL"} Finder launches Calculator' + (f' (missing: {missing})' if missing else ''))
        if not ok:
            failures += 1
            print(log[-3000:])
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1]))
