#!/usr/bin/env python3
"""Checks Champagne's layering rules on #include lines.

    launcher -> services, hle -> kernel -> cpu -> core; everything -> host (host.h only)

Only src/host/* and src/cpu/native/* may include platform headers, and only
src/host/macos/ may contain .mm files.
"""

import os
import re
import sys

ALLOWED = {
    'core': {'core', 'gen'},
    'host': {'core', 'host', 'gen'},
    'cpu': {'core', 'cpu', 'host', 'gen'},
    'kernel': {'core', 'cpu', 'host', 'kernel', 'gen'},
    'services': {'core', 'host', 'kernel', 'services', 'gen'},
    'hle': {'core', 'host', 'kernel', 'hle', 'gen'},
}
PLATFORM = re.compile(r'^(unistd|fcntl|dirent|poll|termios|pthread|windows|mach/|mach-o/|sys/|'
                      r'Cocoa/|AppKit/|Foundation/|CoreGraphics/|copyfile|dlfcn|signal)')
INCLUDE = re.compile(r'^\s*#\s*(?:include|import)\s*([<"])([^>"]+)[>"]')


def main(src):
    bad = []
    for dirpath, _, files in os.walk(src):
        rel = os.path.relpath(dirpath, src)
        layer = rel.split(os.sep)[0]
        if layer not in ALLOWED:
            continue
        for f in files:
            path = os.path.join(dirpath, f)
            if f.endswith('.mm') and not rel.startswith(os.path.join('host', 'macos')):
                bad.append(f'{path}: .mm outside src/host/macos')
            if not f.endswith(('.h', '.cpp', '.mm', '.inc', '.S')):
                continue
            platform_ok = layer == 'host' or rel.startswith(os.path.join('cpu', 'native')) or \
                rel.startswith(os.path.join('cpu', 'unicorn'))
            with open(path, encoding='utf-8', errors='replace') as fh:
                for n, line in enumerate(fh, 1):
                    m = INCLUDE.match(line)
                    if not m:
                        continue
                    kind, inc = m.groups()
                    if kind == '"':
                        top = inc.split('/')[0]
                        if '/' in inc and top in ALLOWED or top == 'gen':
                            if top not in ALLOWED[layer]:
                                bad.append(f'{path}:{n}: {layer} must not include {inc}')
                            elif top == 'host' and layer != 'host' and inc != 'host/host.h':
                                bad.append(f'{path}:{n}: only host/host.h is public')
                    elif PLATFORM.match(inc) and not platform_ok:
                        bad.append(f'{path}:{n}: platform header <{inc}> outside host/')
    for b in bad:
        print(b)
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1]))
