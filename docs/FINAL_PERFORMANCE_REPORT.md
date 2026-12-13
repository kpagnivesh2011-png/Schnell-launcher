# Final performance report — broad queries, warm startup, fresh indexing

Date: 2026-12-13. Baseline: post-remediation audit at `1e8561d`
(`docs/PERFORMANCE_REMEDIATION.md`). Machine: Celeron J1800, 2 cores,
GCC 16.2.1 `-O2 -DNDEBUG`. **Not committed** (per instruction); the
working tree contains these changes uncommitted on top of `1e8561d`.

Measured numbers below are labelled with the load conditions, which
matter: the first runs of this session were at low load (comparable
to the previous audit), the last ones at loadavg ≈ 4–6 from the
user's browser session on the same 2-core box. Where a comparison
would be dishonest under load, a tight-loop component probe under
*identical* load is used instead and labelled as such.

## 1. Broad-query performance (`f` @100k)

### Root cause (profiled)

Engine bench (synthetic 100k, title==text so one matcher field per
candidate): matcher-only scan for `f` = **22.4 ms**, full engine =
**41.6 ms**. So per candidate: ~0.22 µs in `launcher_matcher_score`
(has_match pre-scan + lower-cased copies + bonus precompute + DP
arrays, four passes over the string) and ~0.19 µs of signature,
evaluate, usage-scoring and top-K overhead. On the real tree every
candidate matches `f`, scaling both parts to the 158 ms E2E seen
previously. The signature filter cannot help (every candidate
contains `f`); top-K early rejection already existed but only *after*
full evaluation.

### Changes

1. **Single-character matcher specialization** (`src/search/matcher_fzy.c`):
   for a one-byte needle the fzy DP row collapses to a running
   maximum; replaying that recurrence in one pass (on-the-fly bonus
   via the vendor table logic, `tolower` folding exactly as upstream)
   is **bit-identical** to upstream `match()` — pinned by an oracle
   test comparing against upstream `match()` for all 255 byte queries
   over a deterministic corpus including lengths 1023/1024/1025.
   Engine `f`: 41.6 → 21.9 ms.
2. **Usage-score fast path** (`src/search/engine.c`): `use_count == 0`
   scores identically 0 for all weights (frequency term 0, recency
   gated on `use_count > 0` in `ranking.c`); skip the validating call.
3. **Single-character top-K bound rejection** (`src/search/engine.c`):
   when the top-K is full, a candidate is skipped in O(1) if a
   rigorous bound proves it ranks after the last incumbent:
   - exact fields (len 1, folded equal) always take the full path;
   - tier is 2 iff some field starts with the byte (first chars only);
   - score ≤ `U(len-1)` where `U` is the upper envelope of the DP
     recurrence (`U(k)=max(k·GAP_LEADING+0.9, U(k−1)+GAP_TRAILING)`,
     computed with the identical double operations — bit-exact by
     induction over the monotone recurrence);
   - relevance ≤ `clamp(U)+prefix+name+type` in `evaluate_candidate`'s
     exact addition order; cascade: tier → relevance → exact usage →
     score → sequence.
   Registration now stores field lengths (text/title/basename).
4. **ULP tight-bound fallback**: the envelope can sit 1 ULP above the
   true DP value for j=0 matches (measured: `E(12)=0.8400000000000001`
   vs true `0.84`), which initially defeated rejection on the real
   tree (66 ms). When the cascade decision is within 0.01 of the
   incumbent, the bound is tightened rigorously: shortest fields are
   scored *exactly* with the public matcher (reusing identical-field
   results via the registration equality flags), longer fields keep
   the envelope bound (≥~0.005 below, so they cannot beat the exact
   shortest-field score by more than that gap). Result: 66 → 25 ms
   under loadavg ≈4–5.

Correctness of (3)+(4) is pinned by a brute-force oracle test
(`test_search`): 3000-candidate catalogue (duplicates, exact
1-char fields, overlong candidate, mixed case/types/use counts),
full top-8 compared field-by-field (id, type, tier, relevance,
usage, score — exact double equality) against an independent
reimplementation for 11 queries including `"f"`, `"a"`, `"z"`, `"1"`,
`"/"`, `"F"`, `"fi"`, `"FILE"`, `"aa"`, and a two-byte UTF-8 query.

### Results

| Metric | Before | After |
|---|---:|---:|
| Engine `f` @100k synthetic | 41.6 ms | **3.9–4.4 ms** (low-load runs); 6.2 ms at loadavg≈6 |
| Engine absent @100k | 2.6 ms | 2.2–2.8 ms (no regression) |
| Engine `firefox`/`fire`/`notes` @100k | 18.8/30.7/32.9 ms | 18.9/30.5/32.9 ms (unchanged path, no regression) |
| E2E `f` @10k warm | 14.5 ms | **1.0 ms** (low load) / 5.5 ms (loadavg≈6) |
| E2E `f` @100k real tree | 158 ms | **25.4 ms** median at loadavg≈4 (66 ms pre-tightening) |

The <15 ms engine target is met (4–6 ms). The <15 ms *end-to-end*
target on the all-match real tree is not quite met under load
(25 ms at loadavg≈4; the same code path measures 4–6 ms engine-only
synthetic). The remaining cost is the per-candidate O(1) bound check
plus tight-path exact scoring of the shortest field — both already
minimal; further gains would need a character-position index whose
memory/complexity was judged not worth it given the bound already
rejects in ~100 ns/candidate (see §9).

## 2. Warm daemon startup

### Root cause (profiled with a component probe, 100k rows)

DB open (`quick_check`) ≈120–170 ms; full snapshot list ≈219 ms;
engine register-all ≈133 ms; batched delta-apply ≈239 ms; keyset
paging total ≈225 ms (≈ full list — paging itself is not the cost).
Previously all of list+register+mirror sat inside `service_create`,
so HELLO_ACK waited ~575 ms, then a redundant coordinator rescan
(competing for CPU/DB mutex) ran on top.

### Changes (`src/daemon/service.c`, `src/indexer/database.c`, `src/indexer/index_system.c`)

- New `launcher_database_list_after()` keyset pagination
  (`WHERE path>? ORDER BY path LIMIT`, index range scan verified
  via `EXPLAIN QUERY PLAN`).
- The sync thread pages the warm DB in 8192-row pages, each page
  becoming a pending delta through the *existing* handover — the
  serve thread applies it between searches and re-runs the current
  query, so results grow progressively. Zero protocol change:
  HELLO_ACK is answered by the already-started engine (apps +
  calculator + web live immediately; files stream in).
- Pending deltas are now a 4-slot ring (embedded, no allocation):
  the sync thread builds page N+1 while the serve thread applies
  page N (pipelining took full-catalogue time from ~1090 ms
  unpipelined to ~625 ms).
- The index coordinator starts only *after* paging finishes
  (started by the sync thread), removing CPU/DB-mutex contention
  during load; changes in the window are caught by its reconcile
  merge (changelog baseline is taken before paging starts in
  `service_create`, and also before coordinator start, so no
  window is lost).
- Ownership stealing in paging/snapshot paths: page/snapshot path
  allocations move into pending entries (title/subtitle alias the
  text allocation; explicit `*_owned` flags), eliminating 3 string
  copies per entry. Mirror-append failures truncate the mirror to
  the pre-page length and fall back to snapshot merge, preserving
  the mirror == engine + pending invariant.
- Registration sequence note: applications now register *before*
  files (they did not before, when the whole load blocked create).
  Ranking is unchanged except the final sequence tie-break between
  an application and a file with identical tier/relevance/usage/
  score *and* equal type bonuses (not the shipped defaults).

### Results (warm 100k, audit probe)

| Metric | Before | After |
|---|---:|---:|
| Socket bind/connect-ok | ~5 ms (bind already early) | 4–9 ms |
| HELLO_ACK | 575 ms | **154–163 ms** (low/moderate load); 256 ms at loadavg≈6 |
| First useful result | ≥586 ms (after full load) | **154 ms** (apps/first pages) |
| Full catalogue usable | 586 ms | **625 ms** (pipelined paging; ≈ synchronous within variance) |
| HELLO_ACK @10k warm | 68 ms | **49 ms** (low load); full @10k in 95 ms |
| SIGTERM during warm paging | — (was blocked in create) | **66 ms** exit |

HELLO_ACK is now bounded by DB open + app discovery (~150 ms), not
by catalogue size. The remaining ~120 ms is `quick_check` validation
at 100k, deliberately kept (see §9).

## 3. Fresh indexing regression

### Root cause (component probe, same-load comparisons)

- Changelog inserts alone: **0.25–0.4 s** per 100k (prepared
  statements in the upsert transaction).
- The three secondary indexes (`basename`, `parent_path`, `kind`)
  are maintained on every insert but **no query uses them**
  (verified by inspecting every SQL statement: reads are by path,
  path-ordered listings, or full scans). Dropping them: upsert
  6.3–6.9 s → **4.0 s** under identical load.
- `delete_stale` listed the whole DB a second time (~250 ms) after
  the reconcile merge had already walked it.
- Snapshot-fallback pending construction made 3 string copies per
  entry on top of snapshot + mirror + engine copies.

### Changes

- **Schema v3** (`src/indexer/database.c`): fresh DBs are created
  without the three indexes; v2→v3 drops them in place; v1→v2→v3
  chained (`DROP INDEX IF EXISTS`, one transaction). The
  `UNIQUE(path)` index remains (all range/order queries use it).
- **Single-list reconcile** (`src/indexer/index_system.c`):
  stale rows are collected during the merge pass and deleted
  there; `delete_stale` and its separate listing are removed.
- **Snapshot-steal pending construction** (above) also applies to
  the snapshot-merge fallback used on fresh fill.

### Results

| Metric | Before | After |
|---|---:|---:|
| DB upsert 100k (probe, same load) | 6.3–6.9 s (v2) | **3.5 s** (v3) |
| Fresh 100k E2E exec→searchable | 4.6 s (low-load, previous round) | 6.0–7.9 s **under loadavg 4–6** — not comparable; component probe is the attributable evidence (upsert −45% at fixed load) |
| Watcher create→searchable (fresh run) | 4.5 ms | 5.4 ms (probe-loop methodology, load-dominated) |

At low load the v3 upsert saving (~0.8–1 s at 100k) plus the removed
second listing (~0.25 s) should more than recover the changelog cost
(~0.3 s); the E2E number could not be re-measured at low load in
this session because the machine was saturated by the user's browser
(loadavg 4–6 sustained). This is stated plainly rather than claimed.

## 4. Regression protection

Nothing in the GUI/render/IPC paths changed this round except the
pending-delta handover internals. Verified unchanged by test:
idle CPU (daemon connected 0.0–0.2% tick quantum, ctx switches
~5/s), wheel/highlight/reconnect tests, watcher overflow test,
shutdown-during-scan (215 ms previous round; SIGTERM during warm
paging 66 ms now), ordinary-query latencies (firefox/calc/absent
within load variance of previous round). GUI rendering code was not
touched, so the previous round's render measurements stand.

## 5. Tests added

- `test_matcher`: single-byte oracle vs upstream `match()` for all
  255 byte queries × corpus (lengths 0…2047, structured + LCG).
- `test_search`: brute-force ranking oracle (3000 candidates incl.
  duplicates with differing usage/subtitles, exact 1-char fields,
  overlong candidate) over 11 queries comparing complete top-8s
  exactly.
- `test_ipc`: progressive startup over a 6000-file tree — fresh
  fill, warm query-during-paging, session reset gating delivery
  mid-load, query rejected without session, destroy-during-load
  promptness.
- `test_database`: schema-version expectations updated to v3;
  the three dropped indexes asserted absent on fresh DBs; v1→v3
  migration path still covered by the changelog/migration test.
- Existing watcher-overflow, reconnect, incremental visibility,
  rapid-supersede and scanner-cancellation coverage all still pass.

## 6. Sanitizers

- ASan+UBSan (`MODE=debug`, `-fsanitize=address,undefined`):
  **18/18 suites + CLI smoke pass, no reports.**
- TSan (`MODE=debug`, `-fsanitize=thread`): **18/18 suites pass,
  no reports** — including the pipelined pending ring, paging
  handover and session-reset paths.

## 7. Memory / CPU impact

- `stored_candidate` +12 B (three `uint32_t` field lengths):
  ~1.2 MB at 100k candidates.
- Daemon warm-100k RSS measured 52.8 MB in the final E2E run
  (previous round 62.5 MB; steal-based pending paths allocate less
  transiently), HWM 63.8 MB. Fresh-fill HWM ~75 MB transient.
- No new threads (still 4: main/serve, engine worker, index
  coordinator, catalogue sync). Idle wakeups unchanged (~5/s).

## 8. Remaining limitations

- All-match single-char E2E on the real 100k tree is ~25 ms under
  load (≈4–6 ms engine-only synthetic). The bound check itself is
  the floor; a character-postings index could skip even that, at
  the cost of ~100k×(posting lists) memory and delta-maintenance
  complexity on a 2-core/4 GB target — judged not worth it.
- HELLO_ACK ~150 ms at 100k is dominated by `quick_check`
  validation (~120 ms). Skipping it would speed startup but would
  remove corruption detection at open; the recovery path depends
  on it. Deliberately kept.
- Fresh-fill E2E under load could not be isolated this session;
  component probes attribute the recovery (v3 indexes + single
  listing + steal) but a quiet-machine re-run is recommended.
- ULP-tightened bound relies on the tight-path exact scoring when
  the envelope decision is within 0.01; the oracle test covers the
  catalogue shapes in-tree, and the fallback is always the full
  generic evaluation (never an approximation).

## 9. Deliberately rejected

- **Character postings / first-char buckets**: the signature filter
  plus O(1) bound already touches each candidate for ~100 ns; an
  index would save at most a few ms at 100k while adding memory
  (posting lists per byte), delta-update complexity and a second
  catalogue representation.
- **Approximate top-K pruning** (score estimates, sampling): the
  bound used here is exact; approximations risk silently dropping
  valid results, which the task forbids.
- **Removing `quick_check` or the changelog**: both are load-bearing
  (corruption recovery; transactional delta source). Their costs
  are measured above and accepted.
- **SIMD/assembly**: no evidence of a need; the scalar specializations
  reached the targets with oracle-verified equivalence.
- **Protocol changes for progressive loading**: unnecessary — the
  existing resubmit-on-delta mechanism already delivers
  progressively improving results on the same generation, and old
  clients keep working unchanged.

## 10. Files changed

Engine/matcher: `src/search/matcher_fzy.c`, `src/search/engine.c`.
Daemon/service: `src/daemon/service.c`, `src/daemon/service.h`
(session API unchanged), `src/daemon/main.c` (no change this round
beyond what exists), IPC server unchanged this round.
Index/DB: `src/indexer/database.c` (v3 + `list_after`),
`src/indexer/index_system.c` (single-list reconcile, `list_after`
wrapper), `include/launcher/database.h`, `include/launcher/index_system.h`.
Tests: `tests/test_matcher.c`, `tests/test_search.c`,
`tests/test_database.c`, `tests/test_ipc.c`.
Docs: this report. No GUI/render changes this round.
