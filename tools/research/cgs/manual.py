import os
"""Hand-run layouts for routines whose counts need small values: python manual.py Name argc idx=val ..."""
import sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import ana64 as A
name, argc = sys.argv[1], int(sys.argv[2])
ov = {int(k): int(v, 0) for k, v in (a.split('=') for a in sys.argv[3:])}
A.new()
res = A.try_client(name, argc, ov)
st = dict(A.state)
R = {'id': 0, 'name': name, 'argc': argc, 'ov': ov, 'res1': res}
if 'req' in st:
    R.update(opt=st['opt'], ssz=st['ssz'], rsz=st['rsz'], req=st['req'].hex())
    if st['opt'] & 2:
        rep, info = A.server_reply(name, st['req'], st['ssz'])
        if rep is None: R['err'] = info
        else:
            R['rep'] = rep.hex(); R['res2'] = A.try_client(name, argc, ov, reply=rep)
    else: R['simple'] = True
A.show(R)
