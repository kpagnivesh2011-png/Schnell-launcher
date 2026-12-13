#!/usr/bin/env python3
"""Resource check (v2): isolated daemon idle CPU over 30s after
WATCHING, RSS/PSS at the real (~17k) catalogue; rapid-supersede
latency (21 back-to-back queries, final generation arrival);
GUI RSS taken from run_startup.py peak samples. Writes
bench_v2/results/resources.csv.
"""
import csv, os, subprocess, sys, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from ipc_client_v2 import DaemonIPCV2

BASE = "/tmp/opencode/benchv2"
DAEMON = "/home/mish/LAUNCHER/build/release/launcherd"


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


def cpu_ms(pid):
    f = open(f"/proc/{pid}/stat").read().split()
    return (int(f[13]) + int(f[14])) * 1000 // os.sysconf("SC_CLK_TCK")


def main():
    db = os.path.join(BASE, "appbench.sqlite")
    sock = os.path.join(BASE, "resources.sock")
    try: os.unlink(sock)
    except FileNotFoundError: pass
    daemon = subprocess.Popen([DAEMON, "--db", db, "--root", os.path.expanduser("~"),
                               "--socket", sock],
                              stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    rows = []
    try:
        ipc = None
        t0 = time.monotonic()
        while time.monotonic() - t0 < 60:
            try:
                ipc = DaemonIPCV2(sock, timeout=5); break
            except Exception:
                time.sleep(0.05)
        # Wait WATCHING + READY (quiet catalogue).
        t0 = time.monotonic()
        while time.monotonic() - t0 < 180:
            st = ipc.status()
            if st["state"] == 3 and st["catalogue_state_name"] == "ready":
                break
            time.sleep(0.25)
        rss, pss = mem_info(daemon.pid)
        print(f"daemon ready status={ipc.status()} rss={rss}kb pss={pss}kb", flush=True)
        # Idle CPU 30s (no client queries; connection held open like a GUI open/idle).
        c0 = cpu_ms(daemon.pid); t0 = time.monotonic()
        time.sleep(30)
        idle_cpu = (cpu_ms(daemon.pid) - c0) / ((time.monotonic() - t0) * 1000) * 100
        rss2, pss2 = mem_info(daemon.pid)
        print(f"idle cpu={idle_cpu:.3f}% of one core rss={rss2} pss={pss2}", flush=True)
        rows.append({"subject": "daemon", "phase": "idle_30s_after_watching",
                     "rss_kb": rss2, "pss_kb": pss2, "cpu_percent_1core": round(idle_cpu, 3)})
        # Rapid supersede: 21 queries back-to-back, time to final gen RESULTS.
        queries = ["f", "fi", "fir", "fire", "firef", "firefo", "firefox",
                   "firefo", "firef", "fire", "fir", "fi", "f", "fo", "foo",
                   "foot", "fo", "f", "fi", "fin", "firefox"]
        # Submit-only burst manually (same client object).
        import struct
        from ipc_client_v2 import _frame, _s, T_QUERY, T_RESULTS
        for trial in range(5):
            t0 = time.monotonic()
            last_gen = None
            for q in queries:
                ipc.gen += 1
                last_gen = ipc.gen
                ipc.sock.sendall(_frame(T_QUERY, last_gen, _s(q)))
            # Read until RESULTS for last_gen.
            while True:
                t, g, body = ipc._read()
                if t == T_RESULTS and g == last_gen:
                    break
            dt = (time.monotonic() - t0) * 1000
            print(f"supersede trial{trial}: burst->final_results={dt:.2f}ms", flush=True)
            rows.append({"subject": "daemon", "phase": f"supersede_trial{trial}",
                         "rss_kb": rss2, "pss_kb": pss2, "cpu_percent_1core": round(dt, 3)})
        ipc.close()
    finally:
        if daemon.poll() is None:
            daemon.terminate()
            try: daemon.wait(timeout=5)
            except Exception: daemon.kill(); daemon.wait()
    out = os.path.join(os.path.dirname(os.path.abspath(__file__)), "results")
    path = os.path.join(out, "resources.csv")
    with open(path, "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=list(rows[0].keys()))
        w.writeheader(); w.writerows(rows)
    print("DONE ->", path)


if __name__ == "__main__":
    main()
