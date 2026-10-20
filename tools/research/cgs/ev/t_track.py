import os
"""Decode event datagram payloads with the real 10.6 x86_64 CGEventCreateFromDataAndSource, and encode with CGEventCreateData."""
import sys, struct
sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
from h64 import *
h = H(); h.strict = False
CFDATA_T = 0x55
objs = {}
def cfdata(b):
    a = h.malloc(len(b) + 16); h.write(a + 16, b); objs[a] = (a + 16, len(b)); return a
h.hooks['_CFDataGetTypeID'] = lambda: CFDATA_T
h.hooks['_CFGetTypeID'] = lambda: CFDATA_T if h.arg(0) in objs else 0x77
h.hooks['_CFDataGetBytePtr'] = lambda: objs[h.arg(0)][0]
h.hooks['_CFDataGetLength'] = lambda: objs[h.arg(0)][1]
def mkdata():
    p, n = h.arg(1), h.arg(2); a = h.malloc(16); objs[a] = (p, n); return a
h.hooks['_CFDataCreate'] = lambda: cfdata(h.read(h.arg(1), h.arg(2)))
h.hooks['_CFDataCreateWithBytesNoCopy'] = mkdata
def mut():
    a = h.malloc(16); objs[a] = (h.malloc(0x10000), 0); return a
h.hooks['_CFDataCreateMutable'] = mut
def appb():
    a, p, n = h.arg(0), h.arg(1), h.arg(2); b, l = objs[a]; h.write(b + l, h.read(p, n)); objs[a] = (b, l + n)
h.hooks['_CFDataAppendBytes'] = appb
def setlen():
    a = h.arg(0); b, l = objs[a]; objs[a] = (b, h.arg(1))
h.hooks['_CFDataSetLength'] = setlen
h.hooks['_CFDataGetMutableBytePtr'] = lambda: objs[h.arg(0)][0]
h.hooks['_getpid'] = lambda: 1234; h.hooks['_getuid'] = lambda: 501; h.hooks['_getgid'] = lambda: 20
h.hook(h.cg('_CGEventGetTypeID'), lambda: 0x99)
h.hook(h.cg('_CGTypeCreateInstance'), lambda: h.malloc(0x10 + h.arg(1)))
h.hook(h.cg('_CGSLogMessage'), lambda: print('  CGSLogMessage:', h.cstr(h.arg(0))) or 0)
h.hook(h.cg('_CGSGlobalErrorv'), lambda: print('  CGSGlobalErrorv:', h.cstr(h.arg(1))) or 0)
def decode(payload):
    d = cfdata(payload)
    ev = h.call(h.cg('_CGEventCreateFromDataAndSource'), [0, d, 0])
    return ev
def fget(ev, field):
    return h.call(h.cg('_CGEventGetIntegerValueField'), [ev, field])
def loc(ev):
    h.call(h.cg('_CGEventGetLocation'), [ev]); 
    x = struct.unpack('<d', h.uc.reg_read(XMM[0]).to_bytes(16, 'little')[:8])[0]
    y = struct.unpack('<d', h.uc.reg_read(XMM[1]).to_bytes(16, 'little')[:8])[0]
    return x, y
"""Which wire fields carry a tracking (mouse entered/exited) event's data?
Encodes a record of type 8 with marker words in its data area using the real
CGEventCreateWithEventRecord + CGEventCreateData, and prints the fields."""


def fields(payload):
    out, o = [], 4                              # skip the version word
    while o + 4 <= len(payload):
        d = struct.unpack_from('>I', payload, o)[0]
        fid, code, cnt = d & 0xFFF, (d >> 12) & 0x7, (d >> 16) & 0xFF
        flt = bool(d & 0x8000)
        o += 4
        if code == 0:                           # 8-byte values: two words each
            vals = [struct.unpack_from('>II', payload, o + 8 * i) for i in range(cnt)]
            o += 8 * cnt
        else:
            vals = [struct.unpack_from('>I', payload, o + 4 * i)[0] for i in range(cnt)]
            o += 4 * cnt
        out.append((fid, code, flt, vals))
    return out


for etype in (8, 9):
    rec = bytearray(0xf0)
    struct.pack_into('<HH', rec, 0, 3, 0xf0)    # version, length
    struct.pack_into('<I', rec, 8, etype)
    for off in range(0x40, 0xf0, 4):
        struct.pack_into('<I', rec, off, 0xA0000000 | off)
    r = h.malloc(0x100)
    h.write(r, bytes(rec))
    ev = h.call(h.cg('_CGEventCreateWithEventRecord'), [r, 0xf0])
    dd = h.call(h.cg('_CGEventCreateData'), [0, ev])
    b, l = objs[dd]
    payload = h.read(b, l)
    print('type', etype, 'encoded', l, 'bytes')
    for fid, code, flt, vals in fields(payload):
        shown = [('%#x' % v) if not isinstance(v, tuple) else ('%#x:%#x' % v) for v in vals]
        print('   field', fid, 'code', code, 'float' if flt else '', shown)
print('missing', sorted(set(h.missing)))
