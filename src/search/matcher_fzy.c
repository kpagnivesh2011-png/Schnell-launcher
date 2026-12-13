/*
 * Project matcher API backed by vendored fzy (vendor/fzy/, MIT;
 * see THIRD_PARTY_NOTICES.md). Hot path (has_match/score) allocates
 * nothing; see launcher/matcher.h for the allocation contract.
 */

#include "launcher/matcher.h"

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

bool launcher_matcher_score(const char *query, const char *candidate,
			    double *out_score)
{
	if (out_score == NULL ||
	    !launcher_matcher_has_match(query, candidate)) {
		return false;
	}
	if (*query == '\0') {
		*out_score = 0.0;
		return true;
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
