#!/usr/bin/env python3
"""Test C: file search.
Ours: synthetic real file trees (10k/50k/100k empty files, realistic names),
scanned by an isolated launcherd (own --db/--root/--socket in /tmp/opencode/benchcmp).
Phases: during_initial_scan (queries as soon as IPC answers), post_scan (x20),
cold_daemon_restart (kill + respawn on populated DB -> first successful query).
Fuzzel/Rofi have no native indexed file search; external integrations are
measured separately and labelled as such (find traversal, dmenu stdin list,
rofi filebrowser mode).
Writes results/file_search.csv and prints a generation/scan log to stdout.
"""
import csv, os, shutil, subprocess, sys, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from ipc_client import DaemonIPC
from wlprobe import probe_launch

HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.path.join(HERE, "results"); os.makedirs(OUT, exist_ok=True)
BASE = "/tmp/opencode/benchcmp"
DAEMON = "/home/mish/LAUNCHER/build/release/launcherd"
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
    for s in (sock,):
        try: os.unlink(s)
        except FileNotFoundError: pass
    p = subprocess.Popen([DAEMON, "--db", db, "--root", root, "--socket", sock],
                         stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    return p

def wait_ipc(sock, timeout_s=60):
    t0 = time.monotonic()
    while time.monotonic() - t0 < timeout_s:
        try:
            ipc = DaemonIPC(sock); return ipc, (time.monotonic() - t0) * 1000
        except Exception:
            time.sleep(0.025)
    raise RuntimeError("daemon IPC never came up")

def run_queries(ipc, dataset, phase, reps, rows, tag):
    st = ipc.status()
    for label, q in QUERIES:
        for rep in range(1, reps + 1):
            dt, gen, res = ipc.query(q)
            need = "quixoticledger7734" if label == "rare_needle" else q
            correct = "yes" if any(need.lower() in (r[1] + r[2]).lower() for r in res) else "no"
            rows.append({"launcher": "ours", "path": "daemon_ipc_indexed", "dataset": dataset,
                         "phase": phase, "query_label": label, "query": q, "rep": rep,
                         "latency_ms": round(dt, 3), "result_count": len(res),
                         "top1": res[0][1][:70] if res else "", "needle_in_results": correct if label == "rare_needle" else "n/a",
                         "entries_at_query": st["entries"], "candidates": st["candidates"],
                         "index_state": st["state"], "tag": tag})
    print(f"  {tag} {phase}: entries={st['entries']} state={st['state']}", flush=True)

def kill(p):
    if p.poll() is None:
        p.terminate()
        try: p.wait(timeout=5)
        except Exception: p.kill(); p.wait()

def main():
    sizes = [int(x) for x in sys.argv[1:]] or [10000, 50000, 100000]
    rows = []
    os.makedirs(BASE, exist_ok=True)
    for n in sizes:
        tag = f"tree{n}"
        root = os.path.join(BASE, tag); db = os.path.join(BASE, f"{tag}.sqlite"); sock = os.path.join(BASE, f"{tag}.sock")
        if os.path.exists(root): shutil.rmtree(root)
        for suf in ("", "-wal", "-shm"):
            try: os.unlink(db + suf)
            except FileNotFoundError: pass
        t0 = time.monotonic(); made = gen_tree(root, n); gen_ms = (time.monotonic() - t0) * 1000
        cnt = subprocess.run(["find", root, "-type", "f"], capture_output=True, text=True).stdout.count("\n")
        print(f"== {tag}: created {made} files (find count={cnt}) in {gen_ms/1000:.1f}s", flush=True)
        rows.append({"launcher": "ours", "path": "synthetic_generation", "dataset": str(n),
                     "phase": "tree_generation", "query_label": "", "query": "", "rep": 0,
                     "latency_ms": round(gen_ms, 1), "result_count": cnt, "top1": "",
                     "needle_in_results": "", "entries_at_query": "", "candidates": "",
                     "index_state": "", "tag": f"gen_ms;files={made}"})
        t_spawn = time.monotonic()
        daemon = spawn_daemon(db, root, sock)
        ipc, ready_ms = wait_ipc(sock)
        print(f"  daemon IPC up in {ready_ms:.0f}ms, status={ipc.status()}", flush=True)
        run_queries(ipc, str(n), "during_initial_scan", 5, rows, tag)
        # wait for scan completion: state==3 (watching) and entries stable at >= expected-ish
        t_scan0 = time.monotonic(); last = -1; stable = 0
        while time.monotonic() - t_scan0 < 600:
            st = ipc.status()
            if st["entries"] == last and st["state"] == 3: stable += 1
            else: stable = 0
            last = st["entries"]
            if stable >= 3 and st["state"] == 3: break
            time.sleep(0.5)
        scan_ms = (time.monotonic() - t_spawn) * 1000
        st = ipc.status()
        print(f"  scan complete-ish: {scan_ms/1000:.1f}s entries={st['entries']} state={st['state']}", flush=True)
        rows.append({"launcher": "ours", "path": "daemon_scan", "dataset": str(n),
                     "phase": "initial_scan", "query_label": "", "query": "", "rep": 0,
                     "latency_ms": round(scan_ms, 1), "result_count": st["entries"], "top1": "",
                     "needle_in_results": "", "entries_at_query": st["entries"],
                     "candidates": st["candidates"], "index_state": st["state"],
                     "tag": f"spawn_to_watching_ms;files_on_disk={cnt}"})
        run_queries(ipc, str(n), "post_scan_warm", 20, rows, tag)
        # find traversal baseline on this tree (external, unindexed)
        for rep in range(1, 4):
            t0 = time.monotonic()
            out = subprocess.run(["find", root, "-type", "f", "-name", "*quixoticledger7734*"],
                                 capture_output=True, text=True)
            rows.append({"launcher": "external-find", "path": "traversal_no_index", "dataset": str(n),
                         "phase": "post_scan_warm", "query_label": "rare_needle", "query": "*quixoticledger7734*",
                         "rep": rep, "latency_ms": round((time.monotonic()-t0)*1000, 2),
                         "result_count": out.stdout.count("\n"), "top1": "", "needle_in_results": "yes" if "quixotic" in out.stdout else "no",
                         "entries_at_query": cnt, "candidates": "", "index_state": "", "tag": "find_name_search"})
        ipc.close()
        # cold daemon restart on populated DB
        kill(daemon); time.sleep(0.3)
        t0 = time.monotonic(); daemon = spawn_daemon(db, root, sock)
        ipc, ready_ms = wait_ipc(sock)
        dt, gen, res = ipc.query("quixoticledger7734")
        rows.append({"launcher": "ours", "path": "daemon_cold_restart", "dataset": str(n),
                     "phase": "cold_restart_first_query", "query_label": "rare_needle",
                     "query": "quixoticledger7734", "rep": 1,
                     "latency_ms": round(dt, 3), "result_count": len(res),
                     "top1": res[0][1][:70] if res else "",
                     "needle_in_results": "yes" if res and "quixotic" in (res[0][1] + res[0][2]).lower() else "no",
                     "entries_at_query": ipc.status()["entries"], "candidates": "", "index_state": "",
                     "tag": f"spawn_to_ipc_ready_ms={ready_ms:.0f};spawn_to_first_result_ms={(time.monotonic()-t0)*1000:.0f}"})
        print(f"  cold restart: ipc_ready={ready_ms:.0f}ms first_query={dt:.2f}ms top={res[0][1] if res else ''!r}", flush=True)
        run_queries(ipc, str(n), "post_scan_warm_after_restart", 5, rows, tag)
        ipc.close(); kill(daemon)
        if n == 10000:
            # external fuzzel dmenu + rofi filebrowser integrations on the 10k tree (labelled external)
            lst = os.path.join(BASE, "tree10000.list")
            with open(lst, "w") as fh:
                subprocess.run(["find", root, "-type", "f"], stdout=fh)
            for rep in range(1, 6):
                r = probe_launch("fuzzel", argv_override=["sh", "-c", f"fuzzel -d < {lst}"],
                                 hold_after_enter=0.5, timeout_s=8)
                rows.append({"launcher": "fuzzel", "path": "external_dmenu_find_list", "dataset": "10000",
                             "phase": "post_scan_warm", "query_label": "(none)", "query": "", "rep": rep,
                             "latency_ms": r["first_buffer_commit_ms"], "result_count": "",
                             "top1": "", "needle_in_results": "n/a", "entries_at_query": cnt,
                             "candidates": r["peak_rss_kb"], "index_state": "", "tag": "first_buffer_commit_ms;stdin=find_output"})
            for rep in range(1, 6):
                r = probe_launch("rofi", argv_override=["rofi", "-show", "filebrowser"], hold_after_enter=0.5, timeout_s=8)
                rows.append({"launcher": "rofi", "path": "filebrowser_native_traversal", "dataset": "10000",
                             "phase": "post_scan_warm", "query_label": "(cwd listing)", "query": "", "rep": rep,
                             "latency_ms": r["first_buffer_commit_ms"], "result_count": "",
                             "top1": "", "needle_in_results": "n/a", "entries_at_query": cnt,
                             "candidates": r["peak_rss_kb"], "index_state": "", "tag": "first_buffer_commit_ms;opens_cwd_not_tree_root"})
            print("  external fuzzel-dmenu / rofi-filebrowser probes done", flush=True)
        shutil.rmtree(root, ignore_errors=True)
        for suf in ("", "-wal", "-shm"):
            try: os.unlink(db + suf)
            except FileNotFoundError: pass
        print(f"== {tag} cleaned", flush=True)
    fields = ["launcher", "path", "dataset", "phase", "query_label", "query", "rep", "latency_ms",
              "result_count", "top1", "needle_in_results", "entries_at_query", "candidates", "index_state", "tag"]
    with open(os.path.join(OUT, "file_search.csv"), "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=fields); w.writeheader(); w.writerows(rows)
    print("DONE rows=", len(rows), "->", OUT)

if __name__ == "__main__":
    main()
