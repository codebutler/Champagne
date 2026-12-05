"""Median CPU seconds per build and fixture from a trials file: summarize.py trials.jsonl"""
import json, statistics as st, sys
rows = [json.loads(l) for l in open(sys.argv[1]) if l.startswith('{')]
groups = {}
for r in rows:
    groups.setdefault((r['test'], r['build']), []).append(r)
for (test, build), v in sorted(groups.items()):
    c = sorted(x['cpu'] for x in v)
    tier = f"  compiled {v[0]['compiled']} rejected {v[0]['rejected']} entries {v[0]['entries']}" if 'compiled' in v[0] else ''
    print(f"{test:<7}{build:<20} n={len(v)} cpu {st.median(c):.3f} [{c[0]:.3f}-{c[-1]:.3f}] wall {st.median(x['wall'] for x in v):.3f} load {st.median(x['load'] for x in v):.0f}{tier}")
