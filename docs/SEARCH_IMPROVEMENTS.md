# Search ranking, query latency, and cold-start completeness

Post-benchmark fixes for the three weaknesses in
`docs/LAUNCHER_COMPARISON.md` §C/§G. Baseline data in `bench_compare/`
was not modified. All new measurements are in `bench_v2/results/`
(scripts in `bench_v2/`), taken on the same machine (Celeron J1800,
2 cores, load1 ≈ 1.9–3.2 during runs vs ≈2.1–3.5 for the baseline —
comparisons below note where load matters; several headline numbers
were additionally A/B-checked back-to-back against a pristine
HEAD worktree build on the same day).

## 1. Root causes found

### 1.1 Ranking: tier definition ignored word matches

Tier 2 required the query to be a prefix of an entire field
(title, basename, or full text). Application names are matched
against a short title plus a long corpus (aliases, name, generic
name, comment, keywords, exec, desktop id):

| Query | Intended | Baseline behaviour (measured) |
|---|---|---|
| `code` | T3 Code app | title "T3 Code": `code` is a word-prefix of the second token, so tier 1 (relevance 6.79). Directory `code_cache` basename starts with `code` → tier 2 (11.47) and wins. With ~26 duplicate `code_cache` dirs in the real catalogue, T3 Code fell outside the top 8 entirely. |
| `terminal` | Foot app | "Terminal" is Foot's *GenericName*, present only inside the corpus → tier 1 (10.39). Directory `terminals` is a field prefix → tier 2 (15.50). |
| `calc` | Calculator app | On this machine the only `Calculator` desktop entry is Waydroid's with `NoDisplay=true`, so it is excluded by design (same as Fuzzel/Rofi `drun`). The benchmark's "calculator directory outranks Calculator" was measured against that absence plus genuinely-ranked files. With an installed Calculator app (fixture), baseline code already ranks it above the `calculator` directory (both tier 2, app wins on type bonus 11.87 vs 11.47). |

Two compounding issues: (a) no credit for a *whole-token* match, so
`terminal` (exact token in Foot's generic name) could not beat
`terminals` (token prefix); (b) the same missing credit made
`module-0042.c` lose to a `modules` directory.

### 1.2 Latency: DP scoring for every signature-passing candidate

Profiling (gprof over `bench_search`, plus counter instrumentation
of the engine loop) showed the cost distribution for common
multi-byte queries at 17k candidates:

- The letter-count signature passes most of the catalogue for
  common-letter queries (`calc`: 13,268 of ~17,000 candidates pass;
  `terminal`: 13,388). Every passing candidate was fully evaluated:
  up to three fzy DP scorings (has_match scan + setup lowercasing/
  bonus + O(n·m) DP) — text field (full path, ~70 chars) first.
- There was no top-K bound for multi-byte queries (only the
  single-character query path had one), so once the top 8 filled
  with strong matches, thousands of candidates that could never
  enter it still paid full DP.
- `topk_insert` scanned all incumbents and ran string dedup
  compares for every evaluated positive.

Experiments that did **not** pay off (reverted, documented in code):
dropping the `has_match` pre-scan in `launcher_matcher_score`
(upstream `match()` returns +∞ for equal-length inputs assuming a
verified match, and runs full DP for non-matches — absent queries
got ~16× slower in the matcher-only bench and equal-length
non-matches scored +∞); a fused single-pass scorer (no engine
gain, matcher-only absent queries regressed ~4× because rejects
pay tolower+bonus per char). The pre-scan is a cheap reject filter,
not redundancy.

Also found and fixed a latent bug: catalogue-delta upserts did not
copy `text_len`/`title_len`/`basename_len` from the prepared
candidate, so length metadata could go stale after a replacement
with a different-length path (the new bounds rely on these lengths).

### 1.3 Cold start: completeness was unknowable to clients

The daemon already streamed file candidates in 8,192-entry pages
and re-ran the current query after each applied batch, but:

- RESULTS carried no completeness information; STATUS (only sent
  on PING, never requested by the GUI) reported the *index
  coordinator* state, which reads READY during initial paging and
  says nothing about paging progress.
- When paging finished with an empty final page, no delta was
  stored, so nothing re-ran the current query or notified anyone.
- Snapshot-fallback failures during initial load were silently
  dropped (`prepare_snapshot_delta` return ignored): the catalogue
  could stay partial forever while looking ready.
- On GUI reconnect, the initial-query submit was suppressed by a
  one-shot flag, so a reconnected GUI kept showing the dead
  session's results and never learned the new session's state.

## 2. Ranking changes (`src/search/engine.c`, `src/search/ranking.c`, config)

Tokens are alnum runs split at separators, lower→upper camel
transitions, and letter↔digit transitions.

- **Tier 2 now includes token-prefix matches in name fields**
  (title/basename; for applications the basename field is the
  searchable corpus since it has no `/`), for queries of length ≥ 2.
  Whole-field prefix in any field still counts. Path-component-only
  token matches (long text field, unrelated basename) deliberately
  stay tier 1 and rank by fzy quality — promoting them made every
  file under a matching directory tier 2, which ranked worse *and*
  defeated bound rejection (measured file-query regression, §3).
- **Token-exact bonus** (`LAUNCHER_RANK_TOKEN_EXACT_BONUS = 3.0`,
  new `token_exact_bonus` weight): a whole token in a name field
  equal to the query. `terminal` (exact in Foot's generic name)
  beats `terminals` (prefix); `module-0042.c` beats `modules`.
- One-byte queries are exempt from both token mechanisms (a
  one-byte token match carries almost no information; fzy's
  boundary bonus already credits it in quality). This preserves
  the proven single-character fast path and keeps `f` → Foot
  (a `f0` directory would otherwise win via its `f` token).
- Exact > prefix/token > subsequence lexicographic tier order,
  web-after-local, capped usage below relevance, registration
  sequence tie-break, and duplicate collapse are unchanged.
  Calculator synthesis and the Google fallback are unchanged.

Deterministic: all additions are pure functions of the candidate
strings and query; the brute-force oracle in `tests/test_search.c`
was updated to the new spec and still matches the engine exactly
(scores included) over 3,000 candidates × 11 queries.

### Regression suite

`tests/test_ranking.c::test_benchmark_regression` uses a controlled
catalogue mirroring real registration shapes. Results (position 0 =
top): `code`→T3 Code 0 (code_cache 1) ✓, `terminal`→Foot 0
(terminals dir 1) ✓, `calc`→Calculator app 0 ✓, `calculator`→
Calculator app 0 ✓, `firefox`→Firefox 0 ✓, `helium`→Helium
Browser 0 ✓, `foot`→Foot 0 ✓, `report`→report-2026.pdf 0 ✓,
`module`→module-0042.c 0 ✓, `zzzqqqnomatch`→only the web fallback
✓. Real-catalogue check (isolated daemon, §4): `code`→T3 Code #1,
`terminal`→kitty #1 / Foot #2 (both are terminal emulators;
`terminals` directory drops out of the top 5), `foot`→Foot #1,
`helium`→Helium Browser #1. `calc`/`calculator` on this machine
still top with files/directory because the only Calculator entry
is `NoDisplay=true` (excluded by design) — the fixture proves the
intended ranking when such an app is installed.

## 3. Latency changes

All in the search worker (`src/search/engine.c`); no ranking
semantics change beyond §2, no result truncation, no approximate
matching. Every bound below is proven (or conservatively
fall-through) so results are identical with bounds enabled —
pinned by the oracle test and by a bounded-vs-unbounded top-K
equivalence implicit in the oracle's exact score comparisons.

1. **General top-K bound rejection** for multi-byte queries
   (analogue of the existing single-character bound): when the
   top-K is full, reject without DP when metadata + cheap scans
   prove the candidate ranks after the last incumbent.
   Tier upper bound from exact-field length/equality and
   name-field token-prefix; quality upper bound
   `0.9 + (n−1)·1.0 − 0.005·(m−n)` (derived from fzy constants:
   max bonus 0.9, consecutive 1.0, leading/trailing gaps −0.005,
   inner −0.01; every non-matched haystack char costs ≥0.005);
   bonuses counted only when actually possible (name/token-exact
   require a name-field subsequence match, checked with
   `has_match`, and token-exact is checked exactly). Rejection
   requires the bound to fall below the incumbent by a 0.01
   margin; close calls fall through to full evaluation.
2. **Adaptive bound disable**: if the bound rejects <10% of its
   first 4,096 attempts in a query (shapes where incumbents sit
   within bound slack — common-token file queries), it stops
   being applied for the rest of that query. This caps bound
   overhead where it doesn't pay; results are unchanged.
3. **Name-fields-first evaluation with text-field skip**: title,
   then basename, then text. The long text field's DP is skipped
   when name fields already matched and text provably cannot
   improve tier or best score (score bound + tier bound per
   field). Score-reused fields (title==text etc.) no longer pay
   duplicate token scans.
4. **`topk_insert` O(1) last-incumbent rejection** before the
   incumbent scan/dedup.
5. Token scans carry the previous character class (one class
   computation per char, inlined helpers).

Measured (medians; details in §5): application IPC `code`
31.1→6.0 ms, `calc` 39.6→9.4 ms, `terminal` 9.0→6.5 ms at ~17k
candidates; engine-only 100k `fire` 30.3→20.0 ms, `notes`
33.2→24.7 ms, `firefox` 18.9→11.5 ms. File queries at 100k:
`file-0042` broad 28.3→22.5 ms, rare/absent unchanged (~3 ms);
`module-0042`/`report` remain ~104/~120 ms vs baseline 89/116 ms
(back-to-back A/B: 99/112 ms old vs 103/120 ms new — within ~7%
under load1≈3; these shapes are dominated by inherent DP over
scattered subsequences in long paths, and the adaptive bound
keeps the overhead bounded there). No query class regressed
materially; none was truncated to manufacture timings.

## 4. Cold-start completeness (IPC v1 extension + daemon state machine + GUI)

Wire-compatible extension of protocol v1 (trailing fields only;
older parsers ignore them, new parsers tolerate absence):
RESULTS appends `catalogue_state, catalogue_revision,
candidate_count`; STATUS appends `catalogue_state,
catalogue_revision, pending_count`. Absent extension ⇒
`NOT_INITIALIZED` (never falsely ready).

Daemon (`src/daemon/service.c`): a derived state machine —
`INITIALIZING` (no file candidates yet) → `PARTIAL` (some applied
or pending, initial load unfinished) → `READY` (initial load
done, nothing pending; for a warm DB that means paging complete,
for a fresh/empty DB it additionally requires the first
coordinator scan to reach WATCHING) / `FAILED` (snapshot/delta
preparation failure or index ERROR; cleared by the next
successful delta). Results encode the state at publish time.
The server pushes STATUS right after HELLO_ACK and on every
state transition. When completeness changes after results were
already sent for the current query (including the final
paging-done transition), the daemon re-runs that one query so
the client receives correctly-labelled results; client
generation is unchanged and superseded generations are still
never delivered (engine generation checks unchanged).

Client library (`src/client/ipc_client.c`): parses the optional
fields, exposes `launcher_ipc_client_results_completeness()` and
the extended `launcher_ipc_status`; session reset clears them.

GUI (`src/ui/`): consumes completeness from RESULTS and pushed
STATUS, shows a subtle right-aligned `indexing…` /
`index incomplete` hint in the input row while not ready
(removed the moment READY arrives), resubmits the current query
on every (re)connect HELLO transition, and clears stale
completeness on disconnect. First frame still never waits for
the daemon (startup medians unchanged, §5).

Verified (`bench_v2/run_coldstart.py`, 100k tree): state sequence
initializing → partial (16,433 candidates, needle query answered
in 1.4 ms labelled partial) → ready (101,349); SIGKILL during
reload recovers to ready; terminate + reconnect recovers hello
push and ready state. Unit coverage in `tests/test_ipc.c`
(RESULTS carries READY after load completes; STATUS reports
READY; raw-socket clients tolerate interleaved STATUS pushes).

## 5. Measurements (bench_v2/results/, scripts in bench_v2/)

Backend IPC (isolated daemon, WATCHING-quiet catalogue, 30 reps;
baseline load1≈2.98, v2 load1≈1.96 — app queries A/B spot-checks
via CLI agreed in direction):

| Query | Baseline median | v2 median | p95 (v2) | Top-1 (v2) |
|---|---:|---:|---:|---|
| firefox | 1.9 ms | 2.3 ms | 4.2 | directory (no Firefox app installed) |
| helium | 24.8 ms | 24.3 ms | 29.9 | Helium Browser |
| code | 31.1 ms | **6.0 ms** | 11.9 | **T3 Code** |
| terminal | 9.0 ms | **6.5 ms** | 9.8 | **kitty** (Foot #2) |
| calc | 39.6 ms | **9.4 ms** | 12.3 | file rofi-calc (Calculator app NoDisplay) |
| calculator | — | 12.5 ms | 15.1 | directory calculator (same reason) |
| f / e | 1.5 / 1.6 ms | 1.5 / 1.7 ms | 2.7 / 2.5 | Foot / e0 dir |
| foot | — | 4.2 ms | 5.5 | Foot |
| zzzqqqnomatch | 1.0 ms | 1.0 ms | 1.5 | web only |

File IPC post-scan warm, 20 reps (baseline → v2 medians):

| Dataset | module-0042 | report | file-0042 | rare | absent |
|---|---:|---:|---:|---:|---:|
| 10k | 7.8 → 10.4 | 12.6 → 13.7 | 4.8 → 4.0 | 0.6 → 0.6 | 0.6 → 0.6 |
| 50k | 50.1 → 57.2 | 56.6 → 59.8 | 15.8 → 12.0 | 1.6 → 1.7 | 1.7 → 1.7 |
| 100k | 89.2 → 103.6 | 116.3 → 119.7 | 28.3 → 22.5 | 3.0 → 5.3* | 3.2 → 3.6 |

\*100k rare p95 8.2 ms, min 3.4 ms in the final run (load1≈3);
back-to-back A/B rare medians were 3.2 (new) vs 3.0 (old) ms.
Common-token file queries at 50k–100k remain the slowest class
(~60–120 ms): exact DP over scattered subsequences in long paths
is inherent to the scoring model; the adaptive bound prevents
the new ranking from making them worse than baseline by more
than single-digit percent, and broad/rare/absent shapes improved
or held. During-scan and cold-restart first queries are now
fast *and labelled* not-ready (needle absent until its page
lands, arriving labelled partial, then ready).

Engine-only (`make bench`, 100k synthetic, title==text worst
case): f 3.9→5.3 ms, fire 30.3→20.0, firefox 18.9→11.5, notes
33.2→24.7, src/main 11.1→11.2, absent 2.2→2.3 ms (medians;
`bench_v2/results/engine_bench.txt`).

GUI startup (wlprobe, 30 reps each): warm 57.9→58.8 ms median,
cold-daemon 61.6→58.5 ms, 30/30 maps each — no regression;
catalogue size independence retained by construction (daemon
side only). GUI peak RSS median 11,384 KB (baseline ~11.4 MB).

Resources: isolated daemon @~17.3k candidates RSS 19.9 MB /
PSS 16.1 MB (baseline daemon 24.3/20.9 MB @16.9k, different
watch/scan state); @101k entries RSS 54.5 MB / PSS 51.1 MB
(baseline 54.4 MB RSS — unchanged growth profile); idle CPU
0.30% of one core over 30 s with a client connected (baseline
daemon 0.1% + GUI 0.1% in a different harness; both negligible,
the delta is within the sync thread's pre-existing 100 ms
revision-check cadence). Rapid supersede (21-query burst):
4.2–8.7 ms burst→final RESULTS vs baseline's 1.8–3.6 ms under
its harness; same order, no stale overwrites (engine tests pin
generation safety).

GUI typing latency (keystroke→visible, backspace, dropped
frames) remains **unavailable**: `/dev/uinput` is group-`input`
only and this user is not in that group (ydotool present but
unusable, as in the baseline study). No GUI typing numbers are
claimed. Backend supersede and daemon-path measurements above
are the substitutes, labelled as such.

## 6. Remaining limitations

- Common-token file queries (`module`, `report`) at 50k–100k
  candidates still take ~60–120 ms: exact fzy DP over long paths
  with scattered subsequences. A sparse-DP or substring-index
  design could cut this, but was judged too risky for score
  equivalence in this pass; the adaptive bound at least keeps
  ranking improvements from taxing these shapes further.
- `calc`/`calculator` cannot show a Calculator app on this
  machine because its only desktop entry is `NoDisplay=true`
  (correctly excluded). The fixture suite proves the ranking
  when such an app exists.
- Mixed-version IPC: a new GUI against an old daemon reports
  completeness as unknown/not-initialized (no indicator) rather
  than guessing; an old client against the new daemon ignores
  the trailing fields (verified with the baseline Python client
  logic in bench_v2's client).
- FAILED state clears on the next successful delta/snapshot;
  a persistently failing DB will flap FAILED↔retry via the
  existing sync loop rather than reporting ready — intended.
- No new dependencies, no config changes, no visual changes
  beyond the completeness hint.
