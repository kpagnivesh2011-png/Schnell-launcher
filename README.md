# Schnell

**A fast, minimal, keyboard-first launcher for Linux/Wayland.** Search
applications and indexed files, calculate, or fall back to the web — with
results that update after every character you type. For people who disliked fuzzel and rofi for different reasons and just wanted a launcher.

<table>
  <tr>
    <td><img src="assets/schnell-icon.svg" width="128" alt="Schnell icon"></td>
    <td><img src="assets/schnell-logo.svg" alt="Schnell wordmark"></td>
  </tr>
</table>

- **Fast.** First frame in ~58 ms on a 2-core Celeron J1800 (Fuzzel 288 ms, Rofi 682 ms in the same test).
- **Live.** One query per keystroke. No Enter-to-search, no debounce, stale results are dropped.
- **Native file search.** Indexed in SQLite and kept current incrementally via inotify.
- **Honest.** Partial results are labelled (`indexing…`) until the catalogue is complete.
- **Safe.** Launches use `posix_spawn` with an argv array. Nothing is ever passed through a shell.

> **Status:** early but usable. The search core, the daemon/IPC protocol and
> a minimal Wayland UI are complete. The UI is keyboard-only, with no icons
> and no settings screen.

## Screenshots

![Schnell searching for "t3" — files, directories and the T3 Code application in one list, with matched text highlighted](assets/schnell.png)

Searching for `t3`: directories, files and the T3 Code app in a
single live list, with the matched characters highlighted.

## Compatibility

- Linux, **Wayland only**.
- Your compositor must implement **`wlr-layer-shell`** (`zwlr_layer_shell_v1`).
  Schnell is developed and benchmarked on **niri**. Other compositors that
  implement the protocol (Sway, Hyprland, river, KDE Plasma) should work but
  are untested. **GNOME (Mutter) does not implement it, so Schnell will not
  run there.**

### Known limitations

- **Multi-monitor:** Wayland has no "focused output", so Schnell opens on
  the first output it sees. That is the focused one on typical single-monitor setups.
- **Clipboard on niri:** the calculator result is copied to the Wayland
  selection, but niri drops it when the short-lived client exits and your previous
  clipboard returns. The exact value is also printed to stderr.
- **Large catalogues:** the daemon's memory grows with the number of indexed
  files (~16 MB at ~17k entries, ~54 MB RSS at ~101k), and queries made of very
  common tokens are slower at that size (~100 ms at 100k entries).
- **One UI client at a time** is served by the daemon.

## Install

```sh
git clone https://github.com/kpagnivesh2011-png/Schnell-launcher.git schnell
cd schnell
make
```

`make` builds `schnelld` (daemon), `schnell-cli` (terminal harness) and, when
the Wayland dependencies are present, the `schnell` GUI (see
[Requirements](#requirements)).

To install, keep `schnell` and `schnelld` **in the same directory**, since the
client auto-starts the `schnelld` that sits next to it:

```sh
install -m755 build/release/schnell build/release/schnelld ~/.local/bin/
```

### Bind it to a key

For niri (`~/.config/niri/config.kdl`):

```kdl
binds {
    Alt+A hotkey-overlay-title="Schnell" { spawn "schnell"; }
}
```

### Daemon start-up

By default you don't need to do anything. If the socket is missing, `schnell`
spawns `schnelld` detached and retries for a few seconds, with the empty UI
already on screen. To run the daemon as a user service instead:

```sh
mkdir -p ~/.config/systemd/user
cp packaging/systemd/schnelld.service ~/.config/systemd/user/
systemctl --user enable --now schnelld
```

## Usage

Open Schnell and start typing. The first result is pre-selected.
Launching it again while it is already open just focuses the
existing window (query untouched) instead of opening another.

With an empty query, Schnell shows your recent activity instead:
the applications you launched and files/directories you opened
through Schnell, most recent first (deduplicated; reopening an
item moves it to the top). It is recorded only after a successful
activation, persisted by the daemon, and typing switches straight
back to normal search results; clearing the query brings recents
back. With no history yet, the empty state is unchanged.

The window can be dragged with the mouse by the thin strip with
three dots at the very top; the position is remembered across
launches and always clamped fully on screen. Everything else
keeps its behaviour (typing, row clicks, wheel).

| You type | You get |
| --- | --- |
| `firefox`, `term` | Matching applications (name, keywords, executable, aliases) |
| `report pdf` | Matching indexed files and directories |
| `2+2*3`, `(1+2)^3`, `7 % 3` | A calculator result (`+ - * / % ^`, parentheses, unary signs) |
| text with no good local match | `Search Google for "…"` as the last result |
| `?hello` | Forces the Google result to the top; local results still search `hello` |
| `dict serene` | First definition from your local `sdcv` dictionaries, inline at the top (local results for `serene` below); requires `sdcv` plus a StarDict dictionary installed |

Enter activates the selected result: applications launch, files open with
`xdg-open`, Google opens in your default browser, and calculator results copy
the value (dictionary results copy the definition the same way). If activation fails (e.g. no browser available), the error goes to
stderr and the UI stays open so you can pick another result.

Alt+Space runs the alternate action for the selected result instead:
applications open on the workspace below the current one (the daemon launches
the app, then moves its window below with `niri msg` once it appears and
focuses that workspace), and files/directories open their containing folder
in your default file manager.
Calculator, web and dictionary results have no alternate action and report
an error, leaving the UI open.

### Keybindings

| Key | Action |
| --- | --- |
| Any printable key | Edit the query; results update immediately |
| Backspace / Delete | Edit the query |
| Up / Down | Move the selection (wraps around) |
| Enter | Activate the selected result |
| Alt+Space | Alternate activation (app: workspace below; file/dir: containing folder) |
| Escape | Close |
| Ctrl+A | Select all (the next printable key replaces the query) |
| Ctrl+C / Ctrl+V | Copy the query or selection / paste from the Wayland selection |

## Configuration

`schnelld` accepts flags, and some can also be set through environment variables
that the auto-started daemon inherits:

| Flag | Environment variable | Purpose |
| --- | --- | --- |
| `--db` | `LAUNCHER_DB` | SQLite index database path |
| `--root` | `LAUNCHER_ROOT` | Directory tree to index for file search |
| `--app-dir` | n/a | XDG-style data directory to discover applications from (`<dir>/applications`) |
| `--socket` | `LAUNCHER_SOCK` | IPC socket path (set it for both client and daemon) |
| n/a | `LAUNCHER_DAEMON_BIN` | Client override for the `schnelld` binary to auto-start |
| n/a | `LAUNCHER_UI_STATE` | Window-position state file (default `$XDG_CONFIG_HOME/launcher/ui-state`) |

<!-- TODO: document where users configure aliases, exclude patterns and
     symlink-following, which the architecture doc describes at the library level. -->

> **Naming note:** `Schnell` is the user-facing name. Internal headers
> (`include/launcher/`), environment variables (`LAUNCHER_*`) and the CLI
> harness source still use the `launcher` prefix.

Run `schnelld --help` and `schnell --help` for the full option lists.

## Benchmarks

Measured on one machine (Celeron J1800, 2 cores, under load) against
**Fuzzel 1.15** and **Rofi 2.1.2** with their normal user configs.

| | Schnell | Fuzzel | Rofi |
| --- | --- | --- | --- |
| Warm first frame (median) | **58 ms** | 288 ms | 682 ms |
| First frame, daemon stopped | 59 ms (results stream in) | n/a (no daemon) | n/a (no daemon) |
| Response while typing | ~1–10 ms backend for most queries | ~290 ms frame | 373–687 ms frame |
| Native indexed file search | **Yes** | No (external `find`/dmenu) | No (cwd browser only) |
| Calculator + web fallback | Built in | No | No |
| Memory while open | GUI ~11 MB RSS + daemon 16 MB PSS | 25 MB PSS | 38 MB PSS |
| Idle CPU | <0.3% of one core | 0.00% | ~1% of one core |

**Details and caveats**

- Fuzzel/Rofi figures are their preset-filter GUI launches. Their result
  lists were not read back, so **no ranking comparison is claimed**.
- Schnell backend timings: `code` 6 ms, `terminal` 7 ms, `calc` 9 ms; worst
  measured app query ~25 ms.
- File search at 100k entries: rare or absent term ~3 ms, broad ~23 ms,
  common token ~104–120 ms.
- Ranking sanity checks: `code` → the "T3 Code" app first, `terminal` →
  kitty/Foot first, `calculator` and `foot` → the matching app first.
- Memory is quoted as RSS or PSS as measured; the daemon is the cost of being
  always-on.

In short: Schnell opens 5–12× faster than the incumbents, answers most queries
in single-digit milliseconds and is the only one of the three with native indexed
file search. The trade-offs are a small always-on daemon and slower
common-token file queries at very large catalogues.

## How it works

```text
  schnell (short-lived Wayland client)          schnelld (per-user daemon)
  ┌──────────────────────────────┐   Unix     ┌──────────────────────────────┐
  │ input · keyboard · rendering │◄──socket──►│ search engine (fzy + ranking)│
  └──────────────────────────────┘  (IPC v1)  │ application catalogue        │
                                              │ file index (SQLite + inotify)│
                                              └──────────────────────────────┘
```

The daemon keeps the index, application catalogue and search engine warm, so
the UI can appear in a few frames and stream results in. See
[docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) for module-by-module details
(matcher, async engine, ranking, scanner, database, watcher, IPC protocol and UI).

## Requirements

- Linux
- A C17 compiler (`cc` by default; GCC and Clang are supported)
- GNU Make
- SQLite 3 (core, daemon, CLI)

For the `schnell` GUI additionally: `wayland-client`, `cairo`, `xkbcommon`,
`freetype2`, `fontconfig`, `pixman-1`, `wayland-protocols` and
`wayland-scanner` (all probed via pkg-config). If any are missing, `make` still
builds the daemon, CLI and tests and prints a notice that the GUI was skipped.

Optional, for the `dict <word>` inline dictionary only: `sdcv` and a
StarDict-format dictionary (for example WordNet) under
`/usr/share/stardict/dic` or `~/.stardict/dic`. Without them, `dict …`
rows report that no definition is available; everything else works
without them. (`sdcv` ≥ 0.5.2 is preferred for its JSON output; older
versions fall back to parsing its plain-text output.)

## Building and testing

| Command | Effect |
| --- | --- |
| `make` | Build `schnelld`, `schnell-cli` and (when possible) `schnell` into `build/release/` |
| `make debug` | Build with `-O0 -g` into `build/debug/` |
| `make release` | Build optimized (`-O2 -DNDEBUG`) into `build/release/` |
| `make ui` | Build only the `schnell` GUI |
| `make cli` | Build `schnell-cli` |
| `make test` | Build and run the unit tests |
| `make cli-test` | Smoke-test the CLI against a temporary tree |
| `make clean` | Remove `build/` |

Use another compiler with `make CC=clang`. Debug and release use separate
directories, so switching modes needs no `make clean`. Warnings are errors
(`-Wall -Wextra -Wpedantic -Werror -Wshadow -Wconversion`).

Sanitizer builds work by overriding `CFLAGS` (include `-pthread`):

```sh
# AddressSanitizer + UBSan
make MODE=debug CFLAGS="-std=c17 -Wall -Wextra -Wpedantic -Werror -Wshadow -Wconversion -pthread -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer" test

# ThreadSanitizer
make MODE=debug CFLAGS="-std=c17 -Wall -Wextra -Wpedantic -Werror -Wshadow -Wconversion -pthread -O1 -g -fsanitize=thread -fno-omit-frame-pointer" test
```

### Trying the core without the GUI

`schnell-cli` wires up the index, applications and search engine in a terminal:

```sh
./build/release/schnell-cli --wait-for-scan --query firefox
printf '2+2\n?hello\n' | ./build/release/schnell-cli --stdin \
    --db /tmp/index.sqlite --root ~/src --app-dir ~/.local/share
./build/release/schnell-cli            # interactive terminal UI
```

Useful flags: `--repeat N` (median/p95 timings), `--wait-for-scan`
(deterministic runs) and `--execute` (actually perform actions). Index and
resource statistics go to stderr.

## Contributing

Run `make test` before sending changes, and ideally the ASan/UBSan and TSan
builds above. Code is C17 with warnings as errors, no shell invocation for
launching, and no per-keystroke allocation in the search hot path. Read
[docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) first for the module layout and conventions.

## Licence

GNU General Public License version 3 (see `LICENSE`).
Third-party code: the vendored [fzy](https://github.com/jhawthorn/fzy)
scoring code under `vendor/fzy/` is MIT-licensed.
GNU General Public License version 3 (see `LICENSE`).
Third-party code: the vendored [fzy](https://github.com/jhawthorn/fzy)
scoring code under `vendor/fzy/` is MIT-licensed.
