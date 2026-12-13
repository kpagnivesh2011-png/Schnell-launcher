#!/usr/bin/env python3
"""GUI launch probe: spawn a Wayland launcher under WAYLAND_DEBUG=1 and
measure invocation -> first buffer commit / keyboard enter / frame callback,
using the bracketed timestamps libwayland prints on each protocol line
(reader-thread arrival time is NOT used, only the in-line timestamps).
Also samples peak RSS of the main pid and records CPU jiffies at close.
Close is SIGTERM to the spawned pid (synthetic keystrokes are unavailable
in this session; see docs/LAUNCHER_COMPARISON.md limitations).
Usage: wlprobe.py --launcher ours|fuzzel|rofi [--preset Q] [--hold S] [--label ...] [--out csv-row-file]
       run_startup.py imports probe_launch() directly.
"""
import argparse, os, re, subprocess, sys, threading, time

BRACKET = re.compile(r"\[(\d\d):(\d\d):(\d\d)\.(\d{6})\]")
ATTACH = re.compile(r"-> wl_surface#(\d+)\.attach\(wl_buffer#\d+")
COMMIT = re.compile(r"-> wl_surface#(\d+)\.commit\(\)")
ENTER = re.compile(r"wl_keyboard#\d+\.enter\(")
CBDONE = re.compile(r"wl_callback#\d+\.done\((\d+)\)")
TIMING = re.compile(r"(apps loaded|icon themes loaded|icon paths resolved|frame rendered) in (\d+)s (\d+)µs")

LAUNCHERS = {
    "ours":   ["/home/mish/LAUNCHER/build/release/launcher"],
    "fuzzel": ["fuzzel"],
    "rofi":   ["rofi", "-show", "drun"],
}

def argv_for(name, preset):
    a = list(LAUNCHERS[name])
    if preset:
        if name == "fuzzel": a += ["--search", preset]
        elif name == "rofi": a += ["-filter", preset]
        elif name == "ours": pass  # GUI has no preset-search option
    return a

def make_bracket_clock(t0_wall):
    """libwayland bracket timestamps and Python localtime can disagree on
    timezone basis on this box (observed 8h). Pick the basis (local vs UTC)
    that puts the FIRST bracketed event within a plausible spawn delta;
    subsequent events use event-to-anchor deltas in that same basis."""
    lt = time.localtime(t0_wall); gt = time.gmtime(t0_wall)
    frac = t0_wall - int(t0_wall)
    sod_local = lt.tm_hour*3600 + lt.tm_min*60 + lt.tm_sec + frac
    sod_utc = gt.tm_hour*3600 + gt.tm_min*60 + gt.tm_sec + frac
    state = {"anchor": None}
    def bracket_ms(line):
        m = BRACKET.search(line)
        if not m: return None
        ev_sod = int(m.group(1))*3600 + int(m.group(2))*60 + int(m.group(3)) + int(m.group(4))/1e6
        if state["anchor"] is None:
            d_local = ev_sod - sod_local; d_utc = ev_sod - sod_utc
            state["anchor"] = sod_local if abs(d_local) < abs(d_utc) else sod_utc
        d = ev_sod - state["anchor"]
        if d < -43200: d += 86400
        return d*1000.0
    return bracket_ms

def rss_kb(pid):
    try:
        for line in open(f"/proc/{pid}/status"):
            if line.startswith("VmRSS:"): return int(line.split()[1])
    except Exception: pass
    return None

def cpu_ms(pid):
    try:
        f = open(f"/proc/{pid}/stat").read().split()
        return (int(f[13]) + int(f[14])) * 1000 // os.sysconf("SC_CLK_TCK")
    except Exception: return None

def probe_launch(name, preset=None, hold_after_enter=0.35, timeout_s=6.0,
                 env_extra=None, argv_override=None, extra_flags=None):
    env = dict(os.environ); env["WAYLAND_DEBUG"] = "1"
    if env_extra: env.update(env_extra)
    argv = argv_override or argv_for(name, preset)
    if extra_flags: argv = argv + extra_flags
    events = []          # (rel_ms_or_None, line)
    lock = threading.Lock()
    t0_wall = time.time()
    p = subprocess.Popen(argv, env=env, stdout=subprocess.DEVNULL,
                         stderr=subprocess.PIPE, text=True, bufsize=1)
    peak = [0]
    stop_sampling = threading.Event()
    def sampler():
        while not stop_sampling.is_set():
            r = rss_kb(p.pid)
            if r and r > peak[0]: peak[0] = r
            time.sleep(0.01)
    bracket_ms = make_bracket_clock(t0_wall)
    def reader():
        for line in p.stderr:
            with lock: events.append((bracket_ms(line), line.rstrip()))
    t_r = threading.Thread(target=reader, daemon=True); t_r.start()
    t_s = threading.Thread(target=sampler, daemon=True); t_s.start()
    deadline = time.monotonic() + timeout_s
    entered_at = None
    while time.monotonic() < deadline:
        if p.poll() is not None: break
        with lock:
            if entered_at is None and any(ENTER.search(l) for _, l in events):
                entered_at = time.monotonic()
        if entered_at and time.monotonic() - entered_at >= hold_after_enter: break
        time.sleep(0.005)
    cpu_at_close = cpu_ms(p.pid)
    t_term = time.monotonic()
    close_ok = False
    if p.poll() is None:
        p.terminate()
        try: p.wait(timeout=1.5); close_ok = True
        except Exception:
            p.kill(); p.wait()
    exit_ms = (time.monotonic() - t_term) * 1000
    stop_sampling.set(); t_r.join(timeout=1.0)
    # --- parse events ---
    res = {"pid": p.pid, "argv": " ".join(argv), "peak_rss_kb": peak[0],
           "cpu_ms_at_close": cpu_at_close, "close_ok": close_ok,
           "exit_after_sigterm_ms": round(exit_ms, 1), "success": 0,
           "first_event_ms": None, "first_buffer_commit_ms": None,
           "second_buffer_commit_ms": None, "keyboard_enter_ms": None,
           "first_frame_cb_ms": None, "commits_in_window": 0,
           "fz_timing": ""}
    last_attach = {}
    commits = []
    first_commit_rel = None
    timing_parts = []
    with lock: ev = list(events)
    for rel, line in ev:
        if rel is None:
            m = TIMING.search(line)
            if m: timing_parts.append(f"{m.group(1)}={int(m.group(2))*1000+int(m.group(3))//1000}ms")
            continue
        if res["first_event_ms"] is None: res["first_event_ms"] = round(rel, 1)
        m = ATTACH.search(line)
        if m: last_attach[m.group(1)] = rel
        m = COMMIT.search(line)
        if m and m.group(1) in last_attach and last_attach.pop(m.group(1)) is not None:
            commits.append(rel)
            if first_commit_rel is None: first_commit_rel = rel
        if ENTER.search(line) and res["keyboard_enter_ms"] is None:
            res["keyboard_enter_ms"] = round(rel, 1)
        if CBDONE.search(line) and int(CBDONE.search(line).group(1)) > 0 \
           and first_commit_rel is not None and res["first_frame_cb_ms"] is None \
           and rel >= first_commit_rel:
            res["first_frame_cb_ms"] = round(rel, 1)
    if commits:
        res["success"] = 1
        res["first_buffer_commit_ms"] = round(commits[0], 1)
        if len(commits) > 1: res["second_buffer_commit_ms"] = round(commits[1], 1)
        res["commits_in_window"] = len(commits)
        res["last_commit_ms"] = round(commits[-1], 1)
    res["fz_timing"] = ";".join(timing_parts)
    return res

if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("launcher", choices=list(LAUNCHERS))
    ap.add_argument("--preset"); ap.add_argument("--hold", type=float, default=0.35)
    ap.add_argument("--env", action="append", default=[])
    a = ap.parse_args()
    envx = dict(kv.split("=", 1) for kv in a.env)
    r = probe_launch(a.launcher, a.preset, hold_after_enter=a.hold, env_extra=envx)
    for k, v in r.items(): print(f"{k}={v}")
