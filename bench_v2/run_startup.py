#!/usr/bin/env python3
"""GUI startup bench (v2): reuses bench_compare/wlprobe.py probe_launch
(WAYLAND_DEBUG bracket timestamps). Conditions: warm (resident daemon
on the default socket) and cold-daemon (LAUNCHER_SOCK pointed at a
fresh socket path; the GUI auto-spawns the sibling launcherd).
Writes bench_v2/results/startup.csv. Baseline:
bench_compare/results/startup.csv (ours warm 57.9ms / cold 61.6ms).
"""
import csv, os, subprocess, sys, time
sys.path.insert(0, "/home/mish/LAUNCHER/bench_compare")
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from wlprobe import probe_launch

OUT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "results")
REPS = 30


def main():
    os.makedirs(OUT, exist_ok=True)
    rows = []
    cold_sock = "/tmp/opencode/benchv2/cold-startup.sock"
    conditions = [
        ("warm", {}),
        ("cold_daemon", {"LAUNCHER_SOCK": cold_sock}),
    ]
    for cond, extra in conditions:
        for rep in range(1, REPS + 1):
            load1 = float(open("/proc/loadavg").read().split()[0])
            r = probe_launch("ours", env_extra=extra, hold_after_enter=0.3)
            rows.append({
                "condition": cond, "rep": rep,
                "first_buffer_commit_ms": r.get("first_buffer_commit_ms"),
                "keyboard_enter_ms": r.get("keyboard_enter_ms"),
                "peak_rss_kb": r.get("peak_rss_kb"),
                "success": 1 if r.get("first_buffer_commit_ms") else 0,
                "load1_before": load1,
            })
            print(f"{cond} rep{rep}: commit={r.get('first_buffer_commit_ms')} enter={r.get('keyboard_enter_ms')} rss={r.get('peak_rss_kb')}", flush=True)
            time.sleep(0.2)
    path = os.path.join(OUT, "startup.csv")
    with open(path, "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=list(rows[0].keys()))
        w.writeheader(); w.writerows(rows)
    print("DONE ->", path)


if __name__ == "__main__":
    main()
