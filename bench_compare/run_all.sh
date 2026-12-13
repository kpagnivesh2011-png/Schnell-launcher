#!/bin/sh
# Full benchmark sequence (exact order used for the reported run, minus the
# 100k warm-GUI addendum which needs a short-lived probe parent; see README).
set -eu
cd "$(dirname "$0")"
python3 run_startup.py 30 30
python3 run_search.py
python3 run_memory.py
python3 run_filebench.py 10000 50000 100000
python3 stats.py > results/summary.txt
echo "DONE: see results/ and ../docs/LAUNCHER_COMPARISON.md"
