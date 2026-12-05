#!/usr/bin/env python3
"""Run a single measurement cell serially on macOS. Keep raw logs outside the tree."""
import argparse
import ctypes
import fcntl
import json
import os
from pathlib import Path
import re
import signal
import struct
import subprocess
import time

p = argparse.ArgumentParser(description=__doc__)
for name in ("root", "native", "wasm", "out"):
    p.add_argument("--" + name, type=Path, required=True)
p.add_argument("--seed", type=Path, help="copy this pre-warmed native overlay for each run")
p.add_argument("--engine", choices=["native", "wasm"], required=True)
p.add_argument("--program", choices=["echo", "sw_vers", "loop", "textedit", "app", "genatsdb"], required=True)
p.add_argument("--budget", choices=["off", "instruction", "block"], required=True)
p.add_argument("--counts", choices=["block", "exact"])
p.add_argument("--profile", action="store_true")
p.add_argument("--code-dump", action="store_true", help="with --counts: write every translation's guest and host code")
p.add_argument("--app", help="with --program app: the guest executable to launch to its first document")
p.add_argument("--through-idle", action="store_true",help="continue after the first document to observe background font generation")
p.add_argument("--stop-after-fonts", action="store_true",
               help="stop after both the document and the font-generation result appear in the guest log")
p.add_argument("--runs", type=int, default=3)
p.add_argument("--iterations", type=int, default=10000000)
p.add_argument("--rep-check",action="store_true",help="use an eight-instruction REP store fixture for counter validation")
p.add_argument("--watchdog", type=int, default=1800)
p.add_argument("--pause-font-wait", type=float, default=0,
               help="positive control: suspend this generator process during a selected three-second wait")
p.add_argument("--pause-font-nth", type=int, default=1, help="ordinal of the generator wait to suspend")
p.add_argument("--pause-at-arm", action="store_true", help="delay inside the scheduler when the guest arms the selected wait")
p.add_argument("--clock", choices=["wall", "progress"],
               help="guest monotonic clock (CHAMPAGNE_CLOCK); default: the build's (progress under wasm, wall natively)")
args = p.parse_args()
if (args.program == "app") != bool(args.app):
    p.error("--program app needs --app, and only it")
if args.pause_at_arm and not args.pause_font_wait:
    p.error("--pause-at-arm requires --pause-font-wait")
if args.stop_after_fonts and (args.program != "textedit" or args.counts or args.profile or args.through_idle):
    p.error("the font-result endpoint requires a raw TextEdit process")
if args.pause_font_nth < 1 or (args.pause_font_nth != 1 and not args.pause_font_wait):
    p.error("select a positive wait ordinal with --pause-font-wait")
if args.pause_font_wait and (args.program != "genatsdb" or args.profile or args.pause_font_wait < 0):
    p.error("the font deadline control requires genatsdb and a positive duration without a V8 profile")
if os.getpriority(os.PRIO_PROCESS, 0) < 10:
    os.setpriority(os.PRIO_PROCESS, 0, 10)

args.out.mkdir(parents=True, exist_ok=True)
# Multiple invocations can share an output directory while keeping runs serial.
trial_lock = (args.out / ".measurement.lock").open("a")
fcntl.flock(trial_lock, fcntl.LOCK_EX)

def make_loop(path):
    # Preserve the guest's own loader and dyld environment. Change the entry in
    # a disposable overlay copy of /bin/echo, never the supplied system image.
    data = bytearray((args.root / "bin/echo").read_bytes())
    off = 0
    if data[:4] == bytes.fromhex("cafebabe"):
        count, = struct.unpack_from(">I", data, 4)
        for i in range(count):
            cpu, _, start, length, _ = struct.unpack_from(">5I", data, 8 + i * 20)
            if cpu == 0x1000007:
                off = start
                break
    assert struct.unpack_from("<II", data, off) == (0xfeedfacf, 0x1000007)
    ncmds, = struct.unpack_from("<I", data, off + 16)
    pos = off + 32
    for _ in range(ncmds):
        cmd, size = struct.unpack_from("<II", data, pos)
        if cmd == 25 and data[pos+8:pos+24].rstrip(b"\0") == b"__TEXT":
            vmaddr, _, fileoff, filesize = struct.unpack_from("<QQQQ", data, pos+24)
        if cmd == 5:
            rip, = struct.unpack_from("<Q", data, pos+16+16*8)
        pos += size
    # mov ecx,N; xor eax,eax; inc eax; dec ecx; jnz loop; xor edi,edi;
    # mov eax,SYS_exit; syscall. The entry retires exactly 3*N+5 instructions.
    code = b"\xb9" + struct.pack("<I", args.iterations) + bytes.fromhex("31c0 ffc0 ffc9 75fa 31ff b801000002 0f05")
    if args.rep_check:
        assert 0 < args.iterations <= 2048
        # A stack buffer, REP STOSB, and exit. The entire entry retires eight
        # instructions, independent of the number of bytes stored.
        code = b"\xb9" + struct.pack("<I",args.iterations) + bytes.fromhex("4881ec00080000 4889e7 31c0 f3aa 31ff b801000002 0f05")
    assert 0 <= rip-vmaddr < filesize-len(code) and args.iterations > 0
    start = off + fileoff + rip-vmaddr
    data[start:start+len(code)] = code
    path.write_bytes(data)
    path.chmod(0o755)

libproc = ctypes.CDLL("/usr/lib/libproc.dylib")
libproc.proc_pidinfo.argtypes = (ctypes.c_int, ctypes.c_int, ctypes.c_uint64, ctypes.c_void_p, ctypes.c_int)
def cpu_sample(pid, tid):
    # Darwin SDK PROC_PIDLISTTHREADS and PROC_PIDTHREADINFO use Mach thread
    # handles. The first handle belongs to Node's initial (V8 isolate) thread.
    if not tid:
        ids = (ctypes.c_uint64 * 128)()
        if libproc.proc_pidinfo(pid, 6, 0, ids, ctypes.sizeof(ids)) < 8:
            return 0, None
        tid = ids[0]
    info = ctypes.create_string_buffer(112)
    if libproc.proc_pidinfo(pid, 5, tid, info, len(info)) <= 0:
        return 0, None
    user, system = struct.unpack_from("=QQ", info.raw)
    state, = struct.unpack_from("=i", info.raw, 24)
    return tid, (time.clock_gettime_ns(time.CLOCK_UPTIME_RAW)//1000, (user+system)//1000, state)

def sample_workers(pid, main_tid, output, previous):
    ids = (ctypes.c_uint64 * 128)()
    n = libproc.proc_pidinfo(pid, 6, 0, ids, ctypes.sizeof(ids))
    stamp = time.clock_gettime_ns(time.CLOCK_UPTIME_RAW)//1000
    for tid in ids[:max(0,n)//8]:
        if tid == main_tid: continue
        info = ctypes.create_string_buffer(112)
        if libproc.proc_pidinfo(pid, 5, tid, info, len(info)) != len(info): continue
        user, system = struct.unpack_from("=QQ",info.raw)
        elapsed = (user+system)//1000
        old = previous.get(tid,0)
        previous[tid] = elapsed
        if elapsed > old:
            role = info.raw[48:].split(b"\0",1)[0].decode(errors="replace") or "(unnamed worker)"
            print(stamp,tid,role,elapsed-old,sep="\t",file=output)

def trial_mode():
    if args.pause_at_arm:
        return f"arm{args.pause_font_nth}" + (args.clock or "")
    if args.pause_font_wait:
        return "pause" if args.pause_font_nth == 1 else f"pause{args.pause_font_nth}"
    if os.getenv("CHAMPAGNE_LOG"):
        return "trace"
    if args.stop_after_fonts:
        return "fonts"
    if args.through_idle:
        return "idle"
    return "profile" if args.profile else "time"

overlay_state = "warm" if args.seed else "cold"
cell = "-".join((args.engine, os.path.basename(args.app) if args.app else args.program, args.budget, args.counts or "raw", overlay_state, trial_mode()))
for _ in range(args.runs):
    out = args.out.resolve() / (cell + "-" + str(time.time_ns()))
    out.mkdir(parents=True)
    overlay = out/"overlay"
    overlay.mkdir()
    if args.seed:
        subprocess.run(["/bin/cp", "-cR", str(args.seed.resolve())+"/.", str(overlay)], check=True)
    if args.program == "loop":
        make_loop(overlay/"benchloop")
    env = dict(os.environ, CHAMPAGNE_METRICS="1", CHAMPAGNE_FIRST_DOCUMENT="1",
               CHAMPAGNE_FONT_TRACE="1", CHAMPAGNE_BUDGET=args.budget, CHAMPAGNE_ROOT=str(args.root.resolve()),
               CHAMPAGNE_OVERLAY=str(overlay), CHAMPAGNE_OUTPUT=str(out))
    env.pop("CHAMPAGNE_COUNTS", None)
    env.pop("CHAMPAGNE_CLOCK", None)
    if args.clock:
        env["CHAMPAGNE_CLOCK"] = args.clock
    env.pop("CHAMPAGNE_FONT_PAUSE_NTH", None)
    env.pop("CHAMPAGNE_FONT_PAUSE_MS", None)
    if args.pause_at_arm:
        env["CHAMPAGNE_FONT_PAUSE_NTH"] = str(args.pause_font_nth)
        env["CHAMPAGNE_FONT_PAUSE_MS"] = str(round(args.pause_font_wait * 1000))
    if args.through_idle or args.stop_after_fonts:
        env.pop("CHAMPAGNE_FIRST_DOCUMENT",None)
    if args.counts:
        env["CHAMPAGNE_COUNTS"] = args.counts
    wasm = args.engine == "wasm"
    if args.counts:
        env["CHAMPAGNE_BLOCKS"] = "/out/blocks.csv" if wasm else str(out/"blocks.csv")
    env.pop("CHAMPAGNE_CODE_DUMP", None)
    if args.code_dump:
        env["CHAMPAGNE_CODE_DUMP"] = "/out/code.bin" if wasm else str(out/"code.bin")
    if wasm:
        cmd = ["node"]
        if args.profile:
            cmd += ["--cpu-prof", "--cpu-prof-interval=1000", "--cpu-prof-dir="+str(out),
                    "--cpu-prof-name=cpu.cpuprofile"]
        cmd += [str(args.wasm.resolve()), "--root", "/guest", "--overlay", "/overlay"]
    else:
        cmd = [str(args.native.resolve()), "--root", str(args.root.resolve()), "--overlay", str(overlay)]
    programs = {"echo":["/bin/echo","hi"], "sw_vers":["/usr/bin/sw_vers"], "loop":["/benchloop"],
                "genatsdb":["--watchdog",str(args.watchdog),"/System/Library/Frameworks/ApplicationServices.framework/Versions/A/Frameworks/ATS.framework/Versions/A/Support/genatsdb","-sysFonts","-nolocal"],
                "textedit":["--idle-exit","3","--watchdog",str(args.watchdog),
                            "--screenshot",("/out/screen.png" if wasm else str(out/"screen.png")),
                            "/Applications/TextEdit.app/Contents/MacOS/TextEdit"]}
    programs["app"] = programs["textedit"][:-1] + [args.app or ""]
    cmd += programs[args.program]
    load = os.getloadavg()[0]
    # V8 profiles use mach_absolute_time. libuv hrtime uses MONOTONIC_RAW.
    offset = time.clock_gettime(time.CLOCK_MONOTONIC_RAW) - time.clock_gettime(time.CLOCK_UPTIME_RAW)
    start = time.monotonic()
    print("RUN", out.name, "load", round(load,2), flush=True)
    with (out/"stdout").open("wb") as stdout, (out/"stderr").open("wb") as stderr:
        proc = subprocess.Popen(cmd, env=env, stdout=stdout,
                                stderr=subprocess.PIPE if args.pause_font_wait and not args.pause_at_arm else stderr)
        paused = False
        stopped_at_fonts = False
        wait_ordinal = 0
        if args.pause_font_wait and not args.pause_at_arm:
            for line in proc.stderr:
                stderr.write(line)
                if line.startswith(b"FONTWAIT begin"):
                    wait_ordinal += 1
                else:
                    continue
                if wait_ordinal == args.pause_font_nth:
                    os.kill(proc.pid, signal.SIGSTOP)
                    try:
                        time.sleep(args.pause_font_wait)
                    finally:
                        os.kill(proc.pid, signal.SIGCONT)
                    paused = True
        with ((out/"thread.tsv").open("w") as samples, (out/"workers.tsv").open("w") as workers,
              (out/"stderr").open("rb") as guest_events):
            event_tail = b""
            saw_document = saw_fonts = False
            tid = 0
            previous = {}
            while args.profile or args.program in ("textedit", "app"):
                pid, status, ru = os.wait4(proc.pid, os.WNOHANG)
                if pid:
                    break
                if args.stop_after_fonts:
                    chunk = event_tail + guest_events.read()
                    saw_document |= b"first document window after" in chunk
                    saw_fonts |= b"FontObjects generated =" in chunk
                    event_tail = chunk[-64:]
                    if saw_document and saw_fonts:
                        # All observations for this cohort have arrived. This
                        # isolated child may keep repainting after the document.
                        try:
                            os.kill(proc.pid, signal.SIGTERM)
                        except ProcessLookupError:
                            pass  # Its normal exit has already reached wait4.
                        _, status, ru = os.wait4(proc.pid, 0)
                        stopped_at_fonts = True
                        break
                tid, point = cpu_sample(proc.pid, tid)
                if point:
                    print(*point, sep="\t", file=samples)
                    if args.profile: sample_workers(proc.pid,tid,workers,previous)
                time.sleep(.05 if args.profile else .25)
            else:
                _, status, ru = os.wait4(proc.pid, 0)
        proc.returncode = os.waitstatus_to_exitcode(status)
    wall = time.monotonic()-start
    log = (out/"stderr").read_text(errors="replace")
    marks = {m[0]:list(map(float,m[1:])) for line in log.splitlines() if line.startswith("METRIC ")
             for m in [line.split()[1:]]}
    counters = re.findall(r"^COUNTS ([0-9 ]+)$", log, re.M)
    output = (out/"stdout").read_text(errors="replace")
    valid = proc.returncode == 0 or (stopped_at_fonts and proc.returncode == -signal.SIGTERM)
    if args.pause_at_arm:
        paused = f"FONTCONTROL {args.pause_font_nth} {round(args.pause_font_wait * 1000)}" in log
        valid = valid and paused
    if args.program == "echo":
        valid = valid and output == "hi\n"
    if args.program == "sw_vers":
        valid = valid and "10.6.7" in output and "10J4139" in output
    if args.program == "genatsdb":
        valid = valid and "FontObjects generated =" in log
    if args.program in ("textedit", "app"):
        frame = "first document window after" in log if args.through_idle or args.stop_after_fonts else "document" in marks
        valid = valid and frame and (out/"screen.png").is_file()
        if args.stop_after_fonts:
            valid = valid and "FontObjects generated =" in log
    result = dict(
        valid=valid, stopped_at_fonts=stopped_at_fonts, cell=cell,
        trial_round=os.getenv("CHAMPAGNE_TRIAL_ROUND", "primary"),
        clock=args.clock or "default", host_pause=args.pause_font_wait if paused else 0,
        pause_target=args.pause_font_nth if paused else None,
        node_to_v8_offset=offset, load=load, end_load=os.getloadavg()[0],
        start=start, wall=wall, user=ru.ru_utime, sys=ru.ru_stime,
        rss=ru.ru_maxrss, status=proc.returncode,
        major_faults=ru.ru_majflt, minor_faults=ru.ru_minflt,
        voluntary_switches=ru.ru_nvcsw, involuntary_switches=ru.ru_nivcsw,
        marks=marks, counters=list(map(int, counters[-1].split())) if counters else None,
        fonts=re.findall(r"FontObjects generated = (\d+)", log),
        ats_timeouts=log.count("ATSFindFolder timeout"),
        iterations=args.iterations, rep_check=args.rep_check,
    )
    (out/"result.json").write_text(json.dumps(result)+"\n")
    print(json.dumps(result),flush=True)
    if not valid:
        print("Unsuccessful trial; retain for the completion denominator",flush=True)
