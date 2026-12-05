"""Median CPU and wall seconds per engine from a trials file: summarize.py trials.jsonl [x86-instructions block-entries]"""
import json, statistics as st, sys
rows=[json.loads(l) for l in open(sys.argv[1]) if l.startswith('{')]
g={}
for r in rows:
    g.setdefault((r.get('wasm','-'), r['mode'], r.get('opts','')),[]).append(r)
X=int(sys.argv[2]) if len(sys.argv)>2 else 34648306; E=int(sys.argv[3]) if len(sys.argv)>3 else 7467549
print(f"{'engine':<46} n  cpu s median [range]        wall s median   ns/x86  ns/entry  A64/x86 modules(freed) KiB  load")
for k,v in g.items():
    cpu=sorted(x['cpu'] for x in v); wall=sorted(x['wall'] for x in v); m=st.median(cpu)
    extra=f"{v[0]['a64PerX86']:>7} {v[0]['compiled']:>4}({v[0]['freed']}) {v[0]['bytes']/1024:>6.0f}" if 'a64' in v[0] else ''
    print(f"{' '.join(x for x in k if x!='-'):<46} {len(v)}  {m:.3f} [{cpu[0]:.3f}-{cpu[-1]:.3f}]   {st.median(wall):.3f}   {m*1e9/X:6.1f}  {m*1e9/E:6.0f}  {extra}  {st.median(x['load'] for x in v):.1f}")
