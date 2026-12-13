# Launcher comparison benchmark — reproduction guide

Measurement-only harness (no application source was modified). Raw data in
`results/`; aggregates in `results/summary.txt` (`python3 stats.py`);
conclusions in `../docs/LAUNCHER_COMPARISON.md`.

## Files

| File | Purpose |
|---|---|
| `wlprobe.py` | Spawn a Wayland launcher under `WAYLAND_DEBUG=1`; parse libwayland bracket timestamps → invocation→first buffer-commit / keyboard-enter / frame-callback; peak-RSS sampler; SIGTERM close. |
| `ipc_client.py` | Minimal launcher IPC v1 client (HELLO/QUERY/RESULTS, PING/STATUS) for backend-only timings. |
| `run_startup.py` | Test A+F: 30 interleaved warm launches/launcher (rotating order) + 30 cold-daemon launches (ours). Writes `results/startup.csv`, `results/repeated_launch.csv`. |
| `run_search.py` | Test B+D-substitutes: ours IPC ×30/query, `launcher-cli` ×10/query, fuzzel/rofi preset GUI ×5/query, IPC rapid-supersede trials. Writes `results/application_search.csv`, `results/interactive.csv`. |
| `run_memory.py` | Test E: 30 s idle windows (daemon / GUI open per launcher), 30 s active proxies. Writes `results/memory.csv`. |
| `run_filebench.py` | Test C: synthetic trees 10k/50k/100k scanned by isolated `launcherd` instances (`--db/--root/--socket` under `/tmp/opencode/benchcmp`, deleted after). Writes `results/file_search.csv`. |
| `stats.py` | Aggregates all CSVs (median/p95/min/max/sd, linear-interpolation percentiles) → `results/summary.txt`. |

## Reproduce

```sh
cd ~/LAUNCHER/bench_compare
python3 run_startup.py 30 30
python3 run_search.py
python3 run_memory.py
python3 run_filebench.py 10000 50000 100000
python3 stats.py
```

Requirements: same session types as the original run (niri/Wayland,
`XDG_RUNTIME_DIR` socket for the warm daemon). The 100k-catalogue warm-GUI
numbers (`results/startup_100k.csv`) were taken with short-lived probe
processes against a shell-started synthetic daemon; see the report's
anomaly notes before re-running that part with a long-lived parent.

Known environment constraints discovered during the run (see report):
synthetic GUI keystrokes unavailable (ydotoold blocked by `/dev/uinput`
permissions; niri does not forward `zwp_virtual_keyboard` events to clients),
cold page-cache unavailable (no passwordless sudo for `drop_caches`).
