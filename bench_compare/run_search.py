#!/usr/bin/env python3
"""Test B (application search) + backend/interactive substitutes (Test D).
Paths measured (kept strictly separate in the CSV `path` column):
  ours_daemon_ipc : Unix-socket QUERY -> RESULTS (backend only, no render)
  ours_cli        : launcher-cli in-process engine elapsed_ms (backend only)
  gui_preset      : fuzzel --search Q / rofi -filter Q, invocation -> first
                    buffer commit (end-to-end; results rendered in first frame)
  gui_preset_internal : fuzzel --print-timing-info self-reported breakdown
Interactive GUI typing is unavailable in this session (no synthetic keyboard
reaches layer-shell clients under niri; see report). Rapid-query superseding
is measured over IPC instead and written to interactive.csv.
"""
import csv, os, re, subprocess, sys, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from wlprobe import probe_launch
from ipc_client import DaemonIPC

HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.path.join(HERE, "results"); os.makedirs(OUT, exist_ok=True)
QUERIES = ["firefox", "helium", "code", "terminal", "calc", "f", "e", "zzzqqqnomatch"]
# Expected top application if one exists in this catalogue (for correctness note)
EXPECTED = {"helium": "Helium Browser", "terminal": "Foot", "code": "T3 Code",
            "calc": "Calculator", "firefox": None}
CLI = "/home/mish/LAUNCHER/build/release/launcher-cli"
SOCK = os.path.join(os.environ["XDG_RUNTIME_DIR"], "launcher.sock")
FIELDS = ["launcher", "path", "query", "rep", "latency_ms", "first_buffer_commit_ms",
          "second_buffer_commit_ms", "keyboard_enter_ms", "result_count", "top1",
          "top1_type", "expected_in_results", "peak_rss_kb", "cpu_ms", "internal_timing", "load1"]

def load1(): return float(open("/proc/loadavg").read().split()[0])

def expected_in(q, results):
    exp = EXPECTED.get(q)
    if exp is None: return "n/a-no-such-app-installed"
    return "yes" if any(exp.lower() in t.lower() for _, t, *_ in results) else "no"

def main():
    rows = []
    # --- ours via daemon IPC: 30 reps/query, queries in fixed order, 1s spacing batches
    ipc = DaemonIPC(SOCK)
    st = ipc.status(); print("daemon status:", st, flush=True)
    hits = {}
    for q in QUERIES:
        for rep in range(1, 31):
            dt, gen, res = ipc.query(q)
            hits[q] = res
            rows.append({"launcher": "ours", "path": "daemon_ipc", "query": q, "rep": rep,
                         "latency_ms": round(dt, 3), "first_buffer_commit_ms": "",
                         "second_buffer_commit_ms": "", "keyboard_enter_ms": "",
                         "result_count": len(res),
                         "top1": res[0][1][:80] if res else "", "top1_type": res[0][0] if res else "",
                         "expected_in_results": expected_in(q, res),
                         "peak_rss_kb": "", "cpu_ms": "", "internal_timing": "", "load1": load1()})
        print(f"ipc {q}: median-ish last={rows[-1]['latency_ms']}ms top1={rows[-1]['top1']!r} "
              f"expected={rows[-1]['expected_in_results']}", flush=True)
    # --- rapid-fire superseding over IPC (interactive substitute): submit 20, wait last
    rapid = []
    for trial in range(5):
        qs = ["f", "fi", "fir", "fire", "firef", "fi", "f"] * 3
        t0 = time.monotonic()
        gens = [ipc.query_submit_only(x) for x in qs]
        last_gen = gens[-1]
        dt_ms, seen = ipc.query_wait_gen(last_gen)
        total = (time.monotonic() - t0) * 1000
        rapid.append({"scenario": "ipc_rapid_supersede_21_queries", "trial": trial + 1,
                      "last_gen_wait_ms": round(dt_ms, 2), "submit_to_last_results_ms": round(total, 2),
                      "generations_delivered": " ".join(map(str, seen))})
        print("rapid:", rapid[-1], flush=True)
    ipc.close()
    # --- ours via launcher-cli: 10 reps/query (fresh process each: startup included separately)
    for q in QUERIES:
        for rep in range(1, 11):
            t0 = time.monotonic()
            r = subprocess.run([CLI, "--query", q], capture_output=True, text=True, timeout=30)
            wall = (time.monotonic() - t0) * 1000
            m = re.search(r"elapsed_ms=([\d.]+) count=(\d+)", r.stdout)
            top = ""
            m2 = re.search(r"^1\. \[(.*?)\] (.*?) - ", r.stdout, re.M)
            if m2: top = f"{m2.group(2)[:60]}"
            rows.append({"launcher": "ours", "path": "launcher_cli", "query": q, "rep": rep,
                         "latency_ms": float(m.group(1)) if m else "", "first_buffer_commit_ms": "",
                         "second_buffer_commit_ms": "", "keyboard_enter_ms": "",
                         "result_count": int(m.group(2)) if m else "", "top1": top,
                         "top1_type": m2.group(1) if m2 else "",
                         "expected_in_results": expected_in(q, [("", top)]),
                         "peak_rss_kb": "", "cpu_ms": round(wall, 1), "internal_timing": "process_wall_ms",
                         "load1": load1()})
        print(f"cli {q} done", flush=True)
    # --- fuzzel/rofi preset GUI: 5 reps/query, fuzzel also --print-timing-info
    for name in ["fuzzel", "rofi"]:
        for q in QUERIES:
            for rep in range(1, 6):
                extra = ["--print-timing-info"] if name == "fuzzel" else None
                r = probe_launch(name, preset=q, hold_after_enter=0.6, extra_flags=extra)
                rows.append({"launcher": name, "path": "gui_preset", "query": q, "rep": rep,
                             "latency_ms": "", "first_buffer_commit_ms": r["first_buffer_commit_ms"],
                             "second_buffer_commit_ms": r["second_buffer_commit_ms"],
                             "keyboard_enter_ms": r["keyboard_enter_ms"], "result_count": "",
                             "top1": "", "top1_type": "", "expected_in_results": "unavailable-no-screen-read",
                             "peak_rss_kb": r["peak_rss_kb"], "cpu_ms": r["cpu_ms_at_close"],
                             "internal_timing": r["fz_timing"], "load1": load1()})
            print(f"gui_preset {name} {q} done last_commit={rows[-1]['first_buffer_commit_ms']}", flush=True)
    with open(os.path.join(OUT, "application_search.csv"), "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=FIELDS); w.writeheader(); w.writerows(rows)
    with open(os.path.join(OUT, "interactive.csv"), "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=["scenario", "trial", "last_gen_wait_ms",
                                          "submit_to_last_results_ms", "generations_delivered"])
        w.writeheader(); w.writerows(rapid)
    print(f"DONE rows={len(rows)} -> {OUT}")

if __name__ == "__main__":
    main()
