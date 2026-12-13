/*
 * Project matcher API backed by vendored fzy (vendor/fzy/, MIT;
 * see THIRD_PARTY_NOTICES.md). Hot path (has_match/score) allocates
 * nothing; see launcher/matcher.h for the allocation contract.
 */

#include "launcher/matcher.h"

#include <ctype.h>
#include <math.h>
#include <string.h>

#include "fzy/src/match.h"

static char ascii_lower(unsigned char c)
{
	if (c >= 'A' && c <= 'Z') {
		return (char)(c + ('a' - 'A'));
	}
	return (char)c;
}

bool launcher_matcher_has_match(const char *query, const char *candidate)
{
	const char *h;

	if (query == NULL || candidate == NULL) {
		return false;
	}
	/* Own subsequence scan instead of upstream has_match(): upstream
	 * only folds case for lowercase needles ("FB" fails on
	 * "foo/bar"), while match() folds both sides. Ours folds both. */
	h = candidate;
	for (; *query != '\0'; query++) {
		char wanted = ascii_lower((unsigned char)*query);

		while (*h != '\0' && ascii_lower((unsigned char)*h) != wanted) {
			h++;
		}
		if (*h == '\0') {
			return false;
		}
		h++;
	}
	return true;
}

/* Single-character scoring, specialised from upstream fzy.
 *
 * For a one-byte needle, upstream match_row(row=0) collapses to a
 * running maximum over positions:
 *   M[j] = max(score_j, M[j-1] + SCORE_GAP_TRAILING) on a match,
 *   M[j] = M[j-1] + SCORE_GAP_TRAILING otherwise,
 * with score_j = j * SCORE_GAP_LEADING + bonus[j]. Replaying that
 * recurrence in one pass (bonus computed on the fly exactly as
 * precompute_bonus / COMPUTE_BONUS in vendor/fzy/src/bonus.h, and
 * case folding via tolower exactly as setup_match_struct) yields
 * bit-identical doubles to match() while skipping the has_match
 * pre-scan, the lower-cased copies, the bonus array and the DP
 * arrays. Constants are copied from vendor/fzy/config.h (pinned
 * vendored copy); tests/test_matcher.c pins equivalence against
 * upstream match() for every byte query over a corpus.
 *
 * Matched-ness still follows this wrapper's ASCII has_match
 * semantics, integrated into the same pass. Overlong candidates
 * (> MATCH_MAX_LEN) score -infinity and single-character exact
 * candidates +infinity, exactly as upstream match(). */
static double single_char_bonus(char last_ch, unsigned char ch)
{
	int state;

	if ((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9')) {
		state = 1;
	} else if (ch >= 'A' && ch <= 'Z') {
		state = 2;
	} else {
		return 0.0; /* bonus_states[0] is all zero */
	}
	if (last_ch == '/') {
		return 0.9; /* SCORE_MATCH_SLASH */
	}
	if (last_ch == '-' || last_ch == '_' || last_ch == ' ') {
		return 0.8; /* SCORE_MATCH_WORD */
	}
	if (last_ch == '.') {
		return 0.6; /* SCORE_MATCH_DOT */
	}
	if (state == 2 && last_ch >= 'a' && last_ch <= 'z') {
		return 0.7; /* SCORE_MATCH_CAPITAL */
	}
	return 0.0;
}

static bool score_single_char(unsigned char needle, const char *candidate,
			      double *out_score)
{
	const unsigned char *p;
	char wanted_ascii = ascii_lower(needle);
	char wanted_lower = (char)tolower(needle);
	bool ascii_found = false;
	double prev_score = -INFINITY; /* SCORE_MIN */
	char last_ch = '/';
	size_t len = 0;

	for (p = (const unsigned char *)candidate; *p != '\0'; p++, len++) {
		unsigned char cur = *p;

		if (ascii_lower(cur) == wanted_ascii) {
			ascii_found = true;
		}
		if ((char)tolower(cur) == wanted_lower) {
			double score = (double)len * -0.005 + /* SCORE_GAP_LEADING */
				       single_char_bonus(last_ch, cur);
			double via_gap = prev_score + -0.005; /* SCORE_GAP_TRAILING */

			prev_score = score > via_gap ? score : via_gap;
		} else {
			prev_score = prev_score + -0.005;
		}
		last_ch = (char)cur;
	}
	if (!ascii_found) {
		return false;
	}
	if (len > LAUNCHER_MATCH_MAX_CANDIDATE_LEN) {
		*out_score = -INFINITY; /* upstream: SCORE_MIN */
		return true;
	}
	if (len == 1) {
		*out_score = INFINITY; /* upstream: SCORE_MAX (n == m) */
		return true;
	}
	*out_score = prev_score;
	return true;
}

bool launcher_matcher_score(const char *query, const char *candidate,
			    double *out_score)
{
	if (out_score == NULL || query == NULL || candidate == NULL) {
		return false;
	}
	if (*query == '\0') {
		*out_score = 0.0;
		return true;
	}
	if (query[1] == '\0') {
		return score_single_char((unsigned char)query[0], candidate,
					 out_score);
	}
	if (!launcher_matcher_has_match(query, candidate)) {
		return false;
	}
	*out_score = match(query, candidate);
	return true;
}

bool launcher_matcher_score_with_positions(const char *query,
					   const char *candidate,
					   double *out_score, size_t *positions,
					   size_t positions_capacity,
					   size_t *out_match_count)
{
	size_t query_len;
	double score;

	if (out_score == NULL || out_match_count == NULL || query == NULL ||
	    candidate == NULL) {
		return false;
	}
	query_len = strlen(query);
	if (query_len == 0) {
		*out_score = 0.0;
		*out_match_count = 0;
		return true;
	}
	if (positions == NULL || positions_capacity < query_len ||
	    strlen(candidate) > LAUNCHER_MATCH_MAX_CANDIDATE_LEN ||
	    !launcher_matcher_has_match(query, candidate)) {
		return false;
	}
	score = match_positions(query, candidate, positions);
	if (score == -INFINITY) {
		return false;
	}
	*out_score = score;
	*out_match_count = query_len;
	return true;
}
