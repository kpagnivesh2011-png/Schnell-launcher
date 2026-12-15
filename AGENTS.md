# AGENTS.md — Schnell launcher

Guide for AI agents (and humans) working in this repo. For user-facing docs see
`README.md`; for design rationale see `ARCHITECTURE.md`. If this file and the
code disagree, the code wins — fix this file in the same change.

## What this is

**Schnell** is a fast, keyboard-first application/file launcher for Linux on
**Wayland only** (requires a compositor implementing `wlr-layer-shell`;
developed on niri; GNOME/Mutter does not work). C17, warnings-as-errors, no
shell/eval anywhere, launches via `posix_spawn*` argv arrays only.

Three binaries plus tests:

| Binary | Source | Role |
| --- | --- | --- |
| `schnelld` | `src/daemon/` | Long-lived per-user daemon: file index, app catalogue, search engine, IPC server. Owns all searching and launching. |
| `schnell` | `src/client/` + `src/ui/` | Short-lived Wayland UI client. Never searches locally; talks to the daemon over a Unix socket. Single-instance. |
| `schnell-cli` | `tools/launcher_cli.c` | Terminal harness wiring the whole core without the GUI. Best way to poke the engine headlessly. |

`schnell` auto-starts the sibling `schnelld` next to itself (or
`$LAUNCHER_DAEMON_BIN`) when the socket is missing. **Keep both binaries in
the same directory when installing** (`~/.local/bin/` per README).

## Philosophy

Schnell exists because its author disliked fuzzel and rofi for different
reasons and wanted one launcher that is simply fast and out of the way.
The principles below explain most of the design choices in this codebase;
when a feature seems to fight them, the feature loses.

- **Fast is the feature.** First frame in ~58 ms on a 2-core Celeron
  (fuzzel/rofi measured 288/682 ms). Everything else serves this: a warm
  always-on daemon, results after every keystroke with no Enter-to-search
  and no debounce, a single search worker with depth-1 superseding and
  cooperative cancellation, no allocation in the steady-state hot path,
  and bounded top-K pruning so cost does not grow with catalogue size.
  The accepted trade-off is daemon memory (~16 MB at 17k indexed files).
- **Minimal surface.** One small window, keyboard-only, no icons, no
  settings screen, no decoration, no mouse support, no animations. The UI
  is a text input plus a short result list — nothing to configure, nothing
  to learn. Configuration is flags/environment variables only; there is
  no config file format.
- **Few dependencies, plain C.** Core and daemon link only libc, libm and
  SQLite; the GUI adds the standard Wayland stack. The one piece of
  third-party code (fzy scoring) is a single vendored file. No frameworks,
  no plugin system, no scripting.
- **Local work stays local.** Typing never touches the network and never
  spawns a shell: calculator evaluation, URL building and ranking are pure
  local computation; the browser opens only on Enter. The single exception
  is the local `sdcv` subprocess for `dict ` queries, and even that is one
  bounded, cancellable process. Launches are argv-only `posix_spawn*`.
- **Honest about incomplete things.** Partial catalogues are labelled
  (`indexing…`) until complete; a missing dictionary or browser reports
  why instead of failing silently; activation failures keep the UI open so
  another result can be chosen. Never claim completeness you do not have.
- **Deterministic over clever.** Ranking is a fixed lexicographic order
  with documented bonuses (see below), not a learned model. The same
  query on the same catalogue always yields the same list, which is what
  makes the benchmark regression tests (`code` → T3 Code, `pp` → PPSSPP)
  meaningful.
- **Native, not delegated.** File search is a real indexed catalogue kept
  current with inotify — no shelling out to `find`, no per-keystroke
  filesystem walks. If a job matters to latency it belongs in the daemon,
  warm and incremental.
- **Boring technology, explicit contracts.** Length-prefixed versioned IPC
  with hard bounds, generation-tagged messages so stale results cannot
  clobber fresh ones, header files that document ownership and threading
  contracts. Prefer a dull, testable mechanism over a smart one.

## Build & test

```sh
make            # release: build/release/{schnelld,schnell-cli,schnell}
make ui         # GUI only        make cli   # CLI only
make test       # build + run all 23 unit suites in tests/
make cli-test   # smoke test: tests/cli_smoke.sh against schnell-cli
make debug      # MODE=debug (-O0 -g) into build/debug/
make clean
install -m755 build/release/schnell build/release/schnelld ~/.local/bin/
```

- Compiler flags are part of the contract: `-std=c17 -Wall -Wextra -Wpedantic
  -Werror -Wshadow -Wconversion -pthread` (`Makefile`). New code must compile
  clean under them with both GCC and Clang (`make CC=clang`).
- Wayland deps (`wayland-client cairo xkbcommon freetype2 fontconfig pixman-1
  wayland-protocols` + `wayland-scanner`, probed via pkg-config) are optional:
  without them `make` builds daemon/CLI/tests and prints a notice that the GUI
  was skipped.
- Sanitizers (from README). **Make does not track CFLAGS changes** — delete
  `build/debug` before switching sanitizer modes or you will silently run stale
  binaries:
  ```sh
  rm -rf build/debug
  make MODE=debug CFLAGS="-std=c17 -Wall -Wextra -Wpedantic -Werror -Wshadow -Wconversion -pthread -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer" test
  rm -rf build/debug   # again before TSan
  make MODE=debug CFLAGS="-std=c17 -Wall -Wextra -Wpedantic -Werror -Wshadow -Wconversion -pthread -O1 -g -fsanitize=thread -fno-omit-frame-pointer" test
  ```
- Core link dependencies: `-lm -lsqlite3` only. No curl/network libs.

## Repository map

```text
include/launcher/   public headers (one per subsystem; see table below)
src/common/         foundational utilities + shared IPC frame codec
src/search/         async search engine, fzy matcher wrapper, ranking
src/calculator/     expression lexer/parser/formatter
src/web/            Google URL building + xdg-open
src/dictionary/     "dict <word>" — sdcv subprocess lookup + output parsing
src/indexer/        filesystem scanner, SQLite DB, inotify watcher, coordinator
src/applications/   XDG .desktop discovery/parsing, launch
src/daemon/         schnelld: main, IPC server, service (wiring + activation)
src/client/         GUI entry point, IPC client endpoint, single-instance guard
src/ui/             Wayland UI: surface, keyboard/input, cairo rendering
tools/              schnell-cli harness
protocols/          vendored wlr-layer-shell XML (code generated into build dir)
vendor/fzy/         vendored fzy scoring code (MIT, third-party — do not edit)
tests/              23 unit/integration suites + cli_smoke.sh
assets/             icon/logo/screenshot
packaging/systemd/  schnelld.service (user unit; ExecStart=schnelld)
docs in root:       README.md (users), ARCHITECTURE.md (design), this file
```

`src/applications/.gitkeep`, `src/calculator/.gitkeep`, `src/web/.gitkeep` are
leftover empty placeholders — harmless, ignore them.

### File-by-file (application: ~23,228 lines incl. headers)

Public headers (`include/launcher/` — the API contract for each subsystem;
read the header before using a module):

| Header | Contents |
| --- | --- |
| `config.h` | Compile-time constants: version, visible results (8), all ranking weights/bonuses |
| `common.h` | Error/ownership conventions (below) |
| `memory.h` / `array.h` / `strbuf.h` / `string_util.h` / `logging.h` / `time_util.h` | Checked alloc wrappers (never abort), type-erased array, growable string buffer, ASCII helpers, leveled logging, monotonic clock |
| `result.h` | `launcher_result_type` enum + `launcher_result` struct (see Ranking) |
| `search.h` | Async engine API, candidate registration, ranking weights struct, synthesized-result toggles |
| `matcher.h` | fzy wrapper: has-match, score, score+positions |
| `calculator.h` | Expression parse/format |
| `web.h` | Google URL build/encode, explicit-`?` detection, browser open |
| `dictionary.h` | `dict ` prefix detection, sdcv output parsing, bounded lookup, status enum, synthesized-result candidate-id sentinels |
| `indexer.h` | Scanner config/results/jobs over directory trees |
| `database.h` | SQLite layer (schema v1, WAL, batched transactions, corruption recovery) |
| `watcher.h` | inotify incremental updates |
| `index_system.h` | Coordinator: scanner+DB+watcher lifecycle, snapshots/changelog |
| `recent_history.h` | Recent-activity MRU store (own SQLite file beside the index DB; kind+key upsert, newest-first list, prune-on-record, corrupt-backup recovery) |
| `window_state.h` | Persisted UI window position: output clamping, surface-local drag arithmetic, tiny state-file load/save (client-only) |
| `applications.h` | XDG discovery, desktop-entry records, aliases, launch |
| `ipc.h` | Wire protocol (full frame layout documented in the header), client endpoint API |

Implementation (`src/`):

| Area | Files (lines) | Role |
| --- | --- | --- |
| common | `memory.c` (57), `array.c` (98), `strbuf.c` (158), `string_util.c` (90), `logging.c` (67), `time_util.c` (28), `ipc_frame.c` (425) | Utilities + length-prefixed IPC framing codec shared by daemon and client |
| search | `engine.c` (2570), `ranking.c` (97), `matcher_fzy.c` (189) | One worker thread, depth-1 pending slot, generation cancellation, bounded top-K; weights/usage score; fzy wrapper over `vendor/fzy` |
| calculator | `lexer.c` (150), `parser.c` (286), `format.c` (26), `calculator_internal.h` | Bounded recursive descent; `+ - * / % ^`, parens, unary; depth 64 |
| web | `google_url.c` (154) | Percent-encoding, `?` handling, `xdg-open` via `posix_spawnp` |
| dictionary | `dictionary.c` (600) | Prefix detection; spawns `sdcv -n -e -j --utf8-output -- <term>`, pipe-capped, polled cancellation; JSON/plain parsing |
| indexer | `scanner.c` (961), `database.c` (1499), `watcher.c` (1584), `index_system.c` (932), `ignore.c/.h` (420), `recent_history.c` | Parallel traversal + gitignore rules; SQLite store; inotify batching/overflow rescan; coordinator thread; recent-activity MRU store (own `<db>.recent` SQLite file) |
| applications | `desktop_entry.c` (713), `discovery.c` (467), `application_index.c` (325), `launch.c` (289), `applications_internal.h` | Desktop Entry spec parser; XDG precedence/filtering; engine registration; field-code expansion + `posix_spawn[p]` |
| daemon | `service.c` (2224), `ipc_server.c` (668), `main.c` (228), `service.h`, `ipc_server.h` | Wiring + catalogue sync thread + activation dispatch; socket accept/serve loop (one client at a time); CLI flags/env |
| client | `ipc_client.c` (830), `instance.c` (277) + `.h`, `main.c` (88) | Non-blocking IPC endpoint, daemon auto-spawn; single-instance flock + wake socket; thin GUI entry point |
| ui | `wayland.c` (982), `render.c` (1005), `keyboard.c` (579), `input.c` (418), `layer_shell.c` (190), `ui.h` | Layer-shell surface (TOP layer, exclusive keyboard), main poll loop; cairo/FreeType rendering; xkb input/clipboard/repeat; query editing + activation/ACK handling |

## Runtime architecture

```text
schnell (Wayland client)                    schnelld (daemon, ~always running)
  input · keyboard · render   ◄── Unix socket ──►  service: index + apps + engine
  src/client/, src/ui/        IPC protocol 1     catalogue sync thread (DB → engine)
                                                   search worker thread
                                                   calculator + web + dictionary synthesis
                                                   activation dispatch (launch/open/copy)
```

Query lifecycle (live per keystroke, never Enter-to-search, never debounced):

1. UI sends `QUERY` with a client generation on every keystroke.
2. Daemon maps it to an engine generation and submits to the single search
   worker (depth-1 pending slot; newer queries supersede unstarted ones;
   running scans cancel cooperatively; stale results never publish).
3. `RESULTS` stream back display-ready (title/subtitle/text/action payload).
4. `ACTIVATE` is dispatched **on the daemon** against its cached last results;
   stale generations/unknown results get `ERROR`. Calculator and dictionary
   activation return the value/definition in the `ACK` payload for the UI to
   copy to the Wayland selection (also printed to stderr; on niri the selection
   may not survive client exit). An `ACTIVATE` may carry the v1 action
   extension byte (`LAUNCHER_ACTIVATION_SECONDARY`, Alt+Space): applications
   launch, then the daemon polls `niri msg -j windows` for the new window
   (spawned pid, then app_id) and moves it to the workspace below via
   sequenced `niri msg` calls (pipe-EOF completion — niri has no
   spawn-to-workspace action, and focusing below *before* launching proved
   racy for slow-mapping apps whose windows appear after the UI closes),
   files/directories open their containing folder, synthesized types get
   `ERROR`.

IPC (`include/launcher/ipc.h` is normative): length-prefixed frames, protocol
v1, hard bounds (256 KiB frame, 4 KiB query, 16 KiB string, 32 results on the
wire; daemon serves 8). Socket: `$LAUNCHER_SOCK`, else
`$XDG_RUNTIME_DIR/launcher.sock`, else `/tmp/launcher-<uid>.sock`; created
mode 0700. Messages: `HELLO/HELLO_ACK`, `QUERY`, `RESULTS` (+ v1 catalogue
completeness extension), `ACTIVATE` (+ v1 activation-action extension)
`→ ACK/ERROR`, `PING → STATUS`. Receivers
must tolerate the trailing extension fields being absent.

Result types (`launcher_result_type`, order is part of the wire format —
append only): `APPLICATION=0, FILE=1, DIRECTORY=2, CALCULATOR=3, WEB=4,
DICTIONARY=5`.

## Search & ranking rules

Deterministic order in `src/search/engine.c` (`ranks_before`): web after all
locals → tier (3 exact > 2 prefix/token-prefix > 1 subsequence) → relevance
(capped fzy quality + bonuses) → capped usage score → raw fzy score →
registration sequence. Duplicates (same type + case-insensitive
text/title/subtitle) collapse to the best copy.

Relevance bonuses (`config.h` defaults): prefix (tier-2) 5.0, name-field 2.0,
token-exact 3.0, **field-start 2.0 — not stacked with token-exact** (the
larger applies; both are gated to queries ≥ 2 bytes), type bonuses
(app 1.0, file 0.5, dir 0.6, calculator 1.5, web 0, dictionary 1.5). Usage
boost is capped at 0.25 and can never cross a tier.

Synthesized results (all opt-in via `launcher_search_set_*_enabled`, off by
default; daemon and CLI enable all three):

- **Calculator:** if the whole query parses as an expression containing an
  operator/paren, a CALCULATOR result (title = formatted value) ranks by
  tier-3 relevance. Plain numbers/text fall through to normal search.
- **Web:** `Search Google for "…"` appears only with no exact/prefix local
  match (reserved top-K slot, ranked last); a leading `?` forces it first
  while locals search the stripped term. URL construction is local only —
  **no network while typing**; the browser opens only on activation.
- **Dictionary:** an explicit `dict ` prefix (case-insensitive, whitespace
  required after `dict`, so `dictionary` is unaffected) searches locals for
  the stripped term, **suppresses calculator/web synthesis**, and forces one
  DICTIONARY result first. Its subtitle is the first definition from one
  bounded `sdcv` subprocess (details below) or an explanatory status line;
  `candidate_id` is `LAUNCHER_DICTIONARY_ID_FOUND` only for a real
  definition (activation copies it), else `…_ID_UNAVAILABLE` (activation
  errors). A one-entry cache (last term → subtitle, FOUND/NOT_FOUND only)
  avoids respawning `sdcv` for identical re-queries.

> **Top-K pruning invariant:** `general_cannot_enter` and
> `single_char_cannot_enter` in `engine.c` reject candidates against the
> last incumbent using upper bounds that must stay true upper bounds of
> `evaluate_candidate`’s relevance. If you change any relevance term, update
> *both* the evaluator and the general bound (single-char bound only if the
> term applies to 1-byte queries), and mirror it in the oracle in
> `tests/test_search.c` or the oracle comparison will (correctly) fail.

Synthesized result strings live in ping-pong worker/published buffers and are
valid only until the next publish — consumers (daemon cache, CLI) must copy
them before submitting another query.

## Subsystem notes

- **Indexer:** scanner is metadata-only (`openat`/`fstatat`/`readdir`, contents
  never read except ignore files), hidden entries included by default, noisy
  dirs (`.git`, `.cache`, `node_modules`, …) excluded, gitignore semantics with
  negation. DB is schema v1 (`files` table, WAL); corrupt DBs are renamed to
  `<path>.corrupt` and rebuilt. `index_system` publishes a restored snapshot
  immediately, then rescans in the background and coalesces inotify events;
  overflow triggers a reconciliation rescan.
- **Daemon catalogue sync:** `service.c` pages the warm DB progressively
  (8192-row pages) on a sync thread and hands deltas to the serving thread
  through a 4-deep pending ring; results carry a catalogue-state field
  (`INITIALIZING/PARTIAL/READY/FAILED`) so partial results are labelled, never
  silently complete. The daemon sets `SIGCHLD` to `SIG_IGN` (spawned children
  are auto-reaped; `waitpid` may return `ECHILD` — the dictionary lookup
  tolerates this).
- **Applications:** XDG discovery (highest precedence wins by desktop ID),
  proper Desktop Entry parsing (localisation, escapes, quoted `Exec`), filters
  (Hidden/NoDisplay/TryExec/OnlyShowIn), configured aliases become searchable
  terms. Launch expands field codes and uses `posix_spawn[p]`; `Terminal=true`
  needs an explicit terminal prefix in launch options.
- **Dictionary (`src/dictionary/`):** the only subprocess the search worker
  ever spawns, and only for `dict ` queries. `sdcv -n -e -j --utf8-output --
  <term>` with the term as a single argv entry (phrases must stay one entry;
  `--` keeps dash-leading terms literal), stdout pipe capped at 64 KiB,
  stderr to `/dev/null`, polled every 10 ms against the engine generation and
  a 2 s deadline; stale/timed-out children are `SIGKILL`ed and reaped. JSON
  output (`-j`, sdcv ≥ 0.5.2) is parsed for the first definition with a
  plain-text fallback; an empty JSON array is NOT_FOUND even though sdcv exits
  2. Definitions are whitespace-collapsed to one line, capped at 1024 bytes.
- **UI:** one ~600 px layer surface (TOP layer, anchored top-left with computed
  margins to center it), exclusive keyboard interactivity, custom tiny render
  loop (cairo + FreeType single `sans` font, no icons). The first output the
  compositor reports is used (Wayland has no “focused output” — known
  multi-monitor limitation). Activation failures are logged to stderr and the
  UI **stays open** so another result can be picked. A 12 px drag strip
  (three grip dots) tops the surface: dragging there moves the window via
  layer margins + commit only (`ui_layer_move_to`, no redraw); the position
  is clamped whole-window to the output and persisted client-side on drag
  release (`launcher/window_state.h`; custom positions are never recentred,
  only re-clamped, and survive surface recreation).
- **Recent activity:** successful NORMAL activations of apps/files/dirs (and
  successful secondary *app* launches) are recorded daemon-side after the
  launch succeeds; calculator/web/dictionary and failures never are. The
  exact empty query bypasses the engine in `service.c` and serves the MRU
  (≤8 shown, 50 stored in `<db>.recent`, resolved live — gone entries
  skipped) through the normal RESULTS cache, so typing/clearing/activation
  semantics are unchanged. History is best-effort: a missing/corrupt store
  degrades to the old empty state, never a startup failure.
- **Single instance:** before creating any surface the client `flock`s
  `<socket>.ui.lock` and binds a wakeup datagram socket at `<socket>.ui`.
  A second invocation sends one wake datagram and exits 0; the running instance
  destroys/recreates its layer surface to regain exclusive focus, query state
  untouched. If the guard is unavailable the UI fails open and launches
  normally.

## Configuration

Daemon/CLI flags: `--db`, `--root` (repeatable), `--app-dir` (repeatable),
`--socket` (daemon). Client: `--version/--help` only. `schnell-cli` additionally:
`--query`, `--stdin`, `--repeat N`, `--max-results`, `--timeout-ms`,
`--scan-timeout-ms`, `--wait-for-scan`, `--execute`, `--current-desktop`,
`--locale`. Run `<binary> --help` for the authoritative list.

Environment: `LAUNCHER_SOCK` (both), `LAUNCHER_DB`, `LAUNCHER_ROOT`
(daemon/CLI), `LAUNCHER_DAEMON_BIN` (client override for the auto-started
daemon binary), `LAUNCHER_UI_STATE` (client window-position file override;
default `$XDG_CONFIG_HOME/launcher/ui-state`), `XDG_CACHE_HOME`/`HOME` (default DB:
`<cache>/launcher/index.sqlite`), `XDG_RUNTIME_DIR` (default socket),
`XDG_DATA_HOME`/`XDG_DATA_DIRS` + `XDG_CURRENT_DESKTOP` (app discovery),
`STARDICT_DATA_DIR` + `HOME/.stardict/dic` (consumed by `sdcv` itself).

## Conventions & invariants (do not break)

1. **No shell, ever.** Launches use `posix_spawn[p]` with argv arrays; nothing
   user-typed is interpolated into a command string. No `system()`, no `eval`.
2. **No network while typing.** The only subprocess synthesis may spawn is the
   local `sdcv` lookup, only for `dict ` queries, only on the worker, only
   while its generation is current.
3. **Live-search discipline:** one query per keystroke, no debounce, stale
   generations dropped at every layer (engine pending slot, cooperative
   cancellation, daemon generation mapping, UI watermark).
4. **Allocation conventions** (`common.h`): fallible functions return `bool`
   (false = failure, outputs unchanged) or NULL; allocation wrappers never
   abort; the only allocations are documented growth and `*strdup` functions;
   `*_deinit` functions free owned memory, reset to the zero state, and are
   NULL/repeat-safe. No per-candidate/per-keystroke allocation in the search
   hot path (steady-state submit/scan/collect allocate nothing).
5. **Close-on-exec for fds held across spawns.** The UI auto-spawns the daemon
   while holding the instance lock/control fds; without `O_CLOEXEC`/
   `SOCK_CLOEXEC` the daemon inherits the flock’s open file description and
   keeps the lock after the UI exits (every later launch silently exits with
   no window). Same rule for any fd open at a spawn site (`spawn_daemon` uses
   no file actions and relies on CLOEXEC).
6. **Makefile object lists are explicit in three places** — adding a module
   means updating `CORE_OBJECTS`, `CLI_OBJECTS`, the test-binary recipe’s
   object list, the `$(BIN)`/test prerequisites, and `TEST_PROGRAMS` if it has
   a test. (The GUI rule also needs every linked object in its prerequisites;
   `instance.o` was missing there once and caused stale-binary installs.)
7. **Naming:** product is “Schnell”; internal headers, env vars (`LAUNCHER_*`)
   and `tools/launcher_cli.c` keep the `launcher` prefix. Match surrounding
   style (tabs, `launcher_` prefixes, snake_case).
8. **Docs drift:** `README.md`/`ARCHITECTURE.md` describe behavior at a higher
   level; this file is the agent map. Update the relevant doc in the same
   change when behavior changes.

## Tests

`make test` builds and runs 23 suites (each `tests/test_*.c` is its own binary
with its own `main`):

| Suite | Covers |
| --- | --- |
| `test_config` | `config.h` constants/weights validity |
| `test_memory`, `test_array`, `test_strbuf`, `test_string_util`, `test_logging`, `test_time` | `src/common/` utilities |
| `test_matcher` | fzy wrapper scoring/positions |
| `test_search` | Async engine vs. an in-test oracle (relevance recomputed independently — see pruning invariant above), rapid-fire superseding over 100k candidates |
| `test_ranking` | Tier/type/usage ordering, benchmark regressions (`code`→T3 Code, `terminal`→Foot, `calc`→Calculator), field-start priority |
| `test_calculator` | Lexer/parser/formatter + engine synthesis |
| `test_web` | URL encoding, `?` prefix, fallback suppression/forcing |
| `test_dictionary` | `dict ` prefix rules, JSON/plain parsing fixtures, fake-`sdcv` subprocess (argv capture, phrase as one entry, dash terms, stale-kill, timeout, missing binary), engine integration + cache |
| `test_indexer`, `test_database`, `test_watcher`, `test_index_system` | Scanner over temp trees, SQLite persistence/corruption, inotify churn/overflow, restart persistence |
| `test_applications` | XDG precedence/filtering/localisation, aliases, launching (incl. actions, terminal gating) with fake executables |
| `test_ipc` | Frame codec bounds, malformed frames, socket permissions, and full daemon+client integration over a real Unix socket in-process (fake `xdg-open`/`sdcv` scripts on a temp `PATH`, stale-generation rejection, empty-PATH failures, progressive catalogue states) |
| `test_instance` | Lock contention, wake delivery/draining, release, and the CLOEXEC regression (re-exec probe must acquire after the holder releases) |
| `test_recent_history` | MRU store: ordering, dedup move-to-front, kind-distinct keys, prune cap, persistence, corrupt-file backup/recovery |
| `test_recent` | Service-level recents: recorded only on successful app/file/dir activation (not calculator/failed), recent activation + reorder, typing/clearing transitions, restart persistence |
| `test_window_state` | Position clamp edges, surface-local drag sequences (incl. clamp overshoot/reverse with no drift), state-file roundtrip/garbage/nested-save, default-path env resolution |

Testing patterns established in the suites:

- Temp trees/dirs (`mkdtemp` under `/tmp`) for indexer/DB/IPC fixtures; clean up
  after yourselves.
- PATH manipulation with fake executable scripts is the standard way to test
  spawns (`xdg-open`, browsers, `sdcv` argv capture); restore `PATH`/`env`
  afterwards — suites share the host environment.
- `test_instance` isolates the real guard with `LAUNCHER_SOCK` pointing at a
  temp socket path. IPC tests construct the real service + server thread +
  client in-process.
- Prefer the public API and real behavior over mocks; the only “mocks” are
  fake executables on `PATH` and temp filesystem trees.

Before sending changes: `make test` green, plus the ASan/UBSan and TSan builds
above (delete `build/debug` between sanitizer switches).

## Known limitations

- Wayland/layer-shell only; one UI client at a time; window opens on the first
  output (no focused-output concept).
- Calculator/dictionary clipboard copy can be dropped by niri when the
  short-lived client exits (value/definition also goes to stderr).
- Daemon memory and common-token file-query latency grow with catalogue size
  (~54 MB RSS / ~100 ms at 100k entries; see README benchmarks).
- `dict` needs `sdcv` + StarDict data installed (see Requirements in README);
  without them the row explains the absence instead of failing silently.

## Git

Work happens on `main` (pushes go straight to `origin/main` on
`github.com/kpagnivesh2011-png/Schnell-launcher`). Keep commits focused and
describe behavior, not just files. Run the full test suite before committing.
