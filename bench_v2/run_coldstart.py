#!/usr/bin/env python3
"""Cold-start completeness test (v2): uses the 100k tree/DB left by
run_file_bench.py (or builds a 50k one). Checks, in order:
1. fresh daemon: state sequence while paging (never false-ready),
   query during indexing carries a not-ready completeness,
2. after READY: needle query returns ready completeness,
3. daemon killed mid-(re)scan and restarted: recovers to READY,
4. daemon terminated with a client connected, restarted: a fresh
   connection's pushed STATUS + first query are READY-correct.
Writes bench_v2/results/coldstart.csv + prints a timeline.
"""
import csv, os, subprocess, sys, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from ipc_client_v2 import DaemonIPCV2

BASE = "/tmp/opencode/benchv2"
DAEMON = "/home/mish/LAUNCHER/build/release/launcherd"


def spawn(db, root, sock):
    try: os.unlink(sock)
    except FileNotFoundError: pass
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


def kill(p, sig="TERM"):
    if p.poll() is None:
        p.terminate() if sig == "TERM" else p.kill()
        try: p.wait(timeout=5)
        except Exception: p.kill(); p.wait()


def main():
    n = sys.argv[1] if len(sys.argv) > 1 else "100000"
    root = os.path.join(BASE, f"tree{n}")
    db = os.path.join(BASE, f"tree{n}.sqlite")
    sock = os.path.join(BASE, f"tree{n}.sock")
    if not os.path.isdir(root) or not os.path.exists(db):
        print("run run_file_bench.py first to leave tree/db behind", flush=True)
        return 2
    rows = []

    def note(phase, detail, comp=None, needle="n/a"):
        st = comp[0] if comp else ""
        rows.append({"phase": phase, "detail": detail, "completeness_state": st,
                     "needle_present": needle,
                     "candidates": comp[2] if comp else ""})
        print(f"[{phase}] {detail} state={st} needle={needle}", flush=True)

    # Phase 1: cold daemon on populated DB.
    t0 = time.monotonic()
    daemon = spawn(db, root, sock)
    ipc, ready_ms = wait_ipc(sock)
    note("cold_ipc_up", f"spawn_to_ipc_ready_ms={ready_ms:.0f}")
    # Poll status sequence until ready (records honest transitions).
    seen = []
    queried_partial = False
    deadline = time.monotonic() + 120
    while time.monotonic() < deadline:
        st = ipc.status()
        if not seen or seen[-1] != st["catalogue_state_name"]:
            seen.append(st["catalogue_state_name"])
            note("status_poll", f"state->{st['catalogue_state_name']} candidates={st['candidates']} pending={st['pending_count']}")
        if st["catalogue_state_name"] == "ready":
            break
        if st["catalogue_state_name"] == "partial" and not queried_partial:
            queried_partial = True
            dt, gen, res, comp = ipc.query("quixoticledger7734")
            needle = "yes" if res and res[0][0] in ("file", "directory") and "quixotic" in (res[0][1] + res[0][2]).lower() else "no"
            note("query_during_partial", f"latency_ms={dt:.2f} count={len(res)} top={res[0][1] if res else ''!r}", comp, needle)
        time.sleep(0.05)
    note("status_sequence", " -> ".join(seen))
    # First query AFTER ready must carry ready completeness + needle.
    dt, gen, res, comp = ipc.query("quixoticledger7734")
    needle = "yes" if res and res[0][0] in ("file", "directory") and "quixotic" in (res[0][1] + res[0][2]).lower() else "no"
    note("query_after_ready", f"latency_ms={dt:.2f} top={res[0][1] if res else ''!r}", comp, needle)
    dt, gen, res, comp = ipc.query("module-0042")
    note("query_after_ready_module", f"latency_ms={dt:.2f} count={len(res)}", comp)
    ipc.close()

    # Phase 2: kill (SIGKILL) mid-restart, then restart and recover.
    kill(daemon)
    daemon = spawn(db, root, sock)
    ipc, _ = wait_ipc(sock)
    time.sleep(0.05)  # let paging start
    kill(daemon, "KILL")
    try:
        ipc.close()
    except Exception:
        pass
    note("sigkill_during_load", "daemon SIGKILLed during reload")
    daemon = spawn(db, root, sock)
    ipc, ready_ms = wait_ipc(sock)
    deadline = time.monotonic() + 120
    recovered = False
    while time.monotonic() < deadline:
        st = ipc.status()
        if st["catalogue_state_name"] == "ready":
            recovered = True
            break
        time.sleep(0.05)
    note("recover_after_sigkill", f"recovered={recovered} spawn_to_ipc_ms={ready_ms:.0f}")
    dt, gen, res, comp = ipc.query("quixoticledger7734")
    needle = "yes" if res and res[0][0] in ("file", "directory") and "quixotic" in (res[0][1] + res[0][2]).lower() else "no"
    note("query_after_recovery", f"latency_ms={dt:.2f}", comp, needle)

    # (phase-2 daemon was SIGKILLed above; phase-3 terminates the
    # recovery daemon with its client connected, then reconnects.)
    # Phase 3: terminate with client connected, reconnect fresh.
    kill(daemon, "TERM")
    time.sleep(0.3)
    try:
        ipc.close()
    except Exception:
        pass
    daemon = spawn(db, root, sock)
    ipc, ready_ms = wait_ipc(sock)
    # The STATUS pushed right after HELLO_ACK is recorded by the
    # client while answering an explicit PING below.
    _ = ipc.status()
    pushed = [s["catalogue_state_name"] for s in ipc.pushed_statuses]
    note("reconnect_hello_push", f"pushed={pushed}")
    deadline = time.monotonic() + 120
    ready = False
    while time.monotonic() < deadline:
        if ipc.status()["catalogue_state_name"] == "ready":
            ready = True
            break
        time.sleep(0.05)
    note("reconnect_ready", f"ready={ready}")
    dt, gen, res, comp = ipc.query("quixoticledger7734")
    needle = "yes" if res and res[0][0] in ("file", "directory") and "quixotic" in (res[0][1] + res[0][2]).lower() else "no"
    note("reconnect_query", f"latency_ms={dt:.2f}", comp, needle)
    ipc.close()
    kill(daemon)

    out = os.path.join(os.path.dirname(os.path.abspath(__file__)), "results")
    path = os.path.join(out, "coldstart.csv")
    with open(path, "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=list(rows[0].keys()))
        w.writeheader(); w.writerows(rows)
    print("DONE ->", path)
    return 0


if __name__ == "__main__":
    sys.exit(main())
