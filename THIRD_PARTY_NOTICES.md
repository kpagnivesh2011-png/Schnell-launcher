# Third-party notices

## fzy (vendored)

The fuzzy scoring algorithm in `vendor/fzy/` is copied from the
[fzy](https://github.com/jhawthorn/fzy) project by John Hawthorn,
upstream commit `34b8886` (MIT licence; see `vendor/fzy/LICENSE`).

Files vendored, unmodified except as noted below:

- `vendor/fzy/src/match.c`, `vendor/fzy/src/match.h` — scoring,
  subsequence test and match-position backtrace
- `vendor/fzy/src/bonus.h` — per-position bonus table
- `vendor/fzy/config.h` — upstream `src/config.def.h` (generated
  `config.h` in upstream builds; only the `SCORE_*` constants are
  used by the vendored files)
- `vendor/fzy/LICENSE` — upstream MIT licence text

Not vendored: the fzy terminal UI, choices/tty code, tests and docs.

Local patches to `match.c` (search for `LAUNCHER local patch`):

- `tolower`/`toupper` now receive an `unsigned char` cast. Upstream
  passes a plain (possibly signed) `char`; for bytes ≥ 128 that is
  undefined behaviour. Behaviour for ASCII is unchanged.

LAUNCHER code wraps this library behind its own API in
`include/launcher/matcher.h` / `src/search/matcher_fzy.c` (plan §4.3).
That wrapper supplies a fully case-insensitive subsequence test
(upstream `has_match` only folds case for lowercase needles) and
normalises the empty-query score; see the header for details.
