#!/usr/bin/env python3
"""Steady-state throughput benchmarks, native and WebAssembly (docs/benchmarks.md).

    tools/bench/run.py --root ROOT --seed OVERLAY --native BUILD/launcher/champagne \\
        --wasm BUILD-WASM/launcher/champagne.js --out DIR [--runs 3] [--workloads a,b] [--engines native,wasm]

ROOT is the 10.6 system (a directory); OVERLAY a pre-warmed overlay
(tools/make-warm-overlay.sh), copied afresh for every run. Runs are
interleaved: round 1 of every workload on every engine, then round 2, ...
Each run appends a JSON line to DIR/results.jsonl; DIR/summary.md has the
medians. Run it at low priority on a shared machine (nice -n 10).

Interactive workloads drive the app with CHAMPAGNE_INPUT and set
CHAMPAGNE_BENCH, so the WindowServer reports:
  [bench] input start|end WALL CPU IDLE    the script's first and last step
  [bench] mark NAME WALL CPU IDLE          phase boundaries
  [bench] latency MS                       an injected event (key down, mouse
                                           down or drag, scroll) to the next
                                           flush by the app that received it
(host ns). CPU is the kernel thread's CPU time, which runs all guest code;
IDLE is the part of it spent while no guest thread could run. "Busy" CPU is
CPU minus IDLE: under WebAssembly the idle loop spins (poll can't block), so
plain CPU there counts waiting as work.
"""
import argparse
import json
import os
from pathlib import Path
import re
import shutil
import statistics
import subprocess
import tempfile
import time

TEXTEDIT = "/Applications/TextEdit.app/Contents/MacOS/TextEdit"
CALCULATOR = "/Applications/Calculator.app/Contents/MacOS/Calculator"
FONTBOOK = "/Applications/Font Book.app/Contents/MacOS/Font Book"


def prose(chars, seed=1):
    """Deterministic text of about `chars` characters, in lines of ~60."""
    words = ("the quick brown fox jumps over a lazy dog while seven bold wizards "
             "pack my box with five dozen liquor jugs and sphinx of black quartz judge my vow").split()
    out, line, x = [], "", seed
    while sum(len(l) + 1 for l in out) + len(line) < chars:
        x = (x * 1103515245 + 12345) % 2**31
        w = words[x % len(words)]
        if len(line) + len(w) + 1 > 60:
            out.append(line)
            line = ""
        line = f"{line} {w}" if line else w
    out.append(line)
    return "\\n".join(out)                  # CHAMPAGNE_INPUT's newline escape


def steps(*parts):
    return "; ".join(p for p in parts if p)


WORKLOADS = {
    # Type ~2,000 characters at 20 a second, then select all, cut, paste three
    # times, undo twice, and scroll the long document down and back up.
    "textedit-typing": dict(
        argv=[TEXTEDIT], watchdog=(900, 3600),
        script=steps("pace 50", "mark typing", "type " + prose(2000), "wait 2",
                     "mark editing", "chord cmd+a", "chord cmd+x", "wait 1", "chord cmd+v", "chord cmd+v",
                     "chord cmd+v", "wait 1", "chord cmd+z", "chord cmd+z", "wait 2",
                     "mark scrolling", *["wheel 200,200,-4"] * 25, *["wheel 200,200,4"] * 25, "wait 2")),
    # Lay out a long document again and again: type ~4,000 characters at
    # once (setup), then grow and shrink the window ten times.
    "textedit-resize": dict(
        argv=[TEXTEDIT], watchdog=(900, 3600),
        script=steps("type " + prose(4000, seed=7), "wait 5", "mark resizing",
                     *["drag 470,437,620,537; drag 620,537,470,437"] * 10, "wait 2")),
    # TextEdit open with nothing to do for a minute: what an idle guest costs.
    "textedit-idle": dict(
        argv=[TEXTEDIT], watchdog=(600, 3600), script=steps("mark idle", "wait 60")),
    # Thirty multiplications typed on the keyboard, cleared in between.
    "calculator": dict(
        argv=[CALCULATOR], watchdog=(600, 3600),
        script=steps("pace 40", "mark computing",
                     *[f"type {12345 + i}*{678 + i}=; key 53" for i in range(30)], "wait 2")),
    # Font Book draws a sample for each font: scroll the list down and back
    # up, staying inside it (a wheel event past the end draws nothing). It
    # keeps working for about 10 s (wasm) after its window appears, so wait
    # for that first: this measures scrolling, not launch.
    "fontbook-scroll": dict(
        argv=[FONTBOOK], watchdog=(600, 3600),
        script=steps("wait 15", "mark scrolling", *["wheel 260,250,-2"] * 15, *["wheel 260,250,2"] * 15,
                     "wait 2")),
    # Plain CPU, no UI: 10.6's bc computing pi.
    "cli-bc": dict(argv=["/bin/sh", "-c", "echo 'scale=700; 4*a(1)' | /usr/bin/bc -l"], watchdog=(600, 3600),
                   expect="3.1415926535897932384626433832795028841971"),
    # Python 2.6 summing a series (/usr/bin/python is a wrapper that
    # posix_spawns the framework binary; 10.6's perl does not start yet).
    "cli-python": dict(argv=["/System/Library/Frameworks/Python.framework/Versions/2.6/bin/python2.6", "-c",
                             "print sum((i*i) % 7 for i in xrange(1, 600001))"],
                       watchdog=(600, 3600), expect="1200001"),
}


def run_one(args, name, engine, round_no):
    w = WORKLOADS[name]
    native_watchdog, wasm_watchdog = w["watchdog"]
    out = args.out / f"{name}-{engine}-{round_no}-{time.time_ns()}"
    out.mkdir(parents=True)
    overlay = out / "overlay"
    subprocess.run(["/bin/cp", "-cR", str(args.seed.resolve()) + "/.", str(overlay)], check=True)
    env = dict(os.environ)
    for k in [k for k in env if k.startswith("CHAMPAGNE_")]:
        del env[k]
    interactive = "script" in w
    if interactive:
        env.update(CHAMPAGNE_INPUT=w["script"], CHAMPAGNE_BENCH="1")
    if engine == "wasm":
        env.update(CHAMPAGNE_ROOT=str(args.root.resolve()), CHAMPAGNE_OVERLAY=str(overlay),
                   CHAMPAGNE_OUTPUT=str(out))
        cmd = ["node", str(args.wasm.resolve()), "--root", "/guest", "--overlay", "/overlay"]
        shot = "/out/screen.png"
        watchdog = wasm_watchdog
    else:
        cmd = [str(args.native.resolve()), "--root", str(args.root.resolve()), "--overlay", str(overlay)]
        shot = str(out / "screen.png")
        watchdog = native_watchdog
    cmd += ["--watchdog", str(watchdog)]
    if interactive:
        cmd += ["--idle-exit", "3", "--screenshot", shot]
    cmd += w["argv"]
    start = time.monotonic()
    with (out / "stdout").open("wb") as so, (out / "stderr").open("wb") as se:
        p = subprocess.Popen(cmd, env=env, stdout=so, stderr=se)
        _, status, ru = os.wait4(p.pid, 0)
    wall = time.monotonic() - start
    code = os.waitstatus_to_exitcode(status)
    log = (out / "stderr").read_text(errors="replace")
    stdout = (out / "stdout").read_text(errors="replace")
    r = dict(workload=name, engine=engine, round=round_no, dir=out.name, status=code, wall=wall,
             cpu=ru.ru_utime + ru.ru_stime, rss=ru.ru_maxrss, load=os.getloadavg()[0])
    ok = code == 0 and "guest fault" not in log
    if interactive:
        marks = {}
        for m in re.finditer(r"^\[bench\] (input start|input end|mark \S+) (\d+) (\d+) (\d+)$", log, re.M):
            marks[m[1]] = (int(m[2]) / 1e9, int(m[3]) / 1e9, int(m[4]) / 1e9)
        ok = ok and "input start" in marks and "input end" in marks
        if ok:
            r["steady_wall"] = marks["input end"][0] - marks["input start"][0]
            r["steady_cpu"] = marks["input end"][1] - marks["input start"][1]
            r["steady_busy"] = r["steady_cpu"] - (marks["input end"][2] - marks["input start"][2])
            names = [k for k in marks if k.startswith("mark ")] + ["input end"]
            r["phases"] = {a[5:]: dict(wall=marks[b][0] - marks[a][0], cpu=marks[b][1] - marks[a][1],
                                       busy=marks[b][1] - marks[a][1] - (marks[b][2] - marks[a][2]))
                           for a, b in zip(names, names[1:])}
        # Latency counts in the measured phases only (after the first mark):
        # setup input before it is not what the workload measures.
        first_mark = re.search(r"^\[bench\] mark ", log, re.M)
        measured = log[first_mark.start():] if first_mark else log
        lat = [float(x) for x in re.findall(r"^\[bench\] latency ([0-9.]+)$", measured, re.M)]
        r["latency_n"] = len(lat)
        if lat:
            lat.sort()
            r["latency_median"] = statistics.median(lat)
            r["latency_p95"] = lat[min(len(lat) - 1, int(0.95 * len(lat)))]
    else:
        ok = ok and w["expect"] in stdout.replace("\\\n", "")
    r["ok"] = ok
    shutil.rmtree(overlay, ignore_errors=True)
    with (args.out / "results.jsonl").open("a") as f:
        f.write(json.dumps(r) + "\n")
    print(json.dumps(r), flush=True)
    return r


def summarize(out):
    rows = [json.loads(l) for l in (out / "results.jsonl").read_text().splitlines() if l.strip()]
    by = {}
    for r in rows:
        if r["ok"]:
            by.setdefault((r["workload"], r["engine"]), []).append(r)
    med = lambda rs, k: statistics.median([r[k] for r in rs if k in r]) if any(k in r for r in rs) else None
    fmt = lambda v, n=2: "—" if v is None else f"{v:.{n}f}"
    lines = ["| Workload | Engine | Runs | Process CPU, s | Wall, s | Steady busy CPU, s | Steady CPU, s | "
             "Steady wall, s | Latency median, ms | Latency p95, ms | Busy CPU vs native |",
             "| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |"]
    for (wl, eng), rs in sorted(by.items()):
        nat = by.get((wl, "native"), [])
        base = med(nat, "steady_busy") or med(nat, "cpu")
        mine = med(rs, "steady_busy") or med(rs, "cpu")
        ratio = f"{mine / base:.1f}x" if base and mine else "—"
        lines.append(f"| {wl} | {eng} | {len(rs)} | {fmt(med(rs, 'cpu'))} | {fmt(med(rs, 'wall'))} | "
                     f"{fmt(med(rs, 'steady_busy'))} | {fmt(med(rs, 'steady_cpu'))} | {fmt(med(rs, 'steady_wall'))} | "
                     f"{fmt(med(rs, 'latency_median'), 1)} | {fmt(med(rs, 'latency_p95'), 1)} | {ratio} |")
    failed = [r for r in rows if not r["ok"]]
    if failed:
        lines.append("")
        lines.append("Failed runs: " + ", ".join(f"{r['workload']}/{r['engine']}/{r['round']} ({r['status']})"
                                                 for r in failed))
    (out / "summary.md").write_text("\n".join(lines) + "\n")
    print("\n".join(lines))


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--root", type=Path, required=True)
    p.add_argument("--seed", type=Path, required=True, help="pre-warmed overlay, copied for each run")
    p.add_argument("--native", type=Path)
    p.add_argument("--wasm", type=Path)
    p.add_argument("--out", type=Path, required=True)
    p.add_argument("--runs", type=int, default=3)
    p.add_argument("--start-round", type=int, default=1, help="number the rounds from here (to resume)")
    p.add_argument("--workloads", default=",".join(WORKLOADS))
    p.add_argument("--engines", default="native,wasm")
    p.add_argument("--summary-only", action="store_true", help="rewrite summary.md from results.jsonl")
    args = p.parse_args()
    args.out.mkdir(parents=True, exist_ok=True)
    if not args.summary_only:
        engines = args.engines.split(",")
        for e in engines:
            if not getattr(args, e):
                p.error(f"--{e} is needed for engine {e}")
        for n in args.workloads.split(","):
            if n not in WORKLOADS:
                p.error(f"unknown workload {n}; known: {', '.join(WORKLOADS)}")
        for i in range(args.start_round, args.start_round + args.runs):
            for n in args.workloads.split(","):
                for e in engines:
                    run_one(args, n, e, i)
    summarize(args.out)


if __name__ == "__main__":
    main()
