"""Share of retired x86 instructions that would run compiled under a tiering threshold,
from a per-translation CSV of docs/wasm-attribution/blocks. Usage: heat.py FILE.csv.gz [C0 C1]
(AArch64 instructions per block entry are modelled as C0 + C1 * x86 instructions)."""
import csv, gzip, sys
path = sys.argv[1]
C0 = float(sys.argv[2]) if len(sys.argv) > 2 else 8.0   # fixed A64 insns per TB entry
C1 = float(sys.argv[3]) if len(sys.argv) > 3 else 7.0   # A64 insns per x86 insn
tbs = []
with gzip.open(path, 'rt') as f:
    for row in csv.DictReader(f):
        tbs.append((int(row['instructions']), int(row['entries']), int(row['retired'])))
R = sum(t[2] for t in tbs); E = sum(t[1] for t in tbs)
static_a64 = sum(C0 + C1 * i for i, n, r in tbs)
dyn_a64 = sum((C0 + C1 * (r / n if n else 0)) * n for i, n, r in tbs)
print(f"{path.split('-time-')[0]}: TB instances {len(tbs)}, entries {E/1e6:.1f} M, retired {R/1e6:.1f} M, x86/entry {R/E:.2f}")
print(f"  model A64 = {C0}+{C1}*x86: static {static_a64/1e6:.1f} M insns ({static_a64*4/2**20:.0f} MiB), dynamic {dyn_a64/1e9:.2f} G, A64/x86 {dyn_a64/R:.2f}")
def at_entries(N, label):
    hot = [(i, n, r) for i, n, r in tbs if n > N]
    after = sum((n - N) * (r / n) for i, n, r in hot)
    ops = sum(C0 + C1 * i for i, n, r in hot)
    print(f"  {label}: hot TBs {len(hot):7d}  retired after threshold {100*after/R:5.1f}%  hot static A64 ops {ops/1e3:8.0f} K  warm-up entries {sum(min(n,N) for i,n,r in tbs)/1e6:6.1f} M")
for N in (100, 1000, 10000):
    at_entries(N, f"threshold {N:6d} entries")
# kwemu: threshold in A64 instructions retired by the block (2^17 default), so entries = thr / a64-per-entry
for thr in (2**17, 2**15, 2**13):
    hot = []; after = 0.0
    for i, n, r in tbs:
        per = C0 + C1 * (r / n if n else 0)
        N = thr / per
        if n > N:
            hot.append(i); after += (n - N) * (r / n)
    ops = sum(C0 + C1 * i for i in hot)
    print(f"  kwemu threshold 2^{thr.bit_length()-1} A64 insns: hot TBs {len(hot):7d}  retired after threshold {100*after/R:5.1f}%  hot static A64 ops {ops/1e3:8.0f} K")
