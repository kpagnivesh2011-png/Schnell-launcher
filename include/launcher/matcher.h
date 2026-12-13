#ifndef LAUNCHER_MATCHER_H
#define LAUNCHER_MATCHER_H

#include <stdbool.h>
#include <stddef.h>

#include "launcher/common.h"

/*
 * Fuzzy matcher API (plan §4.3): a small project-owned wrapper around
 * the vendored fzy scoring algorithm (vendor/fzy/, MIT), so the
 * algorithm can be replaced without touching callers. Matching is
 * UI-independent and stateless (safe to call from any thread).
 *
 * Matching is an ASCII case-insensitive subsequence test: every query
 * character must appear in order in the candidate, ignoring case.
 * Scores are upstream fzy scores (higher is better; consecutive,
 * word-boundary, slash and camel-case matches score higher). Two
 * documented normalisations:
 * - An empty query matches every candidate with score 0.0 (upstream
 *   reports -infinity). The search layer, not the matcher, decides
 *   what an empty query means for results (plan §15.1).
 * - A candidate longer than LAUNCHER_MATCH_MAX_CANDIDATE_LEN still
 *   matches, but scores -infinity (upstream MATCH_MAX_LEN limit) and
 *   cannot report positions. Exact case-insensitive equality scores
 *   +infinity (upstream). The ranking layer buckets exact/prefix
 *   matches explicitly (plan §6.2) rather than relying on infinity.
 *
 * Allocation: launcher_matcher_has_match() and
 * launcher_matcher_score() allocate nothing (upstream match() uses
 * ~16 KiB of stack for its DP rows) and are safe in a per-candidate
 * scan over a whole catalogue. The positions variant allocates DP
 * matrices inside upstream code per call, so use it only for the
 * handful of shortlisted results that need highlighting, never per
 * candidate. `positions` is caller-owned scratch, reused across
 * candidates with no allocation.
 */
#define LAUNCHER_MATCH_MAX_CANDIDATE_LEN 1024

/* True if query is a case-insensitive subsequence of candidate.
 * Empty query matches everything. NULL arguments never match. */
bool launcher_matcher_has_match(const char *query, const char *candidate);

/*
 * Score a match (see header notes for empty/overlong/exact cases).
 * False (out_score untouched) on NULL args or no match.
 */
bool launcher_matcher_score(const char *query, const char *candidate,
			    double *out_score);

/*
 * Score plus the candidate byte index of each query character, for
 * highlighting. positions must hold at least strlen(query) entries
 * (for an empty query it may be NULL). On success *out_match_count
 * is strlen(query) and positions[i] is strictly increasing.
 * False (all outputs untouched) on NULL/short buffer, no match, or
 * an overlong candidate whose positions are unavailable.
 */
bool launcher_matcher_score_with_positions(const char *query,
					   const char *candidate,
					   double *out_score, size_t *positions,
					   size_t positions_capacity,
					   size_t *out_match_count);

#endif /* LAUNCHER_MATCHER_H */
