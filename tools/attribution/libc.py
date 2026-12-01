#!/usr/bin/env python3
"""Attribute translation-block retirement to the six exported libSystem memory/string symbols."""
import csv
import collections
import json
from pathlib import Path
import sys

def attribute(out):
    handles = {}
    ranges = collections.defaultdict(set)
    for line in (out/"stderr").read_text(errors="replace").splitlines():
        words = line.split()
        if words[:1] == ["ENGINE"]:
            handles[words[1]] = int(words[2])
        if words[:1] == ["SYMRANGE"] and words[2] != "_objc_msgSend":
            ranges[handles[words[1]]].add((int(words[3],16),int(words[4],16),words[2]))
    hits = collections.Counter()
    for b in csv.DictReader((out/"blocks.csv").open()):
        address = int(b["address"],16)
        for begin,end,name in ranges[int(b["engine"])]:
            if begin <= address < end:
                hits[name] += int(b["retired"])
    return dict(hits)
if __name__=="__main__":
    for trial in map(Path,sys.argv[1:]):
        hits = attribute(trial)
        (trial/"libc.json").write_text(json.dumps(hits)+"\n")
        print(trial.name,hits)
