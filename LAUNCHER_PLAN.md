# Launcher — Project Blueprint

> **Status:** Project plan / implementation specification  
> **Version:** 0.1  
> **Target:** Linux, Wayland-first  
> **Primary implementation language:** C17  
> **First delivery:** Search core and CLI benchmark; UI comes later  
> **Project name:** Not chosen yet

---

## 0. Project Summary

Build a small, extremely responsive, keyboard-first Linux launcher that combines application search, file search, calculator results, and a Google fallback in one live search interface.

The launcher must update its results after **every character typed**. Pressing Enter must select or execute the highlighted result; it must not be required to start a search.

The product should feel as immediate as Fuzzel while doing substantially more. It must remain minimal, visually deliberate, low-overhead, predictable, and useful without an internet connection.

The implementation starts with a testable C search core. The indexer, application discovery, calculator, and fallback are integrated into that core. Only after the core has measurable performance should the project receive its final Wayland interface and visual customization.

### The one-sentence product definition

**A fast, minimal Linux launcher that searches applications and files, calculates expressions, and offers web search — continuously, locally, and without making the user press Enter to see results.**

---

# 1. Product Philosophy

These principles are product requirements, not optional aesthetic preferences.

## 1.1 Instant feedback

- Every character typed updates the query immediately.
- Search must begin as soon as the input changes.
- Results must appear while the user is typing, not after Enter.
- Enter only activates the currently selected result.
- Older search work must never overwrite results for a newer query.
- A slow index, a database operation, or an icon load must never freeze keyboard input.
- The interface should show useful partial results rather than waiting for every provider to finish.

## 1.2 Minimalism

- One search field and one compact result list.
- No dashboard, home screen, feed, news panel, widgets, or decorative content.
- No unnecessary tabs or mode selectors.
- No settings interface until the core product is working.
- Keep the number of visible results small and relevant.
- Every visible element must help the user search, identify, select, or act on a result.

## 1.3 Speed over feature count

- Do not add a feature if it makes the common search path slower without a clear benefit.
- Do not perform disk traversal for every keypress.
- Do not perform network requests while typing.
- Do not decode icons or thumbnails on the search thread.
- Do not repeatedly parse desktop files or reload the index for each query.
- Measure performance before adding optimization complexity.

## 1.4 Keyboard-first interaction

- The complete main workflow must be usable without a mouse.
- The result list must respond to Up and Down.
- Enter activates the selected result.
- Escape closes the launcher.
- Keyboard focus must remain in the search field unless the user deliberately navigates results.
- Mouse support is allowed, but it must not be necessary.

## 1.5 Local-first and privacy-conscious

- Application and file search happen locally.
- File paths and search history stay on the machine.
- No telemetry, analytics, cloud index, AI service, or online suggestion service.
- Google is opened only after the user selects the explicit web-search result.
- Typing a query must never silently send it over the network.

## 1.6 Predictable behaviour

- The same query should produce consistent results unless the index or usage history changes.
- Exact application matches should not be buried under weak file matches.
- The web fallback must not displace a good local result.
- Search ranking must be explainable and testable.
- Launching a file or application must use safe argument handling, never shell-string execution.

## 1.7 Core before customization

The project is developed in this order:

1. Search engine.
2. File indexer.
3. Application discovery and launching.
4. Calculator and web fallback.
5. Performance and correctness testing.
6. Minimal Wayland UI.
7. Appearance customization and optional conveniences.

No theme editor, animation system, plugin framework, or elaborate configuration layer is part of the initial core.

---

# 2. Target Platform and Scope

## 2.1 Initial platform

- Linux.
- Wayland-first.
- Primary development and testing environment: Arch Linux with the niri compositor.
- Use standard Linux facilities where possible.
- Avoid depending on one particular desktop environment.

The initial UI should use the Wayland layer-shell protocol. On niri, the layer choice must be tested with fullscreen windows; niri's layer-shell documentation notes that the overlay layer is the layer that remains visible above fullscreen windows. The launcher should use the appropriate overlay behaviour rather than assuming the top layer is always sufficient.

## 2.2 Explicit non-goals for version 1

The following are deliberately excluded from the first release:

- AI search or AI-generated suggestions.
- Searching inside document contents.
- Full-text indexing of PDFs, source code, or office documents.
- Thumbnail previews.
- A built-in file manager.
- A plugin marketplace.
- Cloud synchronization.
- Online suggestions or search-as-you-type requests to Google.
- System settings panels.
- A general command palette for arbitrary shell commands.
- A custom desktop environment or panel.
- A large extension API.
- Extensive theming or animation controls.

These may be reconsidered later, but none is needed to prove the core launcher.

---

# 3. Required Features

## 3.1 Live unified search

The search field is the main interface. Every query update is sent to the search core immediately.

Search providers:

1. Applications.
2. Files and directories.
3. Calculator.
4. Google fallback, only when local results are not sufficiently relevant or when explicitly requested in a later version.

The results from these providers are presented in one ordered list. The interface may label result types, but it must not force the user to switch tabs.

### Required live-search behaviour

For a query typed as `firefox`:

| Input | Required behaviour |
|---|---|
| `f` | Show the best available matches for `f`. |
| `fi` | Recompute and update the list. |
| `fir` | Recompute and update the list. |
| `fire` | Recompute and update the list. |
| `firef` | Recompute and update the list. |
| `firefox` | Show the strongest matches for the complete query. |

The same rule applies to deletion, cursor edits, pasted text, and replacing the whole query.

### Query lifecycle

- The UI assigns a monotonically increasing query generation number.
- Each query request includes that generation number.
- The search engine checks whether the query is stale while processing candidates.
- A newer query supersedes older unfinished work.
- Results are published only if their generation still matches the latest query.
- The system must not create an unbounded queue of obsolete queries.
- The most recent query always receives priority.

The initial implementation may use a single search worker with cooperative cancellation. A thread pool is not automatically better for this workload; it must be justified by benchmarks.

## 3.2 Application search

Discover installed applications through XDG desktop-entry locations.

Expected search fields:

- Display name.
- Generic name, where present.
- Comment or description, where useful.
- Desktop-file name.
- Executable name, where safely available.
- Keywords, where present.
- User-defined aliases in a later configuration phase.

Expected behaviour:

- Find applications by partial and fuzzy name.
- Prefer exact and prefix matches.
- Handle duplicate desktop entries according to XDG precedence rules.
- Ignore entries that are hidden or marked not to be displayed in menus.
- Respect `TryExec` when validating whether an entry is usable.
- Refresh application records when relevant desktop-entry files change.
- Launch the selected application using its desktop-entry definition.

### Desktop-entry correctness

Desktop-entry `Exec` values are not generic shell commands. The implementation must parse the desktop-entry command syntax and supported field codes correctly. It must not pass the raw `Exec` string to `system()`, `popen()`, or `sh -c`.

Application launch requirements:

- Parse arguments into an argument vector.
- Handle quoting and escaping according to the Desktop Entry Specification.
- Handle or safely omit unsupported file and URL field codes when no file or URL is being supplied.
- Never execute an untrusted desktop-entry string through a shell.
- Support `Terminal=true` only through an explicitly configured terminal strategy; do not guess a terminal emulator.
- Handle malformed entries without crashing the launcher.

Desktop actions / quicklists are useful but not required for the first working version. They can be added after normal application discovery and launching are reliable.

## 3.3 File and directory search

The launcher must maintain a persistent local file index. It must not recursively scan the filesystem every time a query changes.

Search targets:

- Files.
- Directories.
- Basenames.
- Paths.
- Extensions as a useful secondary signal.

The matching system should primarily rank by filename, while still allowing the path to contribute. For example, a file in `~/Projects/launcher/` should be discoverable through either its filename or a useful part of its path.

### Initial indexing roots

Default root:

- The user's home directory.

Additional roots:

- User-configured directories, added in the configuration phase.

Do not scan the entire machine by default. System directories such as `/proc`, `/sys`, `/dev`, `/run`, and unrelated mounted filesystems must not be traversed as part of the default home index.

### Ignore behaviour

The indexer must support exclusions. At minimum:

- Avoid common high-volume directories such as `.git` internals, `node_modules`, build output, caches, and temporary directories.
- Respect user-defined ignore patterns.
- Support `.ignore` and `.gitignore` rules as an explicit indexing goal.
- Keep ignore matching deterministic and covered by tests.
- Do not claim full Git ignore compatibility until the required precedence, negation, directory, and anchoring behaviours are implemented and tested.

Hidden files should remain discoverable because dotfiles are important in developer workflows. Noisy hidden directories can be excluded by default. A future visibility toggle can hide or reveal hidden entries without changing the underlying database.

### Symlink and permission policy

- Do not recursively follow directory symlinks by default.
- A symlink itself may be indexed as an entry.
- Avoid symlink loops.
- Skip paths that cannot be read; do not terminate the entire scan.
- Treat permission errors as recoverable per-entry errors.
- Make mount-boundary behaviour explicit and configurable later.

### File result actions

For a selected file or directory, support:

- Open with the default application.
- Reveal in the file manager, if a reliable desktop integration is available.
- Copy the absolute path, as a later convenience.
- Open with another application, as a later convenience.

The first working version only needs reliable default opening and directory opening. Extra actions must not complicate the normal Enter workflow.

## 3.4 Calculator

The calculator is a first-class search provider, not a separate application.

Examples:

- `25 * 4` → `100`
- `(12 + 8) / 5` → `4`
- `2^10` → `1024`
- `15.5 * 3` → `46.5`

Initial supported syntax:

- Addition.
- Subtraction.
- Multiplication.
- Division.
- Modulo, if implemented with clear semantics.
- Parentheses.
- Decimal numbers.
- Unary plus and minus.
- Exponentiation, if operator precedence and associativity are tested.

Requirements:

- Use a small arithmetic parser; do not use `eval` or a shell.
- Reject malformed expressions safely.
- Detect division by zero and non-finite results.
- Do not crash on very long or adversarial input.
- Format results cleanly without unnecessary trailing zeros.
- Show the result live while the expression is being typed.
- Mark the result as a calculator item so Enter can copy or accept the displayed result.

The calculator should not steal normal text queries. Only display a calculator result when the input parses as a valid expression and the expression is sufficiently unambiguous.

## 3.5 Google fallback

Google search is a fallback, not a search provider that runs on every keystroke.

Behaviour:

- If there is no sufficiently relevant application or file result, display an item such as `Search Google for "query"`.
- The fallback must be visible without requiring the user to press Enter first.
- Selecting the fallback opens the default browser with a properly URL-encoded Google query.
- Do not open a browser automatically.
- Do not make network requests while the user is typing.
- Do not place a weak Google result above a strong local match.
- Handle an empty or whitespace-only query without producing a web result.

The threshold for showing the fallback is a ranking policy. It should be tested using real queries, rather than relying on one arbitrary fuzzy-score constant copied from another application.

A future explicit prefix such as `?` may force a web-search result, but this is not needed to complete the first core milestone.

## 3.6 Keyboard controls

Required controls:

| Key | Behaviour |
|---|---|
| Character / paste | Update query and results immediately. |
| Backspace / Delete | Update query immediately. |
| Up | Select previous result. |
| Down | Select next result. |
| Enter | Activate selected result. |
| Escape | Close launcher. |

Additional keyboard conveniences can be added later. They must not make the basic interface harder to learn.

## 3.7 Recent and frequent results

Recent-use ranking is useful, but it must never overwhelm relevance.

Proposed rule:

- Exact match beats recent-use boost.
- Strong prefix match beats a weak fuzzy match with a recent-use boost.
- Recent and frequent usage only act as small tie-breakers among reasonably relevant results.
- Usage history stays local.

This feature can be implemented after the first ranking baseline is measured.

---

# 4. Technical Decisions

## 4.1 Language: C17

C17 is the selected implementation language.

Reasons:

- Very short compile-test cycles.
- Native code with minimal runtime overhead.
- Direct access to Linux system interfaces.
- Mature support for Wayland, SQLite, pthreads, and filesystem APIs.
- No garbage collector or mandatory managed runtime.
- Suitable for a compact, long-lived Linux utility.

Rust is deliberately not selected because its compile-time and development-cycle overhead is disliked for this project. The goal is to make iteration pleasant and fast, not to win a language benchmark.

### C coding rules

- Prefer clear, small functions over clever abstractions.
- Use explicit ownership rules for allocated memory.
- Check allocation, file, socket, and database errors.
- Avoid global mutable state except for tightly controlled process-wide state.
- Keep public headers small.
- Avoid premature micro-optimizations.
- Use sanitizers during development.
- Treat warnings as defects, but keep compiler-specific flags isolated.
- Use fixed-size buffers only when their limits are explicit and safely checked.
- Never assume filesystem paths fit in `PATH_MAX` for all internal operations; use dynamically sized buffers where appropriate.

## 4.2 Build system: Make

Use a straightforward Makefile.

Required build targets:

- `make` — build the current targets.
- `make debug` — build with debug information and low optimization.
- `make release` — build optimized binaries.
- `make test` — run unit and integration tests.
- `make bench` — run repeatable search and index benchmarks.
- `make clean` — remove generated build output.

Use compiler-generated dependency files (`-MMD -MP`) so header changes rebuild the correct objects. Avoid generating a new build system for every small change.

GCC and Clang should both be supported where practical. The first development environment can use the compiler already installed on the target Linux system.

## 4.3 Fuzzy matching: fzy algorithm

Use the C implementation of the fzy fuzzy-matching/scoring algorithm as the initial matcher.

Reference: https://github.com/jhawthorn/fzy

Why:

- It is already implemented in C.
- Its scoring prefers consecutive character matches.
- It gives useful weight to word boundaries and path separators.
- It is designed to rank what the user likely intended, not merely count matching characters.
- The upstream project is MIT-licensed.

Implementation policy:

- Reuse or vendor only the required matching/scoring code, not the terminal UI.
- Preserve the upstream license and attribution if code is copied.
- Wrap the matcher behind the project's own small API so the algorithm can be replaced later.
- Benchmark with both application names and realistic file paths.
- Do not assume that a fuzzy score alone is a perfect relevance metric; exact and prefix matches need explicit ranking treatment.

## 4.4 Persistent storage: SQLite

Use SQLite as the durable file-index database.

Reasons:

- Small embedded dependency.
- No separate database server.
- Transactional updates.
- Persistent index across launcher openings and restarts.
- Suitable for storing file metadata and index state.

Use prepared statements and batched transactions. Enable WAL mode where appropriate and measure its behaviour on the actual target filesystem.

SQLite is the persistent source of truth; it should not automatically be queried for every candidate on every keypress. The daemon should maintain a compact in-memory search representation and use SQLite for durable storage and recovery.

### Why FTS5 trigram is not the primary fuzzy matcher

SQLite FTS5's trigram tokenizer is useful for substring search, but full-text trigram queries shorter than three Unicode characters do not match rows. This makes it insufficient as the only search path for a launcher that must show useful results after the first character. It may be evaluated as an auxiliary candidate filter later, but the first implementation uses the fzy matcher over an in-memory catalogue.

Reference: https://www.sqlite.org/fts5.html

## 4.5 Filesystem discovery and updates

Use native Linux filesystem facilities:

- `openat()` / `fdopendir()` / `readdir()` for controlled traversal.
- `fstatat()` or equivalent metadata lookup.
- `inotify` for filesystem change notifications.
- `epoll` or a simple poll-based event loop for monitoring descriptors and IPC.
- `pthread` for separating scanning and search work from UI-facing communication.

The indexer must not block the UI or the daemon's query handling while doing a large initial scan.

### Why a custom indexer

A standalone `plocate` or `locate` database is not selected as the main search engine because the launcher needs interactive fuzzy ranking and useful one-character queries. A filesystem traversal command such as `fd` is useful for comparison and testing, but the launcher must not spawn a full filesystem traversal for each query.

The first indexer will be purpose-built around this product's requirements: predictable roots, explicit exclusions, persistent records, update notifications, and an in-memory candidate catalogue.

## 4.6 Application discovery

Read `.desktop` files from the standard XDG application directories and user application directory.

Follow the Freedesktop Desktop Entry Specification:

https://specifications.freedesktop.org/desktop-entry/latest-single/

The implementation should keep desktop-entry parsing separate from application search and launching. This makes the parser testable and prevents launch-specific behaviour from leaking into ranking code.

## 4.7 Concurrency model

Keep concurrency minimal and deliberate.

Initial roles:

- Indexing worker: performs initial scans and filesystem reconciliation.
- Watcher/event loop: receives inotify events and schedules database/cache updates.
- Search worker: matches the latest query against the in-memory catalogue.
- IPC/UI event loop: transfers requests and results without doing expensive work.

The UI thread never traverses directories, performs database migrations, runs fuzzy matching across the full catalogue, or waits for icon decoding.

Do not create one thread per query. Do not allow obsolete work to accumulate. New queries supersede older search generations.

---

# 5. Process Architecture

## 5.1 Proposed process split

Use two executables from the same codebase:

1. `launcherd` — small per-user background service that owns the index, watches filesystem changes, discovers applications, and answers search requests.
2. `launcher` — short-lived Wayland UI client that displays the search surface, sends query updates, and receives result updates.

This avoids keeping a full UI toolkit and surface alive all day just to keep the file index updated.

### Daemon behaviour

- Starts with the user's graphical session through a systemd user service where available.
- Can be started on demand if the service is not running.
- Owns the SQLite database and filesystem watches.
- Maintains the compact in-memory search catalogue.
- Publishes application and file results for each query.
- Does not connect to the display server.
- Does not make network requests.
- Must have a clean shutdown and database recovery path.

### UI client behaviour

- Connects to the daemon over a local Unix-domain socket.
- Displays immediately and keeps keyboard input responsive.
- Sends every changed query with a generation number.
- Receives partial or complete result updates.
- Renders only the current query generation.
- Closes after selection or Escape.

If the daemon is not yet ready, the launcher should still show the search field and allow application/calculator results to appear as soon as their local data is ready. It must not freeze while starting the service.

### IPC

Use a local Unix-domain socket with a small versioned message format.

Requirements:

- Explicit protocol version.
- Length-prefixed messages.
- Query generation identifier.
- Bounded message and result sizes.
- Safe handling of disconnects and malformed data.
- Socket permissions restricted to the current user.
- No TCP listener.

Do not introduce a large JSON dependency solely for local IPC. A small binary protocol or a carefully bounded line protocol is sufficient. Document the protocol before the UI is implemented.

## 5.2 Indexer lifetime and freshness

A persistent watcher is needed if the index is expected to remain current while the UI is closed. The daemon therefore stays in the user session, but it must be substantially lighter than a hidden full launcher window.

The service should:

- Watch indexed directories.
- Add watches for newly created directories.
- Remove watches for deleted or moved directories.
- Coalesce bursts of events before committing updates.
- Handle rename cookies where available.
- Detect watch invalidation.
- Recover from inotify queue overflow by scheduling reconciliation or a full scan of affected roots.
- Periodically reconcile if required for correctness, but never run aggressive full scans at short intervals.

The database remains usable if the daemon is stopped unexpectedly. On the next start, the service should validate its state and reconcile changes rather than blindly trust stale watch state.

---

# 6. Search and Ranking Design

## 6.1 One query, multiple providers

The search core accepts a query and returns a unified result list.

Each result has at least:

- Stable result ID.
- Result type (`application`, `file`, `directory`, `calculator`, `web`).
- Primary display title.
- Secondary description or path.
- Match score / ranking fields.
- Action identifier and action payload.
- Query generation that produced it.

Do not make the UI understand desktop-entry parsing, SQLite rows, calculator syntax, or URL encoding. The UI receives ready-to-display result objects and action identifiers.

## 6.2 Ranking order

Initial ranking signals:

1. Exact normalized title match.
2. Exact basename / application-name match.
3. Prefix match.
4. Strong fzy score.
5. Word-boundary and consecutive-character bonuses from fzy.
6. Match quality in the basename before match quality in the full path.
7. Small recent/frequent-use adjustment, only after relevance is established.
8. Result-type tie-breakers.

Suggested default type preference:

- Exact application match should rank above a same-named desktop file.
- Exact file match should remain easy to find when the query includes a path or extension.
- Calculator output should appear prominently when the whole query is a valid arithmetic expression.
- Web fallback belongs at the bottom and only appears when local confidence is low.

These are starting rules, not hardcoded eternal truths. Build a test corpus of expected rankings and adjust from real use.

## 6.3 Candidate matching and performance

The first implementation can score the in-memory catalogue with fzy and maintain only the top N results using a bounded top-K structure rather than sorting every candidate fully.

Before adding complex indexing structures, benchmark:

- 1,000 entries.
- 10,000 entries.
- 50,000 entries.
- 100,000 entries.
- Larger synthetic catalogues if practical.

Measure one-character, two-character, long, no-match, and path-like queries.

If full-catalogue scans miss the latency target, add a measured candidate-generation layer (for example, first-character buckets or compact character postings). Do not introduce an elaborate secondary index before the benchmark proves it is necessary.

## 6.4 Result count

The UI should show a small number of results, initially around 6–8. The search core may keep a larger top-K pool so the UI can scroll without another full search.

Do not fill the list with weak matches merely to make it look busy.

---

# 7. File Index Design

## 7.1 Database location

Use standard XDG paths:

- Database/cache: `$XDG_CACHE_HOME/<app-id>/index.sqlite`, falling back to `~/.cache/<app-id>/index.sqlite`.
- Persistent user state and usage history: `$XDG_STATE_HOME/<app-id>/`, falling back to `~/.local/state/<app-id>/`.
- Configuration, when introduced: `$XDG_CONFIG_HOME/<app-id>/`, falling back to `~/.config/<app-id>/`.

The index is rebuildable and should be treated as cache data. Usage history is state data. User preferences are configuration data.

## 7.2 Initial schema proposal

The exact schema may change, but it should cover these fields:

```sql
CREATE TABLE files (
    id            INTEGER PRIMARY KEY,
    path          TEXT NOT NULL UNIQUE,
    basename      TEXT NOT NULL,
    parent_path   TEXT NOT NULL,
    extension     TEXT,
    kind          INTEGER NOT NULL,
    size_bytes    INTEGER,
    mtime_ns      INTEGER,
    device_id     INTEGER,
    inode_number  INTEGER,
    indexed_at    INTEGER NOT NULL
);

CREATE INDEX files_basename_idx ON files(basename);
CREATE INDEX files_parent_idx ON files(parent_path);
CREATE INDEX files_kind_idx ON files(kind);
```

This is a starting schema, not a promise to retain every column. Store only metadata that is useful for search, invalidation, or actions. Avoid expensive metadata collection if it does not improve the product.

## 7.3 In-memory catalogue

The daemon should maintain a compact search catalogue derived from SQLite.

Possible representation:

- A contiguous string arena for filenames and paths.
- A compact array of records containing offsets and lengths.
- Small flags for file type and hidden status.
- Stable database IDs for retrieving details when a result is selected.

Avoid one large heap allocation per string if a packed representation is practical. Do not retain large metadata structures that the search path does not use.

The in-memory structure is an optimization. SQLite remains the durable index and recovery source.

## 7.4 Initial scan algorithm

1. Resolve allowed index roots.
2. Start a background recursive scan.
3. Apply exclusion and ignore rules before descending into directories.
4. Collect only useful metadata.
5. Insert or update records in batches.
6. Publish the updated in-memory catalogue incrementally or at safe batch boundaries.
7. Record scan completion and root state.
8. Continue monitoring filesystem changes.

The launcher must be able to return application and calculator results while an initial file scan is still running.

## 7.5 Update algorithm

- File create: add or update the path.
- File delete: remove the path.
- File modify: update stored metadata only when relevant.
- Directory create: add a watch and scan the new subtree.
- Directory delete: remove descendants and watch state.
- Rename: update the affected path and descendants as needed.
- Watch overflow or lost events: reconcile affected roots.

Debounce/coalesce filesystem events to prevent thousands of redundant database writes during bulk operations. Search query updates, however, must remain immediate; filesystem-event batching must never be confused with query debouncing.

---

# 8. Application Index Design

## 8.1 Sources

Read desktop entries from the XDG application locations, including system data directories and the user's local application directory.

Respect XDG directory precedence and desktop-entry visibility rules.

## 8.2 Application record

Each application record should hold:

- Desktop-file ID / relative desktop-file path.
- Display name.
- Generic name.
- Comment.
- Keywords.
- Icon name or icon reference.
- Exec representation parsed into a safe form.
- TryExec state.
- Visibility flags.
- Desktop environment restrictions, if relevant.
- Optional desktop actions in a later milestone.

## 8.3 Parsing and launch safety

- Parse desktop-entry files as structured key/value data.
- Handle localized names with a predictable locale fallback.
- Correctly handle the main `[Desktop Entry]` group.
- Do not treat desktop-entry syntax as shell syntax.
- Do not use a shell to launch the app.
- Use `posix_spawn()` / `posix_spawnp()` or a carefully managed `fork()` + `execve()` path.
- Sanitize or deliberately set environment variables only where required.
- Report launch failure without crashing the daemon or UI.

Application records should refresh when desktop-entry files are installed, removed, or changed.

---

# 9. Calculator Design

The calculator is a pure core module with no UI dependency.

Proposed API shape:

```c
bool calculator_evaluate(
    const char *expression,
    double *out_value,
    char *error_message,
    size_t error_message_size
);
```

The exact signature can change, but the module must be independently unit-testable.

Implementation requirements:

- Tokenizer and parser, not `eval`.
- Explicit operator precedence.
- Explicit handling of unary operators.
- Bounded recursion or an iterative parser to resist deeply nested input.
- Finite-number checks.
- Division-by-zero handling.
- Stable numeric formatting.
- No locale-dependent decimal syntax surprises; initial parsing should define `.` as the decimal separator.

The calculator result becomes a normal result object. The UI does not need a separate calculator screen.

---

# 10. Google Fallback Design

The web fallback provider is local URL construction only.

Proposed URL shape:

```text
https://www.google.com/search?q=<URL-ENCODED-QUERY>
```

Requirements:

- Correctly encode UTF-8 query text.
- Use the user's default browser through normal desktop opening facilities.
- Never concatenate raw query text into a shell command.
- Do not send requests while typing.
- Do not show the fallback for an empty query.
- Show it only if there is no sufficiently good local match, or when a future explicit web-search prefix is used.

A future setting may allow another search engine. Google is the required initial fallback.

---

# 11. User Interface Direction (After the Core)

The UI is intentionally not the first implementation milestone.

## 11.1 Rendering approach

Preferred direction: a small native Wayland client written in C, using:

- `wayland-client`.
- `zwlr-layer-shell-unstable-v1` protocol.
- `xkbcommon` for keyboard/keymap handling.
- `cairo` / `pixman` for drawing where useful.
- `fcft` or an equivalently lightweight font-rendering path.

This is close to the style of dependency stack used by lightweight Wayland launchers such as Fuzzel. The final rendering choice should be confirmed with a small prototype before the full UI is committed.

Do not make GTK4 the default merely for convenience. GTK4 plus a layer-shell integration is a viable fallback if native Wayland implementation becomes disproportionately expensive, but the dependency and memory cost must be measured before choosing it.

## 11.2 Layer behaviour

- Wayland layer-shell surface.
- Test overlay placement on niri, including while a fullscreen window is active.
- Keyboard focus must be acquired reliably when the launcher opens.
- Close cleanly when a result is selected or Escape is pressed.
- Do not steal focus when the launcher is not visible.

## 11.3 Visual direction

The initial design should be restrained:

- One centred or intentionally positioned search surface.
- One prominent input row.
- Compact result rows.
- Clear selected-row highlight.
- App/file/calculator/web type labels only where helpful.
- Consistent spacing and typography.
- Subtle transitions only if they do not affect responsiveness.
- No large borders, clutter, decorative panels, or unnecessary icons.

The initial UI is a functional shell for the search core. Fine-grained themes, custom colors, blur choices, animations, and layout settings belong to a later customization milestone.

## 11.4 Rendering performance rules

- Search result updates should not trigger full-process restarts.
- Reuse text layout and decoded icon data where practical.
- Decode icons asynchronously or lazily.
- Never block the input event loop on disk I/O.
- Redraw only what changed where practical.
- Do not make animation a requirement for opening or closing.

---

# 12. Project Structure

Proposed repository layout:

```text
launcher/
├── Makefile
├── README.md
├── LICENSE
├── .gitignore
├── include/
│   └── launcher/
│       ├── common.h
│       ├── result.h
│       ├── query.h
│       ├── search.h
│       ├── matcher.h
│       ├── database.h
│       ├── indexer.h
│       ├── watcher.h
│       ├── applications.h
│       ├── calculator.h
│       ├── web.h
│       └── ipc.h
├── src/
│   ├── common/
│   │   ├── memory.c
│   │   ├── string.c
│   │   ├── path.c
│   │   └── logging.c
│   ├── search/
│   │   ├── engine.c
│   │   ├── query.c
│   │   ├── ranking.c
│   │   ├── results.c
│   │   └── matcher_fzy.c
│   ├── indexer/
│   │   ├── scanner.c
│   │   ├── traversal.c
│   │   ├── filters.c
│   │   ├── ignore.c
│   │   ├── database.c
│   │   ├── catalogue.c
│   │   └── watcher_inotify.c
│   ├── applications/
│   │   ├── desktop_entry.c
│   │   ├── discovery.c
│   │   ├── application_index.c
│   │   └── launch.c
│   ├── calculator/
│   │   ├── lexer.c
│   │   ├── parser.c
│   │   └── format.c
│   ├── web/
│   │   └── google_url.c
│   ├── daemon/
│   │   ├── main.c
│   │   ├── service.c
│   │   └── ipc_server.c
│   ├── client/
│   │   ├── main.c
│   │   └── ipc_client.c
│   └── ui/
│       ├── wayland.c
│       ├── layer_shell.c
│       ├── keyboard.c
│       ├── input.c
│       ├── render.c
│       └── icons.c
├── vendor/
│   └── fzy/
│       ├── LICENSE
│       └── ...
├── tests/
│   ├── test_matcher.c
│   ├── test_ranking.c
│   ├── test_calculator.c
│   ├── test_desktop_entry.c
│   ├── test_ignore.c
│   ├── test_indexer.c
│   └── test_ipc.c
├── bench/
│   ├── bench_search.c
│   ├── bench_index.c
│   └── datasets/
└── packaging/
    └── systemd/
        └── launcherd.service
```

The UI directories can remain empty or absent during the core phase. The structure exists to keep the eventual UI from becoming entangled with search, indexing, and launching logic.

---

# 13. Module Boundaries and APIs

The exact function signatures should be finalized as implementation begins, but module responsibilities must stay clear.

## 13.1 Search engine

Responsibilities:

- Accept query updates.
- Query application and file catalogues.
- Invoke the calculator parser when applicable.
- Rank and merge results.
- Append Google fallback when the relevance policy requires it.
- Return bounded result lists tagged with the query generation.

It must not:

- Draw UI.
- Open windows.
- Traverse the filesystem.
- Execute arbitrary shell commands.

## 13.2 Indexer

Responsibilities:

- Resolve roots.
- Traverse directories.
- Apply ignore/exclusion policy.
- Collect metadata.
- Update SQLite.
- Keep the in-memory file catalogue current.
- Recover from missed filesystem events.

It must not:

- Perform UI drawing.
- Decide visual result ordering.
- Launch applications.

## 13.3 Application module

Responsibilities:

- Discover desktop entries.
- Parse their metadata.
- Validate visibility and executables.
- Provide application candidates to search.
- Launch a selected application safely.

## 13.4 Calculator module

Responsibilities:

- Parse arithmetic expressions.
- Evaluate valid expressions.
- Return a numeric value or a bounded error.

It must not depend on the UI or shell.

## 13.5 Web module

Responsibilities:

- Encode a query into a Google search URL.
- Return a web result action.

It must not perform a network request.

## 13.6 UI module

Responsibilities:

- Receive keyboard input.
- Maintain the editable query string.
- Send query updates.
- Display the latest result set.
- Maintain selected-result position.
- Dispatch the selected result action.

It must not duplicate search ranking or indexer logic.

---

# 14. Performance Requirements and Benchmarks

All performance numbers below are **targets to measure**, not claims that have already been achieved.

## 14.1 User-perceived latency targets

| Metric | Initial target |
|---|---:|
| Warm daemon query-to-results | Median ≤ 8 ms |
| Warm daemon query-to-results | p95 ≤ 16 ms |
| Useful first results after opening | ≤ 50 ms |
| UI input handling | No perceptible delay |
| Filesystem change reflected in index | Target ≤ 250 ms in normal conditions |
| Search-time network requests | 0 |

These targets must be measured on the actual low-resource target machine as well as a faster development machine. If a target is missed, profile before changing algorithms.

## 14.2 Dataset sizes

Benchmarks must cover at least:

- 1,000 candidates.
- 10,000 candidates.
- 50,000 candidates.
- 100,000 candidates.

Include realistic filenames, hidden files, directory paths, repeated names, extensions, and application names.

## 14.3 Query sets

Benchmark:

- One-character input.
- Two-character input.
- Three-character input.
- Long exact application name.
- Partial filename.
- Acronym-like query.
- Path fragment.
- Extension query.
- No-match query.
- Rapidly changing query sequence.
- Query deletion and replacement.

## 14.4 Memory budget

Keep the daemon lightweight. An initial engineering goal is to keep typical additional resident memory below roughly 50 MiB for a common index around 100,000 paths, but the actual value must be measured and reported. Do not promise this budget before testing; path lengths and catalogue representation can change it significantly.

The transient UI process should not keep the full index in memory if the daemon already owns it.

## 14.5 Benchmark output

Every benchmark run should record:

- CPU and compiler.
- Build mode and optimization flags.
- Dataset size.
- Query.
- Median latency.
- p95 latency.
- Maximum latency.
- Number of matched candidates.
- Peak and steady-state RSS.
- Index database size.
- Initial scan duration.

Do not optimize based only on one hand-picked query.

---

# 15. Testing and Correctness Requirements

## 15.1 Search tests

- Exact match ranks first.
- Prefix match outranks weak fuzzy match.
- Consecutive-character match is rewarded.
- Word-boundary matches work.
- File basename match is stronger than a weak path-only match.
- Stale query results are discarded.
- Empty query does not produce an unbounded result list.
- A rapid sequence of queries returns the latest query's results.

## 15.2 Indexer tests

- Initial scan indexes expected files.
- Excluded directories are skipped.
- Ignore rules work as documented.
- Permission errors do not stop scanning.
- Symlink loops do not hang the scanner.
- File creation is indexed.
- File deletion is removed.
- Rename updates the path.
- Directory creation adds a watch and indexes descendants.
- Watch overflow triggers reconciliation.
- Database restart preserves the index.
- Corrupt or missing cache can be rebuilt.

## 15.3 Application tests

- Valid desktop entries are discovered.
- Hidden and NoDisplay entries are handled correctly.
- Duplicate IDs follow precedence rules.
- Localized display names have a fallback.
- Malformed entries are skipped safely.
- `Exec` quoting and arguments are parsed safely.
- Field codes are handled correctly for supported launch cases.
- Launch failure does not crash the service.
- No shell is used to interpret desktop-entry commands.

## 15.4 Calculator tests

- Operator precedence.
- Parentheses.
- Unary operators.
- Decimal numbers.
- Division by zero.
- Invalid tokens.
- Missing parentheses.
- Deeply nested expressions.
- Very large values and non-finite results.
- Formatting and trailing-zero handling.

## 15.5 IPC tests

- Correct protocol version.
- Valid request and response frames.
- Oversized message rejected.
- Invalid message rejected safely.
- Client disconnect handled.
- Multiple clients handled without corrupting state.
- Stale generations do not leak into the active UI.
- Socket permissions are restricted.

## 15.6 Manual acceptance tests

Before calling the core complete:

1. Start the daemon and verify that it indexes the home directory without freezing.
2. Open the CLI test client and type a query one character at a time.
3. Verify that results change after each character without Enter.
4. Rapidly type and erase queries; ensure stale results never replace newer results.
5. Find an application by partial name and launch it.
6. Find a file by partial basename and open it.
7. Create, rename, and delete a test file; verify that the index updates.
8. Type arithmetic expressions and verify live answers.
9. Search a nonsense query and verify that Google fallback appears.
10. Confirm that no web request occurs until the fallback is selected.
11. Restart the daemon and verify that the persistent index is reused.
12. Test on the target low-memory machine.

---

# 16. Development Milestones

## Milestone 0 — Repository and build skeleton

Deliverables:

- Repository structure.
- Makefile.
- C17 compiler flags.
- Logging and error helpers.
- Test runner.
- Benchmark runner.
- License decision and attribution for vendored code.

Acceptance:

- Clean build.
- Unit-test executable runs.
- Debug and release builds work.
- No UI dependencies are required.

## Milestone 1 — Search engine prototype

Deliverables:

- fzy matcher integration.
- Query object.
- Result object.
- Ranking rules.
- Top-K result selection.
- Query generation/cancellation.
- Synthetic candidate dataset.
- CLI search interface.

Acceptance:

- Results refresh after each character entered into the CLI.
- No Enter is required to trigger a search.
- New queries supersede stale work.
- Ranking tests pass.
- Benchmarks produce reproducible output.

This is the first major proof that the project is worth continuing.

## Milestone 2 — Persistent file indexer

Deliverables:

- SQLite schema and migrations.
- Initial background scanner.
- Exclusion rules.
- In-memory catalogue.
- Search integration.
- Basic index statistics.

Acceptance:

- Initial scan runs without blocking query input.
- Files and directories are searchable.
- Restart reuses the persisted index.
- Benchmark covers at least 50,000 entries.

## Milestone 3 — Live filesystem updates

Deliverables:

- inotify monitoring.
- Directory watch management.
- Event coalescing.
- Rename handling.
- Queue-overflow recovery.
- Reconciliation path.

Acceptance:

- Create, delete, rename, and directory changes are reflected correctly.
- Daemon can remain active while the UI is closed.
- Watcher failure does not permanently corrupt the index.

## Milestone 4 — Application discovery and launch

Deliverables:

- XDG desktop-entry scanner.
- Parser.
- Application catalogue.
- Fuzzy application search.
- Safe launching.

Acceptance:

- Common installed applications are found.
- Exact application matches rank correctly.
- Malformed entries are harmless.
- Selected application launches without shell execution.

## Milestone 5 — Calculator and Google fallback

Deliverables:

- Arithmetic lexer/parser.
- Numeric formatting.
- Calculator result provider.
- Google URL encoder.
- Fallback relevance policy.

Acceptance:

- Valid expressions show live answers.
- Invalid expressions do not crash or dominate normal search.
- Google fallback appears only when appropriate.
- No network request occurs during typing.

## Milestone 6 — Daemon and IPC hardening

Deliverables:

- Local Unix socket protocol.
- User service file.
- On-demand daemon start fallback.
- Client reconnect behaviour.
- Protocol and security tests.

Acceptance:

- UI client can start and close repeatedly.
- Daemon retains the index while the UI is closed.
- Socket is not exposed to other users.
- Daemon can recover from client disconnects.

## Milestone 7 — Minimal Wayland UI

Deliverables:

- Layer-shell surface.
- Search input.
- Result list.
- Keyboard navigation.
- Result activation.
- Basic text rendering.

Acceptance:

- Results update while typing.
- UI remains responsive during index activity.
- Escape closes the UI.
- Enter activates the highlighted result.
- Works on niri, including the fullscreen case.

## Milestone 8 — Visual refinement and customization

Only after the preceding milestones are complete:

- Final spacing and dimensions.
- Font and typography choices.
- Color configuration.
- Optional blur/transparency.
- Carefully limited animation.
- Icon presentation.
- User-configurable index roots and exclusions.
- Optional aliases and recent-result weighting.

Customization must never compromise the core search path.

---

# 17. Features Deferred Until After the Core

These are candidates, not promises for the first release.

- Custom aliases (`browser` → preferred browser).
- User-configurable search roots.
- User-configurable ignore patterns.
- Recent and frequent result weighting.
- Copy file path action.
- Open-with submenu.
- Desktop-entry actions / quicklists.
- Explicit web-search prefix (`?`).
- Command mode (`>`), only with clear safety boundaries.
- Unit conversions.
- Date/time calculations.
- More calculator functions.
- Icon themes and cached icons.
- Search filters or scoped search.
- Multiple search engines.
- Theme and layout configuration.

A feature enters the project only when it has a clear use case, a defined interaction, tests, and an acceptable performance cost.

---

# 18. Security, Reliability, and Failure Handling

- Never execute a query as a shell command.
- Never use `system()` or `sh -c` for application launching or file opening.
- Parse desktop-entry commands according to the specification.
- Use argument vectors and safe process-spawn APIs.
- URL-encode Google queries.
- Bound IPC message sizes and result counts.
- Restrict the daemon socket to the current user.
- Treat all filesystem names and desktop-entry contents as untrusted input.
- Handle invalid UTF-8 or unusual filenames without crashing; preserve the original path bytes where necessary and define display conversion separately.
- Avoid following symlinks recursively by default.
- Recover from permissions errors, removed directories, and inotify overflow.
- Use SQLite transactions for batches and database consistency.
- Keep a recoverable database migration path.
- Log errors to a file or journal without spamming the terminal during normal operation.
- Do not store more search history than required. History should be optional and local.

---

# 19. Licensing and Third-Party Code

The project's own license has not been selected yet.

The fzy upstream repository is MIT-licensed. If its source is vendored or adapted, retain the MIT license text and attribution in `vendor/fzy/` and in the project notices.

Do not copy source from other projects without checking their licenses. Maintain a `THIRD_PARTY_NOTICES.md` once external code is added.

---

# 20. Definition of Done for the First Real Release

The first real release is not complete merely because a search window appears.

It is complete when:

- [ ] It is written in C17.
- [ ] It builds quickly with the documented Makefile.
- [ ] The search engine uses the fzy algorithm or a measured equivalent.
- [ ] Results update after every typed character.
- [ ] No Enter keypress is needed to show search results.
- [ ] Stale query results are discarded.
- [ ] Applications can be discovered and launched.
- [ ] Files and directories are persistently indexed.
- [ ] Filesystem changes update the index without a full rescan for every event.
- [ ] The calculator returns live results for valid arithmetic expressions.
- [ ] Google fallback appears when local results are not sufficiently relevant.
- [ ] Google is not contacted while typing.
- [ ] Keyboard navigation is complete.
- [ ] The Wayland interface works on the target compositor.
- [ ] The UI does not block during indexing or search.
- [ ] Benchmarks document search latency, index time, database size, and memory use.
- [ ] The core remains small, understandable, and independently testable.

---

# 21. Final Technology Summary

| Area | Decision |
|---|---|
| Language | C17 |
| Build | Make |
| Target | Linux, Wayland-first |
| Fuzzy matching | fzy C algorithm |
| Persistent file index | SQLite |
| Filesystem traversal | `openat`, `fdopendir`, `readdir`, metadata syscalls |
| Filesystem updates | inotify |
| Event handling | `epoll` / poll-based loop |
| Concurrency | pthreads, kept minimal |
| Applications | XDG desktop entries |
| Application launch | Safe argument parsing + `posix_spawn`/`exec` path |
| Calculator | Small custom arithmetic parser |
| Web fallback | Local Google URL construction; open only on selection |
| IPC | Local Unix-domain socket |
| UI | Native Wayland layer-shell client; Cairo/pixman and fcft are the initial rendering candidates |
| UI layer on niri | Overlay behaviour, verified with fullscreen windows |
| Daemon | Small per-user background index/search service |
| Customization | Deferred until the core is proven |

---

# 22. Reference Links

These are the technical references used when shaping the plan.

1. **fzy** — C fuzzy finder and scoring algorithm (MIT):  
   https://github.com/jhawthorn/fzy
2. **fzy scoring algorithm explanation:**  
   https://github.com/jhawthorn/fzy/blob/master/ALGORITHM.md
3. **SQLite FTS5 documentation** — including the trigram tokenizer and its short-query limitation:  
   https://www.sqlite.org/fts5.html
4. **Freedesktop Desktop Entry Specification** — application metadata, `Exec` syntax, field codes, and actions:  
   https://specifications.freedesktop.org/desktop-entry/latest-single/
5. **niri layer-shell component notes** — layer selection and fullscreen behaviour:  
   https://github.com/niri-wm/niri/wiki/Layer%E2%80%90Shell-Components
6. **Fuzzel package dependency overview** — useful reference for a lean Wayland launcher dependency stack:  
   https://layers.openembedded.org/layerindex/recipe/426212/
7. **Wayland wlr layer-shell protocol:**  
   https://wayland.app/protocols/wlr-layer-shell-unstable-v1

---

# 23. Immediate Next Step

Do not start with the Wayland window.

Create the repository skeleton and implement **Milestone 1: the C17 search engine prototype**. It should accept a stream of query updates, search a generated catalogue using fzy, rank the results, discard stale work, and print the current top results in a CLI test harness.

The first proof should be simple and measurable:

> Type a query one character at a time. After every character, the result list changes immediately. No Enter. No disk scan. No network. No UI toolkit. No waiting for an old query to finish.

Once that works and the benchmark is acceptable, build the persistent file indexer around it.
