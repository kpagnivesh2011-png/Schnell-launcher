# LAUNCHER performance audit — `launcher` (Wayland GUI) + `launcherd`

Date: 2026-12-12 (second run, post-reboot) · Tree: commit `391d3e8`
(**unchanged since the first audit**) · Build: release (`-O2 -DNDEBUG`,
GCC 16.2.1). Scope: the shipped launcher software only — the `launcher`
Wayland client (`src/ui/`, `src/client/`) and the `launcherd` daemon
(`src/daemon/` plus the search/index/applications/calculator/web core it
links). **`launcher-cli` is excluded** as requested.

This is a re-run of the first audit with the same instruments (recreated
after `/tmp` was wiped by a reboot; methodology identical). Code did not
change, and the numbers reproduced within load variance — see
"Changes since the previous audit" at the end. This file supersedes
`PERFORMANCE_AUDIT.md` for GUI/daemon scope.

Labels: **[M]** measured on this machine · **[I]** inferred from measured
components · **[C]** code-derived from the source path (no direct timing).

## Headline numbers

| Action | Time | Label |
|---|---|---|
| `launcher --help` / `--version` (exec→exit) | **9.3–9.5 ms** median | [M] |
| `launcherd --help` / `--version` (exec→exit) | **2.6–2.7 ms** median | [M] |
| GUI exec → daemon accepts connection (warm daemon) | **43–47 ms** | [M] |
| GUI cold start → first frame configured (after surface create) | **≈4.4 ms** (inside a 40–57 ms `ui_init`) | [M] |
| GUI exec → connected, **cold daemon auto-start** (warm 10k DB) | **243–248 ms** (daemon listening at 119–137 ms; +200 ms retry tick) | [M] |
| Daemon exec → socket ready/HELLO_ACK, fresh DB | **7–14 ms** (scan is async; catalogue empty) | [M] |
| Daemon exec → socket ready, warm DB 10k / 100k | **≈73 ms / ≈486–544 ms** | [M] |
| Daemon exec → fully searchable, fresh 10k / 100k trees | **≈375 ms / ≈3.9 s** | [M] |
| Per-keystroke → painted results, real DB copy (15,995 candidates) | **20.7–41.1 ms** median (query-dependent) | [M] |
| Per-keystroke → results, 10k / 100k candidates (daemon E2E) | **20.7–41.2 ms / 61–307 ms** median | [M] |
| Engine alone, submit→results, absent query @100k | **33.7 ms** median | [M] |
| `render_draw`, placeholder / 8 short rows | **0.46 ms / 2.52 ms** | [M] |
| Resize 0→8 rows to new configure (incl. redraw) | **≈15.4 ms** | [M] |
| Daemon idle CPU, client connected / no client | **1.0–1.4% / ≈0–0.2%** of one core | [M] |
| GUI idle CPU | **0% or ~40–55% of a core, launch-dependent** — see Finding 1 | [M] |
| Daemon RSS @ 0 / 10k / 100k candidates | **4.5 MB / 12.0 MB / 57.2 MB** (HWM 61.1 MB) | [M] |
| GUI RSS (scale 1, ≤8 results) | **≈11 MB** | [M] |
| Single file create → searchable @10k / @100k | **≈89 ms / ≈407 ms** | [M] |
| Keystrokes during warm-start rescan @100k | **`f` p95 ≈1.0 s, max ≈2.9 s** — see Finding 6 | [M] |

## Findings, ranked

### F1 (critical, nondeterministic): self-sustaining repaint loop burns ~40–55% of a core at idle
`buffer_release()` in `src/ui/render.c:275` sets `ui->dirty = true`
**unconditionally**. Sequence: any invalidation after the first presented
frame → draw buffer B → compositor releases buffer A → `dirty` → redraw →
release → draw… a perpetual full-repaint loop with no visible change.
Whether it starts depends on a startup race (initial empty-query RESULTS
arriving after the first configure draw). Reproduced again this run:

- niri, 3 launches: two spun at **≈46% of a core from the first second**,
  one idled at **0.00 s CPU/s** (previous audit: 1 of 3 spun at ~40%, plus
  separate 39% and 0% runs — across both audits roughly half of niri
  launches spin).
- labwc (headless): **5/5 launches ≈55%**, disconnected GUI **52.6%**
  (previous audit: 5/5 ≈53%; stack samples in cairo paint/`text_width`).
- Each spin iteration is a full `ui_render_draw` (0.46 ms at 52 px high,
  2.5 ms with 8 rows), so with results on screen the loop can saturate a core.

No `wl_surface.frame` callback gates redraws (`frame_pending` in
`ui.h:137` is dead). Fix direction: in `buffer_release`, only re-dirty if a
draw is actually pending (a "draw requested while no buffer was free" flag),
or never dirty from release at all — state changes already invalidate.

### F2 (high): daemon results delivery is quantized to 20 ms ticks
`serve_client()` (`ipc_server.c:313`) polls the client socket with
`SERVER_POLL_MS = 20`. Loop order is *poll-results → poll(20 ms)*, so a
result published 1 ms after the poll-results check waits ≈19 ms; published
just before is sent immediately. Reproduced exactly: at 10k candidates
every non-empty query's E2E median is an exact multiple of ≈20.7 ms
(20.7 / 41.0 ms) while the engine itself needs 3.4–6.9 ms [M]; trivial
queries at small catalogues are bimodal (median ≈0.2 ms, p95 ≈20.6 ms).
This dominates per-keystroke latency at ≤16k candidates. The GUI side does
not add this: its `poll()` wakes instantly on the IPC fd.

### F3 (high): any index change triggers a full catalogue reload *inside* the serve loop
When the snapshot generation bumps (one created file is enough),
`poll_results()` synchronously runs `reload_candidates()`: full DB snapshot
(21.6 ms @10k, **323 ms @100k**) + free/re-register every candidate
(5.8 ms / 50 ms) + re-register all apps — all before the next socket read
or RESULTS send. Measured: create 1 file → searchable **89 ms @10k /
407 ms @100k**; a `firefox` query issued right after a delete at 100k hit
**373 ms** p95 [M]. Code-derived tail risk: `reload_candidates()` snapshots
*before* the `clear_candidates()` that fails while the engine is searching
(`service.c:382–388`); on failure the next loop iteration retries the whole
snapshot again. During a long scan this can repeat 323 ms snapshots and
starve RESULTS delivery further (see F6 timing) [C].

### F4 (high): broad queries that match everything are 5–9× slower than absent queries
@100k: absent `zxqw-absent` engine median **33.7 ms**, but `f` (matches
≈every candidate in a realistic tree) **307 ms** via daemon E2E (68 ms in
the synthetic probe catalogue where only ~37% match `f`) [M]. Cause: every
matched candidate goes through `topk_insert`, whose dedup check
`same_identity()` string-compares text/title/subtitle against up to 8
incumbents (3 case-insensitive compares each), plus tier/prefix checks and
usage scoring per match (`engine.c:151–194`, `283–380`). Cost is
O(matches × 8 × string compares) on top of the fzy scans.

### F5 (medium): daemon `poll_results()` pays ~75 µs of `/proc`+SQL+stat work every 20 ms
Every serve-loop iteration calls `get_status()`, which does
`fopen`/`fscanf` on `/proc/self/statm`, `clock_gettime(PROCESS_CPUTIME)`,
3× `stat()` (db/-wal/-shm), a watcher-stats lock, and a real
`PRAGMA user_version` prepare+step (`schema_version`, 14–16 µs/call alone).
Measured again: `service_status()` **73 µs/call**, idle `poll_results()`
**76 µs/call** vs engine `try_results` ≈0.13 µs/call [M]. At 50
iterations/s while connected, connected-idle daemon CPU measures
**1.0–1.4% of a core** (vs ≈0% with no client: 200 ms accept poll) [M].
RSS/CPU/DB-size fields are only consumed by STATUS replies, which the GUI
never requests (`send_ping`/`ipc_client_status` have no caller in `src/ui/`).

### F6 (medium, strengthened this run): warm-start rescan+reload stalls early keystrokes for seconds @100k
`service_create` sets `refresh_on_start=true`. With a warm 100k DB the
socket is ready at ≈490–540 ms, but the coordinator is still re-walking the
tree (≈0.7 s scan + 3.8 s single-txn upsert + delete-stale), after which the
generation bump forces the F3 full reload. Keystrokes issued across that
window measured: `f` median 307 ms (normal), **p95 1,004 ms, max 2,863 ms**
(25 sequential reps spanning the bump) [M]. The previous audit hit this
same window as a >2 s harness timeout without quantifying it; an isolated
60 s-timeout rerun confirms it is a real multi-second stall, not a hang —
queries submitted before the bump answer normally (~330–410 ms for `f`),
and everything returns to normal after the reload. Fix directions as in F3,
plus: skip the refresh-scan when a warm DB is already validated.

### F7 (medium): text ellipsising and long-query display are O(n²) with a malloc per measurement
`text_width()` mallocs+copies the candidate string for every
`cairo_text_extents()` call (`render.c:158–179`), and `ellipsised()` steps
back one codepoint at a time re-measuring the whole string
(`render.c:182–225`); `query_display_start()` does the same per codepoint
for long queries (`render.c:468–486`). Measured `render_draw`:
8 rows × 300-char title+subtitle = **48.6 ms** median; query len 100 =
2.5 ms, len 500 = **14.0 ms** [M]. Realistic basenames are short, but long
subtitles (parent paths, app comments) and pasted long queries hit this on
every frame — compounding F1 (each spin iteration pays it again).

### F8 (low): resize recreates both shm buffers
Every height change (result count crossing 0…8) destroys and recreates
**both** double-buffer slots (memfd+ftruncate+mmap+pool+cairo surface) in
one `ensure_buffers()` call (`render.c:423–451`). The measured 52→468 px
resize-to-configured was **15.4 ms** this run (19.6 ms previously) including
the redraw [M]. Typing through result counts 0→1→…→8 pays a smaller version
of this several times per query sequence [I].

### F9 (low): cold-daemon GUI start wastes up to 200 ms in retry quantization
The client retries `try_connect` every **200 ms** (`wayland.c:881`), and
the daemon only binds its socket *after* `service_create` returns
(`main.c:189→206`). Cold trials (warm 10k DB): daemon listening at
119–137 ms, GUI connected at **243–248 ms** every time — the connect lands
on the first 200 ms tick after listening [M, reproduced].

### F10 (low/misc): dead or missing paths
- Mouse wheel: `pointer_axis` is a no-op (`wayland.c:441`) — no scroll action exists to time.
- No frame callbacks anywhere; damage is always the full buffer (`render.c:672`).
- `PING`/`STATUS` are implemented but the GUI never sends them (F5).
- `launcher_matcher_score_with_positions()` (highlighting) is never called by engine or UI — the GUI draws no match highlighting.
- One cross-session quirk seen once (previous audit): a reconnecting client can receive a stale `RESULTS` frame from the previous session before `HELLO_ACK`.

## Environment & method

- Machine: Intel Celeron J1800 @ 2.41 GHz, 2 cores, 3.9 GiB RAM (the
  project's low-resource target class), Linux 7.3.8 x86_64. This run was
  minutes after a reboot (load still decaying; no Helium/browser load,
  unlike the first audit) — medians of ≥7–25 reps unless stated; shipped
  bench medians reproduced within ~5–10%. CPU-time sampling uses
  `/proc/<pid>/stat` ticks (10 ms resolution).
- Same instruments as the first run, recreated verbatim after `/tmp` was
  wiped (the harness lives in `/tmp/opencode/audit/`, not shipped):
  shipped `make bench`; a C probe linked against the release objects
  (engine, DB, scanner, index system, service API, IPC codec, calculator,
  web, ranking, xkb); a Python IPC client speaking the real protocol
  against isolated `launcherd` instances (temp DBs/roots/sockets; stub
  `xdg-open`/Helium shims; one change: client socket timeout raised
  2 s→60 s for the warm-100k scenario so F6 could be quantified instead
  of aborting); a GUI probe under headless labwc driving shipped
  `src/ui/*` code directly (keystrokes via `ui_input_insert_bytes`, the
  exact post-xkb path; xkb itself timed separately at 0.81 µs).
- Real-scale sample this run: isolated daemon over a **copy** of the
  user's index DB (15,992 entries; original untouched, no daemon was
  running after the reboot), root pointed at a nonexistent dir so the
  startup scan fails harmlessly without `delete_stale` wiping the copy.
- Not E2E-timed (labelled [I]/[C] below): compositor key delivery (no
  injection in the headless bed), paste data path (labwc offered no
  selection source), scale-2 rendering, output-removal.

## 1. Process startup & shutdown

### 1.1 Executable launch (exec→exit, no work) [M]
| Binary/action | Median | Min–max |
|---|---|---|
| `launcher --help` / `--version` | 9.5 / 9.3 ms | 8.3–16 ms |
| `launcherd --help` / `--version` | 2.67 / 2.58 ms | 2.41–3.9 ms |
| `launcher` with invalid `WAYLAND_DISPLAY` (fail-fast rc=1) | 9.3 ms | — |

The GUI's ~7 ms premium is dynamic-linker/relocation work for
wayland+cairo+xkb+fontconfig+freetype (+deps) vs the daemon's
libc/sqlite/m only. `size`: `launcher` text 62,868 B; `launcherd` text
134,996 B. [M]

### 1.2 GUI startup stages [M]
| Stage | Time | Notes |
|---|---|---|
| `ui_init` total (xkb ctx, `wl_display_connect`, 2 registry roundtrips, bind globals, data-device, IPC client create, **FreeType/fontconfig init + font match + face load**) | **40–57 ms** (samples this run; 34–53 ms previous) | [M] aggregate; fontconfig match inferred bulk [I] |
| `ui_layer_create_surface` (queue requests only) | 0.015–0.097 ms | [M] |
| Create → first `configure` (incl. first draw inside the handler) | **4.3–4.4 ms** | [M] under headless labwc |
| First draw (600×52, placeholder) | 0.46 ms | [M] §5 |
| IPC connect + HELLO→HELLO_ACK, warm daemon | **0.58 ms** median (10 reconnects, connect incl.) | [M] |
| Whole: exec → daemon accepts GUI connection (warm daemon) | **43–47 ms** (3 trials) | [M] |
| xkb keymap compile (on keyboard enter, once per launch) | **≈8.1 ms** | [M] via `xkb_keymap_new_from_names`; compositor string-compile equivalent [I] |

After HELLO_ACK the GUI immediately submits the initial empty query in the
same loop iteration (`wayland.c:885`); empty-query engine cost is
0.026–0.037 ms [M] plus F2 quantization.

### 1.3 Daemon startup stages [M unless noted]
`launcherd` order: parse opts → `service_create` (**then** bind socket) →
accept loop. Service-create stages, from probes/E2E:

| Stage | Empty/small | 10k candidates | 100k candidates |
|---|---|---|---|
| Index `init` (DB open incl. `quick_check` + `COUNT`) | ~2.6–4.2 ms (fresh schema) | 10.9–14.2 ms | **117–141 ms** |
| DB snapshot load (list-all + strdup per row) | <1 ms | 21.6 ms | **323 ms** |
| Register files into engine (1 malloc/candidate block) | — | 5.8 ms | 50 ms |
| App discovery + register | fake 3 apps <1 ms; real XDG (49 recs) **9.3 ms** discover + 0.11 ms register | | |
| Engine create+start thread | <0.5 ms | | |
| **Service create total** | **9.0 ms** (small fresh, exec→HELLO) | **43.2 ms** (9k, fake apps) | socket-ready **486–544 ms** (100.5k) |
| Background: watcher register + initial scan + upsert + delete-stale | scan 10,101 entries (1 worker) **65 ms** · upsert 10k **152–156 ms** | → candidates ready ≈375 ms after exec | scan+upsert+delete+reload → **≈3.9 s** after exec |

Per-component DB numbers (probe, synthetic DB files) [M]:

| DB action | 10k rows | 100k rows |
|---|---|---|
| Open fresh (+schema v1) | 4.2 ms | 2.6 ms |
| Reopen existing (`quick_check`) | 10.9–11.0 ms | 117–146 ms |
| Full `integrity_check` (explicit API only; not on open path) | 48.9 ms | **1,938 ms** |
| `COUNT(*)` (warm) | 0.027 ms | 0.048–1.46 ms (first, cold cache) |
| Point get by path (hit) | 0.048 ms | 0.048 ms |
| `PRAGMA user_version` (`schema_version`) | 15.9 µs/call | 14.2 µs/call |
| Upsert, one call (1 txn) | 156 ms (~64k rows/s) | **3,775 ms** (~26k rows/s) |
| Upsert in 1,000-row batches | 152 ms | 4,605 ms |
| `delete_many` 1,000 paths (1 txn) | 13.1 ms | 105 ms |

### 1.4 Auto-start & shutdown [M]
| Action | Time |
|---|---|
| GUI spawns sibling `launcherd` (cold trials, warm 10k DB) | exec→listening 119–137 ms, exec→connected **243–248 ms** (200 ms retry tick, F9) |
| Daemon `SIGTERM`, no client | 32–115 ms across scenarios (coordinator join waits ≤ its 50 ms poll + frees) |
| Daemon `SIGTERM`, client connected idle | **31.7 ms** this run (64 ms previously) |
| Daemon stop **during initial scan** | waits for the in-flight scan to finish — coordinator checks stop only between watcher polls; the sync scanner call has no cancellation [C] (seconds at 100k) |
| Engine destroy (@100k) | 1.6 ms |
| Index-system stop (idle, poll wake) | 0.71–0.74 ms; service destroy 5.7 ms this run (43 ms previously — poll-phase luck) |
| GUI `ui_destroy` teardown | **0.39–0.51 ms** |
| GUI Escape → process exit | local flag→loop exit; not directly timed (no key injection in headless bed) — same machinery as teardown above [C] |

## 2. Per-keystroke pipeline (the hot path)

One printable key, end to end. Engine row isolated; totals at 15,995 real
candidates unless a size is given.

| # | Stage | Time | Label |
|---|---|---|---|
| 1 | compositor → `wl_keyboard.key` dispatch (libwayland) | not isolated (sub-µs queue dispatch) | [C] |
| 2 | xkb: `update_key` + `get_one_sym` + `get_utf8` | **0.81 µs** | [M] |
| 3 | GUI edit: `ui_input_insert_bytes` + IPC QUERY encode+`send()` | **≈30–45 µs** avg per char (probe: insert+send total 0.09–0.36 ms/word) | [M] |
| 4 | GUI immediate repaint of input row (old results still shown) | part of §5 draw (0.46 ms empty / 2.5 ms 8 rows) | [M] |
| 5 | daemon socket wake + `recv` + frame feed/copy + QUERY decode | ≈2–6 µs (codec §3; poll wakes instantly on data) | [M/I] |
| 6 | daemon `service_query` (2 string copies) + engine `submit` (mutex, strbuf swap-in, cond signal) | submit alone **0.2 µs** | [M] |
| 7 | engine worker wake + **full scan** (the real work) | absent: 0.43 ms @1k · 3.7 @10k · 18.9 @50k · **33.7 @100k**; matches add topk work (F4) | [M] §4 |
| 8 | publish + daemon **20 ms tick** delivery | **0–20 ms** quantization (F2) | [M] |
| 9 | daemon cache-store (≤24 `strdup`) + RESULTS encode + `send_all` | frame build **4.9 µs** (@8); included in §3 busy-poll | [M] |
| 10 | GUI wake, `recv`+feed+decode (**24 mallocs** @8 results), gen check, `apply_results` | decode/parse **0.93 µs** codec-only; `apply_results` **0.011 ms** | [M] |
| 11 | if height changed: `set_size`+commit → `configure` → ack + redraw (buffer recreates, F8) | resize-to-configured **15.4 ms** for 0→8 rows (incl. compositor RT + redraw) | [M] |
| 12 | final `render_draw` + `wl_surface_commit` | **0.46–2.5 ms** typical (§5) | [M] |

**Totals (keystroke → results painted):**

| Catalogue | Typical typed query | Daemon E2E median (sequential, incl. F2 ticks) | Engine-only median |
|---|---|---|---|
| 6 (small) | any | 0.17–0.25 ms median **but p95 20.6 ms** (bimodal F2) | 0.03 ms |
| 1,000 synthetic | absent / `fire` | — | 0.43 / 0.56 ms |
| 10,000 real tree | `firefox`, `f`, calc, absent | **20.7 / 41.0 / 20.8 / 20.7 ms** | 4.7 / 6.9 / 3.4 / 3.7 ms |
| 15,995 real DB copy | `firefox` / `f` / `notes` / `2+2` | **20.8 / 41.1 / 41.0 / 20.7 ms** | ≈5.6 / ≈11 / ≈9 / ≈5.4 ms [I] |
| 100,000 real tree | `firefox` / `f` / calc / absent | **61.6 / 307 / 61.7 / 61.3 ms** | 45.9 / 68.1* / 34.3 / 33.7 ms (*37% match; all-match = 307 E2E) |

GUI-probe typing (10k daemon, per-char averages): `firefox` wait-to-applied
avg **26.7 ms**, `file-001` **41.7 ms**, `2+2` **21.5 ms**, `zxqw` **20.9 ms**
— i.e. 1–2 daemon ticks + scan. Calculator results are synthesized **after**
the full candidate scan (`engine.c:440`), so `2+2` costs a full scan
(34.3 ms @100k engine) despite its own parse being ~0.15–0.5 µs. [M/C]

Rapid typing: 1,000 submits = **0.19–0.22 ms total** (0.2 µs each); the
worker's depth-1 pending slot coalesces to the final generation in one
scan (0.78 ms @1k … 51 ms @100k total-to-final) [M]. Mid-scan supersede:
cancel checked every 256 candidates (`engine.c:428`); superseding a
just-started `f` scan at 100k and waiting for the absent query took
**37.0 ms** ≈ one full absent scan [M]. The GUI repaints the input row on
*every* keystroke regardless (stage 4) and drops stale generations in both
daemon and client [C].

## 3. IPC (codec + socket) [M]

| Action | Time |
|---|---|
| Build QUERY frame (small) | 0.48 µs/call |
| Build RESULTS frame, 8 entries (597 B) | 4.85 µs/call |
| Receiver feed+next+parse RESULTS ×8 | 0.93 µs/call |
| Same, fed in 16-byte fragments | 2.09 µs/call |
| Daemon busy-poll `service_query`→encoded RESULTS body (no socket): `fire` @9k | median **7.9 ms** (3.1–3.7 ms for calc/web/absent; `''` 0.13 ms; early reps show ≈26 ms reload-collision outliers) |
| `service_poll_results` idle (incl. F5 get_status) | **75.9 µs/call** |
| `service_status()` | **73.2 µs/call** |
| Client connect + HELLO_ACK (warm daemon) | **0.58 ms** median (min 0.40, max 1.19) |
| Per RESULTS frame allocations | daemon: cache 24 `strdup` + 2 writer buffers + 1 body copy + receiver frame copy; client: 24 string mallocs + array calloc. All included in §2 stages; codec CPU itself is µs-scale [M/C] |

Frame sizes: QUERY ≈25 B (typed), RESULTS ≈0.6 KB @8 typical strings.
The `send_all` POLLOUT-retry path (100 ms polls) cannot trigger at these
sizes absent a wedged peer [C].

## 4. Search engine & matcher [M]

Matcher-only scan (`launcher_matcher_score`, shipped `bench_search`,
median of 21):

| Dataset | `f` | `fire` | `firefox` | `notes` | `src/main` | `zxqw-absent` |
|---|---|---|---|---|---|---|
| 1k | 0.23 | 0.20 | 0.15 | 0.21 | 0.13 | 0.07 |
| 10k | 2.46 | 1.94 | 1.53 | 2.20 | 1.28 | 0.72 |
| 50k | 11.6 | 9.88 | 7.90 | 10.9 | 6.84 | 3.67 |
| 100k | 23.3 | 19.6 | 15.4 | 21.9 | 13.2 | 7.34 |

Engine submit→results (probe, **daemon configuration: calculator+web on,
max_results=8**, median of 15; file-shaped candidates):

| Size | `''` | `f` | `fire` | `firefox` | absent | `2+2` | `?hello world` | 52×`a` |
|---|---|---|---|---|---|---|---|---|
| 1k | 0.037 | 0.70 | 0.56 | 0.54 | 0.43 | 0.36 | 0.36 | 0.38 |
| 10k | 0.026 | 6.90 | 5.50 | 4.73 | 3.73 | 3.41 | 3.45 | 3.40 |
| 50k | 0.029 | 53.6† | 27.0 | 23.2 | 18.9 | 18.1 | 17.6 | 16.7 |
| 100k | 0.029 | 68.1 | 54.8 | 45.9 | **33.7** | 34.3 | 35.7 | 33.2 |

† 50k `f` median spiked this run (p95 113 ms; 34.4 ms in first audit) —
load transient during that query set; all other 50k queries match the
first audit within ~10%.

Engine ≈2.5–4.5× the matcher-only scan (extra field evaluations with
strcmp dedup, `basename_start` strlen+scan per candidate, tier/prefix
checks, usage score per match, topk). Scaling is linear; per-candidate
absent cost ≈0.34 µs @100k. Long absent queries (200/1,000 chars via
daemon E2E) cost the same as short absent queries — fzy fails fast
without a subsequence prefix [M].

| Engine action | @1k | @10k | @50k | @100k |
|---|---|---|---|---|
| Register collection | 0.46 ms | 5.8 ms | 65 ms | 50 ms |
| Submit only | 0.2 µs | 0.2 µs | 0.2 µs | 0.2 µs |
| `try_results` idle | ~0.13 µs/call (7.8–8.0M/s) | | | |
| Clear candidates (free all) | 0.12 ms | 0.80 ms | 4.6 ms | 8.9 ms |
| Destroy engine | 0.09 ms | 0.30 ms | 0.98 ms | 1.6 ms |
| Usage score, `use_count=0` (daemon registrations always 0) | 0.037 µs/call | | | |
| Usage score, `use_count=7` (pow path; never taken by daemon-registered candidates) | 0.30 µs/call | | | |

## 5. GUI rendering [M]

All draws are full-surface repaints (cairo `paint` + container + input +
≤8 rows, `damage_buffer` = whole buffer). Scale 1, 600 px wide (labwc
headless; scale-2 multiplies pixel-fill ≈4× [I]):

| Scene | `render_draw` median |
|---|---|
| Empty query (placeholder), 600×52 | **0.46 ms** |
| 8 short rows, 600×468 | **2.52 ms** (p95 5.3 ms under load) |
| 8 rows, 300-char title+subtitle (ellipsised) | **48.6 ms** (F7) |
| Query len 20 / 100 / 500 (0 results) | 1.45 / 2.48 / **14.0 ms** (F7; 9.4 ms previous run) |
| `move_selection` + full repaint | 2.55 ms |

Buffer management: double-buffered `wl_shm`, 600×468×4 B ≈1.12 MB/slot at
scale 1. Buffers are **recreated (×2 slots)** on every size change (F8);
when both are busy `render_draw` defers via `dirty` (the same flag F1
abuses on release). No frame callbacks; commit pacing is entirely
compositor-release-driven.

## 6. Every GUI input action

Function costs exclude the repaint (§5) unless stated; every
state-changing action ends in exactly one full `render_draw` in the loop
(plus a possible resize-configure redraw, §2 stage 11).

| Action | Work | Cost | Label |
|---|---|---|---|
| Type printable char | xkb 0.81 µs + insert splice O(len) + QUERY send ≈30 µs + repaint | results when daemon answers (§2 totals) | [M] |
| Backspace / Delete | `memmove` O(query len); **no-op at boundary: no IPC, no repaint** | <1 µs edit at typed lengths; E2E backspace→results 22.0 ms @10k (F2-bound) | [M/C] |
| Left / Right | cursor ±1 codepoint; **no IPC** | 0.016 µs/pair measured (O(1)+boundary scan) + repaint | [M] |
| Home / End | cursor to edge; no IPC | included above + repaint | [M] |
| Ctrl+A (select all) | set sel range; no IPC | <0.1 µs + repaint (selection rect adds 2 `text_width` measures) | [M/C] |
| Type over selection | delete range + insert (single QUERY) | as printable | [M] |
| ↑ / ↓ (selection) | wrap-around index + scroll adjust; no IPC | 0.007 µs/call loop (O(1); treat as <0.1 µs) + full repaint 2.5 ms | [M] |
| Enter (valid, latest gen) | ACTIVATE encode+send; `awaiting_ack` latch | send ≈30 µs; ACK round-trip: calc **1.2 ms** E2E in probe (incl. 0.5 ms poll granularity); spawn types §7 | [M] |
| Enter (no results / stale gen / awaiting ACK) | early return, no IPC | O(1) | [C] |
| Activation error reply | log to stderr, **UI stays open** | daemon-side §7 error path µs–ms | [M] |
| Escape | set done; loop exits after current iteration; teardown §1.4 | not directly timed (no key injection) [C] | [C] |
| Ctrl+C (copy query/selection) | malloc copy + `wl_data_source` create + 3 offers + `set_selection` | **3.8 µs** request; bytes written later when a receiver asks (compositor-driven `write()`) | [M/C] |
| Ctrl+V (paste) | `pipe()` + `offer_receive`; source writes → 1 KiB chunk reads → sanitize→spaces/drop-controls O(bytes) → **one** insert = one QUERY | request ≈ clipboard-copy scale (µs); **data-path E2E not measurable in headless bed** (no selection source); sanitize+insert components µs/KB [I] | [I/C] |
| Other Ctrl/Alt chords | ignored (no text, no IPC) | O(1) | [C] |
| Key auto-repeat | synthesized at compositor `repeat_info` (defaults: delay 600 ms, rate 25/s → 40 ms); Esc/Enter repeats suppressed; each repeat = full keystroke pipeline | per-repeat = printable/backspace row above | [C/M components] |
| Mouse motion (hover row change) | `hover_row` arithmetic; repaint only if row changed | <1 µs + repaint when changed | [C/M] |
| Mouse left-click on row | hover + activate-selected (§7) | ACTIVATE path | [C] |
| Mouse wheel | **ignored** (`pointer_axis` no-op) | 0 | [C] |
| Focus loss (`wl_keyboard.leave`) | close (if configured) | teardown §1.4 | [C] |
| Compositor closes surface (`closed`) | close | teardown §1.4 | [C] |
| Output removed | destroy+recreate surface on another output | not timed (single-output machines unaffected) | [C] |
| Output scale change | `dirty` → redraw with ×scale² buffers (slot recreates) | redraw §5 ×pixel factor [I] | [C/I] |
| Results arrive (any query) | decode (§3) + `apply_results` 0.011 ms + possible resize (F8) + repaint | §2 stage 10–12 | [M] |
| `PING`/STATUS exchange | **never sent by the GUI** (dead path, F5) | daemon status cost 73 µs if used | [C/M] |

## 7. Activation dispatch (Enter/click → launched) [M]

Daemon acts on its cached last RESULTS (generation must match; stale →
ERROR in 0.001 ms direct / 0.2–6.3 ms E2E samples). Times are spawn-return
only — the daemon never waits for the child, and the ACK (→ GUI close)
returns as soon as `posix_spawn*` succeeds.

| Target | Path | Median |
|---|---|---|
| Calculator | `strdup` of formatted value; ACK payload; GUI offers selection + prints value + closes | **0.11 µs** direct · 0.11–0.26 ms E2E |
| Application (`/bin/true` entry) | linear scan of apps hashing each desktop-id (49 apps), TryExec re-check (PATH `access()` walk), field-expand argv, `posix_spawn(p)` | **1.01 ms** (50 reps, direct) |
| File/directory | `posix_spawnp("xdg-open", path)` (stub script) | **2.2–3.5 ms** E2E median |
| Web (Google) | build URL (0.5 µs @20 chars) + find `helium.desktop` (1.3 µs miss / 0.09 µs early hit) + launch stub | **1.1–2.9 ms** E2E (stub is a shell script) |
| Web fallback if no Helium entry | failed `posix_spawnp("helium-browser")` then `("helium")` — two PATH searches | not isolated; each failed spawnp ≈0.2–1 ms [I] |
| Stale/unknown | bounds+gen checks | 0.001 ms direct |

Note for files: the ACK only proves `xdg-open` *spawned*; `xdg-open`
itself is a shell script whose own startup/detection time happens after
the GUI has already closed, entirely off the launcher's clock. [C]

## 8. Indexing, database, watcher (daemon background) [M]

| Action | Time |
|---|---|
| Scan tree10k (10,101 entries, daemon config = 1 worker) | **65 ms** median (~155k entries/s) |
| Same, 4 workers (not used by daemon) | 46 ms (~217k entries/s); shipped `bench_index`: 55 ms |
| Scan @100k (in daemon fresh-start aggregate) | ≈0.7 s [I] from linear scaling; total exec→searchable 3.9 s incl. upsert/delete/reload |
| Upsert scanned entries | §1.3 table (100k single-txn **3.8 s**) |
| `delete_stale` after scan | list-all (strdup/row) + merge + batched delete — inside the 3.9 s aggregate; list component = snapshot cost 323 ms @100k [I] |
| Watcher register-tree | per-dir `inotify_add_watch` + ignore parsing on coordinator thread, before scan; watches ramp during 100k startup STATUS samples; aggregate hidden in startup [I] |
| Watcher idle loop | `poll(50 ms)` on inotify fd — wakes **immediately** on events (not quantized to 50 ms); ~20 timeout wakeups/s when idle [C] |
| File create → watcher applies (DB) → generation bump | coordinator wakes on event; apply in 1 txn; `COUNT(*)` refresh 0.03–1.5 ms |
| File create → searchable (E2E, client connected) | **89 ms @10k / 407 ms @100k** — dominated by F3 full reload in serve loop |
| Overflow (>16,384 queued events) | reconciliation rescan (full scan+upsert+delete-stale+watches rebuild) — exercised by shipped tests; seconds-scale at 100k [C/I] |

## 9. Applications, calculator, web (micro-costs) [M]

| Action | Time |
|---|---|
| App discovery, real XDG (49 records kept) | **9.3 ms** (parse + filter + TryExec `access()` per entry) |
| Register 49 apps into engine | 0.11 ms |
| `applications_find` miss / early hit (49) | 1.29 / 0.09 µs |
| Calculator `parse_query`: `42` (reject) / `2+2` / complex / div-by-zero | 0.013 / 0.15 / 0.68–1.17 / 0.14 µs |
| Calculator 200-term expression (399 ch) | 13.2 µs |
| Calculator format `%.15g` | 1.54 µs |
| URL build len 20 / 200 / 2,000 | 0.50 / 3.3 / 29.6 µs |
| `is_explicit_query` (`?`) | 0.006 µs |

## 10. Idle behaviour & memory [M]

Daemon (3 threads always: main/serve, engine worker, index coordinator):

| State | CPU | Main-thread wakeups |
|---|---|---|
| Connected client, idle | **1.0–1.4% of one core** (0.050–0.070 s per 5 s across scenarios) | ≈49/s (20 ms loop, F5) |
| No client | **0.000–0.010 s per 5 s (≤0.2%)** | 5/s (200 ms accept poll) |
| + coordinator watcher poll | included above (20/s timeouts, ~no CPU) | — |

GUI (1 thread; poll timeout 50 ms → ≤20 wakeups/s idle):
**0%/s in non-spinning launches; 40–55% of a core when F1 fires**
(this run: niri 2 of 3 launches spun at ≈46%, 1 idle; labwc 5/5 ≈55%).
Disconnected GUI (no daemon socket, 200 ms retries) showed the same spin
rates — F1 is independent of IPC.

Memory:

| Process / state | RSS |
|---|---|
| `launcherd`, 6 candidates | 4.5 MB (HWM 4.5 MB) |
| `launcherd`, 10,104 candidates | 12.0 MB |
| `launcherd`, user's real DB copy (15,995 cand.) | 12.7 MB (HWM 14.0 MB) |
| `launcherd`, 100,503 candidates | 57.2 MB (HWM 61.1 MB after watcher reload) |
| `launcher` GUI, ≤8 results, scale 1 | ≈10.8–11.1 MB (incl. 2×1.12 MB buffers, fontconfig cache) |

Daemon memory per candidate ≈0.5 KB at 100k (path stored as text +
subtitle + basename in one malloc block, plus `stored_candidate` array
entry, plus allocator retention from snapshot/reload transients, which
is why HWM > RSS after reloads).

## 11. Recommendations (priority order)

1. **F1**: don't set `dirty` unconditionally in `buffer_release` — only
   when a draw was requested while no buffer was free. Add a
   `wl_surface.frame` callback gate if pacing is ever needed. This is
   worth ~0.4 core on affected launches.
2. **F2**: wake the serve loop on engine publish (self-pipe/eventfd
   registered in the same `poll()`, or submit-side condvar + timeout 0
   semantics). Removes the uniform 0–20 ms quantization that dominates
   keystroke latency below ~50k candidates.
3. **F3/F6**: incremental candidate updates (apply DB delta since last
   generation) instead of snapshot+clear+register-all; at minimum move
   the reload off the serve loop, coalesce bursts, don't snapshot before
   the clear that can fail, and skip the refresh-scan when a warm DB is
   already validated.
4. **F5**: cache `schema_version`/RSS/DB-bytes in `get_status` (update at
   ≤1 Hz or on generation change); the 20 ms loop should cost ~1 µs.
5. **F4**: for all-match queries, dedup-compare only until the candidate
   provably can't enter top-8, or dedup by candidate-id hash set instead
   of 8×3 string compares per match.
6. **F7**: ellipsise by binary search over codepoints; measure substrings
   without malloc (reused buffer / scratch copy made once per text).
7. **F9**: bind the daemon socket before `service_create` (serve empty
   results until candidates load) to cut cold-start quantization; or
   retry-connect on a shorter backoff (e.g. 10 ms → 200 ms ramp).
8. **F8**: keep buffers at max height (8 rows) and only resize on
   scale/output change; or recreate only the free slot per resize.

## Appendix: reproducibility, limitations, changes since previous audit

- Re-run shipped baselines: `make bench` (matcher/engine/scanner numbers
  in §4/§8 reproduce within load variance).
- Probes live outside the repo (`/tmp/opencode/audit/{probe.c,ui_probe.c,e2e.py,gui_e2e.py}`,
  recreated verbatim after the reboot wiped `/tmp`; one harness change:
  warm-100k client timeout 2 s→60 s, see F6) and link the shipped release
  objects; audit instances used throwaway DBs/sockets/roots and stub
  `xdg-open`/Helium binaries. The user's real DB file was only copied
  read-only; no daemon was left running by the audit and no source files
  were modified (`git status` clean except this file).
- Not measured directly (labelled [I]/[C] above): compositor key-event
  delivery latency; paste data-path E2E (no selection source in the
  headless bed); scale-2 render costs; output-removal teardown timing;
  shutdown during an in-flight initial scan; watcher register-tree
  isolated cost; failed-Helium-spawn fallback cost; `delete_stale`
  isolated cost at 100k. GUI idle on niri is launch-race dependent (F1) —
  single-launch samples will not reliably reproduce either value.
- **Changes since the previous audit (same code, `391d3e8`):** all
  findings reproduced. Quantified deltas: F1 spun in 2/3 niri launches
  this run (1/3 previously); F6 now measured at p95 ≈1.0 s / max ≈2.9 s
  for early keystrokes @100k warm (previously only a harness timeout);
  warm-100k socket-ready 486–544 ms (was 507 ms); watcher visibility
  89 ms @10k (was 133 ms), 407 ms @100k (was 367 ms); resize-to-configured
  15.4 ms (was 19.6 ms); 500-char query render 14.0 ms (was 9.4 ms);
  service destroy 5.7 ms (was 43 ms — poll-phase luck); daemon
  connected-idle 1.0–1.4% (was 1.2%). Environment differed (fresh boot,
  no browser load; loadavg still decaying during early runs) — absolute
  values ±20% run-to-run on individual samples, medians stable.
