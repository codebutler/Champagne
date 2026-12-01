#!/usr/bin/env python3
"""Summarize retired instructions by translation heat and guest address range."""
import collections
import csv
import json
from pathlib import Path
import sys

COMMPAGE = 0x7fffffe00000
REGIONS = ((0x600, 0x780, "bzero"), (0x780, 0x7a0, "bcopy"),
           (0x7a0, 0x800, "memmove"), (0x1000, 0x1010, "memset_pattern"),
           (0x1200, 0x1210, "longcopy"))

def summarize(trial):
    handles = {}
    ranges = collections.defaultdict(set)
    for line in (trial / "stderr").read_text(errors="replace").splitlines():
        words = line.split()
        if words[:1] == ["ENGINE"]:
            handles[words[1]] = int(words[2])
        if words[:1] == ["SYMRANGE"] and words[2] != "_objc_msgSend":
            ranges[handles[words[1]]].add((int(words[3], 16), int(words[4], 16), words[2]))
    functions = collections.Counter()
    commpage = collections.Counter()
    lengths = collections.Counter()
    starts = set()
    heat = dict.fromkeys((10, 100, 1000, 10000), 0)
    hot_instances = dict.fromkeys(heat, 0)
    retired_after_threshold = dict.fromkeys(heat, 0)
    total = entries = translated = 0
    with (trial / "blocks.csv").open() as f:
        for block in csv.DictReader(f):
            engine = int(block["engine"])
            address = int(block["address"], 16)
            retired = int(block["retired"])
            hits = int(block["entries"])
            translated += 1
            total += retired
            entries += hits
            starts.add((engine, address))
            instructions = int(block["instructions"])
            if retired > hits * instructions:
                raise ValueError(f"{trial.name}: a translation retired more than its static budget")
            lengths[instructions] += 1
            for cutoff in heat:
                if hits >= cutoff:
                    heat[cutoff] += retired
                    hot_instances[cutoff] += 1
                    # At most cutoff * instructions can retire before admission.
                    retired_after_threshold[cutoff] += max(0, retired - cutoff * instructions)
            for begin, end, name in ranges[engine]:
                if begin <= address < end:
                    functions[name] += retired
            if COMMPAGE <= address < COMMPAGE + 0x2000:
                for begin, end, name in REGIONS:
                    if begin <= address - COMMPAGE < end:
                        commpage[name] += retired
    reported = json.loads((trial / "result.json").read_text())["counters"]
    if (translated, entries, total, *heat.values()) != (reported[0], reported[2], reported[4], *reported[7:11]):
        raise ValueError(f"{trial.name}: block CSV differs from the guest retirement counters")
    return dict(instances=translated, distinct_engine_starts=len(starts), entries=entries,
                retired=total, heat=heat, hot_instances=hot_instances,
                retired_after_threshold_lower_bound=retired_after_threshold, static_lengths=lengths, libc=functions,
                commpage_by_block=commpage, commpage_by_instruction=reported[5], objc=reported[6])

if __name__ == "__main__":
    for trial in map(Path, sys.argv[1:]):
        result = summarize(trial)
        (trial / "blocks.json").write_text(json.dumps(result, indent=2) + "\n")
        print(trial.name, result["instances"], result["retired"], result["heat"])
