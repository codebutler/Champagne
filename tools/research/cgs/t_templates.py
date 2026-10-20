import os
"""Build a success reply for every routine purely from cgs_routines.py (zeroed outs) and check the real
10.6 client stub accepts it (returns 0)."""
import sys, struct, json
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import ana64 as A
from cgs_routines import CGS_ROUTINES
NDR = b'\0\0\0\0\1\0\0\0'
def build(rid, r):
    rep = r['reply']; size = rep['size']
    if not rep['complex']:
        body = NDR + struct.pack('<i', 0) + bytes(size - 36)
        return struct.pack('<IIIIII', 0x12, size, A.REPLY_PORT, 0, 0, rid + 100) + body
    d = b''
    for off, kind in rep['descs']:
        if kind == 'port': d += struct.pack('<IIHBB', 0x3333, 0, 0, 0x11, 0)
        else: d += struct.pack('<QBBBBI', 0x20300000, 0, 1, 0, 1 if kind == 'ool' else 2, 0)
    n = len(rep['descs'])
    body = struct.pack('<I', n) + d
    if size > 24 + len(body): body += NDR
    if size - 24 - len(body) < 0: raise ValueError("bad template %d %r" % (rid, rep))
    body += bytes(size - 24 - len(body))
    return struct.pack('<IIIIII', 0x80000012, size, A.REPLY_PORT, 0, 0, rid + 100) + body
L = {R['id']: R for R in json.load(open(A.N + '/layouts.json'))}
ok = bad = 0
for rid, r in sorted(CGS_ROUTINES.items()):
    if 'reply' not in r or r['reply'].get('var'): continue
    R = L[rid]; ov = {int(k): v for k, v in (R.get('ov') or {}).items()}
    A.new()
    try: rb = build(rid, r)
    except ValueError as ex: print(ex); bad += 1; continue
    res = A.try_client(r["name"], R["argc"], ov, reply=rb)
    if res != ('ret', 0): bad += 1; print('REJECT', rid, r['name'], res)
    else: ok += 1
print('accepted', ok, 'rejected', bad)
