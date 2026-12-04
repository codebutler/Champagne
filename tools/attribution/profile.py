#!/usr/bin/env python3
"""Attribute CPU to leaves in a named V8 profile, bounded by guest measurement marks."""
import argparse
import bisect
import collections
import gzip
import json
from pathlib import Path
import re
import subprocess

def symbols(build, nm):
    """Map a function back to its object. Omit ambiguous weak/template symbols."""
    names = collections.defaultdict(set)
    files = list(build.glob("**/*.c.o")) + list(build.glob("**/*.cpp.o"))
    for demangle in ([], ["--demangle"]):
        args = [nm, "--defined-only", "--print-file-name", *demangle, *map(str, files)]
        for line in subprocess.check_output(args, text=True).splitlines():
            m = re.match(r"(.*?\.o):\s*[0-9a-fA-F]+\s+[TtWw]\s+(.+)$", line)
            if m:
                names[m[2]].add(m[1])
    return {k:next(iter(v)) for k,v in names.items() if len(v)==1}

def classify(name, origin):
    if "tcg_qemu_tb_exec" in name or "/tcg/tci.c.o" in origin: return "interpreter"
    if "tcg_optimize" in name or "/tcg/optimize.c.o" in origin: return "optimize"
    if re.search(r'tlb_fill|tlb_set_page|victim_tlb_hit|unaligned_access|io_readx|io_writex', name):
        return "MMU slow or refill"
    if "/accel/tcg/cputlb.c.o" in origin or re.search(r'(?:_mmu_|(?:ld|st)[a-z_]*_mmu|tlb_)',name):
        if re.search(r"(?:^|_)(?:load_helper|ld[a-z0-9]*)(?:_|$)", name):
            return "MMU loads"
        if re.search(r"(?:^|_)(?:store_helper|st[a-z0-9]*)(?:_|$)", name):
            return "MMU stores"
        return "MMU/TLB management"
    if "uc_tracecode" in name or "hook_count_cb" in name or "helper_check_exit_request" in name:
        return "hook"
    # The fixed-signature TCI call adapters are emitted into the translator's
    # object file. They execute when the guest runs the previously built block.
    if name.startswith(("adapter_helper_", "helper_")): return "other helpers"
    if any(x in name for x in ("probe::", "attribution::", "champagne_block_tag")): return "probe"
    if ("/tcg/" in origin and "/accel/tcg/" not in origin) or any(x in origin for x in
        ("translate.c.o","translate-all.c.o","translator.c.o","fpu/translate","/emit.c.o")):
        return "translation"
    if re.search(r'tb_gen_code|tcg_gen_code|translator_loop|gen_intermediate_code|disas_insn',name):
        return "translation"
    if "/src/services/" in origin or "champagne::services::" in name: return "services"
    if "/src/hle/" in origin or "champagne::hle::" in name: return "HLE"
    if "/src/kernel/" in origin or "champagne::kernel::" in name: return "kernel"
    if re.search(r'helper_|_helper',name) or "_helper.c.o" in origin or "/fpu/" in origin or "tcg-runtime" in origin: return "other helpers"
    if "/src/cpu/" in origin or "champagne::cpu::" in name or re.search(r"cpu_exec|cpu_tb_exec|tb_lookup|tb_htable_lookup|cpu_loop_exec|uc_emu_start|vm_start|tb_find",name): return "CPU engine"
    # Library and host wrappers inherit the nearest identifiable caller.
    return None

def analyze(out, origins):
    rec = json.loads((out/"result.json").read_text())
    prof = json.loads((out/"cpu.cpuprofile").read_text())
    nodes = {n["id"]:n for n in prof["nodes"]}
    parent = {ch:n["id"] for n in prof["nodes"] for ch in n.get("children",())}
    def leaf_group(key):
        caller = key
        while caller in nodes:
            if "poll_idle" in nodes[caller]["callFrame"]["functionName"]:
                return "scheduler idle"
            caller = parent.get(caller)
        while key in nodes:
            name = nodes[key]["callFrame"]["functionName"]
            group = classify(name, origins.get(name,""))
            if group: return group
            key = parent.get(key)
        return "unresolved"
    groups = {k:leaf_group(k) for k in nodes}
    def subsystem(key, group):
        if group not in {"kernel", "services"}:
            return None
        prefix = f"/src/{group}/"
        while key in nodes:
            name = nodes[key]["callFrame"]["functionName"]
            source = origins.get(name, "")
            if prefix in source:
                relative = source.split(prefix, 1)[1]
                relative = re.sub(r"^CMakeFiles/[^/]+\.dir/", "", relative)
                unit = relative.split("/", 1)[0]
                return f"{group}/{unit if '.' not in unit else 'common'}"
            key = parent.get(key)
        return f"{group}/unresolved"
    subsystems = {k:subsystem(k, group) for k,group in groups.items()}
    def translating(key):
        while key in nodes:
            name = nodes[key]["callFrame"]["functionName"]
            if re.search(r"(?:^|_)(?:tb_gen_code|tcg_gen_code|translator_loop|gen_intermediate_code|tcg_optimize)(?:_|$)", name):
                return True
            key = parent.get(key)
        return False
    in_translation = {k:translating(k) for k in nodes}
    translation_cpu = 0
    dispatch_self = 0
    mark_end = rec["marks"].get("document") or rec["marks"].get("completed")
    if not mark_end:
        raise ValueError(f"{out.name}: missing interval end in process log")
    mark_start = rec["marks"]["main"]
    lo, hi = [(m[1]-rec["node_to_v8_offset"])*1e6 for m in (mark_start,mark_end)]
    proc_cpu = mark_end[0]-mark_start[0]
    idle_cpu = mark_end[2]-mark_start[2]
    timeline = [tuple(map(int,line.split())) for line in (out/"thread.tsv").read_text().splitlines()]
    stamp = prof["startTime"]
    points = []
    for dt, key in zip(prof["timeDeltas"],prof["samples"]):
        stamp += dt
        if lo <= stamp <= hi:
            points.append((stamp,key))
    # Occasionally a profiler delta is negative. Use time order for the join.
    points.sort()
    stamps = [x[0] for x in points]
    charged = collections.Counter()
    leaves = collections.Counter()
    detail = collections.Counter()
    host_states = collections.Counter()
    for first,second in zip(timeline,timeline[1:]):
        a, ac = first[:2]
        b, bc = second[:2]
        left,right = max(a,lo),min(b,hi)
        if right<=left or bc<ac: continue
        if len(first)>2: host_states[first[2]]+=(right-left)/1e6
        cpu = (bc-ac)/1e6*(right-left)/(b-a)
        i,j = bisect.bisect_left(stamps,left),bisect.bisect_left(stamps,right)
        if i==j:
            charged["unsampled interval"]+=cpu
            continue
        weight = cpu/(j-i)
        for _,key in points[i:j]:
            if in_translation[key]: translation_cpu+=weight
            if "tcg_qemu_tb_exec" in nodes[key]["callFrame"]["functionName"]: dispatch_self+=weight
            charged[groups[key]]+=weight
            if subsystems[key]: detail[subsystems[key]] += weight
            leaves[nodes[key]["callFrame"]["functionName"]]+=weight
    worker_names = collections.Counter()
    worker_file = out/"workers.tsv"
    if worker_file.exists():
        for line in worker_file.read_text().splitlines():
            stamp,handle,role,delta = line.split("\t")
            if lo <= int(stamp) <= hi:
                worker_names[role] += int(delta)/1e6
        for role, cpu in worker_names.items():
            charged["worker "+role] += cpu
    # This remainder includes threads too short to sample and interval boundaries.
    charged["other process CPU / sampling residual"] = proc_cpu-sum(charged.values())
    return dict(cpu=proc_cpu,dispatch_self=dispatch_self,translation_inclusive=translation_cpu,idle_cpu=idle_cpu,idle_wall=mark_end[3]-mark_start[3],
                host_state_wall=host_states,worker_names=worker_names,subsystems=detail,profile_samples=len(points),begin=lo,end=hi,groups=charged,leaves=leaves.most_common(60))

if __name__=="__main__":
    p = argparse.ArgumentParser(description=__doc__)
    source = p.add_mutually_exclusive_group(required=True)
    source.add_argument("--build", type=Path)
    source.add_argument("--symbols", type=Path, help="archived compressed function-to-object map")
    p.add_argument("--nm",default="llvm-nm")
    p.add_argument("trials",type=Path,nargs="+")
    args=p.parse_args()
    if args.symbols:
        with gzip.open(args.symbols, "rt") as f:
            origins = json.load(f)
    else:
        origins = symbols(args.build,args.nm)
    for out in args.trials:
        result=analyze(out,origins)
        (out/"cpu.json").write_text(json.dumps(result,indent=2)+"\n")
        print(out.name, json.dumps(result["groups"]))
