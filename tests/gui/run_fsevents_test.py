#!/usr/bin/env python3
"""File-system change notifications reach an Open panel (docs/fsevents.md).

guest:  TextEdit's File > Open... shows Documents; meanwhile another guest
        process creates a file there.
volume: the panel shows a volume (--volume Work=DIR, chosen in its
        sidebar); meanwhile the host writes a file into DIR.

Either way the FSEvents service must send the panel's stream the folder
(/Users/alpine/Documents/, /Volumes/Work/), and the panel must list it
again (it opens it by id, /.vol/...). The panel's Open button pulses, so the
session never goes idle: the watchdog ends it.

    run_fsevents_test.py CHAMPAGNE_BINARY [guest|volume]

Needs CHAMPAGNE_ROOT; skipped (exit 77) without it.
"""

import os
import subprocess
import sys
import tempfile
import time

SKIP = 77
APP = '/Applications/TextEdit.app/Contents/MacOS/TextEdit'
NAME = 'Made-By-Guest.txt'


def relisted(lines, start, folder):
    sent = next((i for i in range(start, len(lines))
                 if '[fsevents] to pid' in lines[i] and folder in lines[i]), None)
    return sent is not None, sent is not None and any('TextEdit: open /.vol/' in l for l in lines[sent:])


def guest(binary, root, d):
    env = dict(os.environ, CHAMPAGNE_INPUT='wait 1; chord cmd+o; wait 60', CHAMPAGNE_LOG='file')
    # the panel takes its time the first time (sidebar icons, LaunchServices)
    script = f'{APP} & sleep 45; echo hi > /Users/alpine/Documents/{NAME}; sleep 15'
    p = subprocess.run([binary, '--root', root, '--overlay', os.path.join(d, 'overlay'), '--watchdog', '75',
                        '/bin/sh', '-c', script], capture_output=True, text=True, env=env, timeout=240)
    lines = p.stderr.splitlines()
    made = next((i for i, l in enumerate(lines) if NAME in l and 'open' in l), None)
    if made is None:
        print('the file was never created')
        return 1, p.stderr
    sent, again = relisted(lines, made, '/Users/alpine/Documents/')
    return (0 if again and 'guest fault' not in p.stderr else 1), p.stderr, sent, again


def volume(binary, root, d):
    vol = os.path.join(d, 'vol')
    os.makedirs(vol)
    with open(os.path.join(vol, 'Already-There.txt'), 'w') as f:
        f.write('a')
    # Open..., then the volume in the panel's sidebar (Devices: Macintosh HD, Work)
    env = dict(os.environ, CHAMPAGNE_INPUT='wait 1; chord cmd+o; wait 25; gclick 300,224; wait 60', CHAMPAGNE_LOG='file')
    p = subprocess.Popen([binary, '--root', root, '--overlay', os.path.join(d, 'overlay'), '--volume', f'Work={vol}',
                          '--watchdog', '90', APP], stderr=subprocess.PIPE, stdout=subprocess.DEVNULL, text=True, env=env)
    time.sleep(70)                      # the panel shows Work by now
    with open(os.path.join(vol, NAME), 'w') as f:
        f.write('hi')
    err = p.communicate(timeout=180)[1]
    lines = err.splitlines()
    # the guest changes nothing on the volume: any event for it is the host's file
    sent, again = relisted(lines, 0, '/Volumes/Work/')
    return (0 if again and 'guest fault' not in err else 1), err, sent, again


def main(binary, mode):
    root = os.environ.get('CHAMPAGNE_ROOT')
    if not root:
        print('CHAMPAGNE_ROOT is not set: skipping')
        return SKIP
    with tempfile.TemporaryDirectory() as d:
        r = (guest if mode == 'guest' else volume)(binary, root, d)
        if r[0]:
            if len(r) > 2:
                print('event sent:', r[2], 'folder listed again:', r[3])
            print('\n'.join(l for l in r[1].splitlines() if 'fsevents' in l)[-3000:] or r[1][-3000:])
            return 1
        print(f'ok ({mode}): the panel heard of the change and listed the folder again')
        return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1], sys.argv[2] if len(sys.argv) > 2 else 'guest'))
