# Schnell architecture

This document describes how Schnell is built, module by module. For
installation and usage, see the [README](../README.md).

## Overview

```text
  schnell (Wayland client)                       schnelld (daemon)
  src/client/, src/ui/                           src/daemon/
  ┌────────────────────────┐   Unix socket      ┌───────────────────────────────┐
  │ wayland · keyboard     │◄── IPC protocol 1 ►│ service: wiring + activation  │
  │ input · cairo render   │                    │ search engine (worker thread) │
  └────────────────────────┘                    │ application catalogue         │
                                                │ index system                  │
                                                │  ├ scanner  (traversal)       │
                                                │  ├ database (SQLite)          │
                                                │  └ watcher  (inotify)         │
                                                └───────────────────────────────┘
```

**Naming note:** the product is Schnell, but internal headers
(`include/launcher/`), constants, environment variables (`LAUNCHER_*`) and
`tools/launcher_cli.c` use the `launcher` prefix.

## Layout

```text
include/launcher/   public headers (config.h constants; common/memory/array/
                    strbuf/string_util/logging/time_util for src/common/;
                    matcher.h for the fzy-backed matcher)
src/common/         foundational utilities (memory.c, array.c, strbuf.c,
                    string_util.c, logging.c, time_util.c), the shared
                    IPC framing codec (ipc_frame.c), and window_state.c
                    (persisted window position + drag arithmetic)
src/search/         matcher_fzy.c (fzy wrapper), engine.c (async worker,
                    generation/cancellation, top-K), ranking.c (weights,
                    bounded usage score)
src/indexer/        scanner.c (traversal, parallel workers, async job),
                    ignore.c (.gitignore/.ignore rules), database.c
                    (SQLite storage), watcher.c (inotify updates),
                    index_system.c (coordinated lifecycle),
                    recent_history.c (MRU store, own SQLite file)
src/applications/   desktop_entry.c (spec parser), discovery.c (XDG
                    precedence/filtering), application_index.c (records,
                    engine registration), launch.c (field expansion +
                    posix_spawn)
src/calculator/     lexer.c, parser.c (bounded recursive descent),
                    format.c (%.15g result formatting)
src/web/            google_url.c (percent-encoded URL building,
                    explicit-`?` detection, xdg-open spawning)
src/dictionary/     dictionary.c ("dict " prefix detection, one
                    bounded sdcv subprocess lookup, JSON/plain
                    output parsing)
src/daemon/         schnelld: main.c (entry/options), service.c
                    (index+apps+engine wiring, activation dispatch),
                    ipc_server.c (socket accept/serve loop)
src/client/         GUI entry point (main.c), the non-blocking IPC
                    client (ipc_client.c) and the single-instance
                    guard (instance.c)
src/ui/             Wayland UI: wayland.c (globals/outputs/main poll loop),
                    layer_shell.c (overlay surface), keyboard.c (xkb,
                    repeat, clipboard), input.c (query editing/selection),
                    render.c (cairo/FreeType)
tools/              launcher_cli.c (the `schnell-cli` harness)
protocols/          vendored wlr-layer-shell-unstable-v1.xml (generated
                    code lands in the build dir)
vendor/fzy/         vendored fzy scoring code (MIT)
tests/              unit tests, run via `make test`
assets/             static assets
packaging/systemd/  schnelld.service user-service file
```

Directories carry a `.gitkeep` until the milestone that implements them
lands real code.

## Search

### Fuzzy matcher (`src/search/matcher_fzy.c`)

`launcher/matcher.h` wraps the vendored [fzy](https://github.com/jhawthorn/fzy)
scoring code (`vendor/fzy/`, MIT):

- `launcher_matcher_has_match()`: allocation-free, ASCII case-insensitive
  subsequence test (substring and scattered matches, one-character queries included).
- `launcher_matcher_score()`: fzy score; allocation-free, safe to run over a
  whole catalogue per query (no per-candidate allocation).
- `launcher_matcher_score_with_positions()`: score plus matched byte
  positions for highlighting; intended only for shortlisted results.

Empty queries match everything with score 0. Candidates over 1024 bytes still
match at the lowest score (upstream limit).

### Asynchronous search engine (`src/search/engine.c`)

`launcher/search.h` implements the live-search core. Providers register
candidate collections (copied once at registration). The caller submits a new
query on every keystroke and polls or waits for results: no Enter, and
searching never blocks the caller.

- A single long-lived worker thread scans candidates (no thread per keystroke).
- The pending slot has depth one; newer queries supersede unstarted ones.
- Running scans cancel cooperatively when their generation goes stale.
- Results publish only if still latest, so stale results can never overwrite newer ones.
- Steady-state submit/scan/collect allocate nothing (reused buffers; published
  results are copied into the caller's array).
- Empty queries publish an empty result list.

Covered by `tests/test_search.c`, including rapid-fire superseding over
100,000 candidates.

### Unified ranking (`src/search/ranking.c`)

Applications, files/directories, calculator and web candidates share one result
list (`launcher/result.h`: id, type, text/title/subtitle, fzy score, tier,
relevance/usage scores, generation). Ordering is deterministic:

1. Web results always follow local ones.
2. Tier: exact > prefix > subsequence, taken over the best of
   title/basename/full text, so name matches beat path-only matches.
3. Relevance: capped fzy quality plus prefix/name/type bonuses from
   `launcher_ranking_weights` (internally configurable; defaults in `config.h`).
4. Usage score: recency decay plus diminishing frequency, capped at
   `LAUNCHER_RANK_MAX_USAGE_BOOST`. It can only break near-ties and never crosses a tier.
5. Raw fzy score, then registration sequence.

Duplicates (same type and case-insensitive text/title/subtitle) collapse to the
best-ranked copy. Calculator results get the largest type bonus within their
tier; turning all type bonuses off makes registration order decide instead.
The bounded top-K size is set via `launcher_search_create(max_results)`.
Covered by `tests/test_ranking.c`.

### Calculator (`src/calculator/`)

`launcher/calculator.h` is a lexer plus recursive-descent parser (`lexer.c`,
`parser.c`, `format.c`) supporting `+ - * / %`, parentheses, right-associative
`^`, unary +/-, and decimal and exponent numbers parsed manually (locale-free
`.`), with `fmod` modulo.

- Recursion depth is bounded (64) and every operation is finite-checked.
- Division/modulo by zero and malformed input are reported errors. There is
  never an `eval` and never a shell.
- `launcher_calculator_parse_query()` recognises only complete expressions
  containing an operator or parenthesis, so plain numbers and text fall through
  to normal search.
- Results format with `%.15g` (no trailing zeros, `-0` becomes `0`).
- `launcher_search_set_calculator_enabled` makes the engine synthesise a
  CALCULATOR result (title = formatted value) on every keystroke.

Covered by `tests/test_calculator.c`.

### Google fallback (`src/web/google_url.c`)

`launcher/web.h` builds `https://www.google.com/search?q=…` URLs locally with
strict percent-encoding (everything outside `A-Za-z0-9-_.~` becomes `%XX`,
UTF-8 byte-wise). There are no network requests and no suggestions while typing.

- `launcher_search_set_web_fallback_enabled` synthesises a WEB result
  (`Search Google for "…"`) only when no local exact/prefix-tier match exists.
- It always ranks after local results, with a reserved top-K slot so a full list
  of weak matches can't crowd it out.
- A leading `?` forces the web result to the front for the stripped term (local
  results still search the stripped term below it).
- `launcher_web_open_url` opens the system browser via `xdg-open`
  (`posix_spawnp`, argv only, http(s)-validated). It is used for Google
  activation by both the CLI harness and the daemon.

Covered by `tests/test_web.c`.

### Inline dictionary (`src/dictionary/`)

`launcher/dictionary.h` powers `dict <word>` queries: optional leading
spaces, case-insensitive `dict` plus whitespace, then the term (which may
be a phrase). With dictionary results enabled
(`launcher_search_set_dictionary_enabled`), the engine searches locals for
the stripped term, suppresses calculator/web synthesis, and forces one
DICTIONARY result to the front whose subtitle is the first definition —
or an explanatory line when `sdcv` or the entry is unavailable.

- Exactly one short-lived subprocess per lookup, on the search worker:
  `sdcv -n -e -j --utf8-output -- <term>` (`posix_spawnp`, argv only,
  term as a single entry after `--`, stdout on a pipe capped at 64 KiB,
  stderr to `/dev/null`). No shell, no network, and normal queries never
  spawn anything.
- The pipe is polled in 10 ms slices checking the engine generation and
  a 2 s deadline; a stale or timed-out lookup kills and reaps the child.
  A one-entry term→subtitle cache avoids respawning for identical
  re-queries (catalogue refreshes, backspace-and-retype).
- Output parsing takes the first definition from sdcv's JSON form
  (`-j`), with a plain-text fallback for older sdcv; definitions are
  whitespace-collapsed to one line and capped at 1024 bytes. An empty
  JSON array is "not found" even though sdcv exits nonzero.
- Activation copies the definition through the same ACK/clipboard path
  as the calculator; status-only rows (no `sdcv`, no entry, timeout)
  error with the UI staying open.

Covered by `tests/test_dictionary.c` (prefix rules, parser fixtures,
fake-`sdcv` argv/timeout/stale-kill/missing-binary checks, engine
integration) and the dictionary cases in `tests/test_ipc.c`.

## Indexing

### Filesystem scanner (`src/indexer/scanner.c`)

`launcher/indexer.h` scans configured roots with metadata-only traversal
(`openat`/`fstatat`/`readdir`). Indexed file contents are never read; only
`.gitignore`/`.ignore` control files are. Results are path-sorted entries
(kind, hidden flag, size, mtime, device/inode).

Policies:

- Hidden entries are included unless disabled.
- Noisy directories (`.git`, `.cache`, `node_modules`, `build`, …) are excluded by default.
- Configured exclude patterns (basename or root-relative) win over ignore-file negations.
- `.gitignore`/`.ignore` support negation, directory-only and anchored patterns,
  and `*`/`?`/`[...]`/`**`. Deeper files win, and `.ignore` applies after
  `.gitignore` at the same depth.
- Directory symlinks are indexed but not followed unless `follow_symlinked_dirs`
  is set, with ancestor-loop detection either way.
- Permission and disappearing-entry errors are counted in stats and are never fatal.

Scanning runs 1–64 parallel directory workers over a shared task queue and
reports progress by callback. `launcher_indexer_*` wraps it in one background
thread with polling and cancellation so the UI never blocks.
Covered by `tests/test_indexer.c` (temporary trees).

### Persistent index database (`src/indexer/database.c`)

`launcher/database.h` is the only SQLite-facing module; search logic never sees SQL.

- **Schema v1** (`PRAGMA user_version`): `files(id, path UNIQUE, basename,
  parent_path, extension, kind, size_bytes, mtime_ns, device_id, inode_number,
  indexed_at)` with indexes on basename/parent/kind.
- **Transactions:** all operations use prepared statements inside batched
  transactions (`BEGIN IMMEDIATE … COMMIT`, rollback on any failure,
  pre-validated batches are atomic), with WAL, `synchronous=NORMAL` and an internal mutex.
- **Open:** creates or migrates to v1 and refuses newer versions untouched.
- **Corruption:** renames the bad file to `<path>.corrupt` and starts fresh
  (flagged via `launcher_database_recovered_corruption()`). The index is
  rebuildable cache data.
- **Upserts:** scanner results go in via `launcher_database_upsert_entries()`
  (deriving parent/extension), with path-ordered listing and `integrity_check` support.

Call it from the indexing worker, never the UI thread.
Covered by `tests/test_database.c`, including close/reopen persistence and
garbage-corruption recovery.

### Incremental updates (`src/indexer/watcher.c`)

`launcher/watcher.h` watches indexed directories with inotify and applies events
to SQLite in batches, so ordinary changes never rebuild the index.

- Events are drained and coalesced (last action per path wins, rename pairs
  matched by cookie).
- Renames move the row/subtree in one transaction and rewrite watch paths.
- Directory deletions remove the subtree.
- Created or moved-in directories are indexed recursively and watch-registered
  (closing the populate race).
- The scanner's hidden/ignore/exclude policy applies, and the database's own
  files are never indexed.
- `IN_Q_OVERFLOW` triggers a reconciliation rescan (upsert what exists, delete
  what vanished, rebuild watches), also available explicitly.

Drive it synchronously via `launcher_watcher_poll()` from the indexer worker, or
with `launcher_watcher_start()` (one event-loop thread, graceful stop).
Covered by `tests/test_watcher.c` over temporary trees, including a >16k-event
overflow churn and a live search-engine-from-database check.

### Index system (`src/indexer/index_system.c`)

`launcher/index_system.h` coordinates scanner, database and watcher behind one
lifecycle, so Schnell never waits for a complete scan.

- `init()` opens the DB and publishes the restored snapshot immediately (usable
  before any scan).
- `start()` runs one coordinator thread that registers watches, rescans in the
  background (upserting missing entries, deleting stale rows unless a root
  failed), drains queued events, then loops on watcher polls, republishing the
  snapshot after each batch.
- `stop()`/`destroy()` shut down gracefully (an in-flight scan finishes first).
- Status reporting covers state, scan stats/duration and entries/sec, watch
  count, schema/recovery flags, live process RSS/CPU, and database file sizes.

Covered by `tests/test_index_system.c`, including restart persistence and
searchable incremental changes.

## Applications (`src/applications/`)

`launcher/applications.h` discovers applications from XDG data dirs
(`<dir>/applications`; highest precedence wins by desktop ID) and parses desktop
entries with a proper spec parser: groups, localized keys with locale fallback,
escapes, lists and quoted `Exec` tokenisation.

- **Filtering:** Hidden/NoDisplay, OnlyShowIn/NotShowIn (against
  `XDG_CURRENT_DESKTOP`), and TryExec availability.
- **Records** hold name, generic name, comment, icon, keywords, categories,
  parsed Exec argv and desktop actions.
- **Aliases:** configured aliases (by desktop ID or app name) become searchable
  terms on their target.
- **Search registration:** available apps register into the engine as
  APPLICATION candidates. The searchable corpus is aliases, name, generic name,
  comment, keywords, executable and desktop ID. Refresh works via rediscover
  plus `launcher_search_clear_candidates`.
- **Launching** expands field codes (`%f %F %u %U %i %c %k %%`, deprecated codes
  removed) and uses `posix_spawn`/`posix_spawnp`, never a shell.
  `Terminal=true` entries require an explicit terminal prefix in the launch options.

Covered by `tests/test_applications.c` over temporary XDG trees (precedence and
duplicates, filtering, localisation, quoting, aliases, per-character search,
launching including actions and terminal gating).

## Daemon and IPC

### `schnelld` (`src/daemon/`)

`schnelld` is the long-lived per-user service. It owns the index system,
application catalogue and search engine (calculator and Google fallback enabled,
8 results). It registers candidates and reloads them whenever the index snapshot
generation changes (the same pattern as the CLI harness), and serves **one UI
client at a time** over a local Unix socket: accept, serve until disconnect,
then accept the next.

Activation is dispatched **on the daemon** against its own cached last-results:

| Result type | Action |
| --- | --- |
| Application | `launcher_application_launch` |
| File / directory | `posix_spawnp xdg-open` (argv only) |
| Calculator | ACK carrying the exact formatted value, for the UI to copy |
| Web | `launcher_web_open_url` (`xdg-open`, argv only, http(s)-validated) |
| Dictionary | ACK carrying the definition (subtitle), for the UI to copy; status-only rows error |

Stale or unknown activations get an ERROR reply. The URL is never part of a
shell string, and nothing is opened while typing.

Recent activity (`launcher/recent_history.h`, `src/indexer/recent_history.c`)
is daemon-side and deliberately outside the search engine: successful NORMAL
activations of applications/files/directories (plus successful secondary
*application* launches; secondary file activation opens the containing folder,
not the file) upsert `(kind, key=desktop-id|path)` into a small separate
SQLite store (`<db>.recent`, pruned to 50, corrupt files backed up and
recreated — the file-index schema is untouched) and move the entry to the
front of an in-memory MRU mirror loaded at startup. An exact empty query
bypasses the engine in `poll_results` and serves up to 8 recents through the
normal RESULTS cache/encoding (so ACTIVATE and stale-generation checks work
unchanged), resolving entries live (apps by desktop id, files by index
lookup; gone entries are skipped). Non-empty queries, ranking, and the IPC
wire format are untouched.

### Wire protocol (`launcher/ipc.h`, `src/common/ipc_frame.c`, `src/client/ipc_client.c`)

`launcher/ipc.h` documents the exact frame layout. The protocol is:

- **Length-prefixed and versioned** (protocol 1).
- **Hard-bounded:** 256 KiB frames, 4 KiB queries, 32 results, 16 KiB strings.
- **Generation-aware:** client query generations are echoed in
  RESULTS/ACK/ERROR; the daemon maps client generations to engine generations,
  so superseded queries never produce results.
- **Local-only:** the socket file is created with mode 0700.

| Message | Direction | Purpose |
| --- | --- | --- |
| HELLO / HELLO_ACK | client ↔ daemon | Version handshake |
| QUERY | client → daemon | Current query text and generation |
| RESULTS | daemon → client | Type, candidate id, display-ready title/subtitle, action text |
| ACTIVATE → ACK / ERROR | client → daemon → client | Activate a result (incl. Alt+Space alternate activation via the v1 action extension byte) |
| PING → STATUS | client → daemon → client | Liveness and status |

Covered by `tests/test_ipc.c`: a fake `xdg-open` capture script on `PATH`,
socket-permission and malformed-frame checks, stale-generation rejection, and
empty-`PATH` activation failure.

## Wayland UI (`schnell`, `src/client/`, `src/ui/`)

`schnell` is a short-lived native Wayland client (C17) using wayland-client,
`zwlr-layer-shell-unstable-v1` on the **overlay** layer (so it stays above
fullscreen windows on niri), xkbcommon, Cairo over double-buffered `wl_shm`, and
FreeType + fontconfig via cairo-ft for a single fixed `sans` font.

It is single-instance (`src/client/instance.c`): before creating any surface
it takes an exclusive `flock` on `<daemon-socket>.ui.lock` and binds a wakeup
datagram socket at `<daemon-socket>.ui`. A second invocation finds the lock
held, sends one wake datagram, and exits without a window (instead of stacking
a surface that would queue on the daemon's backlog); the running instance
drains the datagram in its poll loop and recreates its layer surface so the
compositor re-grants it exclusive keyboard focus, query state untouched. The
lock releases on exit or death, so a crashed instance never blocks the next
launch; if the guard itself is unavailable the UI fails open and launches
normally.

### Layout

The whole interface is one compact rectangle (~600 logical px, clamped to the
output; height grows with results up to 8 visible rows, then scrolls):

- A 12px drag strip on top (three grip dots; press-and-move drags the window).
- A text input below it (placeholder "Search applications, files, calculate…").
- Result rows underneath: a title plus a secondary line (generic name/comment
  for apps, parent path for files, the expression for the calculator, the Google
  prompt for web). The selected row is highlighted.
- No icons, no settings and no decoration.

### Input handling

- Printable characters update the query and results **immediately**: one IPC
  QUERY per keystroke, never Enter-to-search, never debounced. Results for
  obsolete generations are dropped in both daemon and UI.
- Backspace/Delete edit immediately. Up/Down move the selection (wrapping,
  following the scroll window; the first result is auto-selected). Enter
  activates and Escape closes. Alt+Space sends the alternate activation
  (`LAUNCHER_ACTIVATION_SECONDARY`): the daemon dispatches it by type —
  applications launch, then the daemon polls `niri msg -j windows` for the
  new window (spawned pid, then app_id), moves it to the workspace below
  (`focus-window --id`, `move-window-to-workspace-down`), and verifies/
  corrects the view by explicit `focus-workspace` index for a few polls
  (pipe-EOF completion; this absorbs startup-window recreation in apps like
  PPSSPP without a fixed stability wait. Focusing below *before* launching
  was tried first and proved racy for slow-mapping apps, whose windows
  appear after the UI closes and focus has fallen back; a blind trailing
  `focus-workspace-down` overshoots because the move itself already
  switches the focused workspace),
  files/directories open their containing folder via `xdg-open`, and
  calculator/web/dictionary results are rejected with an error.
- Ctrl+A selects all (the next printable replaces it). Ctrl+V pastes the Wayland
  selection (`wl_data_device` offers, `text/plain` preferred). Ctrl+C copies the
  selection or query.
- Calculator activation offers the formatted value as `text/plain;charset=utf-8`
  before closing. On niri the selection is dropped when this short-lived client
  exits (the old clipboard content returns), so the exact value is also printed
  to stderr.
- Activation failures (e.g. no browser) are reported on stderr and the UI
  **stays open** so another result can be chosen.
- Auto-repeat is synthesized from `wl_keyboard.repeat_info`.

### Event loop and surface

The event loop polls the display fd, the IPC socket fd and any clipboard-paste
pipe together, and never blocks on the daemon. The surface is centred on an
output (the first completed `wl_output`; core Wayland exposes no "focused
output", so on multi-monitor setups this is the first output). It handles
integer output scale, output removal, and resize via layer-shell configure events.

Dragging uses only the existing TOP|LEFT layer anchor: the position is the
pair of layer margins, clamped whole-window inside the output
(`launcher_window_clamp_position`). Pointer motion during a drag (started
only in the top strip, so text/row/wheel interaction is unaffected) recomputes
margins from surface-local deltas with clamp-corrected expectations
(`launcher_window_drag_offer/apply` in `src/common/window_state.c`, so the
exact arithmetic is unit-tested headlessly) and commits — no redraw, no
allocation. Positioning is absolute from the drag-begin origin
(`pos = begin_pos + (latest_local − grab_local)`, clamped): measured on
niri, surface-local pointer coords do **not** rebase when layer margins
move the surface mid-drag — they stay relative to the drag-begin origin
for the whole drag (locals fell ~77px in a capture where the applied
position fell ~480px under delta-from-grab models, which accordingly
either accelerate away from the cursor or, frame-coalesced, bunch up
waiting for `wl_surface.frame` callbacks that margin-only commits don't
fire). The absolute formula depends only on the newest coords, so it is
applied once per input dispatch batch at input rate, timing-independent;
on a compositor that does rebase locals it degrades to a bounded lag of
roughly one frame's mouse movement rather than runaway acceleration.
Release/leave flushes the newest coords synchronously.
The final position is saved on drag release (and on destroy if a drag was
interrupted) to `$LAUNCHER_UI_STATE` /
`$XDG_CONFIG_HOME/launcher/ui-state` and restored at startup; with no saved
position the centred default is unchanged, and a custom position is never
recentred by resizes/output changes, only re-clamped into the output.

## CLI test interface (`tools/launcher_cli.c`)

`schnell-cli` wires the whole core together without the GUI: the index system
(restored snapshot immediately, background scan, watching), application
discovery/registration, and the search engine with calculator and Google
fallback enabled.

- Queries update after every character (no Enter needed). Each query prints its
  generation, elapsed ms and ranked results
  (`type title - subtitle (score/relevance/tier)`) on stdout, while
  index/resource statistics (entries, watches, DB size, RSS, CPU, schema, scan
  timing) go to stderr.
- `--repeat N` adds a median/p95 timing summary for benchmarks;
  `--wait-for-scan` makes runs deterministic.
- Interactive Enter prints an `ACTION …` line (launch/open/copy/open-url);
  actual execution happens only with `--execute`.
- `make cli-test` smoke-tests all sources together.

## Foundational utilities (`src/common/`)

| Header | Contents |
| --- | --- |
| `launcher/common.h` | Error/ownership conventions followed by all utilities |
| `launcher/memory.h` | Overflow-checked `calloc`/`realloc`/`strdup` wrappers |
| `launcher/array.h` | Type-erased dynamic array (init/push/reserve/get/clear/deinit) |
| `launcher/strbuf.h` | Always-NUL-terminated growable string buffer |
| `launcher/string_util.h` | Prefix/suffix, ASCII case-insensitive eq, trim, `strndup` |
| `launcher/logging.h` | Leveled logging to a caller-owned `FILE *` (default stderr) |
| `launcher/time_util.h` | `CLOCK_MONOTONIC` timestamps for benchmarks |

**Conventions** (full text in `common.h`):

- Fallible functions return `bool` (false = failure, outputs unchanged) or NULL.
- Allocation wrappers never abort.
- The only allocations are documented growth and the `*strdup` functions.
- Deinit functions free owned memory, reset to the zero state, and are
  NULL/repeat-safe.

Every utility is covered by a test suite in `tests/` (`test_memory`,
`test_array`, `test_strbuf`, `test_string_util`, `test_logging`, `test_time`),
run via `make test`.
