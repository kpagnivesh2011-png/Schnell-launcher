#ifndef LAUNCHER_RESULT_H
#define LAUNCHER_RESULT_H

#include <stddef.h>
#include <stdint.h>

#include "launcher/common.h"

/* Result kinds (plan §6.1). Providers beyond the search engine itself
 * (calculator, web) arrive in later milestones; the engine treats all
 * kinds uniformly as candidates. */
typedef enum {
	LAUNCHER_RESULT_APPLICATION = 0,
	LAUNCHER_RESULT_FILE,
	LAUNCHER_RESULT_DIRECTORY,
	LAUNCHER_RESULT_CALCULATOR,
	LAUNCHER_RESULT_WEB,
	LAUNCHER_RESULT_DICTIONARY,
	LAUNCHER_RESULT_TYPE_COUNT /* sentinel, not a real type */
} launcher_result_type;

/*
 * One ranked search result (plan §6.1). The string pointers are
 * borrowed from the engine's candidate storage: valid until the
 * engine is destroyed (registration only appends, so they stay valid
 * across later registrations and queries).
 *
 * rank_tier: 3 = exact case-insensitive match, 2 = prefix match
 * (whole-field prefix in any field, or a token-prefix — the query
 * as a prefix of a word/token — inside a name field for
 * multi-byte queries), 1 = other subsequence match, over the best
 * of the candidate's title, basename and full text (plan §6.2).
 * Ordering is: web results after all local results, then tier,
 * then relevance_score (fzy quality capped + prefix/name/
 * token-exact/type bonuses), then the capped usage_score, then
 * raw fzy score, then registration sequence — fully deterministic
 * (see launcher/search.h).
 */
typedef struct {
	uint64_t candidate_id;		/* stable caller-supplied id */
	launcher_result_type type;	/* provider kind */
	const char *text;		/* searchable text that matched */
	const char *title;		/* primary display text */
	const char *subtitle;		/* secondary display text ("" if none) */
	double score;			/* best-field fzy score */
	int rank_tier;			/* 3 exact, 2 prefix, 1 subsequence */
	uint64_t sequence;		/* registration order, tie-break */
	double relevance_score;	/* tier-local relevance incl. bonuses */
	double usage_score;	/* capped recency/frequency boost */
	uint64_t generation;	/* query generation that produced this */
	/* Match highlighting (engine-computed for the final top-K
	 * only; see launcher/search.h): match_field selects the
	 * field that produced the best score (0=text, 1=title,
	 * 2=basename-of-text) and match_positions[i] is the byte
	 * index in that field of the i-th query byte (UTF-8 safe:
	 * indices are codepoint starts for valid UTF-8 input).
	 * match_positions points into engine-owned scratch valid
	 * until the next publish/destroy, like the synthesized
	 * calculator/web strings; NULL/0 when unavailable. */
	int match_field;
	size_t *match_positions;
	size_t match_count;
} launcher_result;

#endif /* LAUNCHER_RESULT_H */
