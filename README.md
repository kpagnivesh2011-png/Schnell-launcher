# Schnell

**Schnell** (formerly LAUNCHER; the binaries are still named `launcher`
and `launcherd`) is a fast, minimal, keyboard-first Linux launcher
(application and file search, calculator, web fallback) that updates
results after every character typed.

**Status:** search core complete (Milestones 0–5) plus the Milestone 6
daemon/IPC and Milestone 7 minimal Wayland UI: `launcherd` owns the
index/applications/engine and serves the `launcher` Wayland client
over a versioned Unix-socket IPC protocol (`include/launcher/ipc.h`).
The UI is a single rectangle — input on top, live results beneath —
keyboard-only, updating after every character. Google activation
opens Helium specifically (never the default browser).

## Why choose Schnell

Measured on the same machine (Celeron J1800, 2 cores, under load)
against Fuzzel 1.15 and Rofi 2.1.2 with their normal user configs.
Fuzzel/Rofi figures are their preset-filter GUI launches (their
result lists were not read back in that study, so no ranking claims
are made for them); Schnell figures are first-frame / daemon-IPC
medians from the same study plus current re-measurements.

| | Schnell | Fuzzel | Rofi |
| --- | --- | --- | --- |
| Warm first frame (median) | **58 ms** | 288 ms | 682 ms |
| First frame, daemon stopped | 59 ms (maps before the daemon is ready; results stream in) | n/a (no daemon) | n/a (no daemon) |
| After typing starts | backend answers in ~1–10 ms for most queries (`code` 6 ms, `calc` 9 ms, `terminal` 7 ms; worst measured app query ~25 ms) | preset-filter frame ~290 ms end-to-end, query-independent | preset-filter frame 373–687 ms depending on query |
| Native indexed file search | **yes** — 100k entries: rare/absent ~3 ms, broad ~23 ms, common-token ~104–120 ms | no (external `find`/dmenu only) | no (cwd filebrowser listing only) |
| Ranking sanity | `code` → T3 Code first, `terminal` → kitty/Foot first, `calculator`/`foot` → the app first (token-aware tiers) | not measured (lists not read back) | not measured (lists not read back) |
| Cold-start honesty | partial results are labelled partial while indexing (`indexing…` hint); ready only when the catalogue is complete | renders its filtered list in the first frame | renders its filtered list in the first frame |
| Calculator + web fallback | built in (Google via Helium only, never the default browser) | no | no |
| Memory while open | GUI ~11 MB RSS + daemon 16 MB PSS at ~17k entries (daemon grows with catalogue: ~54 MB RSS at 101k) | 25 MB PSS, single process | 38 MB PSS, single process |
| Idle CPU | negligible (<0.3% of one core) | 0.00% | ~1% of one core |

In short: Schnell opens 5–12× faster than the incumbents, answers
most queries in single-digit milliseconds, is the only one of the
three with native indexed file search, and stays honest about
incomplete results during cold starts — at the cost of a small
always-on daemon whose memory grows with the catalogue size.
Its known weak spot is common-token file queries at very large
catalogues (~100 ms at 100k entries), still labelled and bounded
rather than silently approximate.

## Fuzzy matcher (`src/search/matcher_fzy.c`)

`launcher/matcher.h` wraps the vendored [fzy](https://github.com/jhawthorn/fzy)
scoring code (`vendor/fzy/`, MIT):

- `launcher_matcher_has_match()` — allocation-free, ASCII
  case-insensitive subsequence test (substring and scattered matches,
  one-character queries included)
- `launcher_matcher_score()` — fzy score; allocation-free, safe to run
  over a whole catalogue per query (no per-candidate allocation)
- `launcher_matcher_score_with_positions()` — score plus matched byte
  positions for highlighting; intended only for shortlisted results

Empty queries match everything with score 0; candidates over 1024 bytes
still match at the lowest score (upstream limit).

## Asynchronous search engine (`src/search/engine.c`)

`launcher/search.h` implements the live-search core (plan §3.1/§4.7):
providers register candidate collections (copied once at registration);
the caller submits a new query on every keystroke and polls/waits for
results — no Enter, and searching never blocks the caller. A single
long-lived worker thread scans candidates (no thread per keystroke);
the pending slot has depth one, newer queries supersede unstarted ones,
running scans cancel cooperatively when their generation goes stale,
and results publish only if still latest, so stale results can never
overwrite newer ones. Steady-state submit/scan/collect allocate
nothing (reused buffers, published results copied into the caller's
array). Empty queries publish an empty result list. Covered by
`tests/test_search.c`, including rapid-fire superseding over
100,000 candidates.

## Filesystem scanner (`src/indexer/scanner.c`)

`launcher/indexer.h` scans configured roots with metadata-only
traversal (`openat`/`fstatat`/`readdir`; indexed file contents are
never read — only `.gitignore`/`.ignore` control files are). Results
are path-sorted entries (kind, hidden flag, size, mtime, device/inode).
Policies: hidden entries included unless disabled; noisy directories
(`.git`, `.cache`, `node_modules`, `build`, …) excluded by default;
configured exclude patterns (basename or root-relative) win over
ignore-file negations; `.gitignore`/`.ignore` support negation,
directory-only and anchored patterns, `*`/`?`/`[...]`/`**` (deeper
files win, `.ignore` after `.gitignore` at the same depth);
directory symlinks are indexed but not followed unless
`follow_symlinked_dirs` is set, with ancestor-loop detection either
way. Permission/disappearing-entry errors are counted in stats, never
fatal. Scanning runs 1–64 parallel directory workers over a shared
task queue and reports progress by callback; `launcher_indexer_*`
wraps it in one background thread with polling and cancellation so
the UI never blocks. Covered by `tests/test_indexer.c` (temporary
trees).

## Persistent index database (`src/indexer/database.c`)

`launcher/database.h` is the only SQLite-facing module (search logic
never sees SQL). Schema v1 (`PRAGMA user_version`): `files(id,
path UNIQUE, basename, parent_path, extension, kind, size_bytes,
mtime_ns, device_id, inode_number, indexed_at)` with indexes on
basename/parent/kind. All operations use prepared statements inside
batched transactions (`BEGIN IMMEDIATE … COMMIT`, rollback on any
failure, pre-validated batches are atomic), WAL + `synchronous=NORMAL`,
and an internal mutex. Open creates/migrates to v1, refuses newer
versions untouched, and recovers from corruption by renaming the bad
file to `<path>.corrupt` and starting fresh (flagged via
`launcher_database_recovered_corruption()`; index is rebuildable
cache data, plan §7.1). Scanner results upsert via
`launcher_database_upsert_entries()` (deriving parent/extension),
with path-ordered listing and `integrity_check` support. Call it
from the indexing worker, never the UI thread. Covered by
`tests/test_database.c`, including close/reopen persistence and
garbage-corruption recovery.

## Incremental updates (`src/indexer/watcher.c`)

`launcher/watcher.h` watches indexed directories with inotify and
applies events to SQLite in batches — ordinary changes never rebuild
the index: events are drained and coalesced (last action per path
wins, rename pairs matched by cookie), renames move the row/subtree
in one transaction and rewrite watch paths, directory deletions
remove the subtree, and created/moved-in directories are indexed
recursively and watch-registered (closing the populate race). The
watcher applies the scanner's hidden/ignore/exclude policy and never
indexes the database's own files. `IN_Q_OVERFLOW` triggers a
reconciliation rescan (upsert what exists, delete what vanished,
rebuild watches), also available explicitly. Drive it synchronously
via `launcher_watcher_poll()` from the indexer worker or with
`launcher_watcher_start()` (one event-loop thread, graceful stop).
Covered by `tests/test_watcher.c` over temporary trees, including a
>16k-event overflow churn and a live search-engine-from-database
check.

## Index system (`src/indexer/index_system.c`)

`launcher/index_system.h` coordinates scanner, database and watcher
behind one lifecycle. `init()` opens the DB and publishes the
restored snapshot immediately (usable before any scan);
`start()` runs one coordinator thread that registers watches,
background-rescans (upserting missing entries, deleting stale rows
unless a root failed), drains queued events, then loops on watcher
polls republishing the snapshot after each batch — so the launcher
never waits for a complete scan. `stop()`/`destroy()` shut down
gracefully (an in-flight scan finishes first). Status reporting
includes state, scan stats/duration and entries/sec, watch count,
schema/recovery flags, live process RSS/CPU, and database file
sizes. Covered by `tests/test_index_system.c`, including restart
persistence and searchable incremental changes.

## Applications (`src/applications/`)

`launcher/applications.h` discovers applications from XDG data dirs
(`<dir>/applications`, highest precedence wins by desktop ID),
parses desktop entries with a proper spec parser (groups, localized
keys with locale fallback, escapes, lists, quoted Exec tokenisation),
and filters Hidden/NoDisplay, OnlyShowIn/NotShowIn (against
`XDG_CURRENT_DESKTOP`), and TryExec availability. Records hold name,
generic name, comment, icon, keywords, categories, parsed Exec argv,
and desktop actions. Configured aliases (by desktop ID or app name)
become searchable terms on their target. Available apps register
into the search engine as APPLICATION candidates (searchable corpus:
aliases, name, generic, comment, keywords, executable, desktop ID),
and refresh works via rediscover + `launcher_search_clear_candidates`.
Launching expands field codes (`%f %F %u %U %i %c %k %%`, deprecated
codes removed) and uses `posix_spawn`/`posix_spawnp` — never a shell;
`Terminal=true` entries require an explicit terminal prefix in the
launch options. Covered by `tests/test_applications.c` over
temporary XDG trees (precedence/duplicates, filtering, localisation,
quoting, aliases, per-character search, launching incl. actions and
terminal gating).

## Calculator (`src/calculator/`)

`launcher/calculator.h` implements a proper lexer + recursive-descent
parser (`lexer.c`, `parser.c`, `format.c`): `+ - * / %`, parentheses,
right-associative `^`, unary +/-, decimal and exponent numbers parsed
manually (locale-free `.`), `fmod` modulo. Recursion depth is bounded
(64), every operation is finite-checked, and division/modulo by zero
and malformed input are reported errors — never eval, never a shell.
`launcher_calculator_parse_query()` recognises only complete
expressions containing an operator/parenthesis, so plain numbers and
text queries fall through to normal search. Results format with
`%.15g` (no trailing zeros, `-0` → `0`) for accepting/copying.
Enabling calculator results on the search engine
(`launcher_search_set_calculator_enabled`) synthesises a CALCULATOR
result (title = formatted value) updated on every keystroke.
Extensive coverage in `tests/test_calculator.c`.

## Google fallback (`src/web/google_url.c`)

`launcher/web.h` builds `https://www.google.com/search?q=…` URLs
locally with strict percent-encoding (everything outside
`A-Za-z0-9-_.~` becomes `%XX`, UTF-8 byte-wise) — no network requests
and no suggestions while typing. Enabling the fallback on the search
engine (`launcher_search_set_web_fallback_enabled`) synthesises a
WEB result (`Search Google for "…"`) only when no local
exact/prefix-tier match exists, always ranked after local results
(with a reserved top-K slot so a full list of weak matches can't
crowd it out). A leading `?` forces the web result to the front for
the stripped term (locals still search the stripped term below it).
`launcher_web_open_url` (used by the CLI harness) opens the system
browser via `xdg-open` (`posix_spawnp`, argv only); the GUI daemon
deliberately does **not** use it for Google activation — see the
Helium flow under "Daemon and IPC" above. Covered by
`tests/test_web.c`.

## Daemon and IPC (`src/daemon/`, `src/common/ipc_frame.c`, `src/client/ipc_client.c`)

`launcherd` is the long-lived per-user service (plan §5.1): it owns
the index system, application catalogue and search engine (calculator
and Google fallback enabled, 8 results), registers candidates and
reloads them whenever the index snapshot generation changes (same
pattern as the CLI harness below), and serves **one UI client at a
time** over a local Unix socket — accept → serve until disconnect →
next. The wire protocol (`launcher/ipc.h` documents the exact frame
layout) is length-prefixed, versioned (protocol 1), hard-bounded
(256 KiB frames, 4 KiB queries, 32 results, 16 KiB strings), carries
client query **generations** (echoed in RESULTS/ACK/ERROR; the daemon
maps client generations to engine generations and superseded queries
never produce results), and the socket file is created mode 0700.
Messages: HELLO/HELLO_ACK, QUERY, RESULTS (type, candidate id,
display-ready title/subtitle, action text), ACTIVATE → ACK/ERROR,
PING → STATUS. Activation is dispatched **on the daemon** against
its own cached last-results (apps via `launcher_application_launch`,
files via `posix_spawnp xdg-open` argv, calculator ACKs the exact
formatted value for the UI to copy, web via Helium — see below);
stale or unknown activations get an ERROR reply.

Google activation never uses the default browser or `xdg-open`: the
daemon looks up the `helium.desktop` record from normal XDG
discovery and launches it through `launcher_application_launch` with
the Google URL as target (`%U` expansion — or, when the entry has no
URI field code, the URL appended as its own argv element). With no
usable Helium entry it spawns `helium-browser`, then `helium`, with
the URL as a separate argv element. The URL is never part of a shell
string, and nothing is opened while typing. Covered by
`tests/test_ipc.c` (fake `.desktop` entries whose Exec is a capture
script, fake `xdg-open`/`helium-browser` on PATH, socket-permission
and malformed-frame checks, stale-generation rejection).

## Wayland UI (`launcher`, `src/client/`, `src/ui/`)

`launcher` is a short-lived native Wayland client (C17,
wayland-client, `zwlr-layer-shell-unstable-v1` on the **overlay**
layer so it stays above fullscreen windows on niri, xkbcommon,
Cairo over double-buffered `wl_shm`, FreeType+fontconfig via
cairo-ft for the single fixed font). The entire interface is one
compact rectangle (~600 logical px, clamped to the output, height
grows with results up to 8 visible rows then scrolls): a text input
on top (placeholder "Search applications, files, calculate…"),
result rows directly underneath (title + secondary line: generic/
comment for apps, parent path for files, expression for the
calculator, the Google prompt for web), selected row highlighted.
No icons, no settings, no decoration.

Keyboard is complete without a mouse: printable characters update
the query and results **immediately** (one IPC QUERY per keystroke,
never Enter-to-search, never debounced, results for obsolete
generations are dropped in both daemon and UI), Backspace/Delete
edit immediately, Up/Down move the selection (wrapping, following
the scroll window; first result auto-selected), Enter activates,
Escape closes. Ctrl+A selects all (next printable replaces),
Ctrl+V pastes the Wayland selection (`wl_data_device` offers,
`text/plain` preferred), Ctrl+C copies the selection/query, and
calculator activation offers the formatted value as
`text/plain;charset=utf-8` before closing. Note: on niri the
selection is dropped when this short-lived client exits (the old
clipboard content returns); the exact value is also printed to
stderr so it is never lost. Activation failures (e.g. Helium
missing) are reported on stderr and the UI **stays open** so another
result can be chosen. The Wayland event loop polls the display fd,
the IPC socket fd and any clipboard-paste pipe together and never
blocks on the daemon; auto-repeat is synthesized from
`wl_keyboard.repeat_info`. The surface is centred on an output
(first completed `wl_output`; core Wayland exposes no "focused
output", so on multi-monitor setups this picks the first output,
which is the focused one on typical single-output setups), handles
integer output scale, output removal, and resize via layer-shell
configure events.

### Running it

```sh
make                                   # builds launcherd, launcher-cli and launcher (GUI when Wayland deps are present)
./build/release/launcher               # opens the search surface (auto-starts launcherd if needed)
```

Bind it to a key in your compositor. For niri (`~/.config/niri/config.kdl`):

```kdl
binds {
    Alt+A hotkey-overlay-title="Launcher" { spawn "launcher"; }
}
```

The daemon auto-starts on demand: when the socket is missing or
refused, the client spawns the sibling `launcherd` next to its own
executable (`/proc/self/exe` directory, or `$LAUNCHER_DAEMON_BIN`)
detached and retries for a few seconds while the empty UI is
already on screen. Alternatively run it as a user service:

```sh
mkdir -p ~/.config/systemd/user
cp packaging/systemd/launcherd.service ~/.config/systemd/user/
systemctl --user enable --now launcherd
```

Environment variables: `LAUNCHER_SOCK` (IPC socket path, both
sides), `LAUNCHER_DAEMON_BIN` (client auto-start override),
`LAUNCHER_DB` / `LAUNCHER_ROOT` (daemon database/index root,
inherited by an auto-started daemon). `launcherd` also accepts
`--db`, `--root`, `--app-dir`, `--socket` flags.

## CLI test interface (`tools/launcher_cli.c`)

`launcher-cli` wires the whole core together without the GUI:
index system (restored snapshot immediately, background scan,
watching), application discovery/registration, and the search
engine with calculator + Google fallback enabled.

```sh
make cli
./build/release/launcher-cli --wait-for-scan --query firefox
printf '2+2\n?hello\n' | ./build/release/launcher-cli --stdin \
    --db /tmp/index.sqlite --root ~/src --app-dir ~/.local/share
./build/release/launcher-cli            # interactive terminal UI
```

Queries update after every character (no Enter needed); each query
prints its generation, elapsed ms, and ranked results
(`type title - subtitle (score/relevance/tier)`) on stdout, while
index/resource statistics (entries, watches, DB size, RSS, CPU,
schema, scan timing) go to stderr. `--repeat N` adds a median/p95
timing summary for benchmarks, `--wait-for-scan` makes runs
deterministic, and interactive Enter prints an `ACTION …` line
(launch/open/copy/open-url; actual execution only with
`--execute`). `make cli-test` smoke-tests all sources together.

### Unified ranking (`src/search/ranking.c`)

Applications, files/directories, calculator and web candidates share
one result list (`launcher/result.h`: id, type, text/title/subtitle,
fzy score, tier, relevance/usage scores, generation). Ordering is
deterministic (plan §6.2/§3.7): web results always follow local ones;
then tier (exact > prefix > subsequence over the best of
title/basename/full text, so name matches beat path-only matches);
then relevance (capped fzy quality + prefix/name/type bonuses from
internally configurable `launcher_ranking_weights`, defaults in
`config.h`); then a capped usage score (recency decay + diminishing
frequency, max `LAUNCHER_RANK_MAX_USAGE_BOOST`) that can only break
near-ties — it never crosses a tier; then raw fzy score and
registration sequence. Duplicates (same type and case-insensitive
text/title/subtitle) collapse to the best-ranked copy. Calculator
results get the largest type bonus within their tier; turning all
type bonuses off makes registration order decide instead. Dedicated
coverage in `tests/test_ranking.c`; the bounded top-K size is
configurable via `launcher_search_create(max_results)`.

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

Conventions (full text in `common.h`): fallible functions return `bool`
(false = failure, outputs unchanged) or NULL; allocation wrappers never
abort; the only allocations are documented growth and the `*strdup`
functions; deinit functions free owned memory, reset to the zero state,
and are NULL/repeat-safe. Every utility is covered by a test suite in
`tests/` (`test_memory`, `test_array`, `test_strbuf`, `test_string_util`,
`test_logging`, `test_time`), run via `make test`.

## Requirements

- Linux
- A C17 compiler (`cc` by default; GCC and Clang are both supported)
- GNU Make
- SQLite 3 (core/daemon/CLI)

For the `launcher` GUI binary additionally: wayland-client, cairo,
xkbcommon, freetype2, fontconfig, pixman-1, wayland-protocols and
`wayland-scanner` (all probed via pkg-config; when they are missing
`make` still builds the daemon, CLI and tests and prints a skip
notice for the GUI). Fonts are rendered with FreeType+fontconfig
through cairo-ft (one `sans` family at fixed sizes); the
layer-shell protocol XML is vendored under `protocols/`.

## Build and test commands

| Command | Effect |
| --- | --- |
| `make` | Build `launcherd`, `launcher-cli` and (when Wayland deps are present) `launcher` (release mode: `build/release/`) |
| `make debug` | Build with `-O0 -g` into `build/debug/` |
| `make release` | Build optimized (`-O2 -DNDEBUG`) into `build/release/` |
| `make ui` | Build just the `launcher` GUI binary |
| `make test` | Build and run the unit tests (incl. `test_ipc`) |
| `make cli` | Build `launcher-cli` (also built by plain `make`) |
| `make cli-test` | Smoke-test the CLI against a temporary tree |
| `make clean` | Remove all build output (`build/`) |

Use another compiler with `make CC=clang`. Sanitizer builds work by
overriding `CFLAGS` (include `-pthread`); pkg-config flags for the
UI target are appended after `CFLAGS` in the UI rules, so they
survive the override, e.g.:

```sh
make MODE=debug CFLAGS="-std=c17 -Wall -Wextra -Wpedantic -Werror -Wshadow -Wconversion -pthread -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer" test
make MODE=debug CFLAGS="-std=c17 -Wall -Wextra -Wpedantic -Werror -Wshadow -Wconversion -pthread -O1 -g -fsanitize=thread -fno-omit-frame-pointer" test
```

```sh
./build/release/launcherd --help     # daemon options
./build/release/launcher --help      # GUI client (opens the search surface with no arguments)
```

Debug and release builds use separate directories, so switching modes does
not require `make clean`. Compiler warnings are treated as errors
(`-Wall -Wextra -Wpedantic -Werror -Wshadow -Wconversion`, see `Makefile`),
and header dependencies are tracked automatically (`-MMD -MP`).

## Layout

Repository layout:

```text
include/launcher/   public headers (config.h constants; common/memory/array/
                    strbuf/string_util/logging/time_util for src/common/;
                    matcher.h for the fzy-backed matcher)
src/common/         foundational utilities: memory.c, array.c, strbuf.c,
                    string_util.c, logging.c, time_util.c
src/search/         matcher_fzy.c (fzy wrapper), engine.c (async worker,
                    generation/cancellation, top-K), ranking.c (weights,
                    bounded usage score)
src/indexer/        scanner.c (traversal, parallel workers, async job),
                    ignore.c (.gitignore/.ignore rules), database.c
                    (SQLite storage), watcher.c (inotify updates),
                    index_system.c (coordinated lifecycle)
src/applications/   desktop_entry.c (spec parser), discovery.c (XDG
                    precedence/filtering), application_index.c (records,
                    engine registration), launch.c (field expansion +
                    posix_spawn)
src/calculator/     lexer.c, parser.c (bounded recursive descent),
                    format.c (%.15g result formatting)
src/web/            google_url.c (percent-encoded URL building,
                    explicit-`?` detection, xdg-open spawning)
src/daemon/         launcherd: main.c (entry/options), service.c
                    (index+apps+engine wiring, activation dispatch),
                    ipc_server.c (socket accept/serve loop)
src/client/         launcher GUI entry point (main.c) and the
                    non-blocking IPC client (ipc_client.c)
src/ui/             Wayland UI: wayland.c (globals/outputs/main
                    poll loop), layer_shell.c (overlay surface),
                    keyboard.c (xkb, repeat, clipboard), input.c
                    (query editing/selection), render.c (cairo/FreeType)
src/common/         also ipc_frame.c (shared IPC framing codec)
protocols/          vendored wlr-layer-shell-unstable-v1.xml
                    (generated code lands in the build dir)
vendor/fzy/         vendored fzy scoring code (MIT)
tests/              unit tests, run via `make test` (incl. test_ipc.c)
assets/             static assets
packaging/systemd/  launcherd.service user-service file
```

Empty directories carry a `.gitkeep` and gain real code only in the
milestone that implements them — no placeholder implementations.

## Licence

GNU General Public License version 3 (see `LICENSE`).
Third-party code: the vendored fzy scoring code under `vendor/` (MIT).
