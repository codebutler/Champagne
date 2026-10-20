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
def hexwords(s): return bytes.fromhex(s.replace(' ', '').replace('\n', ''))
# Leopard worked examples (datagram header LE + BE payload); strip 8-byte header
EX = {
 'ldown': '''00000000 80000000 00000002 00014037 00000001 0002c038 42c80000 42c80000
0002c039 42c80000 42c80000 0001003a 3b9aca00 00000000 0001403b 00000100
00014033 0000002a 00014000 00000001 00014001 00000001 00014002 000000ff
00014003 00000000 0001405b 0000002a 0001405c 0000002a 0001406a 0000012c
0001406b 00000300''',
 'keydown_a': '''00000000 70000000 00000002 00014037 0000000a 0002c038 42c80000 42c80000
0002c039 42c80000 42c80000 0001003a 3b9aca00 00000000 0001403b 00000100
00014033 0000002a 00014009 00000000 00014008 00000000 0001400a 00000028
0001404c 00000000 0001404d 00000061 00014052 00000061''',
 'activate': '''00000000 48000000 00000002 00014037 0000000d 0002c038 00000000 00000000 0002c039 00000000 00000000
0001003a 3b9aca00 00000000 0001403b 00000100 00014033 00000000 00014053 00000001'''}
FIELDS = {'type(55)': 55, 'ts(58)': 58, 'flags(59)': 59, 'window(51)': 51, 'evnum(0)': 0, 'click(1)': 1, 'pressure(2)': 2,
          'button(3)': 3, 'keycode(9)': 9, 'autorep(8)': 8, 'kbdtype(10)': 10, 'subtype(83)': 83, 'winH(106)': 106, 'dispH(107)': 107, 'wum(91)': 91}
for name, s in EX.items():
    dg = hexwords(s); typ, ln = struct.unpack_from('<II', dg, 0); payload = dg[8:]
    assert ln == len(payload), (ln, len(payload))
    ev = decode(payload)
    print(name, 'event=%#x' % ev, 'type', h.r32(ev + 0x20), 'loc', loc(ev))
    print('   ', {k: fget(ev, v) for k, v in FIELDS.items()})
    # dump raw record 0xf0 at ev+0x18
    rec = h.read(ev + 0x18, 0xf0)
    print('    rec', ' '.join(rec[i:i + 4].hex() for i in range(0, 0xf0, 4)))
    # re-encode with the real encoder
    try:
        dd = h.call(h.cg('_CGEventCreateData'), [0, ev])
        b, l = objs[dd]; print('    CGEventCreateData ->', l, 'bytes:', h.read(b, l).hex())
    except Exception as ex:
        print('    encode failed', ex)
print('missing', sorted(set(h.missing)))
