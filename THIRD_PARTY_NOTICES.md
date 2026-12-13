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

## wlr-layer-shell protocol XML (vendored)

`protocols/wlr-layer-shell-unstable-v1.xml` is the
`zwlr_layer_shell_unstable_v1` Wayland protocol definition,
vendored because many systems ship libwayland but not this
protocol's XML. Source: the wlroots project protocol directory
(`protocol/wlr-layer-shell-unstable-v1.xml`, fetched from
gitlab.freedesktop.org/wlroots/wlroots).

Copyright © 2017 Drew DeVault. Permission to use, copy, modify,
distribute, and sell this software and its documentation for any
purpose is hereby granted without fee, provided that the above
copyright notice and this permission notice appear in all copies
(as they do in the vendored XML file itself). The full licence
text is in the `<copyright>` element of the XML file.

The Makefile generates the C client header / private protocol
code from this XML at build time with `wayland-scanner` into the
build directory; no generated code is committed. The xdg-shell
protocol (for the `xdg_popup` reference from layer-shell's
`get_popup`) is taken from the system `wayland-protocols`
package at build time.
