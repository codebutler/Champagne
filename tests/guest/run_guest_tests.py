#!/usr/bin/env python3
"""Golden command-line runs of 10.6 programs (milestones M1 and M2).

    run_guest_tests.py CHAMPAGNE_BINARY

Needs CHAMPAGNE_ROOT (the extracted 10.6.7 system); without it every test
is skipped (exit 77). Each run gets a fresh overlay.
"""

import os
import subprocess
import sys
import tempfile

SKIP = 77


def main(binary):
    root = os.environ.get('CHAMPAGNE_ROOT')
    if not root:
        print('CHAMPAGNE_ROOT is not set: skipping')
        return SKIP
    failures = 0
    with tempfile.TemporaryDirectory() as overlay:
        def run(*argv, timeout=60):
            p = subprocess.run([binary, '--root', root, '--overlay', overlay, '--watchdog', '30', *argv],
                               capture_output=True, text=True, timeout=timeout)
            return p.returncode, p.stdout, p.stderr

        def check(name, ok, detail=''):
            nonlocal failures
            print(f'{"ok  " if ok else "FAIL"} {name}')
            if not ok:
                failures += 1
                print('  ' + detail.replace('\n', '\n  ')[:2000])

        code, out, err = run('/bin/echo', 'hello')
        check('echo', code == 0 and out == 'hello\n', out + err)

        code, out, err = run('/bin/ls', '/')
        names = out.split()
        check('ls /', code == 0 and all(n in names for n in ('Applications', 'System', 'usr', 'bin')), out + err)

        code, out, err = run('/usr/bin/sw_vers')
        check('sw_vers', code == 0 and 'ProductVersion:\t10.6.7' in out and 'BuildVersion:\t10J4139' in out,
              out + err)

        code, out, err = run('/usr/bin/defaults', 'write', 'com.example.test', 'foo', '-int', '42')
        check('defaults write', code == 0, out + err)
        code, out, err = run('/usr/bin/defaults', 'read', 'com.example.test', 'foo')
        check('defaults read', code == 0 and out.strip() == '42', out + err)

        code, out, err = run('/usr/bin/plutil', '-lint', '/System/Library/CoreServices/SystemVersion.plist')
        check('plutil -lint', code == 0 and out.strip().endswith(': OK'), out + err)

        code, out, err = run('/bin/sh', '-c', 'echo shell; exit 3')
        check('sh -c', code == 3 and out == 'shell\n', out + err)

        # fork, exec, pipes, redirection, wait, a file in the overlay
        code, out, err = run('/bin/sh', '-c',
                             'echo "b a c" | tr " " "\\n" | sort > /tmp/sorted; cat /tmp/sorted; '
                             'rm /tmp/sorted; test -e /tmp/sorted || echo gone')
        check('sh pipeline', code == 0 and out == 'a\nb\nc\ngone\n', out + err)

        # seteuid drops root and takes it back; setuid drops it for good, and the
        # new id reaches children (coreservicesd starts each user's lsregister this
        # way; ignoring it made LaunchServices think a second, root session began)
        code, out, err = run('--uid', '0', '/usr/bin/python2.6', '-u', '-c',
                             'import os\n'
                             'os.seteuid(501); dropped = os.geteuid(); os.seteuid(0)\n'
                             'os.setuid(501)\n'
                             'print dropped, os.getuid(), os.geteuid()\n'
                             'os.system("/usr/bin/id -u")\n'
                             'try:\n    os.setuid(0); print "regained"\n'
                             'except OSError, e:\n    print "EPERM" if e.errno == 1 else e\n')
        check('setuid', code == 0 and out == '501 501 501\n501\nEPERM\n', out + err)

        # What a program writes to a shared mapping reaches the file, though it
        # ends without msync or munmap and has closed the file; a child that
        # maps it too neither loses its own change nor undoes the parent's.
        # In the overlay, then on a volume.
        shared = ('import mmap, os, sys\n'
                  'path = sys.argv[1]\n'
                  'f = open(path, "w+b"); f.write("old " * 2048); f.flush()\n'
                  'm = mmap.mmap(f.fileno(), 8192); f.close()\n'
                  'm[0:3] = "new"\n'
                  'if os.fork() == 0:\n'
                  '    g = open(path, "r+b"); n = mmap.mmap(g.fileno(), 8192)\n'
                  '    n[4096:4099] = "two"\n'
                  '    os._exit(0)\n'
                  'os.wait()\n'
                  'print open(path).read(4), m[4096:4099]\n'
                  'm[4:7] = "end"\n'
                  'os._exit(0)\n')
        want = 'new end ' + 'old ' * 1022 + 'two ' + 'old ' * 1023
        code, out, err = run('/usr/bin/python2.6', '-u', '-c', shared, '/tmp/mapped')
        code2, out2, err2 = run('/bin/cat', '/tmp/mapped')
        check('shared mapping', code == 0 and out == 'new  two\n' and out2 == want, out + err + out2[:40] + err2)
        with tempfile.TemporaryDirectory() as disk:
            code, out, err = run('--volume', 'Work=' + disk, '/usr/bin/python2.6', '-u', '-c', shared,
                                 '/Volumes/Work/mapped')
            path = os.path.join(disk, 'mapped')
            got = open(path).read() if os.path.exists(path) else ''
            check('shared mapping on a volume', code == 0 and out == 'new  two\n' and got == want,
                  out + err + got[:40])

        # a deleted system file stays deleted (whiteouts persist), and can come back
        code, out, err = run('/bin/rm', '/usr/share/dict/README')
        code2, out2, err2 = run('/bin/ls', '/usr/share/dict')
        check('whiteout', code == 0 and 'README' not in out2.split() and 'words' in out2.split(), out2 + err2)
        code, out, err = run('/bin/sh', '-c', 'echo back > /usr/share/dict/README; cat /usr/share/dict/README')
        check('recreate after delete', code == 0 and out == 'back\n', out + err)
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1]))
