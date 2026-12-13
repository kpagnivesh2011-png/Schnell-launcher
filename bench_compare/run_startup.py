#!/usr/bin/env python3
"""Test A (GUI startup) + Test F (repeated launch).
Warm: 30 rounds, launchers interleaved with rotating order.
Cold (ours only): daemon SIGTERM-ed before each of 30 GUI launches;
the GUI auto-spawns the daemon, as in normal use.
Writes results/startup.csv and results/repeated_launch.csv.
"""
import csv, os, subprocess, sys, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from wlprobe import probe_launch, rss_kb

OUT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "results")
os.makedirs(OUT, exist_ok=True)
FIELDS = ["launcher", "condition", "round", "order_bias_note", "load1_before",
          "first_event_ms", "first_buffer_commit_ms", "second_buffer_commit_ms",
          "keyboard_enter_ms", "first_frame_cb_ms", "success", "commits_in_window",
          "peak_rss_kb", "cpu_ms_at_close", "close_ok", "exit_after_sigterm_ms",
          "daemon_pid_before", "daemon_rss_kb_before", "daemon_pid_after",
          "daemon_rss_kb_after", "argv"]

def load1():
    return float(open("/proc/loadavg").read().split()[0])

def daemon_pid():
    r = subprocess.run(["pgrep", "-x", "launcherd"], capture_output=True, text=True)
    pids = r.stdout.split()
    return int(pids[0]) if pids else None

def kill_daemon():
    pid = daemon_pid()
    if pid is None: return
    os.kill(pid, 15)
    for _ in range(60):
        if not os.path.exists(f"/proc/{pid}"): return
        time.sleep(0.05)
    os.kill(pid, 9)
    for _ in range(40):
        if not os.path.exists(f"/proc/{pid}"): return
        time.sleep(0.05)
    raise RuntimeError("launcherd did not die")

def run_one(launcher, condition, rnd, rows):
    dp_before = daemon_pid() if launcher == "ours" else None
    dr_before = rss_kb(dp_before) if dp_before else None
    if condition == "cold_daemon" and launcher == "ours":
        kill_daemon()
        dp_before = None; dr_before = None
    l1 = load1()
    r = probe_launch(launcher, preset=None, hold_after_enter=0.35)
    time.sleep(0.15)  # let any auto-spawned daemon settle before sampling
    dp_after = daemon_pid() if launcher == "ours" else None
    dr_after = rss_kb(dp_after) if dp_after else None
    row = {"launcher": launcher, "condition": condition, "round": rnd,
           "order_bias_note": "", "load1_before": l1,
           "first_event_ms": r["first_event_ms"],
           "first_buffer_commit_ms": r["first_buffer_commit_ms"],
           "second_buffer_commit_ms": r["second_buffer_commit_ms"],
           "keyboard_enter_ms": r["keyboard_enter_ms"],
           "first_frame_cb_ms": r["first_frame_cb_ms"],
           "success": r["success"], "commits_in_window": r["commits_in_window"],
           "peak_rss_kb": r["peak_rss_kb"], "cpu_ms_at_close": r["cpu_ms_at_close"],
           "close_ok": r["close_ok"], "exit_after_sigterm_ms": r["exit_after_sigterm_ms"],
           "daemon_pid_before": dp_before, "daemon_rss_kb_before": dr_before,
           "daemon_pid_after": dp_after, "daemon_rss_kb_after": dr_after,
           "argv": r["argv"]}
    rows.append(row)
    print(f"[{condition}] round={rnd} {launcher}: commit={row['first_buffer_commit_ms']}ms "
          f"enter={row['keyboard_enter_ms']}ms ok={row['success']} load1={l1}", flush=True)
    return row

def main():
    n_warm = int(sys.argv[1]) if len(sys.argv) > 1 else 30
    n_cold = int(sys.argv[2]) if len(sys.argv) > 2 else 30
    rows = []
    launchers = ["ours", "fuzzel", "rofi"]
    for rnd in range(1, n_warm + 1):
        order = launchers[rnd % 3:] + launchers[:rnd % 3]  # rotate start offset
        for name in order:
            run_one(name, "warm", rnd, rows)
    for rnd in range(1, n_cold + 1):
        run_one("ours", "cold_daemon", rnd, rows)
    with open(os.path.join(OUT, "startup.csv"), "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=FIELDS); w.writeheader(); w.writerows(rows)
    with open(os.path.join(OUT, "repeated_launch.csv"), "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=FIELDS); w.writeheader()
        w.writerows([r for r in rows if r["condition"] == "warm"])
    print(f"DONE rows={len(rows)} -> {OUT}")

if __name__ == "__main__":
    main()
