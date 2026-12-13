#!/usr/bin/env python3
"""Aggregate bench_compare/results/*.csv into summary tables.
Percentile method: linear interpolation between closest ranks (numpy 'linear').
Run: python3 stats.py  (all numbers below are computed from the CSVs at runtime)
"""
import csv, os, statistics, sys
HERE = os.path.dirname(os.path.abspath(__file__))
R = os.path.join(HERE, "results")

def rows(name):
    p = os.path.join(R, name)
    return list(csv.DictReader(open(p))) if os.path.exists(p) else []

def nums(vals):
    out = []
    for v in vals:
        try: out.append(float(v))
        except Exception: pass
    return out

def pct(v, q):
    if not v: return float("nan")
    s = sorted(v); k = (len(s) - 1) * q; f = int(k); c = min(f + 1, len(s) - 1)
    return s[f] + (s[c] - s[f]) * (k - f)

def summ(vals):
    v = nums(vals)
    if not v: return "n/a"
    return (f"n={len(v)} med={pct(v,.5):.1f} p95={pct(v,.95):.1f} min={min(v):.1f} "
            f"max={max(v):.1f} sd={statistics.pstdev(v) if len(v)>1 else 0:.1f}")

def med(vals):
    v = nums(vals); return f"{pct(v,.5):.1f}" if v else "n/a"

print("===== STARTUP (Test A) first_buffer_commit_ms =====")
st = rows("startup.csv")
for cond in ["warm", "cold_daemon"]:
    for name in ["ours", "fuzzel", "rofi"]:
        g = [r for r in st if r["condition"] == cond and r["launcher"] == name]
        if not g: continue
        ok = sum(r["success"] == "1" for r in g)
        print(f"{cond:12s} {name:7s} success={ok}/{len(g)} commit[{summ([r['first_buffer_commit_ms'] for r in g])}] "
              f"enter_med={med([r['keyboard_enter_ms'] for r in g])} framecb_med={med([r['first_frame_cb_ms'] for r in g])} "
              f"first_event_med={med([r['first_event_ms'] for r in g])} peakRSS_med={med([r['peak_rss_kb'] for r in g])}KB "
              f"cpu_at_close_med={med([r['cpu_ms_at_close'] for r in g])}ms close_ok={sum(r['close_ok']=='True' for r in g)}/{len(g)}")
        loads = nums([r["load1_before"] for r in g])
        if loads: print(f"             load1 range {min(loads):.2f}..{max(loads):.2f} median {pct(loads,.5):.2f}")
print("ours daemon RSS warm block (kb): first_before=",
      next((r["daemon_rss_kb_before"] for r in st if r["launcher"]=="ours" and r["condition"]=="warm" and r["daemon_rss_kb_before"]), None),
      "last_after=", [r["daemon_rss_kb_after"] for r in st if r["launcher"]=="ours" and r["condition"]=="warm"][-1:])
s100 = rows("startup_100k.csv")
print(f"ours warm 100k catalogue: commit[{summ([r['first_buffer_commit_ms'] for r in s100])}] enter_med={med([r['keyboard_enter_ms'] for r in s100])} peakRSS_med={med([r['peak_rss_kb'] for r in s100])}KB daemonRSS={s100[0]['daemon_rss_kb'] if s100 else 'n/a'}KB")

print("\n===== APP SEARCH (Test B) ours daemon IPC latency_ms (backend only) =====")
app = rows("application_search.csv")
for q in ["firefox","helium","code","terminal","calc","f","e","zzzqqqnomatch"]:
    g = [r for r in app if r["path"]=="daemon_ipc" and r["query"]==q]
    top1s = {}
    for r in g: top1s[(r["top1_type"], r["top1"])] = top1s.get((r["top1_type"], r["top1"]), 0) + 1
    top = max(top1s.items(), key=lambda kv: kv[1])[0] if top1s else ("","")
    exp = g[0]["expected_in_results"] if g else "?"
    print(f"ipc  {q:16s} [{summ([r['latency_ms'] for r in g])}] top1={top[0]}:{top[1][:38]!r} expected={exp}")
print("\n-- ours launcher-cli elapsed_ms (backend only, fresh process; cpu_ms col = whole-process wall) --")
for q in ["firefox","helium","code","terminal","calc","f","e","zzzqqqnomatch"]:
    g = [r for r in app if r["path"]=="launcher_cli" and r["query"]==q]
    print(f"cli  {q:16s} [{summ([r['latency_ms'] for r in g])}] process_wall_med={med([r['cpu_ms'] for r in g])}ms top1={g[0]['top1'][:38]!r}" if g else f"cli {q} none")
print("\n===== APP SEARCH GUI preset (invocation -> first buffer commit, results in first frame) =====")
for name in ["fuzzel","rofi"]:
    for q in ["firefox","helium","code","terminal","calc","f","e","zzzqqqnomatch"]:
        g = [r for r in app if r["path"]=="gui_preset" and r["launcher"]==name and r["query"]==q]
        if g: print(f"{name:7s} {q:16s} [{summ([r['first_buffer_commit_ms'] for r in g])}] 2ndcommit_med={med([r['second_buffer_commit_ms'] for r in g])} peakRSS_med={med([r['peak_rss_kb'] for r in g])}KB cpu_med={med([r['cpu_ms'] for r in g])}ms internal={g[0]['internal_timing']}")
print("\n===== INTERACTIVE substitutes (Test D, IPC backend) =====")
for r in rows("interactive.csv"): print(r)
print("\n===== FILE SEARCH (Test C) ours daemon IPC post_scan_warm latency_ms =====")
fs = rows("file_search.csv")
for ds in ["10000","50000","100000"]:
    for lab in ["common_module","common_report","broad_file","rare_needle","absent"]:
        g = [r for r in fs if r["dataset"]==ds and r["phase"]=="post_scan_warm" and r["path"]=="daemon_ipc_indexed" and r["query_label"]==lab]
        if g: print(f"ds={ds:7s} {lab:16s} [{summ([r['latency_ms'] for r in g])}] cnt_med={med([r['result_count'] for r in g])} top1={g[0]['top1'][:44]!r}")
print("-- during initial scan (entries=0 phase) rare_needle --")
for ds in ["10000","50000","100000"]:
    g = [r for r in fs if r["dataset"]==ds and r["phase"]=="during_initial_scan" and r["query_label"]=="rare_needle"]
    if g: print(f"ds={ds} [{summ([r['latency_ms'] for r in g])}] cnt={g[0]['result_count']} top1={g[0]['top1'][:44]!r} (file absent: catalogue still empty)")
print("-- cold restart first query + scan/generation rows --")
for r in fs:
    if r["path"] in ("daemon_cold_restart","daemon_scan","synthetic_generation"):
        print(r["dataset"], r["path"], "latency_ms=", r["latency_ms"], "count=", r["result_count"], "top1=", r["top1"][:40], "tag=", r["tag"])
print("-- after-restart rare_needle reps (file present in results?) --")
for ds in ["10000","50000","100000"]:
    g = [r for r in fs if r["dataset"]==ds and r["phase"]=="post_scan_warm_after_restart" and r["query_label"]=="rare_needle"]
    print(f"ds={ds} reps={len(g)} file_top1_in={sum('quixoticledger' in r['top1'] for r in g)} lat[{summ([r['latency_ms'] for r in g])}]")
print("-- external (non-equivalent) --")
for path in ["traversal_no_index","external_dmenu_find_list","filebrowser_native_traversal"]:
    for ds in sorted(set(r["dataset"] for r in fs if r["path"]==path)):
        g = [r for r in fs if r["path"]==path and r["dataset"]==ds]
        print(f"{path} ds={ds} [{summ([r['latency_ms'] for r in g])}]")
print("\n===== MEMORY (Test E) =====")
for r in rows("memory.csv"):
    print(f"{r['subject']:14s} {r['phase']:38s} RSSmed={r['rss_median_kb']}KB RSSmax={r['rss_max_kb']} PSSmed={r['pss_median_kb']}KB CPU%1core={r['cpu_percent_1core']} win={r['window_s']}s samples={r['samples']} {r['notes']}")
print("\n===== REPEATED LAUNCH (Test F) = warm block of startup.csv =====")
for name in ["ours","fuzzel","rofi"]:
    g = [r for r in rows("repeated_launch.csv") if r["launcher"]==name]
    print(f"{name:7s} success={sum(r['success']=='1' for r in g)}/{len(g)} commit[{summ([r['first_buffer_commit_ms'] for r in g])}] peakRSS_first={g[0]['peak_rss_kb']}KB peakRSS_last={g[-1]['peak_rss_kb']}KB")
