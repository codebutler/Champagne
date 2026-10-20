import os
"""Run the real 10.6 x86_64 __CGSLockWindow against hand-built shmem records (10.6 layout)."""
import sys, struct
sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
from h64 import *
h = H(); h.strict = False
log = []
SH = {}  # id -> (addr, size)
base = 0x20000000
def shm(sid, size):
    global base
    SH[sid] = (base, size); a = base; base += (size + 0xfff) & ~0xfff; h.write(a, b'\0' * size); return a
W, Hh = 200, 100
DEPTH = int(sys.argv[1], 0) if len(sys.argv) > 1 else 0x1004
INFO = shm(1, 0x1000); LOCK = shm(2, 0x1000); BINFO = shm(3, 0x1000); GUARD = shm(4, 0x1000)
RB = (W * 4 + 63) & ~63
PIX = shm(5, RB * Hh)
def rect(x0, y0, x1, y1): return struct.pack('<9i', -0x80000000, 2, y0, 4, x0, x1, y1, 2, 0x7fffffff)
gx, gy = 100, 50
reg = rect(gx, gy, gx + W, gy + Hh)
# info record (10.6 layout)
struct.pack_into('<III', h.uc.mem_read(INFO, 0) and bytearray(0) or bytearray(12), 0, 0, 0, 0)
i = bytearray(0x200)
struct.pack_into('<II I', i, 0, 0x42, 0x5003, 0)
i[0x0c] = 1; i[0x0f] = 1; i[0x10] = 1
struct.pack_into('<IIIIf', i, 0x14, 0, 1, DEPTH, 4, 1.0)   # level, buffered, depth, display depth, alpha
struct.pack_into('<IIII', i, 0x2c, 1, 0x100, len(reg), 1)  # vis ref/len/seed
struct.pack_into('<IIII', i, 0x3c, 1, 0, 0, 1)             # dirty ref/len/seed
struct.pack_into('<III', i, 0x4c, 1, 0x140, len(reg))      # shape
struct.pack_into('<4f', i, 0x58, gx, gy, W, Hh)
struct.pack_into('<II', i, 0x68, 1, 1)
i[0x100:0x100 + len(reg)] = reg; i[0x140:0x140 + len(reg)] = reg
h.write(INFO, bytes(i))
b = bytearray(0x38)
struct.pack_into('<IIIIIIII', b, 0, 0, 1, W, Hh, 5, 0, RB, 0)
h.write(BINFO, bytes(b))
# hooks
def resolve():
    ref = h.arg(0); sid, off = ref & 0xffffffff, ref >> 32
    log.append('Resolve(%d,%#x,mode=%d,%s)' % (sid, off, h.arg(1), h.cstr(h.arg(2))))
    return SH[sid][0] + off if sid in SH else 0
def mapshm():
    sid, mode, out = h.arg(0), h.arg(1), h.arg(2)
    log.append('MapShmem(%d,mode=%d)' % (sid, mode))
    if sid not in SH: return 1000
    h.w64(out, SH[sid][0]); return 0
def gbi():
    log.append('GetWindowBackingInfo(cid=%#x, wid=%#x)' % (h.arg(0), h.arg(1)))
    h.w64(h.arg(2), 3); h.w64(h.arg(3), 4); return 0
def sync():
    log.append('Sync(wid=%#x, mode=%d, seed=%d) lock+8=%d' % (h.arg(1), h.arg(2), h.arg(3), h.r32(LOCK + 8)))
    h.w32(LOCK + 8, 0); return 0
def settype():
    log.append('SetWindowType(%#x,%d)' % (h.arg(1), h.arg(2))); return 0
h.hook(h.cg('_CGSResolveShmemReference'), resolve)
h.hook(h.cg('_CGSMapShmem'), mapshm)
h.hook(h.cg('_CGSUnmapShmem'), lambda: 0)
h.hook(h.cg('__CGSGetWindowBackingInfo'), gbi)
h.hook(h.cg('__CGSSynchronizeWindowBackingStore'), sync)
h.hook(h.cg('__CGSSetWindowType'), settype)
DSS = int(sys.argv[2]) if len(sys.argv) > 2 else 0
h.hook(h.cg('_CGSDisplaySynchronizeSeed'), lambda: DSS)
h.hook(h.cg('_CGSDisplaysWindowWriteAccess'), lambda: 0)
for n in ('__CGSLogTrace', '__CGSTraceRegion'): h.hook(h.cg(n), lambda: 0)
# window object
win = h.malloc(0x1e0)
h.w32(win + 0x20, 0x42); h.w32(win + 0x24, 0x5003); h.w64(win + 0x28, h.malloc(4)); h.w32(win + 0x3c, 2)
h.w64(win + 0x44, 1); h.w64(win + 0x50, INFO); h.w64(win + 0x58, 2); h.w64(win + 0x60, LOCK)
RG = [0x7700]
def newempty():
    RG[0] += 0x10; h.w64(h.arg(0), RG[0]); return 0
def fromshm():
    # (data, len, &region)
    d = h.read(h.arg(0), h.arg(1)); ints = struct.unpack('<%di' % (len(d) // 4), d)
    log.append('region from shmem: %s' % (ints,)); RG[0] += 0x10; h.w64(h.arg(2), RG[0]); return 0
h.hook(h.cg('_CGSNewEmptyRegion'), newempty)
h.hook(h.cg('__CGSNewRegionFromShmemData'), fromshm)
for n in ('_CGSReleaseRegion',): h.hook(h.cg(n), lambda: 0)
def union():
    RG[0] += 0x10; h.w64(h.arg(2), RG[0]); return 0
h.hook(h.cg('_CGSUnionRegion'), union)
for off in (0x98, 0xa8, 0xb8, 0xc0):
    h.call(h.cg('_CGSNewEmptyRegion'), [win + off])
r = h.call(h.cg('__CGSLockWindow'), [0x5003, win, 0x14])
print('LockWindow ->', r & 0xffffffff)
for l in log: print('  ', l)
print('missing imports:', sorted(set(h.missing)))
d = lambda o: struct.unpack('<d', h.read(win + o, 8))[0]
print('bounds', [d(o) for o in (0x70, 0x78, 0x80, 0x88)])
print('obj+0x168 binfo=%#x +0x178 guard=%#x +0x184 bseed=%d +0x188 rowbytes=%d +0x190 base=%#x +0x1a0 id=%d +0x180 mapmode=%d' % (
    h.r64(win + 0x168), h.r64(win + 0x178), h.r32(win + 0x184), h.r32(win + 0x188), h.r64(win + 0x190), h.r32(win + 0x1a0), h.r32(win + 0x180)))
print('guard+0x10 modified byte=', h.read(GUARD + 0x10, 1)[0], ' guard count', h.r32(GUARD))
# unlock
log.clear()
r = h.call(h.cg('__CGSUnlockWindow'), [0x5003, win, 0x14])
print('UnlockWindow ->', r & 0xffffffff, log)
# second lock: nothing re-read
log.clear()
r = h.call(h.cg('__CGSLockWindow'), [0x5003, win, 0x14]); print('LockWindow#2 ->', r & 0xffffffff, log)
h.call(h.cg('__CGSUnlockWindow'), [0x5003, win, 0x14])
