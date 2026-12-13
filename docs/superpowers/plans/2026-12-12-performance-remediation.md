# Performance Remediation Implementation Plan

> **For agentic workers:** Native execution in this session per the supplied task (phases A-F), tests after each phase.

**Goal:** Address audit findings F1-F14 (audit.md, 2026-12-12 @391d3e8) on the C17 Wayland launcher without changing ranking semantics or the IPC wire format.

**Architecture:** Deferred-render flag in GUI; eventfd wakeups for engine publish and catalogue-delta readiness; background catalogue sync thread applying DB changelog deltas (schema v2 `changes` table) to the engine between searches; registration-time candidate signatures/basenames for safe filtering; binary-search text ellipsising over a reused scratch buffer; max-height shm pools with cheap per-height buffer views.

**Tech Stack:** C17, GCC -O2, Wayland/Cairo, SQLite (WAL), pthreads, inotify.

## Global Constraints
- Target: Celeron J1800, 2 cores, 4 GB, Arch, Wayland, GCC -O2.
- No rewrite, no Rust, no heavyweight deps, no visual redesign, IPC framing unchanged.
- Never block GUI/serve threads on DB/index work; never lose stale-generation protection.
- Full test suite after each phase; ASan/UBSan/TSan at the end.

## Review Focus
- GUI redraw deferred during buffer exhaustion must still fire exactly once (F1).
- eventfd wakeups must not be lost between result check and poll (F2).
- Changelog deltas must handle moves/subtree deletes/clear without stale entries (F3).
- Candidate signature filter must be a provable necessary condition (no false rejects).
- Session reset must not deliver previous-client RESULTS before HELLO_ACK (F13).

---
- [x] Phase A: F1 repaint loop, F2 eventfd delivery, F7 cheap generation/status path
- [x] Phase B: F3 incremental sync thread + DB changelog, F4 warm delta reconcile, F14 scan cancellation
- [x] Phase C: F5 top-K early reject/dedup, F6 signature candidate filter, basenames at registration, positions in engine results
- [x] Phase D: F8 binary-search ellipsising/no per-measure malloc, F9 max-height buffer pools
- [x] Phase E: F10 early socket bind + GUI retry backoff, F11 wheel navigation, F12 GUI highlighting, F13 session reset (daemon+client)
- [x] Phase F: full tests, ASan/UBSan/TSan, benchmarks, audit comparison, commit+push
