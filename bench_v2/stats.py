#!/usr/bin/env python3
"""Summarize bench_v2/results/*.csv: median/p95/min/max/sd per group.
Usage: python3 bench_v2/stats.py [results_dir]"""
import csv, os, statistics, sys

R = sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(os.path.abspath(__file__)), "results")


def rows(name):
    p = os.path.join(R, name)
    return list(csv.DictReader(open(p))) if os.path.exists(p) else []


def nums(vals):
    out = []
    for v in vals:
        try:
            out.append(float(v))
        except Exception:
            pass
    return out


def pct(v, q):
    if not v:
        return float("nan")
    s = sorted(v); k = (len(s) - 1) * q; f = int(k); c = min(f + 1, len(s) - 1)
    return s[f] + (s[c] - s[f]) * (k - f)


def summ(vals):
    v = nums(vals)
    if not v:
        return "n/a"
    return (f"n={len(v)} med={pct(v, .5):.2f} p95={pct(v, .95):.2f} min={min(v):.2f} "
            f"max={max(v):.2f} sd={statistics.pstdev(v) if len(v) > 1 else 0:.2f}")


print("===== APP SEARCH (daemon IPC, backend only) =====")
for q in ["firefox", "helium", "code", "terminal", "calc", "calculator", "f", "e", "foot", "report", "module", "zzzqqqnomatch"]:
    g = [r for r in rows("application_search.csv") if r["query"] == q]
    if g:
        print(f"{q:16s} [{summ([r['latency_ms'] for r in g])}] top1={g[0]['top1_type']}:{g[0]['top1'][:44]!r} top5={g[0]['top5'][:110]!r}")

print("\n===== FILE SEARCH (daemon IPC, backend only) =====")
for ds in ["10000", "50000", "100000"]:
    for lab in ["common_module", "common_report", "broad_file", "rare_needle", "absent"]:
        g = [r for r in rows("file_search.csv") if r["dataset"] == ds and r["phase"] == "post_scan_warm" and r["query_label"] == lab]
        if g:
            print(f"ds={ds:7s} {lab:16s} [{summ([r['latency_ms'] for r in g])}] top1={g[0]['top1'][:44]!r} comp={g[0]['completeness_name']}")
    for r in rows("file_search.csv"):
        if r["dataset"] == ds and r["phase"] in ("during_initial_scan", "cold_restart_first_query") and r["query_label"] == "rare_needle":
            pass
    g = [r for r in rows("file_search.csv") if r["dataset"] == ds and r["phase"] == "during_initial_scan" and r["query_label"] == "rare_needle"]
    if g:
        print(f"ds={ds:7s} during-scan rare [{summ([r['latency_ms'] for r in g])}] comp={g[0]['completeness_name']} needle={g[0]['needle_present']}")
    g = [r for r in rows("file_search.csv") if r["dataset"] == ds and r["phase"] == "cold_restart_first_query"]
    for r in g:
        print(f"ds={ds:7s} cold-restart first latency={r['latency_ms']} comp={r['completeness_name']} needle={r['needle_present']} tag={r['tag']}")

print("\n===== STARTUP (GUI first buffer commit) =====")
for cond in ["warm", "cold_daemon"]:
    g = [r for r in rows("startup.csv") if r["condition"] == cond]
    if g:
        ok = sum(r["success"] == "1" for r in g)
        print(f"{cond:12s} success={ok}/{len(g)} commit[{summ([r['first_buffer_commit_ms'] for r in g])}] enter_med={pct(nums([r['keyboard_enter_ms'] for r in g]), .5):.1f} peakRSS_med={pct(nums([r['peak_rss_kb'] for r in g]), .5):.0f}KB")
