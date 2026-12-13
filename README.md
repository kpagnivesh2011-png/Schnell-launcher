# LAUNCHER

A fast, minimal, keyboard-first Linux launcher (application and file search,
calculator, web fallback) that updates results after every character typed.

**Status:** build skeleton, foundational C utilities, and the fzy fuzzy
matcher foundation (see `LAUNCHER_PLAN.md` Milestones 0–1, matcher only).
No complete search pipeline yet — search engine/query/ranking, file
indexer, applications, calculator, IPC and UI arrive in later milestones
behind the directory layout below.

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
src/search/         matcher_fzy.c (fzy wrapper); engine/query/ranking later
src/indexer/        file scanner, SQLite database, in-memory catalogue, watcher
src/applications/   desktop-entry discovery/parsing and safe launching
src/calculator/     arithmetic parser and formatting
src/web/            Google fallback URL construction
src/daemon/         launcherd entry point (src/daemon/main.c)
src/client/         launcher UI client (after the core)
src/ui/             Wayland UI (after the core)
vendor/fzy/         vendored fzy scoring code (MIT; see THIRD_PARTY_NOTICES.md)
tests/              unit tests, run via `make test`
bench/              bench_search.c: synthetic matcher benchmark (`make bench`)
packaging/systemd/  launcherd service file (added with the daemon)
```

Empty directories carry a `.gitkeep` and gain real code only in the
milestone that implements them — no placeholder implementations.

## Licence

Not chosen yet (see `LAUNCHER_PLAN.md` §19). Third-party code is
acknowledged in `THIRD_PARTY_NOTICES.md` (currently fzy, MIT).
