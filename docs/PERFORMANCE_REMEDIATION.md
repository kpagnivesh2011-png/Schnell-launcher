# Performance remediation — findings F1–F14

Date: 2026-12-12. Baseline: `audit.md` (2026-12-12, commit `391d3e8`).
Machine: Intel Celeron J1800, 2 cores, 4 GB, GCC 16.2.1 `-O2` (same
machine/methodology as the audit). Labels: **[M]** measured here,
**[C]** code-derived, **[A]** audit baseline measurement.

## Summary by finding

| # | Fix | Where |
|---|---|---|
| F1 | `buffer_release` no longer sets `dirty` unconditionally; deferred draws park in `draw_deferred` and are re-armed exactly once by the next release | `src/ui/render.c`, `src/ui/ui.h` |
| F2 | Engine publishes on an `eventfd`; serve loop polls client + engine-notify + catalogue-notify (200 ms stop-check fallback only) | `src/search/engine.c`, `src/daemon/ipc_server.c`, `src/daemon/service.c` |
| F3 | DB schema v2 `changes` changelog (written in the same transactions as every upsert/delete/move/clear); background sync thread prepares deltas off the serve thread; serve thread applies small atomic engine deltas between searches; large batches use a snapshot merge on the sync thread | `src/indexer/database.c`, `src/indexer/index_system.c`, `src/daemon/service.c`, engine `apply_catalogue_delta` |
| F4 | Warm reconcile upserts only new/changed rows and bumps the generation only when something changed; restored index serves immediately | `src/indexer/index_system.c` (`upsert_changed_entries`) |
| F5 | Top-K computes rank position before any string dedup (numeric early reject); dedup checks stable id, then short title; basename offset, field-equality flags and char-count signatures computed once at registration | `src/search/engine.c` |
| F6 | Candidate pre-filter: per-candidate capped alphanumeric counts (text+title) vs query counts — a provable necessary condition for any field subsequence match (counts capped at 3 on both sides), so no valid result can be filtered out. No index structure added | `src/search/engine.c` |
| F7 | `poll_results` no longer calls `get_status`: only a flag/try-results check remain. Expensive status (RSS/CPU/stat/SQL pragma) runs only on STATUS/PING. Schema version cached in the DB handle; cheap generation getters added | `src/daemon/service.c`, `src/indexer/index_system.c`, `src/indexer/database.c` |
| F8 | Text measurement via one reused scratch buffer (no per-measure malloc); ellipsising and long-query windowing are binary searches over UTF-8 codepoint boundaries | `src/ui/render.c` |
| F9 | Shm pools are created once at max height (input + 8 rows) per width/scale; height changes swap only the `wl_buffer` view. One new pool per draw at most; busy (compositor-owned) buffers are never touched | `src/ui/render.c` |
| F10 | Daemon binds/listens its socket before `service_create`; GUI reconnect uses bounded exponential backoff 10→200 ms | `src/daemon/main.c`, `src/daemon/ipc_server.c`, `src/ui/wayland.c` |
| F11 | Vertical wheel axis accumulated (15 units/step), clamped selection movement, one redraw per crossed step batch | `src/ui/wayland.c`, `src/ui/input.c` |
| F12 | Engine computes match positions for finalists only and exposes them on `launcher_result`; GUI recomputes the same fzy positions for displayed rows (cached scratch, capped query/candidate lengths) and draws matched runs in an accent colour. Ranking untouched | `src/search/engine.c`, `include/launcher/result.h`, `src/ui/render.c`, `Makefile` |
| F13 | Daemon resets all per-client state on accept/disconnect (`begin/end_session`); poll delivers nothing without a session. Client resets receiver + pending slots on reconnect and drops RESULTS arriving before HELLO_ACK | `src/daemon/service.c`, `src/daemon/ipc_server.c`, `src/client/ipc_client.c`, `src/common/ipc_frame.c` |
| F14 | Scanner honours a cooperative cancel flag wired to the index-system stop flag; cancelled scans commit nothing (no upsert/delete/bump) | `include/launcher/indexer.h`, `src/indexer/scanner.c`, `src/indexer/index_system.c` |

Architectural notes: IPC wire format unchanged. Schema v1 databases
migrate in place to v2 (`changes` + `meta` tables; existing rows
untouched). The daemon gains one thread (catalogue sync). Candidate
ids for files are now the stable DB row ids instead of snapshot
positions. `malloc_trim(0)` runs after large (>4096) snapshot/apply
batches and large initial loads to return transient arenas.

## Measured results [M] (medians; before = audit [A])

Engine only, 100k candidates (`make bench`):

| Query | Before [A] | After [M] |
|---|---:|---:|
| `f` | 70.9 ms | 43.9 ms |
| `fire` | 59.7 ms | 30.8 ms |
| `firefox` | 49.4 ms | 20.4 ms |
| `notes` | 58.3 ms | 34.4 ms |
| `src/main` | 38.6 ms | 11.2 ms |
| `zxqw-absent` | 31.9 ms | 2.1 ms |

Daemon E2E keystroke→RESULTS, warm DB (audit python IPC probe):

| Catalogue | Query | Before [A] | After [M] |
|---|---|---:|---:|
| 10k | `firefox` | 20.7 ms | 3.1 ms |
| 10k | `f` | 41.0 ms | 14.5 ms |
| 10k | `2+2` | 20.8 ms | 1.0 ms |
| 10k | absent | 20.7 ms | 0.4 ms |
| 100k | `f` (all-match tree) | 307 ms | 158 ms |
| 100k | `firefox` | 61.6 ms | 29.6 ms |
| 100k | `2+2` | 61.7 ms | 8.5 ms |
| 100k | absent | 61.3 ms | 2.2 ms |

Startup / idle:

| Metric | Before [A] | After [M] |
|---|---|---|
| GUI idle CPU, labwc (was 5/5 spinning) | ~55% core | 0.00% (5/5 trials, 5 s, tick resolution) |
| GUI idle CPU, disconnected | 52.6% | 0.00% |
| Daemon idle CPU, client connected | 1.0–1.4% | 0.0–0.2% (≤1 scheduler tick / 5 s) |
| GUI cold exec→connected (warm 10k DB) | 243–248 ms | 117–125 ms; gap after socket-listen ≈0 ms |
| Warm 100k early keystrokes during rescan | p95 1004 ms, max 2863 ms | `f` p95 193 ms (no seconds-scale stall; reconcile is delta-only) |
| Fresh 100k exec→searchable | ≈3.9 s | 4.6 s (see regressions) |
| SIGTERM during fresh 100k scan | waits for scan (seconds) | exit in 215 ms |
| Watcher create→searchable (100k, audit probe loop) | ≈407 ms [A] | 4.5 ms (poll-loop methodology; same-generation delivery also regression-tested in test_ipc) |

Rendering (audit UI probe under headless labwc):

| Scene | Before [A] | After [M] |
|---|---|---|
| Placeholder draw | 0.46 ms | 0.66 ms (clear clipped to logical height; cap surface) |
| 8 short rows | 2.52 ms | 2.6 ms |
| 8 rows × 300-char title+subtitle | 48.6 ms | 6.4–7.2 ms |
| 500-char query draw | 14.0 ms | 1.7–2.4 ms (run variance) |
| 0→8 row resize-to-configured | 15.4 ms | 13.7–22 ms across runs — probe pump quantizes at ~10 ms polls, so this metric is inconclusive; pool recreation itself is removed [C] |

Memory: GUI RSS ≈11 MB → ≈13 MB (max-height buffers + scratch)
[M]. Daemon warm 100k RSS 57.2 MB → 62.5 MB (catalogue mirror +
candidate signatures, net of `malloc_trim`) [M]; fresh-fill HWM
93 MB transient peak, steady-state 55.6 MB after trim [M].

## Targets not met / regressions (honest list)

- **100k all-match broad query (`f`)**: 158 ms E2E vs 15 ms target.
  Every candidate matches, so the signature filter cannot skip
  work and full fzy scoring per candidate/field dominates. Common
  and absent queries meet the spirit of the target (absent 2.2 ms,
  `firefox` 29.6 ms); the one-character all-match case remains the
  known worst case.
- **100k warm HELLO_ACK**: ~575 ms (before 486–544 ms). The socket
  binds at exec and GUI unix-connect succeeds immediately, but the
  initial catalogue snapshot load still completes synchronously in
  `service_create` before serving. <100 ms cold connection at 100k
  is not achieved; the post-listen stall is.
- **Fresh 100k time-to-searchable regressed** 3.9 s → 4.6 s [M]:
  changelog inserts on every upsert plus the snapshot-merge
  fallback for the initial fill. Search is available (empty, then
  complete) throughout and socket-ready is ~7 ms, but total fill
  time grew ~18%.
- **Pathological rendering** (300-char rows) is 6.4–7.2 ms vs the
  3 ms aspirational target; normal rows and 500-char queries meet it.
- **Resize-to-configured** could not be shown faster with the
  audit probe (±10 ms quantization) though the recreate-both-buffers
  mechanism is gone [C].

## Verification

- Full existing suite: 18/18 test programs + CLI smoke pass [M].
- ASan+UBSan build: full suite + CLI smoke pass, no reports [M].
- TSan build: full suite passes, no reports [M] (covers the new
  sync-thread handover, incremental visibility and reconnect tests).
- New regression tests: engine catalogue delta + highlight
  positions (`test_search`), broad-query top-K/signature safety
  (`test_ranking`), DB changelog + v1→v2 migration
  (`test_database`), daemon incremental create/rename/delete on
  the same generation and raw-socket reconnect ordering
  (`test_ipc`). Existing watcher-overflow coverage in
  `test_watcher` still passes.
- GUI idle verified under headless labwc (warm connected,
  disconnected, cold autostart) with the audit probes.

Remaining known limitations: fresh-fill cost above; all-match
one-char queries at 100k; no `wl_surface.frame` pacing (buffer
release with the deferred flag is sufficient and adds no latency);
wheel step size assumes the conventional 15-units-per-click
reporting (fractional events accumulate correctly regardless).
