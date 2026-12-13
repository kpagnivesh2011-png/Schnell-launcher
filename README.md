# LAUNCHER

A fast, minimal, keyboard-first Linux launcher (application and file search,
calculator, web fallback) that updates results after every character typed.

**Status:** skeleton, utilities, fzy matcher, async search engine with
unified ranking, persistent indexing subsystem, XDG application
discovery/launching, built-in calculator, and Google fallback (see
`LAUNCHER_PLAN.md` Milestones 0–6 core-minus-IPC/UI). IPC and the
Wayland UI arrive in later milestones.

## Fuzzy matcher (`src/search/matcher_fzy.c`)

`launcher/matcher.h` wraps the vendored [fzy](https://github.com/jhawthorn/fzy)
scoring code (`vendor/fzy/`, MIT — see `THIRD_PARTY_NOTICES.md`):

- `launcher_matcher_has_match()` — allocation-free, ASCII
  case-insensitive subsequence test (substring and scattered matches,
  one-character queries included)
- `launcher_matcher_score()` — fzy score; allocation-free, safe to run
  over a whole catalogue per query (no per-candidate allocation)
- `launcher_matcher_score_with_positions()` — score plus matched byte
  positions for highlighting; intended only for shortlisted results

Empty queries match everything with score 0; candidates over 1024 bytes
still match at the lowest score (upstream limit). `make bench` runs the
deterministic synthetic benchmark (1k/10k/50k/100k candidates, fixed
seed/query set, median/p95/max per query).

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
100,000 candidates; `make bench` also reports submit→results engine
latency at 100k.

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
trees); `make bench` also runs `bench_index` over a synthetic
10,000-file tree (sequential vs 4 workers).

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
Opening a result uses the system browser via `xdg-open`
(`posix_spawnp`, argv only). Covered by `tests/test_web.c`.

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

No third-party dependencies are needed for the skeleton.

## Build and test commands

| Command | Effect |
| --- | --- |
| `make` | Build `launcherd` (release mode: `build/release/launcherd`) |
| `make debug` | Build with `-O0 -g` into `build/debug/launcherd` |
| `make release` | Build optimized (`-O2 -DNDEBUG`) into `build/release/launcherd` |
| `make test` | Build and run the unit tests |
| `make bench` | Run the reproducible synthetic matcher benchmark |
| `make clean` | Remove all build output (`build/`) |

Use another compiler with `make CC=clang`.

The built skeleton entry point only reports its version:

```sh
./build/release/launcherd            # launcherd 0.1.0
./build/release/launcherd --help
```

Debug and release builds use separate directories, so switching modes does
not require `make clean`. Compiler warnings are treated as errors
(`-Wall -Wextra -Wpedantic -Werror -Wshadow -Wconversion`, see `Makefile`),
and header dependencies are tracked automatically (`-MMD -MP`).

## Layout

Following `LAUNCHER_PLAN.md` §12:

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
src/daemon/         launcherd entry point (src/daemon/main.c)
src/client/         launcher UI client (after the core)
src/ui/             Wayland UI (after the core)
vendor/fzy/         vendored fzy scoring code (MIT; see THIRD_PARTY_NOTICES.md)
tests/              unit tests, run via `make test`
bench/              bench_search.c: synthetic matcher/engine benchmark;
                    bench_index.c: scanner benchmark (`make bench` runs both)
packaging/systemd/  launcherd service file (added with the daemon)
```

Empty directories carry a `.gitkeep` and gain real code only in the
milestone that implements them — no placeholder implementations.

## Licence

Not chosen yet (see `LAUNCHER_PLAN.md` §19). Third-party code is
acknowledged in `THIRD_PARTY_NOTICES.md` (currently fzy, MIT).
