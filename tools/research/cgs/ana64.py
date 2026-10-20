import os
import sys, struct, json
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from h64 import *
N = os.path.dirname(os.path.abspath(__file__))
REPLY_PORT = 0x2207; REQ_PORT = 0x1103
ARGBASE = lambda i: 0x10000000 + i * 0x40000
SMALL = lambda i: 0x10 + i
IN = 0x20000000; OUT = 0x20100000
routines = []
for l in open(N + '/subsys.txt'):
    f = l.split()
    if len(f) >= 3 and f[0].isdigit():
        routines.append((int(f[0]), f[1], int(f[2].split('=')[1]), int(f[3].split('=')[1])))
state = {}
h = None
def mach_msg():
    msg, opt, ssz, rsz = h.arg(0), h.arg(1) & 0xffffffff, h.arg(2) & 0xffffffff, h.arg(3) & 0xffffffff
    st = state
    if opt & 1:
        st['req'] = h.read(msg, ssz); st['opt'] = opt; st['rsz'] = rsz; st['ssz'] = ssz
    if not opt & 2: return 0
    if st.get('reply') is None: return 0x10004003
    rep = bytearray(st['reply']); convert_descs(rep, recv=True)
    h.write(msg, bytes(rep) + struct.pack('<II', 0, 8))
    return 0
def new():
    global h
    h = H()
    h.hooks['_mach_msg'] = mach_msg; h.hooks['_mach_msg_overwrite'] = mach_msg
    h.hook(h.cg('___CGXDeclareRcvMIGCall'), lambda: 0)
    return h
def fillargs():
    for i in range(1, 24):
        h.write(ARGBASE(i), b''.join(struct.pack('<I', 0xA0000000 | (i << 20) | k) for k in range(0x400)))
def fl(j): return struct.unpack('<I', struct.pack('<f', 1001.0 + j))[0]
def xmmv(j): return fl(j) | ((0x40900000 + j) << 32)
def run_client(addr, argc, ov):
    fillargs()
    args = [REQ_PORT] + [ov.get(i, ARGBASE(i)) for i in range(1, argc)]
    return h.call(addr, args[:6], args[6:] + [ARGBASE(i) for i in range(argc, argc + 4)], xmm=[xmmv(j) for j in range(8)])
def classify(w, ov={}, nxt=None):
    for i in range(1, 24):
        if w == ARGBASE(i): return 'a%d' % i
    if (w & 0xF0000000) == 0xA0000000 and ((w >> 20) & 0xff) < 24 and (w & 0xFFFFF) < 0x400:
        return 'a%d[%d]' % ((w >> 20) & 0xff, w & 0xfffff)
    if w == REQ_PORT: return 'REQ_PORT'
    if w == REPLY_PORT: return 'REPLY_PORT'
    for j in range(8):
        if w == fl(j): return 'xmm%d(%s)' % (j, 'double' if nxt == 0x40900000 + j else 'float')
    for m in (2, 4, 8, 12, 16, 20, 24, 32):
        for i in range(1, 24):
            if w == (ARGBASE(i) * m) & 0xffffffff: return 'a%d*%d' % (i, m)
    for i in ov:
        for m in (1, 2, 4, 8, 12, 16, 20, 24, 32):
            if w == SMALL(i) * m: return 'a%d' % i + ('' if m == 1 else '*%d' % m)
    return None
def try_client(name, argc, ov, reply=None):
    addr = h.cg('__CGS' + name)
    state.clear(); state['reply'] = reply
    try:
        r = run_client(addr, argc, ov)
    except Exception as ex:
        return ('crash', str(ex)[:200])
    r &= 0xffffffff
    return ('ret', r if r < 0x80000000 else r - (1 << 32))
def client_request(name, argc):
    cands = [{}] + [{i: SMALL(i)} for i in range(1, argc)]
    for ov in cands:
        res = try_client(name, argc, ov)
        if 'req' in state: return ov, res, dict(state)
    for i in range(1, argc):
        for j in range(i + 1, argc):
            ov = {i: SMALL(i), j: SMALL(j)}
            res = try_client(name, argc, ov)
            if 'req' in state: return ov, res, dict(state)
    allsmall = {i: SMALL(i) for i in range(1, argc)}
    res = try_client(name, argc, allsmall)
    if 'req' in state: return allsmall, res, dict(state)
    return None, res, None
def descs(m):
    """yield (offset, size, type) of descriptors in a complex message"""
    bits, = struct.unpack_from('<I', m, 0)
    if not bits & 0x80000000: return []
    n, = struct.unpack_from('<I', m, 24); p = 28; out = []
    for i in range(n):
        t = m[p + 11]; sz = 12 if t == 0 else 16
        out.append((p, sz, t)); p += sz
    return out
DCVT = {0x13: 0x11, 0x14: 0x11, 0x11: 0x11, 0x15: 0x12, 0x12: 0x12, 0x10: 0x10, 0x16: 0x12}
def convert_descs(m, recv=False):
    for p, sz, t in descs(m):
        if t == 0: m[p + 10] = DCVT.get(m[p + 10], m[p + 10])
        else: m[p + 8] = 0
def dump(msg, ov):
    out = []; ws = [struct.unpack_from('<I', msg, o)[0] for o in range(0, len(msg) - len(msg) % 4, 4)]
    for k, w in enumerate(ws):
        out.append((4 * k, w, classify(w, ov, ws[k + 1] if k + 1 < len(ws) else None)))
    return out
def server_reply(name, req, ssz, small=False):
    srv = h.cg('__X' + name); impl = h.cg('__CGX' + name) or h.cg('_CGX' + name)
    if srv is None: return None, 'no server stub'
    m = bytearray(req)
    struct.pack_into('<I', m, 4, ssz)
    bits, = struct.unpack_from('<I', m, 0)
    rem, loc = struct.unpack_from('<II', m, 8)
    struct.pack_into('<II', m, 8, loc, rem)
    rb = bits & 0xff; lb = (bits >> 8) & 0xff
    cvt = {0x13: 0x11, 0x14: 0x11, 0x15: 0x12, 0x12: 0x12, 0x11: 0x11, 0x10: 0x10, 0: 0}
    struct.pack_into('<I', m, 0, (bits & ~0xffff) | (cvt.get(rb, rb) << 8) | cvt.get(lb, lb))
    convert_descs(m)
    m += struct.pack('<II', 0, 0x34) + b'\0' * 0x40
    h.write(IN, bytes(m)); h.write(OUT, b'\xee' * 0x5000)
    h.write(OUT, struct.pack('<6I', cvt.get(lb, lb), 36, struct.unpack_from('<I', m, 8)[0], 0, 0, struct.unpack_from('<I', m, 20)[0] + 100))
    called = {}
    def impl_hook():
        args = [h.arg(i) for i in range(24)]
        called['args'] = args
        for idx, a in enumerate(args):
            if (OUT <= a < OUT + 0x5000) or (STACK <= a < STACK + 0x200000):
                h.w32(a, (0x40 + idx) if small else 0xB0000000 | (idx << 16))
        return 0
    if impl: h.hook(impl, impl_hook)
    try:
        h.call(srv, [IN, OUT])
    except Exception as ex:
        return None, 'server crash ' + str(ex)[:200]
    finally:
        if impl: h.unhook(impl)
    if 'args' not in called: return None, 'impl not called; reply retcode=%#x' % h.r32(OUT + 32)
    size = h.r32(OUT + 4)
    if size > 0x5000: return None, 'reply too big %#x' % size
    return h.read(OUT, size), called['args']
def analyze(rid, nm, argc):
    R = {'id': rid, 'name': nm, 'argc': argc}
    if h.cg('__CGS' + nm) is None: R['err'] = 'no client stub'; return R
    ov, res, st = client_request(nm, argc)
    R['ov'] = ov; R['res1'] = res
    if not st: R['err'] = 'no request sent'; return R
    R['opt'] = st['opt']; R['rsz'] = st['rsz']; R['ssz'] = st['ssz']; R['req'] = st['req'].hex()
    if not st['opt'] & 2: R['simple'] = True; return R
    rep, info = server_reply(nm, st['req'], st['ssz'])
    if rep is None and ('too big' in info or 'crash' in info):
        rep, info = server_reply(nm, st['req'], st['ssz'], small=True); R['smallouts'] = True
    if rep is None: R['err'] = info; return R
    R['rep'] = rep.hex(); R['implargs'] = [hex(x) for x in info[:12]]
    res = try_client(nm, argc, ov, reply=rep)
    R['res2'] = res
    outs = {}
    for i in range(1, argc):
        if i in ov: continue
        ws = struct.unpack('<4I', h.read(ARGBASE(i), 16))
        if ws[0] != (0xA0000000 | (i << 20)) or ws[1] != (0xA0000000 | (i << 20) | 1): outs[i] = [hex(x) for x in ws]
    R['outs'] = outs
    return R
def show(R, f=sys.stdout):
    print('== %d %s argc=%d' % (R['id'], R['name'], R['argc']), file=f)
    for k in ('err', 'ov', 'res1', 'opt', 'ssz', 'rsz', 'simple', 'res2', 'outs'):
        if k in R: print('  %s: %s' % (k, R[k]), file=f)
    ov = R.get('ov', {}) or {}
    if 'req' in R:
        print('  request:', file=f)
        m = bytes.fromhex(R['req']); dd = {p: (sz, t) for p, sz, t in descs(m)}
        for o, w, c in dump(m, ov):
            if o in dd: c = (c or '') + '  <desc %s>' % {0: 'port', 1: 'ool', 2: 'oolports'}.get(dd[o][1], dd[o][1])
            print('    %3d %08x %s' % (o, w, c or ''), file=f)
    if 'rep' in R:
        print('  reply:', file=f)
        m = bytes.fromhex(R['rep']); dd = {p: (sz, t) for p, sz, t in descs(m)}
        for o, w, c in dump(m, ov):
            if (w >> 24) == 0xB0: c = 'OUT(implarg %d)' % ((w >> 16) & 0xff)
            if R.get('smallouts') and 0x40 <= w < 0x58: c = 'OUT(implarg %d) [small]' % (w - 0x40)
            if o in dd: c = (c or '') + '  <desc %s>' % {0: 'port', 1: 'ool', 2: 'oolports'}.get(dd[o][1], dd[o][1])
            print('    %3d %08x %s' % (o, w, c or ''), file=f)
if __name__ == '__main__':
    if sys.argv[1] == 'ALL':
        res = []
        for rid, x, argc, mr in routines:
            nm = x[3:]
            new()
            try: R = analyze(rid, nm, argc)
            except Exception as ex: R = {'id': rid, 'name': nm, 'argc': argc, 'err': 'exc ' + str(ex)[:200]}
            R['missing'] = sorted(set(h.missing))
            res.append(R); print(rid, nm, R.get('err', ''), R.get('res2', ''), file=sys.stderr)
        json.dump(res, open(N + '/layouts.json', 'w'), indent=0)
        with open(N + '/layouts.txt', 'w') as f:
            for R in res: show(R, f)
    else:
        for nm in sys.argv[1:]:
            for rid, x, argc, mr in routines:
                if x == '__X' + nm: break
            new(); show(analyze(rid, nm, argc))
