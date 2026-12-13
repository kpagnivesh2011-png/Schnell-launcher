# Performance & reliability audit

Date: 2026-12-12. Scope: existing code only (no new features);
critical findings were fixed and re-measured.

## Environment & method

- Machine: Intel Celeron J1800 @ 2.41 GHz, 2 cores, 3.9 GiB RAM
  (the plan's low-resource target class), Linux 7.3.8 x86_64,
  GCC 16.2.1 `-O2`, kernel inotify limits: 524288 watches,
  16384 queued events.
- `make bench` (deterministic synthetic data, fixed seeds),
  a throwaway C audit probe linked against the release objects
  (100k-row DB, init/idle/rapid/incremental timings), the CLI
  against a synthetic 10,000-file tree (fresh-DB cold runs and
  warm runs), and full-suite ASan/UBSan + TSan runs.
  `valgrind`/`perf` are not installed in this environment;
  sanitizers + timing probes were used instead.
- Every number below is from a run on this machine; timings vary
  with load, so medians of repeats are reported where applicable.

## Measurements

### Cold / warm startup and index restoration (100k rows)

| Measurement | Before | After fixes |
|---|---|---|
| `index_system_init` on a 100k-row DB | 824 ms | **129 ms** |
| Explicit snapshot load @100k (on demand) | — (was inside init) | 225 ms |
| DB `COUNT(*)` | 1.3 ms | 1.3 ms |
| DB point get (hit / miss) | 0.05–0.19 ms | — |
| DB full `integrity_check` | 610–810 ms | (explicit API only) |
| DB `quick_check` | 124 ms | used at open |
| CLI cold (fresh DB, 10,101 entries, incl. scan+upsert+exit) | 0.39–0.46 s | 0.38–0.44 s |
| CLI warm query (existing DB, no scan wait) | 0.62 s median | **0.43 s median** |
| CLI warm + wait-for-scan | 0.55 s median | 0.51 s median |

Init is now dominated by `quick_check` (~124 ms @100k ≈
1.2 µs/row). The restored index is queryable immediately after
init; a full snapshot costs one table listing when a caller
asks for it.

### Search latency (100,000 candidates, `make bench` engine section)

| Query | Median submit→results |
|---|---|
| `zxqw-absent` (no match) | 31 ms |
| `src/main` | 40 ms |
| `firefox` | 49 ms |
| `notes` | 58 ms |
| `fire` | 59 ms |
| `f` | 72 ms |

Matcher-only scans of the same catalogue: 13–36 ms median
depending on query. The engine evaluates title/basename/text
fields per candidate, hence the gap. This is still well above
the plan §14 warm target (median ≤ 8 ms): closing that gap needs
the candidate-generation layer §6.3 describes (first-character
buckets/postings), which is future work, not a defect. An
exact-name-field early exit was added (no measurable change on
this query set, whose matches are rarely exact name fields).

Rapid typing, measured directly: 501 submits coalesce in
0.11 ms of submitter time; the final generation publishes
correctly (gen 501, top id = target) in ~44 ms total. 201 rapid
calculator submits similarly coalesce to the final `25*4 → 100`.
No stale generation was ever published after a newer submit.

### Indexing throughput

- Scanner (`bench_index`, 10,101 entries): sequential 65 ms
  median (~154k entries/s), 4 workers 51 ms (~198k entries/s).
- SQLite upsert, 100k rows: **1.84 s single batch / 1.92 s in
  1,000-row batches (~52k rows/s)** — batch size is not the
  bottleneck; per-row index maintenance dominates. One
  transaction per batch regardless.
- DB list-all @100k: 180–230 ms (stepping only, no copies).

### Incremental latency

Create/delete visibility through index-system snapshot:
**~1.2 ms** each way (1 ms poll quantization; inotify wakes the
coordinator immediately). No full reload per batch any more
(see fixes).

### Memory & idle CPU

- CLI at 10,101 entries: **13.1 MB RSS** (`/proc/self/statm` via
  status), ~0.35–0.43 s CPU per cold/warm run quoted above.
- Init probe @100k rows: RSS 27.1 MB before (internal snapshot
  + caller's copy) → **16.8 MB after** (caller's snapshot copy
  only, measured after loading it).
- Idle watching (small tree, 5 s): **0.0024 s CPU = 0.05 %** of
  one core (watcher poll timeout 50 ms ⇒ ~20 wakeups/s; engine
  and CLI idle loops block on condition variables/poll).

## Findings fixed

1. **Full `integrity_check` on every DB open** (610–810 ms
   @100k): replaced with `quick_check` (124 ms @100k) on the
   open/validate path; the full check remains as the explicit
   `launcher_database_integrity_check()` API. Garbage-header and
   schema-mismatch recovery paths are unchanged.
2. **Full snapshot reload per watcher batch + at init** in the
   index system (a ~180 ms table listing @100k for every
   applied batch): publishing now bumps a generation counter
   and refreshes the row count (`COUNT(*)` ≈ 1.3 ms);
   `launcher_index_system_snapshot()` loads the database on
   demand. This also removed the duplicate internal copy of
   the whole index (~10 MB @100k).
3. **`make bench` link break**: `bench_search` was not linked
   with calculator/web objects (broken since those
   integrations). Fixed in the Makefile.
4. **Test leak** (`test_ranking` created an engine it never
   destroyed; caught by LeakSanitizer) and a **timing-dependent
   rapid-supersede test expectation** (TSan run: an intermediate
   generation may legitimately publish first; the consumer now
   loops to the final generation). Both were test bugs, not
   product bugs.
5. Engine: exact name-field matches now short-circuit field
   evaluation (cannot be beaten on tier/relevance).

## Verified clean

- **Leaks/UB:** full ASan+UBSan suite (all 17 suites + CLI
  smoke) passes with no reports.
- **Races:** full TSan suite passes with no reports.
- **Stale results:** rapid-submit probes (files + calculator)
  always land on the final generation; publish-time generation
  check intact.
- **Overflow:** watcher test churns >16,384 events past the
  kernel queue limit and recovers via reconciliation.
- **Allocations in the search hot path:** submit/search/collect
  reuse preallocated buffers (two strbufs, two result arrays);
  matcher scoring is stack-only; the only per-batch heap work
  is registration-time copying.
- **Idle wakeups:** see 0.05 % CPU above; no busy loops found.

## Residual risks / known limitations (documented, not fixed here)

- Brute-force engine latency @100k (31–72 ms) vs the §14
  8 ms median target — needs candidate generation (§6.3).
- Calculator/web synthesized result strings live in alternating
  engine buffers: consumers must copy them before submitting
  the next query (documented in `search.h`).
- The CLI harness reloads the full candidate set when the
  index generation changes (fine for a test tool; the daemon's
  catalogue should update incrementally later).
- If `max_user_watches` is exceeded, some directories go
  unwatched; failures are counted in watcher stats and the
  active watch count is visible in status, but there is no
  periodic re-reconciliation yet.
- `stop()` joins the coordinator after an in-flight initial
  scan finishes (scanner has no cancellation knob).
- No `valgrind`/`perf` available in this environment; CPU
  attribution is by targeted probes rather than sampling
  profiles.
