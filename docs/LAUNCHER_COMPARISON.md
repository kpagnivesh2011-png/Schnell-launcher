# Comparative Performance Benchmark — launcher vs Fuzzel vs Rofi

Measurement-only study. No application source code, configuration defaults,
database schema, or search algorithms were modified. Raw measurements,
scripts, and exact commands are in `bench_compare/` (`results/*.csv`,
`results/summary.txt`, `results/make_bench_engine_only.txt`); every number
below is computed from those CSVs by `bench_compare/stats.py`
(median/p95/min/max/sd; percentiles by linear interpolation).

## 1. Environment (recorded before/during the run)

| Item | Value |
|---|---|
| Machine | Intel Celeron J1800 @ 2.41 GHz, 2 cores (1 socket × 2, no HT) |
| RAM | 3,802 MiB total; ~1.1 GiB available during the run; 1.9 GiB swap, ~0.7 GiB used |
| Kernel | Linux 7.3.8-arch1-1 x86_64 |
| Distribution | Arch Linux (rolling), GCC 16.2.1, Python 3.14.10 |
| Compositor | niri 26.04 (8ed0da4), Wayland session, `XDG_CURRENT_DESKTOP=niri` |
| Display | Samsung HDMI-A-1, 1360×768 @ 60.015 Hz (preferred mode), scale 1 |
| Our launcher | commit `86e01b5`, release build (`-O2 -DNDEBUG`, GCC, not stripped), `build/release/launcher{,d,-cli}` |
| Fuzzel | 1.15.0-5 (`+cairo +png +svg(resvg) -assertions`), user's config (`~/.config/fuzzel/fuzzel.ini`, match-mode `fzf`, icons on) |
| Rofi | 2.1.2-1, binary reports `2.1.2-dirty`, Wayland build (`-wayland-layer` supported), user's config (`matching: "normal"`, tokenize on, icons on, modi `drun,run,filebrowser,window`) |
| Catalogue | 90 `.desktop` files (71 system + 19 local) → 49 registered applications in our daemon; real index DB: 16,912 entries / 16,949 candidates, 4,544 inotify watches |
| Background load | **Elevated throughout**: 1-min load average 2.06–3.53 on 2 cores (Helium browser processes, the agent harness running this benchmark, niri, Waybar, cairo-dock, foot, nvim). Load was recorded per launch (`load1_before` in `startup.csv`); launchers were interleaved/rotated so the bias is shared, but absolute times are slower than on an idle machine. |
| Filesystem cache | Warm throughout. Cold-cache runs were **not achievable**: `sudo` requires a password (`sudo -n` fails) so `/proc/sys/vm/drop_caches` could not be used. Cold results below are therefore *cold-daemon* (ours) only; Fuzzel/Rofi have no daemon and no cold-cache numbers exist. |

Configurations used are the normal user-facing ones: `launcher` (auto-spawns
`launcherd` when needed), `fuzzel` with the user's `fuzzel.ini`, and
`rofi -show drun` with the user's `config.rasi`. No custom scripts were used
for Fuzzel/Rofi in the headline tests; external integrations are measured
separately in §4 and labelled as such.

## 2. Methodology

- **First frame (Test A/B end-to-end):** each GUI was spawned under
  `WAYLAND_DEBUG=1`. libwayland prints a bracketed wall-clock timestamp per
  protocol message; elapsed times are computed from those in-line timestamps
  (not reader-thread arrival), anchored at the spawn instant. Reported
  events, identical definitions for all three launchers:
  - `first_buffer_commit_ms` — first `wl_surface.attach(wl_buffer…)` followed
    by `commit()` on that surface (client-submitted first visible frame;
    empty pre-configure commits are excluded by construction).
  - `keyboard_enter_ms` — first `wl_keyboard.enter` (input accepted).
  - `first_frame_cb_ms` — first non-zero `wl_callback.done` after the first
    buffer commit (compositor presentation callback). Our launcher requests
    no frame callbacks (0 `frame()` requests in its protocol log), so this
    is `n/a` for it; the other two ledgers show it is 12–20 ms after commit.
- Success required an actual buffer commit; a process that exits or never
  maps is counted as failure, never as fast.
- **Close:** launchers were closed with SIGTERM to the spawned pid (verified
  exit). Synthetic keyboard injection was unavailable in this session (see
  §6), so Escape-close and GUI typing could not be timed; this is stated
  wherever it matters instead of being estimated.
- **Backend timings are never mixed with end-to-end timings.** Our daemon
  search latency comes from a from-spec Python reimplementation of IPC v1
  (`bench_compare/ipc_client.py`: QUERY→RESULTS) and cross-checked with
  `launcher-cli`'s own `elapsed_ms`. Fuzzel/Rofi have no supported non-GUI
  filter API, so for them the preset-filter GUI launch (`--search`/`-filter`)
  *is* the end-to-end search measurement.
- Order effects: startup launchers interleaved round-robin with rotated
  starting order; 30 repetitions for startup, 30 (IPC) / 10 (CLI) / 5 (GUI
  preset) for search; load recorded before every launch/batch.
- RSS = `VmRSS` from `/proc/<pid>/status` (10 ms sampling for peaks);
  PSS from `smaps_rollup` where readable. CPU = process utime+stime jiffies.

---

## A. Executive summary

- **Opens fastest:** our launcher, by a wide margin under the recorded load —
  warm first-frame median **57.9 ms** vs Fuzzel **287.8 ms** vs Rofi
  **681.8 ms** (30/30 successful maps each). Even with the daemon stopped it
  shows its (empty) UI in **61.6 ms** median.
- **Becomes usable fastest:** asymmetric by design. Fuzzel/Rofi render their
  (preset-)filtered list in the first frame. Our GUI's first frame is an
  empty prompt; the first result appears after the first keystroke, whose
  backend latency (IPC) is query-dependent: **1.5 ms (`f`) … 39.6 ms
  (`calc`)** median at the real 16.9k catalogue. With the daemon stopped,
  answers additionally wait for daemon readiness (≈33 ms @10k to ≈157 ms
  @100k catalogue, synthetic measurement) and the very first answers contain
  only applications + the Google fallback until file candidates register
  (§4).
- **Responds fastest to queries:** for broad/absent/app-name queries our
  daemon backend answers in **1–2 ms** median; for some queries it takes
  **25–40 ms** (`helium` 24.8, `code` 31.1, `calc` 39.6) — see ranking and
  cost notes in §C. Fuzzel's preset-filter frame time is query-independent
  (~290 ms end-to-end, of which its self-reported matching is ~16 ms).
  Rofi's preset frame time is bimodal (373 ms vs 633–687 ms by query; cause
  not established — plausibly icon/render work for matching entries).
- **Least memory:** single-process PSS while open: Fuzzel 25.3 MB, Rofi
  37.6 MB. Ours is two processes: GUI 5.0 MB PSS + daemon 20.9 MB PSS ≈
  **25.8 MB combined — effectively tied with Fuzzel**, well below Rofi.
  Combined RSS (36 MB) also ties Fuzzel (36 MB) vs Rofi (66 MB). Our daemon
  grows with the catalogue (54 MB RSS at 101k entries vs 24 MB at 16.9k);
  Fuzzel/Rofi footprints are catalogue-independent because they do not index
  files.
- **Least idle CPU:** Fuzzel measured 0.00 % of one core over 30 s open;
  ours 0.1 % (GUI) + 0.1 % (daemon); Rofi 1.06 %. All low; Rofi's idle loop
  is measurably busier.
- **Overall:** our launcher is competitive and much faster to first frame,
  with unique native file search, at the cost of a permanent daemon and
  query-dependent backend spikes plus ranking quirks detailed in §C/§G.
  No single-metric winner is declared.

## B. Startup comparison (Test A, `results/startup.csv`)

First buffer commit after invocation, ms. Warm = daemon running (ours) /
warm page cache (all). Cold for Fuzzel/Rofi: not measured (no daemon;
cold page cache not achievable without passwordless sudo — see §1).

| Launcher | Warm startup median | Cold startup median | p95 (warm) | First usable result |
|---|---:|---:|---:|---|
| Our launcher | **57.9** | 61.6 (frame; daemon stopped) | 68.5 | Empty prompt at first frame; first result after 1st keystroke = IPC median 1.5–39.6 ms by query (§C). Cold-daemon: + daemon-ready lag 33–157 ms by catalogue size (§4) |
| Fuzzel | 287.8 | n/a | 319.2 | Filtered list in first frame (preset runs §C); keyboard enter median 290.1 ms |
| Rofi | 681.8 | n/a | 784.8 | Filtered list in first frame (preset runs §C); keyboard enter median 729.5 ms |

Detail (medians): first protocol event after spawn — ours 9.2 ms, Fuzzel
46.3 ms, Rofi 45.8 ms (exec/dynamic-link/registry cost). Keyboard-enter
medians: ours 59.4 ms, Fuzzel 290.1 ms, Rofi 729.5 ms. Presentation-callback
medians: Fuzzel 300.6 ms, Rofi 740.0 ms, ours n/a (no frame callbacks
requested). Cold-daemon ours: median 61.6 ms, p95 85.9 ms, max 145.2 ms —
the GUI intentionally maps before the daemon is ready. Warm daemon with the
synthetic 100k catalogue (`results/startup_100k.csv`, n=10): median
**60.8 ms**, p95 69.7 ms, keyboard enter 62.6 ms — catalogue size does not
slow GUI startup (daemon memory does grow, §D). Close via SIGTERM succeeded
30/30 for every launcher/condition (median exit after SIGTERM: ours
3.9 ms, Fuzzel 7.9 ms, Rofi 17.4 ms).

## C. Search comparison (Tests B–D)

Matching semantics differ and are **not** claimed equivalent: ours scores
all enabled providers (apps + indexed files/dirs + calculator + Google
fallback) with fzy subsequence scoring plus tier/relevance ranking;
Fuzzel (user config) uses `fzf` matching over name/generic/exec/keywords/
categories/comment; Rofi (user config) uses `normal` tokenized matching
over its drun fields. Result *lists* can therefore legitimately differ.

### C.1 Application search — ours, backend only (`application_search.csv`)

Daemon IPC QUERY→RESULTS, 30 reps/query, real catalogue (16,949 candidates).
`launcher-cli` elapsed_ms (10 reps, fresh process) tracked the IPC medians
closely, so IPC overhead is small relative to engine time.

| Query | IPC median | IPC p95 | Top-1 result | Expected app in top-8? |
|---|---:|---:|---|---|
| `firefox` | 1.9 ms | 5.3 ms | directory `com.android.proxyhandler` | n/a — Firefox is not installed on this machine |
| `helium` | 24.8 ms | 36.4 ms | application **Helium Browser** | yes (top-1) |
| `code` | 31.1 ms | 39.3 ms | directory `code_cache` | **no — T3 Code is absent from top-8** |
| `terminal` | 9.0 ms | 10.0 ms | directory `terminals` | yes — Foot is in results, but not top-1 |
| `calc` | 39.6 ms | 47.4 ms | directory `calculator` | yes — Calculator app in results, not top-1 |
| `f` | 1.5 ms | 3.0 ms | application Foot | — |
| `e` | 1.6 ms | 2.3 ms | directory `e0` | — |
| `zzzqqqnomatch` | 1.0 ms | 2.3 ms | web (Google fallback) | — (correctly the only result) |

Honest costs: (1) backend latency is strongly query-dependent (1–40 ms at
only ~17k candidates, under load) — scattered-subsequence queries such as
`calc`/`code` are the slow ones; (2) ranking/finding issue, **not** fixed
per benchmark rules: for `code` the intended application (T3 Code) does not
reach the top-8 at all, and for `terminal`/`calc` directories outrank the
application. The correct app remains *selectable* only where it is in the
top-8.

### C.2 Application search — Fuzzel/Rofi end-to-end preset GUI

Invocation → first buffer commit with the filter pre-applied (n=5/query;
results list is rendered in that frame; screen contents were not read back,
so correctness of their lists is **unavailable** in this benchmark).
Fuzzel is query-independent (~290 ms; self-reported internals per run:
apps loaded median 16 ms, icon paths resolved 7.5 ms, frame rendered
18 ms — the remainder is exec/Wayland/compositor time under load). Rofi is
bimodal: `firefox`/`code`/`calc`/`zzzqqqnomatch` ≈ 373 ms vs
`helium`/`terminal`/`f`/`e` ≈ 633–687 ms (cause not established).

| Query | Fuzzel median | Rofi median |
|---|---:|---:|
| firefox | 294.7 ms | 372.6 ms |
| helium | 295.4 ms | 660.7 ms |
| code | 290.1 ms | 381.3 ms |
| terminal | 290.1 ms | 633.4 ms |
| calc | 292.1 ms | 373.7 ms |
| f | 292.1 ms | 686.8 ms |
| e | 290.3 ms | 667.7 ms |
| zzzqqqnomatch | 302.9 ms | 373.1 ms |

These are end-to-end numbers and must not be compared directly with the
IPC backend numbers in C.1. For calibration only: ours' GUI first frame
(57.9 ms, empty prompt) + first-keystroke backend (1.5–39.6 ms) implies a
first-result time of roughly 60–100 ms warm — derived from separately
measured components, not a single observed GUI typing event (§6).

### C.3 File search (Test C, `results/file_search.csv`)

Ours is the only launcher with native indexed file search. Synthetic trees
of real (empty) files with realistic names were built and scanned by
isolated `launcherd` instances (creation 0.4 s/2.1 s/4.4 s; spawn→watching
scan 2.0 s/3.6 s/5.2 s for 10k/50k/100k; indexed entries include
directories: 10,130 / 50,650 / 101,300). IPC latency, post-scan warm,
20 reps/query (medians):

| Dataset | rare needle `quixoticledger7734` | absent | broad `file-0042` | common `module-0042` | common `report` |
|---|---:|---:|---:|---:|---:|
| 10,000 | 0.6 ms | 0.6 ms | 4.8 ms | 7.8 ms | 12.6 ms |
| 50,000 | 1.6 ms | 1.7 ms | 15.8 ms | 50.1 ms | 56.6 ms |
| 100,000 | 3.0 ms | 3.2 ms | 28.3 ms | 89.2 ms | 116.3 ms |

The planted needle file was top-1 in all post-scan reps at all sizes.
Pattern: rare/absent queries stay fast; common queries (many matches to
score/rank) scale roughly linearly and reach ~90–116 ms at 100k — close to
raw traversal cost (below). During the initial scan (catalogue still
empty) and immediately after a cold daemon restart, queries answer in
~0.2–0.7 ms but the needle file is **absent** (results = applications +
Google fallback only, count=1) until file candidates register; after
restart the file was present by the rare-needle reps for 50k/100k but not
within the first 5 rare-needle reps at 10k (0/5), i.e. there is a short
window where first answers are fast but incomplete. Cold-restart
spawn→IPC-ready was 33 ms (10k), 88 ms (50k), 157 ms (100k).

External/non-equivalent comparisons (labelled, not native search):
`find <tree> -name '*quixoticledger7734*'` (traversal, no index) median
28.9 ms @10k, 123.8 ms @50k, 242.7 ms @100k. Fuzzel dmenu fed with `find`
output: only 1 of 5 runs produced a frame (303 ms) — the `sh -c` wrapper's
SIGTERM orphaned the Fuzzel child, so this measurement is reported as
failed/unavailable beyond n=1. Rofi filebrowser mode (cwd listing, not
recursive search): first frame median 564.9 ms (n=5) on the 10k tree's
parent directory.

Supplementary engine-only data from the project's own `make bench`
(deterministic synthetic catalogue, saved verbatim in
`results/make_bench_engine_only.txt`): matcher scan at 100k ≈ 8–35 ms by
query (median); async engine submit→results at 100k ≈ 2.2–33.7 ms by
query; scanner-only (no DB) ≈ 144k entries/s sequential, ≈201k/s with
4 workers for 10k files. These engine numbers explain, but do not replace,
the daemon IPC numbers above.

### C.4 Interactive responsiveness (Test D)

GUI typing latency (type → visible update, backspace/selection movement,
search-while-loading in the GUI) is **unavailable** in this session: no
synthetic keyboard path reaches these clients (ydotoold cannot open
`/dev/uinput` — user is not in the `input` group and sudo needs a password;
a custom `zwp_virtual_keyboard` client was built and verified to connect,
but niri delivered zero key events from it to the focused client).
Substitutes measured on the real daemon path instead:

- Rapid superseding: 21 IPC queries submitted back-to-back ×5 trials —
  RESULTS for the final generation arrived 1.34–2.13 ms after its wait
  began (1.8–3.6 ms after the burst started); delivered generations were
  only the latest (occasionally also the previous) — no stale-overwrite
  observed (`results/interactive.csv`).
- Open/close behaviour: 30/30 successful map+close cycles for every
  launcher (§B), plus supplementary back-to-back SIGTERM cycles against
  the real daemon: ours 10/10, Fuzzel 10/10 first-frame successes.
- Search during catalogue loading (backend): see §C.3 — fast but
  incomplete answers during/just-after load.
- Reconnection after daemon termination: cold-daemon block 30/30 —
  GUI auto-spawns the daemon, first frame median 61.6 ms (§B).

Dropped-frame counts/input-lag distributions for GUI typing: unavailable
(no injection path). CPU behaviour while typing: only the saturated-IPC
proxy in §D exists; do not read it as typing CPU.

## D. Resource comparison (Test E, `results/memory.csv`)

30 s windows; CPU % is of one core. "Search CPU" proxies are **not**
equivalent work (ours: daemon answering 2,384 IPC queries in 30 s with no
rendering; Fuzzel/Rofi: repeated preset launches) and are shown for
completeness, not ranked.

| Launcher | Idle RSS | Idle PSS | Peak RSS (startup median) | Idle CPU | Search CPU (proxy, see note) |
|---|---:|---:|---:|---:|---|
| Our launcher (GUI + daemon) | 11.5 + 24.3 = 35.8 MB | 5.0 + 20.9 = 25.8 MB | GUI 11.4 MB; daemon flat 24.3 MB (54.4 MB @101k entries) | 0.1 % + 0.1 % | daemon 92 % (2,384 IPC queries/30 s, backend only) |
| Fuzzel | 36.3 MB | 25.3 MB | 36.3 MB | 0.00 % | 66.6 % (66 preset launches/30 s, proxy) |
| Rofi | 66.3 MB | 37.6 MB | 66.8 MB | 1.06 % | 84.5 % (33 preset launches/30 s, proxy) |

No helper processes were observed for Fuzzel/Rofi (single process each).
Our daemon RSS was flat across all samples (no growth in idle; across the
30-launch warm block its RSS went 19,336 → 19,212 KB — the first value is
from a smaller earlier snapshot state, i.e. no leak growth was detected).

## E. Interactive responsiveness — summary

Covered in C.4: GUI-typing metrics unavailable (documented cause);
backend rapid-supersede is 1–4 ms end-to-end at the socket; repeated
open/close is 30/30 for all three under main-suite conditions; one
probe-environment anomaly (synthetic-daemon launches parented by a
long-lived Python process wedge at the 6th cycle) was isolated to the
probe setup by controls (same daemon config from a shell parent: 8/8;
real daemon from the same Python parent: 70/70) and is **not** counted as
a product failure. See §F.3.

## F. Limitations

1. **Loaded machine.** All absolute times were taken at load1 ≈ 2.1–3.5 on
   2 cores with the user's browser and this benchmark harness running.
   Interleaving protects the *ordering*; absolute ms values will be lower
   on an idle machine (Fuzzel's own internals sum to ≪ its wall time).
2. **Instrumentation overhead.** `WAYLAND_DEBUG=1` adds per-message logging
   to all three clients (same conditions, but absolute values include it).
3. **Close path.** SIGTERM was used because synthetic keystrokes are
   unavailable; Escape-close timing/behaviour was not measured. The
   synthetic-daemon wedge anomaly above occurred under SIGTERM cycles from
   a long-lived Python parent and did not reproduce from a shell parent or
   against the real daemon — recorded here as an environment/probe
   interaction (niri retained a stale "launcher" layer surface during the
   wedge; the wedged GUI was blocked in `unix_wait_for_peer` having sent
   empty commits but never processing `configure`), not as a launcher
   defect. It should be re-checked if rapid launch/close cycling is ever
   reported by users.
4. **Asymmetry of "first usable".** Fuzzel/Rofi preset runs render filtered
   results in the first frame; our GUI has no preset-query option and its
   first frame is an empty prompt. Backend IPC numbers are therefore
   reported separately from end-to-end preset numbers and never averaged
   together.
5. **No cold page cache, no GUI typing** (permissions above). Rofi's
   preset bimodality and its 1 % idle CPU are reported as observed; causes
   were not isolated.
6. **Catalogues differ in kind.** Ours searches apps+files+calculator+web
   fallback in one list; Fuzzel/Rofi headline runs search applications
   only. File-search comparisons are therefore native-vs-external and
   labelled as such. Synthetic file trees used empty files (the scanner is
   metadata-only, so this is representative for scan/index cost, but names
   are synthetic).
7. **Daemon lifecycle note.** The originally-running daemon (started
   before this benchmark) was terminated by the cold-daemon tests, as
   designed. An auto-spawned daemon once died with the harness session
   (stale socket left behind); backend suites were then run against a
   directly-started daemon (same binary/DB/socket). Within-session
   persistence across GUI disconnects was otherwise verified repeatedly.

## G. Verdict

- **Where our launcher wins:** time to first frame, decisively (58 ms vs
  288/682 ms warm; still ~62 ms with the daemon down; ~61 ms even against
  a 100k catalogue); native indexed file search (rare/absent queries
  0.6–3.2 ms up to 100k files, where unindexed traversal costs 29–243 ms);
  backend answers for broad/app queries (1–2 ms); rapid query superseding
  (~2 ms to final-generation results); combined memory comparable to
  Fuzzel despite also carrying the file index.
- **Where Fuzzel wins:** single-process simplicity (nothing to keep
  alive, no IPC, no index to go stale); zero measured idle CPU; perfectly
  query-independent preset search (~290 ms end-to-end, ~16 ms of it
  app-loading by its own instrumentation); footprint independent of
  catalogue size because it indexes nothing.
- **Where Rofi wins:** nothing in this run. It is slowest to first frame
  (682 ms), heaviest (66 MB RSS / 37 MB PSS), busiest at idle (~1 % CPU),
  and its preset search is bimodal and slowest for matching queries. Its
  strengths (modes, theming, plugins) are features this benchmark did not
  reward. (One caveat: Rofi's numbers include its icon/theme machinery
  under heavy system load; on an idle machine the gap would shrink, but
  the ordering by 5–12× is not explained by load alone since launches
  were interleaved under identical load.)
- **Where comparisons are not meaningful:** engine-only vs end-to-end
  latencies; the active-search CPU proxies (different work); file search
  for Fuzzel/Rofi (no native equivalent measured); GUI typing latency for
  all three (unavailable); cold-cache startup for Fuzzel/Rofi
  (unavailable).
- **Is our launcher competitive for its intended use?** Yes — for a
  keyboard-first app+file launcher on this class of hardware it opens
  5–12× faster than the incumbents, answers most backend queries in
  single-digit ms, and is the only one of the three that can find files
  natively. The honest weaknesses found (documented, not fixed, per
  benchmark rules) are: (1) query-dependent backend spikes up to ~40 ms
  already at 17k candidates and ~90–116 ms for common queries at 100k
  files; (2) ranking places directories above applications for
  `code` (intended app outside top-8), `terminal`, and `calc`;
  (3) the first answers after a cold daemon start are incomplete
  (applications + Google fallback) until file candidates register;
  (4) an always-on daemon whose RSS grows with catalogue size
  (24 MB @17k → 54 MB @101k). None of these overturn the startup/file
  -search advantages, but (1) and (2) are the places a user would
  actually feel it.

---

### Raw data & reproduction

`bench_compare/results/`: `startup.csv` (120 launches),
`repeated_launch.csv`, `application_search.csv` (400 rows),
`file_search.csv` (478 rows), `interactive.csv`, `memory.csv`,
`startup_100k.csv`, `summary.txt`, `make_bench_engine_only.txt`.
Scripts and exact commands: `bench_compare/README.md`, `run_all.sh`.

---

## Post-fix re-measurement (SEARCH_IMPROVEMENTS)

The three weaknesses in §G were addressed in a follow-up change
(see `docs/SEARCH_IMPROVEMENTS.md` for root causes, design, and
limitations). New measurements live in `bench_v2/results/`
(scripts `bench_v2/run_app_bench.py`, `run_file_bench.py`,
`run_coldstart.py`, `run_startup.py`, `run_resources.py`);
the baseline data above is unchanged. Same machine; load1
≈1.9–3.2 during v2 runs (baseline ≈2.1–3.5).

- **Ranking:** `code` → T3 Code #1 (was absent from top-8);
  `terminal` → kitty #1, Foot #2 (was `terminals` directory #1,
  Foot #6); `calc` top is now the token-exact file `rofi-calc`
  (a Calculator *application* still cannot appear on this
  machine: its only entry is `NoDisplay=true` — a controlled
  fixture in `tests/test_ranking.c` proves Calculator-app-first
  ranking when installed). Controlled regression suite:
  `test_benchmark_regression` (all 10 required queries).
- **App backend latency (IPC medians, ~17k):** `code`
  31.1→6.0 ms, `calc` 39.6→9.4 ms, `terminal` 9.0→6.5 ms,
  `helium` 24.8→24.3 ms, `firefox` 1.9→2.3 ms, `f`/`e`/absent
  unchanged (~1–1.7 ms).
- **File backend latency (IPC medians):** 100k `file-0042`
  28.3→22.5 ms, rare 3.0→~3 ms, absent 3.2→3.6 ms;
  `module-0042` 89.2→103.6 ms and `report` 116.3→119.7 ms
  (back-to-back A/B vs baseline binary: 99/112 ms old vs
  103/120 ms new — common-token DP cost is inherent; see
  SEARCH_IMPROVEMENTS §5). 10k/50k rows in `bench_v2/results/`.
- **Cold start:** RESULTS/STATUS now carry catalogue
  completeness (initializing → partial → ready / failed);
  during-indexing answers are labelled not-ready (100k tree:
  partial at 16,433 candidates, ready at 101,349; SIGKILL and
  reconnect recovery verified). GUI shows a subtle
  `indexing…` hint while incomplete.
- **Startup/resources unchanged:** GUI first-frame warm
  57.9→58.8 ms, cold-daemon 61.6→58.5 ms (30/30 each); daemon
  @17k RSS 19.9 MB / PSS 16.1 MB, @101k RSS 54.5 MB (baseline
  54.4 MB); idle CPU 0.3% of one core (daemon). GUI typing
  latency remains unavailable (no synthetic keyboard path:
  user not in `input` group), as in the baseline study.
