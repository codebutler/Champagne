#!/usr/bin/env python3
"""Measurements for a persistent translated-code cache (docs/code-cache.md).

Reads trial directories written by run.py with --counts block --code-dump:
stderr (ENGINE and IMAGE lines), blocks.csv (one row per translation) and
code.bin (each translation's guest bytes and host code). Prints JSON.

  codecache.py determinism TRIAL...            same program, several runs
  codecache.py regions TRIAL                    where the work is
  codecache.py coverage TRIAL_A TRIAL_B         B's blocks found in A's set
  codecache.py size TRIAL [TRIAL...]            distinct blocks and code bytes
  codecache.py hot TRIAL                        the same by entry count
"""
import collections
import csv
import gzip
import json
from pathlib import Path
import struct
import sys

COMMPAGE = (0x7FFFFFE00000, 0x7FFFFFE00000 + 0x200000)
DYLD = "/usr/lib/dyld"


class Trial:
    def __init__(self, path):
        self.path = Path(path)
        ptr_instance = {}
        self.images = collections.defaultdict(list)   # instance -> [(lo, hi, slide, path)]
        self.names = {}                                # instance -> task name
        self.main = {}                                 # instance -> main executable path
        for line in (self.path / "stderr").read_text(errors="replace").splitlines():
            w = line.split()
            if w[:1] == ["ENGINE"]:
                ptr_instance[w[1]] = int(w[2])
            elif w[:1] == ["IMAGE"] and w[1] in ptr_instance:
                inst = ptr_instance[w[1]]
                lo, hi, slide = (int(x, 16) for x in w[4:7])
                path = " ".join(w[7:])
                self.images[inst].append((lo, hi, slide, path))
                self.names[inst] = w[2]
                if slide == 0 and path != DYLD:
                    self.main[inst] = path
        self.rows = []
        with (self.path / "blocks.csv").open() as f:
            for r in csv.DictReader(f):
                inst = int(r["engine"])
                a = int(r["address"], 16)
                region, image, offset = self.classify(inst, a)
                self.rows.append(dict(
                    inst=inst, tag=int(r["tag"]), addr=a, n=int(r["instructions"]), entries=int(r["entries"]),
                    bytes=int(r["bytes"]), hash=r["hash"], cs_base=r["cs_base"], flags=r["flags"],
                    cflags=r["cflags"], host=int(r["host_bytes"]), ops=int(r["ops"]),
                    region=region, image=image, offset=offset, task=self.task(inst)))

    def task(self, inst):
        return Path(self.main.get(inst, self.names.get(inst, "?"))).name

    def classify(self, inst, a):
        if COMMPAGE[0] <= a < COMMPAGE[1]:
            return "commpage", "commpage", a - COMMPAGE[0]
        for lo, hi, slide, path in reversed(self.images[inst]):
            if lo <= a < hi:
                if path == DYLD:
                    return "dyld", path, a - lo
                if path == self.main.get(inst) or path.startswith("/Applications/"):
                    return "app", path, a - lo
                if path.startswith(("/System/", "/usr/")):
                    return "system", path, a - lo
                return "other image", path, a - lo
        return "runtime", "runtime", a

    def code(self):
        """(instance, tag) -> (guest bytes, host code)."""
        out = {}
        data = (self.path / "code.bin").read_bytes()
        i = 0
        while i + 24 <= len(data):
            inst, tag, addr, glen, hlen = struct.unpack_from("<IIQII", data, i)
            i += 24
            out[(inst, tag)] = (data[i:i + glen], data[i + glen:i + glen + hlen])
            i += glen + hlen
        return out


def key_abs(r):
    """What a cache must match at a guest address: address, bytes, TB flags."""
    return (r["addr"], r["hash"], r["cs_base"], r["flags"], r["cflags"])


def key_rel(r):
    """The same, relative to the image the code lives in (slide-independent)."""
    if r["region"] == "runtime":
        return key_abs(r)
    return (r["image"], r["offset"], r["hash"], r["cs_base"], r["flags"], r["cflags"])


def weight(r):
    return r["entries"] * r["n"]


def pick(trial, scope):
    """scope: 'app' (the program's own task) or 'all' (every task)."""
    if scope == "all":
        return trial.rows
    prog = app_task(trial)
    return [r for r in trial.rows if r["task"] == prog]


def app_task(trial):
    """The program under test: the task running an application or a command
    (/Applications, /usr/bin, /bin), not a daemon; else the busiest task."""
    w = collections.Counter()
    for r in trial.rows:
        w[r["task"]] += weight(r)
    programs = {trial.task(i) for i, p in trial.main.items() if p.startswith(("/Applications/", "/usr/bin/", "/bin/"))}
    for task, _ in w.most_common():
        if task in programs:
            return task
    return w.most_common(1)[0][0]


def pct(a, b):
    return round(100.0 * a / b, 3) if b else None


def regions(trial):
    out = {}
    for scope in ("app", "all"):
        rows = pick(trial, scope)
        total_w = sum(weight(r) for r in rows)
        keys = {}
        for r in rows:
            keys.setdefault(key_rel(r), r["region"])
        per = collections.defaultdict(lambda: [0, 0])
        for r in rows:
            per[r["region"]][0] += weight(r)
        for k, reg in keys.items():
            per[reg][1] += 1
        out[scope] = dict(
            task=app_task(trial) if scope == "app" else "all",
            executed=total_w, translations=len(rows), distinct=len(keys),
            regions={reg: dict(executed_pct=pct(v[0], total_w), distinct=v[1], distinct_pct=pct(v[1], len(keys)))
                     for reg, v in sorted(per.items(), key=lambda kv: -kv[1][0])})
        imgs = collections.Counter()
        for r in rows:
            if r["region"] == "system":
                imgs[r["image"]] += weight(r)
        out[scope]["top_system_images"] = [(Path(p).name, pct(w, total_w)) for p, w in imgs.most_common(8)]
        rt = [r for r in rows if r["region"] == "runtime"]
        out[scope]["runtime_examples"] = sorted({hex(r["addr"]) for r in rt})[:8]
    return out


def determinism(trials):
    res = {}
    for scope in ("app", "all"):
        sets_abs = []
        sets_rel = []
        for t in trials:
            rows = pick(t, scope)
            # Daemon keys include the task, which a per-process cache would.
            sets_abs.append({(r["task"],) + key_abs(r): r for r in rows})
            sets_rel.append({(r["task"],) + key_rel(r): r for r in rows})
        pairs = []
        for i in range(len(trials)):
            for j in range(len(trials)):
                if i == j:
                    continue
                for name, sets in (("absolute", sets_abs), ("image-relative", sets_rel)):
                    a, b = sets[i], sets[j]
                    hit_w = sum(weight(r) for k, r in b.items() if k in a)
                    tot_w = sum(weight(r) for r in b.values())
                    miss = collections.Counter()
                    for k, r in b.items():
                        if k not in a:
                            miss[r["region"]] += weight(r)
                    pairs.append(dict(base=i, other=j, key=name, distinct_found_pct=pct(sum(k in a for k in b), len(b)),
                                      executed_found_pct=pct(hit_w, tot_w),
                                      missing_executed_pct_by_region={k: pct(v, tot_w) for k, v in miss.most_common()}))
        # Why keys differ: same image offset and bytes at another address, or
        # same address with other bytes or other flags.
        why = collections.Counter()
        base_rel = sets_rel[0]
        base_pc = collections.defaultdict(set)
        base_pc_hash_flags = collections.defaultdict(set)
        for r in base_rel.values():
            base_pc[(r["task"], r["addr"])].add(r["hash"])
            base_pc_hash_flags[(r["task"], r["addr"], r["hash"])].add((r["cs_base"], r["flags"], r["cflags"]))
        for t_rows in sets_abs[1:]:
            base_abs = sets_abs[0]
            for k, r in t_rows.items():
                if k in base_abs:
                    continue
                rel = (r["task"],) + key_rel(r)
                if rel in base_rel:
                    why["moved (same image offset and bytes, other address)"] += weight(r)
                elif (r["task"], r["addr"], r["hash"]) in base_pc_hash_flags:
                    why["same address and bytes, other TB flags"] += weight(r)
                elif (r["task"], r["addr"]) in base_pc:
                    why["same address, other bytes"] += weight(r)
                else:
                    why[f"not translated in run 0 ({r['region']})"] += weight(r)
        tot = sum(sum(weight(r) for r in s.values()) for s in sets_abs[1:])
        res[scope] = dict(pairs=pairs, mismatch_reasons_executed_pct={k: pct(v, tot) for k, v in why.most_common()})
    # Image placement per task and path across runs.
    placement = collections.defaultdict(dict)
    for i, t in enumerate(trials):
        for inst, imgs in t.images.items():
            for lo, hi, slide, path in imgs:
                placement[(t.task(inst), path)].setdefault(i, set()).add(lo)
    moved = [(task, Path(p).name, {i: sorted(hex(x) for x in v) for i, v in runs.items()})
             for (task, p), runs in placement.items()
             if len(runs) == len(trials) and len({frozenset(v) for v in runs.values()}) > 1]
    res["images"] = dict(task_image_pairs=len(placement), placed_differently=len(moved), examples=moved[:12])
    # Variety of TB flags within a run.
    fl = collections.Counter((r["cs_base"], r["flags"], r["cflags"]) for r in trials[0].rows)
    res["tb_flag_variants_run0"] = [(list(k), v) for k, v in fl.most_common(6)]
    same_pc_bytes = collections.defaultdict(set)
    for r in trials[0].rows:
        same_pc_bytes[(r["inst"], r["addr"])].add(r["hash"])
    res["run0_addresses_with_several_byte_versions"] = sum(len(v) > 1 for v in same_pc_bytes.values())
    return res


def coverage(a, b):
    """How much of B (its program task) is already in A's cache (all of A's tasks)."""
    out = {}
    a_rows = pick(a, "all")
    b_rows = pick(b, "app")
    for name, key in (("absolute", key_abs), ("image-relative", key_rel)):
        a_keys = {key(r) for r in a_rows}
        a_app_keys = {key(r) for r in pick(a, "app")}
        per = {}
        for region in ("system", "all"):
            rows = [r for r in b_rows if region == "all" or r["region"] == region]
            bk = {key(r): r for r in rows}
            tot = sum(weight(r) for r in rows)
            per[region] = dict(
                distinct=len(bk),
                distinct_in_a_all_tasks_pct=pct(sum(k in a_keys for k in bk), len(bk)),
                executed_in_a_all_tasks_pct=pct(sum(weight(r) for r in rows if key(r) in a_keys), tot),
                distinct_in_a_app_pct=pct(sum(k in a_app_keys for k in bk), len(bk)),
                executed_in_a_app_pct=pct(sum(weight(r) for r in rows if key(r) in a_app_keys), tot))
        out[name] = per
    return dict(a=app_task(a), b=app_task(b), **out)


def size(trials, scope="all"):
    seen = {}
    for t in trials:
        code = t.code()
        for r in pick(t, scope):
            k = key_rel(r)
            if k not in seen and (r["inst"], r["tag"]) in code:
                seen[k] = (r, code[(r["inst"], r["tag"])])
    guest = b"".join(g for _, (g, h) in seen.values())
    host = b"".join(h for _, (g, h) in seen.values())
    by_region = collections.Counter(r["region"] for r, _ in seen.values())
    return dict(
        programs=[app_task(t) for t in trials], scope=scope, distinct=len(seen),
        by_region=dict(by_region),
        guest_bytes=len(guest), guest_gzip=len(gzip.compress(guest, 9)),
        host_bytes=len(host), host_gzip=len(gzip.compress(host, 9)),
        tcg_ops=sum(r["ops"] for r, _ in seen.values()),
        guest_instructions=sum(r["n"] for r, _ in seen.values()))


def hot(trial):
    """Blocks (merged by image-relative key across tasks) by how often they ran."""
    entries = collections.Counter()
    first = {}
    for r in trial.rows:
        k = key_rel(r)
        entries[k] += r["entries"]
        first.setdefault(k, r)
    tot_w = sum(weight(r) for r in trial.rows)
    tot_host = sum(r["host"] for r in first.values())
    out = []
    for t in (1, 10, 100, 1000, 10000):
        ks = [k for k, n in entries.items() if n >= t]
        out.append(dict(min_entries=t, distinct=len(ks), distinct_pct=pct(len(ks), len(first)),
                        executed_pct=pct(sum(entries[k] * first[k]["n"] for k in ks), tot_w),
                        host_bytes=sum(first[k]["host"] for k in ks),
                        host_pct=pct(sum(first[k]["host"] for k in ks), tot_host),
                        guest_bytes=sum(first[k]["bytes"] for k in ks)))
    return out


def main():
    cmd, *paths = sys.argv[1:]
    trials = [Trial(p) for p in paths]
    if cmd == "determinism":
        out = determinism(trials)
    elif cmd == "regions":
        out = regions(trials[0])
    elif cmd == "coverage":
        out = coverage(trials[0], trials[1])
    elif cmd == "hot":
        out = hot(trials[0])
    elif cmd == "size":
        out = {s: size(trials, s) for s in ("app", "all")}
    else:
        raise SystemExit(__doc__)
    print(json.dumps(out, indent=1))


if __name__ == "__main__":
    main()
