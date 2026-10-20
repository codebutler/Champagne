"""Standalone unicorn x86_64 harness for 10.6.7 CoreGraphics (and other dylibs) -- no dyld, imports are Python stubs."""
import os, sys, struct, bisect, subprocess
# the repo's usermode/x64 (for macho64), four levels up from here
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '../../../../usermode/x64'))
import macho64
from unicorn import Uc, UC_ARCH_X86, UC_MODE_64, UC_HOOK_CODE, UC_HOOK_MEM_UNMAPPED, UC_HOOK_MEM_INVALID
from unicorn import x86_const as X
S = os.path.dirname(os.path.abspath(__file__))
R = os.environ.get('SL_ROOT') or sys.exit('set SL_ROOT to the extracted 10.6.7 root')
CG = R + '/System/Library/Frameworks/ApplicationServices.framework/Versions/A/Frameworks/CoreGraphics.framework/Versions/A/CoreGraphics'
IMP = 0x200000000; HEAP = 0x300000000; STACK = 0x7ff000000000; SENT = 0x7fe000000000
ARGS = [X.UC_X86_REG_RDI, X.UC_X86_REG_RSI, X.UC_X86_REG_RDX, X.UC_X86_REG_RCX, X.UC_X86_REG_R8, X.UC_X86_REG_R9]
XMM = [getattr(X, 'UC_X86_REG_XMM%d' % i) for i in range(8)]
RAX, RSP, RIP = X.UC_X86_REG_RAX, X.UC_X86_REG_RSP, X.UC_X86_REG_RIP

def uleb(d, p):
    r = s = 0
    while True:
        b = d[p]; p += 1; r |= (b & 0x7f) << s; s += 7
        if not b & 0x80: return r, p
def sleb(d, p):
    r = s = 0
    while True:
        b = d[p]; p += 1; r |= (b & 0x7f) << s; s += 7
        if not b & 0x80:
            if b & 0x40: r -= 1 << s
            return r, p

_NM = {}
class Image:
    def __init__(self, h, path, base):
        raw = open(path, 'rb').read()
        off, size = macho64.x86_64_slice(raw)
        self.d = d = raw[off:off + size]
        self.mo = mo = macho64.MachO64(d)
        self.base = base; self.path = path
        lo = min(s.vmaddr for s in mo.segments if s.vmsize)
        self.slide = base - lo
        for s in mo.segments:
            if not s.vmsize or s.name == '__PAGEZERO': continue
            h.uc.mem_map(s.vmaddr + self.slide, (s.vmsize + 0xfff) & ~0xfff, 7)
            h.uc.mem_write(s.vmaddr + self.slide, d[s.fileoff:s.fileoff + s.filesize])
        segs = [s for s in mo.segments]
        # dyld info
        p = 32; dinfo = None
        for _ in range(struct.unpack_from('<I', d, 16)[0]):
            cmd, cs = struct.unpack_from('<II', d, p)
            if cmd in (0x22, 0x80000022): dinfo = struct.unpack_from('<10I', d, p + 8)
            p += cs
        self.imports = {}
        if dinfo:
            ro, rs, bo, bs, wo, ws, lo_, ls, eo, es = dinfo
            self._rebase(h, d[ro:ro + rs], segs)
            for o, s_ in ((bo, bs), (lo_, ls), (wo, ws)):
                if s_: self._bind(h, d[o:o + s_], segs)
        out = _NM.get(path) or _NM.setdefault(path, subprocess.run(['nm', '-arch', 'x86_64', path], capture_output=True, text=True).stdout)
        self.sym = {}
        for l in out.splitlines():
            f = l.split()
            if len(f) == 3: self.sym.setdefault(f[2], int(f[0], 16) + self.slide)
        self.by = sorted((v, k) for k, v in self.sym.items())
        self.addrs = [a for a, _ in self.by]
    def _rebase(self, h, ops, segs):
        p = 0; typ = 1; seg = 0; off = 0
        def do():
            a = segs[seg].vmaddr + off + self.slide
            v = struct.unpack('<Q', h.uc.mem_read(a, 8))[0]
            h.uc.mem_write(a, struct.pack('<Q', (v + self.slide) & (2**64 - 1)))
        while p < len(ops):
            b = ops[p]; p += 1; op = b & 0xf0; imm = b & 0x0f
            if op == 0x00: break
            elif op == 0x10: typ = imm
            elif op == 0x20: seg = imm; off, p = uleb(ops, p)
            elif op == 0x30: x, p = uleb(ops, p); off += x
            elif op == 0x40: off += imm * 8
            elif op == 0x50:
                for _ in range(imm): do(); off += 8
            elif op == 0x60:
                n, p = uleb(ops, p)
                for _ in range(n): do(); off += 8
            elif op == 0x70: do(); x, p = uleb(ops, p); off += 8 + x
            elif op == 0x80:
                n, p = uleb(ops, p); sk, p = uleb(ops, p)
                for _ in range(n): do(); off += 8 + sk
    def _bind(self, h, ops, segs):
        p = 0; seg = off = 0; name = None; addend = 0
        def do():
            a = segs[seg].vmaddr + off + self.slide
            h.uc.mem_write(a, struct.pack('<Q', h.import_addr(name) + addend))
            self.imports[a] = name
        while p < len(ops):
            b = ops[p]; p += 1; op = b & 0xf0; imm = b & 0x0f
            if op == 0x00: continue  # DONE (lazy bind has many)
            elif op == 0x10: pass
            elif op == 0x20: _, p = uleb(ops, p)
            elif op == 0x30: pass
            elif op == 0x40:
                e = ops.index(b'\0', p); name = ops[p:e].decode(); p = e + 1
            elif op == 0x50: pass
            elif op == 0x60: addend, p = sleb(ops, p)
            elif op == 0x70: seg = imm; off, p = uleb(ops, p)
            elif op == 0x80: x, p = uleb(ops, p); off = (off + x) & (2**64 - 1)
            elif op == 0x90: do(); off += 8
            elif op == 0xA0: do(); x, p = uleb(ops, p); off = (off + 8 + x) & (2**64 - 1)
            elif op == 0xB0: do(); off += 8 + imm * 8
            elif op == 0xC0:
                n, p = uleb(ops, p); sk, p = uleb(ops, p)
                for _ in range(n): do(); off += 8 + sk
    def name(self, a):
        i = bisect.bisect_right(self.addrs, a) - 1
        if i < 0: return hex(a)
        v, n = self.by[i]
        return n if v == a else '%s+%#x' % (n, a - v)

DATA_IMPORTS = {'_NDR_record': b'\0\0\0\0\1\0\0\0', '_mach_task_self_': struct.pack('<I', 0x103),
                '___stack_chk_guard': struct.pack('<Q', 0x1234567812345678), '_vm_page_size': struct.pack('<Q', 0x1000)}

class H:
    def __init__(self, images=(CG,)):
        self.uc = uc = Uc(UC_ARCH_X86, UC_MODE_64)
        self.imp = {}; self.impnames = []
        uc.mem_map(IMP, 0x100000, 7); uc.mem_write(IMP, b'\xc3' * 0x100000)
        uc.mem_map(HEAP, 0x10000000, 3); self.brk = HEAP + 0x1000
        uc.mem_map(STACK, 0x200000, 3); uc.mem_map(SENT, 0x1000, 7)
        uc.mem_map(0x10000000, 0x01000000, 7); uc.mem_map(0x20000000, 0x00400000, 7)
        self.tls = 0x20380000
        uc.msr_write(0xC0000101, self.tls)  # GS base
        self.hooks = {}; self.missing = []
        self.imgs = []
        base = 0x100000000
        for p in images:
            im = Image(self, p, base); self.imgs.append(im)
            base = (max(s.vmaddr + s.vmsize for s in im.mo.segments) + im.slide + 0x100000) & ~0xfffff
        self.cgimg = self.imgs[0]
        uc.hook_add(UC_HOOK_CODE, self._imp_hook, begin=IMP, end=IMP + 0x100000)
        uc.hook_add(UC_HOOK_MEM_UNMAPPED, self._bad)
        self.default_imports()
        self.trace = False
    def import_addr(self, name):
        if name not in self.imp:
            a = IMP + 0x40 * len(self.impnames)
            self.imp[name] = a; self.impnames.append(name)
            if name in DATA_IMPORTS: self.uc.mem_write(a, DATA_IMPORTS[name])
        return self.imp[name]
    def cg(self, s):
        return self.cgimg.sym.get(s)
    def sym(self, s):
        for im in self.imgs:
            if s in im.sym: return im.sym[s]
    def symbolicate(self, a):
        if IMP <= a < IMP + 0x100000:
            i = (a - IMP) // 0x40
            return 'import:' + (self.impnames[i] if i < len(self.impnames) else '?')
        for im in self.imgs:
            if im.base <= a < im.base + 0x10000000: return im.path.rsplit('/', 1)[-1] + '`' + im.name(a)
        return hex(a)
    def _bad(self, uc, access, addr, size, value, _):
        self.err = 'unmapped access %#x (type %d) at %s' % (addr, access, self.symbolicate(uc.reg_read(RIP)))
        return False
    # memory helpers
    def read(s, a, n): return bytes(s.uc.mem_read(a, n)) if n else b''
    def write(s, a, d):
        if d: s.uc.mem_write(a, bytes(d))
    def r32(s, a): return struct.unpack('<I', s.uc.mem_read(a, 4))[0]
    def w32(s, a, v): s.uc.mem_write(a, struct.pack('<I', v & 0xffffffff))
    def r64(s, a): return struct.unpack('<Q', s.uc.mem_read(a, 8))[0]
    def w64(s, a, v): s.uc.mem_write(a, struct.pack('<Q', v & (2**64 - 1)))
    def cstr(s, a, n=512):
        b = s.read(a, n); return b[:b.find(b'\0')].decode('latin1')
    def arg(s, i):
        if i < 6: return s.uc.reg_read(ARGS[i])
        return s.r64(s.uc.reg_read(RSP) + 8 + 8 * (i - 6))
    def malloc(s, n):
        a = (s.brk + 15) & ~15; s.brk = a + max(n, 1); s.write(a, b'\0' * max(n, 1)); return a
    # import emulation
    def _imp_hook(self, uc, addr, size, _):
        i = (addr - IMP) // 0x40
        name = self.impnames[i] if i < len(self.impnames) else '?'
        fn = self.hooks.get(name)
        if fn is None:
            self.missing.append(name)
            if self.strict:
                self.err = 'unimplemented import %s (from %s)' % (name, self.symbolicate(self.r64(uc.reg_read(RSP))))
                uc.emu_stop(); return
            r = 0
        else:
            r = fn()
        if r is not None:
            uc.reg_write(RAX, r & (2**64 - 1))
        # emulate ret
        sp = uc.reg_read(RSP); uc.reg_write(RIP, self.r64(sp)); uc.reg_write(RSP, sp + 8)
    def default_imports(self):
        H = self.hooks; self.strict = True
        def memmove():
            d, s_, n = self.arg(0), self.arg(1), self.arg(2)
            if n: self.write(d, self.read(s_, n))
            return d
        def bzero():
            if self.arg(1): self.write(self.arg(0), b'\0' * self.arg(1))
        def memset():
            if self.arg(2): self.write(self.arg(0), bytes([self.arg(1) & 0xff]) * self.arg(2))
            return self.arg(0)
        def strlen(): return len(self.cstr(self.arg(0), 4096).encode('latin1'))
        def mig_strncpy():
            d, s_, n = self.arg(0), self.arg(1), self.arg(2)
            if not n: return 0
            b = self.read(s_, n); z = b.find(b'\0')
            if z < 0: b = b[:n - 1] + b'\0'; ln = n
            else: b = b[:z + 1]; ln = z + 1
            self.write(d, b); return ln
        def strncpy():
            d, s_, n = self.arg(0), self.arg(1), self.arg(2)
            b = self.read(s_, n); z = b.find(b'\0')
            if z >= 0: b = b[:z] + b'\0' * (n - z)
            self.write(d, b); return d
        def malloc(): return self.malloc(self.arg(0))
        def calloc(): return self.malloc(self.arg(0) * self.arg(1))
        for n in ('_memcpy', '_memmove', '___memcpy_chk', '___memmove_chk'): H[n] = memmove
        H['_bzero'] = bzero; H['_memset'] = memset; H['___bzero'] = bzero
        H['_strlen'] = strlen; H['_mig_strncpy'] = mig_strncpy; H['_strncpy'] = strncpy
        def memchr():
            a, c, n = self.arg(0), self.arg(1) & 0xff, self.arg(2)
            i = self.read(a, n).find(bytes([c])) if n else -1
            return 0 if i < 0 else a + i
        def memcmp():
            a, b = self.read(self.arg(0), self.arg(2)), self.read(self.arg(1), self.arg(2))
            return 0 if a == b else (-1 if a < b else 1)
        def strcmp():
            a, b = self.cstr(self.arg(0)), self.cstr(self.arg(1))
            return 0 if a == b else (-1 if a < b else 1)
        H['_memchr'] = memchr; H['_memcmp'] = memcmp; H['_strcmp'] = strcmp
        H['_malloc'] = malloc; H['_calloc'] = calloc; H['_free'] = lambda: 0
        H['_mig_get_reply_port'] = lambda: 0x2207
        for n in ('_mig_put_reply_port', '_mig_dealloc_reply_port', '_vm_deallocate', '_mach_port_deallocate',
                  '_mach_msg_destroy', '_mig_deallocate', '_mach_vm_deallocate', '_mach_port_mod_refs', '___stack_chk_fail'):
            H[n] = lambda: 0
        H['_pthread_mutex_lock'] = lambda: 0; H['_pthread_mutex_unlock'] = lambda: 0
        H['_mach_task_self'] = lambda: 0x103
    def hook(self, a, fn):
        """hook an internal function address; fn returns value -> function returns it"""
        def cb(uc, addr, size, _):
            r = fn()
            if r is not None:
                uc.reg_write(RAX, r & (2**64 - 1))
                sp = uc.reg_read(RSP); uc.reg_write(RIP, self.r64(sp)); uc.reg_write(RSP, sp + 8)
        if a in self.hooks: self.uc.hook_del(self.hooks.pop(a))
        self.hooks[a] = self.uc.hook_add(UC_HOOK_CODE, cb, begin=a, end=a)
    def unhook(self, a):
        if a in self.hooks: self.uc.hook_del(self.hooks.pop(a))
    def call(self, addr, args, stackargs=(), xmm=None, maxins=5000000):
        sp = STACK + 0x1f0000
        sa = list(stackargs)
        sp -= 8 * len(sa)
        if len(sa) % 2: sp -= 8
        for i, a in enumerate(sa): self.w64(sp + 8 * i, a)
        sp -= 8; self.w64(sp, SENT)
        for i, a in enumerate(args[:6]): self.uc.reg_write(ARGS[i], a & (2**64 - 1))
        for i, a in enumerate(args[6:]): self.w64(sp + 8 + 8 * i, a)  # unusual; prefer stackargs
        if xmm:
            for i, v in enumerate(xmm): self.uc.reg_write(XMM[i], v)
        self.uc.reg_write(RSP, sp); self.err = None
        try:
            self.uc.emu_start(addr, SENT, count=maxins)
        except Exception as ex:
            raise RuntimeError('%s; %s at %s' % (ex, self.err, self.symbolicate(self.uc.reg_read(RIP))))
        if self.err: raise RuntimeError(self.err)
        if self.uc.reg_read(RIP) != SENT: raise RuntimeError('did not return; rip=%s' % self.symbolicate(self.uc.reg_read(RIP)))
        return self.uc.reg_read(RAX)
