#!/usr/bin/env python3
"""App-search backend bench (v2): isolated launcherd (copied real DB,
tmp socket) + IPC QUERY->RESULTS medians. Writes
bench_v2/results/application_search.csv. Baseline for comparison:
bench_compare/results/application_search.csv (daemon_ipc rows).
"""
import csv, os, shutil, subprocess, sys, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from ipc_client_v2 import DaemonIPCV2

BASE = "/tmp/opencode/benchv2"
DAEMON = "/home/mish/LAUNCHER/build/release/launcherd"
REAL_DB = os.path.expanduser("~/.cache/launcher/index.sqlite")
QUERIES = ["firefox", "helium", "code", "terminal", "calc", "calculator",
           "f", "e", "foot", "report", "module", "zzzqqqnomatch"]
REPS = 30


def mem_info(pid):
    rss = pss = None
    try:
        for line in open(f"/proc/{pid}/status"):
            if line.startswith("VmRSS:"):
                rss = int(line.split()[1])
    except Exception:
        pass
    try:
        for line in open(f"/proc/{pid}/smaps_rollup"):
            if line.startswith("Pss:"):
                pss = int(line.split()[1])
    except Exception:
        pass
    return rss, pss


def main():
    os.makedirs(BASE, exist_ok=True)
    db = os.path.join(BASE, "appbench.sqlite")
    sock = os.path.join(BASE, "appbench.sock")
    for suf in ("", "-wal", "-shm"):
        try:
            os.unlink(db + suf)
        except FileNotFoundError:
            pass
    subprocess.run(["sqlite3", REAL_DB, f".backup {db}"], check=True)
    try:
        os.unlink(sock)
    except FileNotFoundError:
        pass
    daemon = subprocess.Popen([DAEMON, "--db", db, "--root", os.path.expanduser("~"),
                               "--socket", sock],
                              stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    rows = []
    try:
        # Wait for IPC + catalogue READY (extension-aware).
        ipc = None
        t0 = time.monotonic()
        while time.monotonic() - t0 < 60:
            try:
                ipc = DaemonIPCV2(sock, timeout=5)
                break
            except Exception:
                time.sleep(0.05)
        if ipc is None:
            raise RuntimeError("daemon IPC never came up")
        load1 = float(open("/proc/loadavg").read().split()[0])
        print(f"daemon up; load1={load1}", flush=True)
        # First STATUS may be a hello push; poll until READY.
        t0 = time.monotonic()
        while time.monotonic() - t0 < 60:
            st = ipc.status()
            if st["catalogue_state_name"] == "ready":
                break
            time.sleep(0.1)
        # Also wait for the coordinator reconcile scan (WATCHING)
        # so delta batches/resubmits do not pollute query timings.
        t0 = time.monotonic()
        while time.monotonic() - t0 < 180:
            st = ipc.status()
            if st["state"] == 3 and st["catalogue_state_name"] == "ready":
                break
            time.sleep(0.25)
        print(f"initial status={ipc.status()}", flush=True)
        rss, pss = mem_info(daemon.pid)
        print(f"daemon pid={daemon.pid} rss_kb={rss} pss_kb={pss}", flush=True)
        for q in QUERIES:
            for rep in range(1, REPS + 1):
                dt, gen, res, comp = ipc.query(q)
                rows.append({
                    "query": q, "rep": rep, "latency_ms": round(dt, 3),
                    "result_count": len(res),
                    "top1": res[0][1][:70] if res else "",
                    "top1_type": res[0][0] if res else "",
                    "top5": " | ".join(f"{r[0]}:{r[1][:40]}" for r in res[:5]),
                    "completeness_state": comp[0] if comp else "",
                    "candidates": comp[2] if comp else "",
                    "daemon_rss_kb": rss or "", "daemon_pss_kb": pss or "",
                    "load1": load1,
                })
            top5 = rows[-REPS]["top5"] if rows else ""
            print(f"{q}: top5={top5}", flush=True)
        ipc.close()
    finally:
        if daemon.poll() is None:
            daemon.terminate()
            try:
                daemon.wait(timeout=5)
            except Exception:
                daemon.kill(); daemon.wait()
    out = os.path.join(os.path.dirname(os.path.abspath(__file__)), "results")
    os.makedirs(out, exist_ok=True)
    path = os.path.join(out, "application_search.csv")
    with open(path, "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=list(rows[0].keys()))
        w.writeheader(); w.writerows(rows)
    print("DONE ->", path)


if __name__ == "__main__":
    main()
