#!/usr/bin/env python3
"""File-search bench (v2): synthetic trees at 10k/50k/100k scanned by
isolated launcherd; post-scan IPC medians + cold-restart first query
(with catalogue completeness from the v1 extension). Writes
bench_v2/results/file_search.csv. Baseline:
bench_compare/results/file_search.csv. Trees/DBs stay under
/tmp/opencode/benchv2 for run_coldstart.py reuse (delete manually).
"""
import csv, os, shutil, subprocess, sys, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from ipc_client_v2 import DaemonIPCV2

BASE = "/tmp/opencode/benchv2"
DAEMON = os.environ.get("LAUNCHERD_BIN", "/home/mish/LAUNCHER/build/release/launcherd")
QUERIES = [("common_module", "module-0042"), ("common_report", "report"),
           ("broad_file", "file-0042"), ("rare_needle", "quixoticledger7734"),
           ("absent", "qqqzzznotfound99")]
EXTS = [".txt", ".md", ".py", ".c", ".rs", ".log", ".json", ".yaml"]


def gen_tree(root, n):
    os.makedirs(root, exist_ok=True)
    per_dir = 100
    made = 0
    idx = 0
    while made < n:
        proj = idx // 20; mod = (idx // 5) % 20; slot = idx % 5
        d = os.path.join(root, f"project-{proj:04d}", f"src-{slot}", f"module-{mod:04d}")
        os.makedirs(d, exist_ok=True)
        for k in range(per_dir):
            if made >= n: break
            ext = EXTS[(made + k) % len(EXTS)]
            if made in (5, 5005, 50005, 99995):
                name = f"zzquixoticledger7734_report-{made}{ext}"
            elif made in (15, 15015, 75015):
                name = f"annual-report-2026-final-{made}{ext}"
            else:
                name = f"file-{made:06d}{ext}"
            p = os.path.join(d, name)
            fd = os.open(p, os.O_CREAT | os.O_WRONLY, 0o644); os.close(fd)
            made += 1
        idx += 1
    return made


def spawn_daemon(db, root, sock):
    try:
        os.unlink(sock)
    except FileNotFoundError:
        pass
    return subprocess.Popen([DAEMON, "--db", db, "--root", root, "--socket", sock],
                            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def wait_ipc(sock, timeout_s=60):
    t0 = time.monotonic()
    while time.monotonic() - t0 < timeout_s:
        try:
            return DaemonIPCV2(sock), (time.monotonic() - t0) * 1000
        except Exception:
            time.sleep(0.025)
    raise RuntimeError("daemon IPC never came up")


def wait_ready(ipc, timeout_s=600):
    t0 = time.monotonic()
    last_entries = -1
    stable = 0
    while time.monotonic() - t0 < timeout_s:
        st = ipc.status()
        if st["catalogue_state_name"] == "ready":
            return st, (time.monotonic() - t0) * 1000
        # Old-daemon A/B fallback: WATCHING + stable entries.
        if st["catalogue_state_name"].startswith("not_initialized") and st["state"] == 3:
            if st["entries"] == last_entries and st["entries"] > 0:
                stable += 1
                if stable >= 3:
                    return st, (time.monotonic() - t0) * 1000
            else:
                stable = 0
            last_entries = st["entries"]
        time.sleep(0.2)
    raise RuntimeError("catalogue never became ready")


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


def run_queries(ipc, dataset, phase, reps, rows, tag, daemon_pid=None):
    st = ipc.status()
    rss, pss = mem_info(daemon_pid) if daemon_pid else (None, None)
    for label, q in QUERIES:
        for rep in range(1, reps + 1):
            dt, gen, res, comp = ipc.query(q)
            rows.append({"dataset": dataset, "phase": phase, "query_label": label,
                         "query": q, "rep": rep, "latency_ms": round(dt, 3),
                         "result_count": len(res),
                         "top1": res[0][1][:70] if res else "",
                         "needle_present": ("yes" if any(r[0] in ("file", "directory") and "quixoticledger7734" in (r[1] + r[3]).lower() for r in res) else "no") if label == "rare_needle" else "n/a",
                         "completeness_state": comp[0] if comp else "",
                         "completeness_name": ("ready" if comp and comp[0] == 3 else "not_ready" if comp else "unknown"),
                         "candidates_at_query": comp[2] if comp else "",
                         "entries": st["entries"], "tag": tag,
                         "daemon_rss_kb": rss or "", "daemon_pss_kb": pss or ""})
    print(f"  {tag} {phase}: entries={st['entries']} state={st['catalogue_state_name']}", flush=True)


def kill(p):
    if p.poll() is None:
        p.terminate()
        try:
            p.wait(timeout=5)
        except Exception:
            p.kill(); p.wait()


def main():
    sizes = [int(x) for x in sys.argv[1:]] or [10000, 50000, 100000]
    rows = []
    os.makedirs(BASE, exist_ok=True)
    load1 = float(open("/proc/loadavg").read().split()[0])
    for n in sizes:
        tag = f"tree{n}"
        root = os.path.join(BASE, tag); db = os.path.join(BASE, f"{tag}.sqlite"); sock = os.path.join(BASE, f"{tag}.sock")
        if os.path.exists(root):
            shutil.rmtree(root)
        for suf in ("", "-wal", "-shm"):
            try: os.unlink(db + suf)
            except FileNotFoundError: pass
        t0 = time.monotonic(); made = gen_tree(root, n)
        print(f"== {tag}: created {made} files in {time.monotonic()-t0:.1f}s load1={load1}", flush=True)
        t_spawn = time.monotonic()
        daemon = spawn_daemon(db, root, sock)
        ipc, ready_ms = wait_ipc(sock)
        print(f"  daemon IPC up in {ready_ms:.0f}ms, status={ipc.status()}", flush=True)
        # Queries during initial scan: capture completeness honestly.
        run_queries(ipc, str(n), "during_initial_scan", 2, rows, tag, daemon.pid)
        st, wait_ms = wait_ready(ipc)
        scan_ms = (time.monotonic() - t_spawn) * 1000
        rss, pss = mem_info(daemon.pid)
        print(f"  ready: scan_ms={scan_ms:.0f} entries={st['entries']} rss={rss}kb pss={pss}kb", flush=True)
        run_queries(ipc, str(n), "post_scan_warm", 20, rows, tag, daemon.pid)
        ipc.close(); kill(daemon); time.sleep(0.3)
        # Cold restart on populated DB.
        t0 = time.monotonic(); daemon = spawn_daemon(db, root, sock)
        ipc, ready_ms = wait_ipc(sock)
        dt, gen, res, comp = ipc.query("quixoticledger7734")
        rows.append({"dataset": str(n), "phase": "cold_restart_first_query",
                     "query_label": "rare_needle", "query": "quixoticledger7734",
                     "rep": 1, "latency_ms": round(dt, 3), "result_count": len(res),
                     "top1": res[0][1][:70] if res else "",
                     "needle_present": "yes" if res and res[0][0] in ("file", "directory") and "quixotic" in (res[0][1] + res[0][3]).lower() else "no",
                     "completeness_state": comp[0] if comp else "",
                     "completeness_name": ("ready" if comp and comp[0] == 3 else "not_ready" if comp else "unknown"),
                     "candidates_at_query": comp[2] if comp else "",
                     "entries": ipc.status()["entries"],
                     "tag": f"spawn_to_ipc_ready_ms={ready_ms:.0f};spawn_to_first_result_ms={(time.monotonic()-t0)*1000:.0f};scan_ms={scan_ms:.0f}",
                     "daemon_rss_kb": rss or "", "daemon_pss_kb": pss or ""})
        print(f"  cold restart: ipc_ready={ready_ms:.0f}ms first_query={dt:.2f}ms comp={comp} top={res[0][1] if res else ''!r}", flush=True)
        run_queries(ipc, str(n), "post_scan_warm_after_restart", 5, rows, tag, daemon.pid)
        ipc.close(); kill(daemon)
        print(f"== {tag} done (tree/db retained in {BASE})", flush=True)
    out = os.path.join(os.path.dirname(os.path.abspath(__file__)), "results")
    os.makedirs(out, exist_ok=True)
    path = os.path.join(out, "file_search.csv")
    with open(path, "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=list(rows[0].keys()))
        w.writeheader(); w.writerows(rows)
    print("DONE rows=", len(rows), "->", path)


if __name__ == "__main__":
    main()
