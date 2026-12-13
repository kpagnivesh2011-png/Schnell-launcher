#!/usr/bin/env python3
"""Test E: memory / idle CPU. 30s windows per spec.
Phases: ours daemon idle; ours GUI open (daemon sampled too); fuzzel open;
rofi open; active-searching proxies (ours: IPC hammer 30s; fuzzel/rofi:
preset-launch loop for 30s, because no synthetic typing exists in-session).
Writes results/memory.csv (one summary row per subject/phase).
"""
import csv, os, subprocess, sys, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from ipc_client import DaemonIPC

HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.path.join(HERE, "results"); os.makedirs(OUT, exist_ok=True)
CLK = os.sysconf("SC_CLK_TCK")
SOCK = os.path.join(os.environ["XDG_RUNTIME_DIR"], "launcher.sock")

def pidof(name):
    r = subprocess.run(["pgrep", "-x", name], capture_output=True, text=True)
    return int(r.stdout.split()[0]) if r.stdout.split() else None

def rss_pss(pid):
    rss = pss = None
    try:
        for line in open(f"/proc/{pid}/status"):
            if line.startswith("VmRSS:"): rss = int(line.split()[1])
    except Exception: pass
    try:
        for line in open(f"/proc/{pid}/smaps_rollup"):
            if line.startswith("Pss:"): pss = int(line.split()[1]); break
    except Exception: pass
    return rss, pss

def cpu_jiffies(pid):
    try:
        f = open(f"/proc/{pid}/stat").read().split()
        return int(f[13]) + int(f[14])
    except Exception: return 0

def sample_window(pid, seconds=30, label=""):
    samples = []; t0 = time.monotonic(); c0 = cpu_jiffies(pid)
    r0, p0 = rss_pss(pid)
    while time.monotonic() - t0 < seconds:
        r, p = rss_pss(pid)
        if r is not None: samples.append((r, p))
        time.sleep(0.5)
    dt = time.monotonic() - t0
    dcpu = (cpu_jiffies(pid) - c0) / CLK
    rss_vals = sorted(s[0] for s in samples)
    pss_vals = sorted(s[1] for s in samples if s[1] is not None)
    med = lambda v: v[len(v)//2] if v else ""
    return {"rss_start_kb": r0, "rss_median_kb": med(rss_vals),
            "rss_max_kb": max(rss_vals) if rss_vals else "",
            "pss_median_kb": med(pss_vals), "cpu_jiffies_s": round(dcpu, 3),
            "cpu_percent_1core": round(100.0 * dcpu / dt, 3), "window_s": round(dt, 1),
            "samples": len(samples)}

def main():
    rows = []
    def add(subject, phase, pid, dur=30, notes=""):
        if pid is None:
            print(f"SKIP {subject} {phase}: no pid"); return
        s = sample_window(pid, dur)
        row = {"subject": subject, "phase": phase, **s, "notes": notes,
               "load1": float(open("/proc/loadavg").read().split()[0])}
        rows.append(row); print(row, flush=True)

    dp = pidof("launcherd")
    add("ours-daemon", "daemon_idle_no_gui_30s", dp)

    gui = subprocess.Popen(["/home/mish/LAUNCHER/build/release/launcher"],
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    time.sleep(1.5)
    add("ours-gui", "gui_open_idle_30s", gui.pid)
    s = sample_window(dp, 5)  # daemon during/just after GUI window (short re-sample)
    rows.append({"subject": "ours-daemon", "phase": "daemon_during_gui_open_resample5s", **s,
                 "notes": "daemon sampled across GUI-open period boundary", "load1": ""})
    print(rows[-1], flush=True)
    gui.terminate(); gui.wait(timeout=5)

    for name, argv in [("fuzzel", ["fuzzel"]), ("rofi", ["rofi", "-show", "drun"])]:
        p = subprocess.Popen(argv, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        time.sleep(2.0 if name == "rofi" else 1.5)
        add(name, "gui_open_idle_30s", p.pid)
        p.terminate()
        try: p.wait(timeout=3)
        except Exception: p.kill()

    # Active searching proxies (30s each)
    ipc = DaemonIPC(SOCK); dp = pidof("launcherd")
    c0 = cpu_jiffies(dp); t0 = time.monotonic(); n = 0
    qs = ["f", "firefox", "module", "calc", "terminal", "e", "helium"]
    while time.monotonic() - t0 < 30:
        ipc.query(qs[n % len(qs)]); n += 1
    dt = time.monotonic() - t0; dcpu = (cpu_jiffies(dp) - c0) / CLK
    r, pss = rss_pss(dp)
    rows.append({"subject": "ours-daemon", "phase": "active_ipc_search_30s",
                 "rss_start_kb": "", "rss_median_kb": r, "rss_max_kb": r, "pss_median_kb": pss,
                 "cpu_jiffies_s": round(dcpu, 3), "cpu_percent_1core": round(100*dcpu/dt, 3),
                 "window_s": round(dt, 1), "samples": n,
                 "notes": f"{n} IPC queries in window (backend only, no render)",
                 "load1": float(open("/proc/loadavg").read().split()[0])})
    print(rows[-1], flush=True); ipc.close()

    for name, argv in [("fuzzel", ["fuzzel", "--search", "f"]), ("rofi", ["rofi", "-show", "drun", "-filter", "f"])]:
        t0 = time.monotonic(); launches = 0; cpu_s = 0.0
        # run in helper shell so we can sum child cpu via /usr/bin/time -v style: use resource of waited children
        import resource
        base = resource.getrusage(resource.RUSAGE_CHILDREN)
        while time.monotonic() - t0 < 30:
            p = subprocess.Popen(argv, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            time.sleep(0.45 if name == "fuzzel" else 0.9)
            if p.poll() is None: p.terminate()
            try: p.wait(timeout=2)
            except Exception: p.kill(); p.wait()
            launches += 1
        ru = resource.getrusage(resource.RUSAGE_CHILDREN)
        dcpu = (ru.ru_utime + ru.ru_stime) - (base.ru_utime + base.ru_stime)
        rows.append({"subject": name, "phase": "active_preset_launch_loop_30s_PROXY",
                     "rss_start_kb": "", "rss_median_kb": "", "rss_max_kb": "", "pss_median_kb": "",
                     "cpu_jiffies_s": round(dcpu, 3),
                     "cpu_percent_1core": round(100*dcpu/(time.monotonic()-t0), 3),
                     "window_s": round(time.monotonic()-t0, 1), "samples": launches,
                     "notes": "PROXY: repeated preset launches (no synthetic typing); children CPU only",
                     "load1": float(open("/proc/loadavg").read().split()[0])})
        print(rows[-1], flush=True)

    fields = ["subject", "phase", "rss_start_kb", "rss_median_kb", "rss_max_kb", "pss_median_kb",
              "cpu_jiffies_s", "cpu_percent_1core", "window_s", "samples", "notes", "load1"]
    with open(os.path.join(OUT, "memory.csv"), "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=fields); w.writeheader(); w.writerows(rows)
    print("DONE ->", OUT)

if __name__ == "__main__":
    main()
