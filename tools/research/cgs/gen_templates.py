import os
import json, struct, sys
N = os.path.dirname(os.path.abspath(__file__))
L = json.load(open(N + '/layouts.json'))
VARINLINE = {29253, 29310, 29430, 29532, 29579, 29820, 29899}
EXTRA = {
 29211: {'note': 'hand-decoded (harness could not size counts): 32 n1, wids[n1], n2, places[n2], n3, relWids[n3] (each <= 0x400)', 'req_size_test': 80,
         'reply': {'size': 36, 'complex': False, 'descs': [], 'outs': [], 'desc_outs': []}},
}
lines = ['# Auto-generated from layouts.json (CoreGraphics 10.6.7 x86_64). msgh_id -> reply template.',
'# Little-endian. NDR record = 00 00 00 00 01 00 00 00.',
'# reply: size = msgh_size the client stub accepts for a success reply (fixed-size replies; "var" = depends on counts),',
'# complex = reply carries descriptors; descs = list of (offset, kind) kind: port (12 bytes) / ool (16 bytes: u64 addr, u8 dealloc, u8 copy, u8 pad, u8 type=1, u32 size) / oolports (16 bytes);',
'# outs = [(offset, out_arg_index_in_C_signature, nbytes)]  (arg 0 = the destination port)',
'# desc_outs = [(descriptor offset, out_arg_index)]',
'# A success reply is: header(24) [+ u32 desc count + descriptors] + NDR(8) + RetCode(u32=0) [non-complex only] + outs.',
'# Error reply (any routine): 36 bytes = header + NDR + RetCode!=0.',
'# simple=True: simpleroutine, no reply.  req_size_test = request size seen in the harness (with the harness argument values; variable-size requests differ).',
'CGS_ROUTINES = {']
for R in L:
    rid = R['id']; e = {'name': R['name']}
    if 'err' in R and 'req' not in R: e['note'] = R['err']
    if R.get('simple'): e['simple'] = True
    if 'req' in R:
        e['req_size_test'] = R['ssz']
        e['req_complex'] = bool(struct.unpack_from('<I', bytes.fromhex(R['req']), 0)[0] & 0x80000000)
    if 'rep' in R:
        rep = bytes.fromhex(R['rep']); bits, size = struct.unpack('<II', rep[:8])
        cx = bool(bits & 0x80000000); descs = []; p = 24
        if cx:
            n, = struct.unpack('<I', rep[24:28]); p = 28
            for i in range(n):
                t = rep[p + 11]; descs.append((p, {0: 'port', 1: 'ool', 2: 'oolports'}.get(t, t))); p += 12 if t == 0 else 16
        words = [struct.unpack('<I', rep[o:o + 4])[0] for o in range(0, len(rep) - len(rep) % 4, 4)]
        marks = []
        for i, w in enumerate(words):
            if (w >> 24) == 0xB0: marks.append((i * 4, (w >> 16) & 0xff))
            elif R.get('smallouts') and 0x41 <= w < 0x58 and i * 4 >= p: marks.append((i * 4, w - 0x40))
        outs = []
        for k, (o, j) in enumerate(marks):
            if o < p: continue
            nxt = marks[k + 1][0] if k + 1 < len(marks) else len(rep)
            nb = 4
            while o + nb < nxt and words[(o + nb) // 4] == 0xeeeeeeee: nb += 4
            outs.append((o, j, nb))
        dmarks = [(o, j) for (o, j) in marks if o < p]
        e['reply'] = {'size': size, 'complex': cx, 'descs': descs, 'outs': outs, 'desc_outs': dmarks}
        if R.get('smallouts'): e['reply']['var'] = True
        if R.get('res2', ['', ''])[1] != 0: e['reply']['client_rejected'] = R.get('res2')
    if 'err' in R and 'req' in R: e['note'] = R['err']
    if rid in VARINLINE and 'reply' in e:
        e['reply']['var'] = True; e['note'] = 'variable-size reply (inline byte array / count); zeroed template rejected by client (MIG_TYPE_ERROR); answer RetCode 1000 unless implemented'
    if rid in EXTRA: e.update(EXTRA[rid])
    lines.append('    %d: %r,' % (rid, e))
lines.append('}')
open(N + '/cgs_routines.py', 'w').write('\n'.join(lines) + '\n')
print(len(L))
