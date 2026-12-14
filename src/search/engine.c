/*
 * Asynchronous live-search engine (see launcher/search.h for the
 * contract). One worker thread, depth-one pending slot, cooperative
 * cancellation via an atomic latest-generation, and preallocated
 * result buffers swapped on publish — steady-state submit/search/
 * collect allocate nothing.
 */

#include "launcher/search.h"

#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>

#include "launcher/array.h"
#include "launcher/calculator.h"
#include "launcher/config.h"
#include "launcher/dictionary.h"
#include "launcher/matcher.h"
#include "launcher/memory.h"
#include "launcher/strbuf.h"
#include "launcher/string_util.h"
#include "launcher/web.h"

typedef struct {
	uint64_t id;
	launcher_result_type type;
	uint64_t sequence;
	char *text;	 /* into block */
	char *title;	 /* into block */
	char *subtitle;	 /* into block */
	void *block;	 /* one allocation holding all three strings */
	uint64_t use_count;
	int64_t last_used_unix_ns;
	/* Registration-time metadata (computed once, not per query):
	 * basename byte offset into text, field-equality flags
	 * (bit0 title==text, bit1 title==basename), and a capped
	 * alphanumeric character-count signature over text+title
	 * (2 bits per letter/digit, counts capped at 3) used as a
	 * provably-safe candidate pre-filter. */
	size_t basename_offset;
	uint32_t text_len;
	uint32_t title_len;
	uint32_t basename_len;
	uint64_t letter_counts;
	uint64_t digit_counts;
	uint8_t field_flags;
} stored_candidate;

struct launcher_search_engine {
	size_t max_results;
	launcher_ranking_weights ranking_weights; /* immutable after create */
	launcher_array candidates; /* of stored_candidate */

	pthread_mutex_t mutex;
	pthread_cond_t work_cond; /* pending query / shutdown */
	pthread_cond_t done_cond; /* published results / idle */
	bool mutex_ready;
	bool conds_ready;

	pthread_t worker;
	bool worker_started;
	bool stopping;	   /* guarded by mutex */
	bool has_pending;  /* guarded by mutex */
	bool searching;	   /* guarded by mutex; worker is scanning */
	uint64_t pending_generation;
	uint64_t latest_generation_locked;
	uint64_t next_generation;
	uint64_t published_generation;
	uint64_t consumed_generation; /* single-consumer watermark */
	uint64_t next_sequence;	    /* registration order, guarded by mutex */

	launcher_strbuf pending_query; /* guarded by mutex (submit) */
	launcher_strbuf worker_query;  /* owned by worker while searching */

	launcher_result *worker_results;
	size_t worker_count;
	launcher_result *published_results;
	size_t published_count;
	/* Highlight positions scratch, ping-ponged with the result
	 * arrays on publish (segment per result slot). */
	size_t *worker_positions;
	size_t worker_positions_cap;
	size_t *published_positions;
	size_t published_positions_cap;

	bool calculator_enabled; /* guarded by mutex, read by worker */
	/* ping-pong with worker/published results on publish */
	launcher_strbuf calculator_worker_text;
	launcher_strbuf calculator_worker_title;
	launcher_strbuf calculator_published_text;
	launcher_strbuf calculator_published_title;
	bool web_fallback_enabled; /* guarded by mutex, read by worker */
	launcher_strbuf web_worker_text;
	launcher_strbuf web_worker_title;
	launcher_strbuf web_published_text;
	launcher_strbuf web_published_title;
	bool dictionary_enabled; /* guarded by mutex, read by worker */
	/* ping-pong with worker/published results on publish; the
	 * subtitle pair carries the definition (or status line). */
	launcher_strbuf dictionary_worker_text;
	launcher_strbuf dictionary_worker_title;
	launcher_strbuf dictionary_worker_subtitle;
	launcher_strbuf dictionary_published_text;
	launcher_strbuf dictionary_published_title;
	launcher_strbuf dictionary_published_subtitle;
	/* One-entry lookup cache (worker-owned): the last completed
	 * FOUND/NOT_FOUND term and the subtitle shown for it, so
	 * re-running the identical query (catalogue refresh,
	 * backspace-and-retype) never respawns sdcv. */
	launcher_strbuf dictionary_cache_term;
	launcher_strbuf dictionary_cache_subtitle;
	launcher_dictionary_status dictionary_cache_status;
	bool dictionary_cache_valid;

	_Atomic uint64_t latest_generation;
	_Atomic bool shutdown_requested;
	int notify_fd; /* eventfd signalled on publish; -1 if unavailable */
};

/* ---------------- ranking (bounded top-K, no allocation) ---------------- */

static char ascii_lower(unsigned char c)
{
	if (c >= 'A' && c <= 'Z') {
		return (char)(c + ('a' - 'A'));
	}
	return (char)c;
}

/* Fold one byte for signature purposes: 'A'-'Z' -> 'a'-'z', else
 * unchanged (matches the matcher's ASCII case-insensitivity). */
static unsigned char signature_fold(unsigned char c)
{
	return (unsigned char)ascii_lower(c);
}

static void signature_add_char(uint64_t *letter_counts,
			       uint64_t *digit_counts, unsigned char c)
{
	unsigned char folded = signature_fold(c);

	if (folded >= 'a' && folded <= 'z') {
		unsigned shift = (unsigned)(folded - 'a') * 2U;
		uint64_t count = (*letter_counts >> shift) & UINT64_C(3);

		if (count < 3) {
			*letter_counts += UINT64_C(1) << shift;
		}
	} else if (folded >= '0' && folded <= '9') {
		unsigned shift = (unsigned)(folded - '0') * 2U;
		uint64_t count = (*digit_counts >> shift) & UINT64_C(3);

		if (count < 3) {
			*digit_counts += UINT64_C(1) << shift;
		}
	}
}

static void signature_add_text(const char *text, uint64_t *letter_counts,
			       uint64_t *digit_counts)
{
	const unsigned char *p = (const unsigned char *)text;

	while (*p != '\0') {
		signature_add_char(letter_counts, digit_counts, *p);
		p++;
	}
}

/* Byte offset of the basename within text (same semantics as
 * basename_start() below, computed once at registration). */
static size_t basename_offset_of(const char *text)
{
	const char *end = text + strlen(text);
	const char *p = end;
	const char *slash = NULL;
	const char *q;

	while (p > text && p[-1] == '/') {
		p--;
	}
	for (q = text; q < p; q++) {
		if (*q == '/') {
			slash = q;
		}
	}
	return slash != NULL ? (size_t)(slash + 1 - text) : 0;
}

static bool starts_with_ignore_case(const char *s, const char *prefix)
{
	while (*prefix != '\0') {
		if (ascii_lower((unsigned char)*s) !=
		    ascii_lower((unsigned char)*prefix)) {
			return false;
		}
		s++;
		prefix++;
	}
	return true;
}

/*
 * True if `a` ranks strictly before `b`. Lexicographic tuple:
 * local before web, tier, relevance, capped usage, raw fzy score,
 * registration sequence. Tiers and relevance precede usage, so
 * recency/frequency can never push a weak match above a stronger
 * tier or a materially more relevant one (plan §3.7).
 */
static bool ranks_before(const launcher_result *a, const launcher_result *b)
{
	bool a_web = a->type == LAUNCHER_RESULT_WEB;
	bool b_web = b->type == LAUNCHER_RESULT_WEB;

	if (a_web != b_web) {
		return !a_web;
	}
	if (a->rank_tier != b->rank_tier) {
		return a->rank_tier > b->rank_tier;
	}
	if (a->relevance_score != b->relevance_score) {
		return a->relevance_score > b->relevance_score;
	}
	if (a->usage_score != b->usage_score) {
		return a->usage_score > b->usage_score;
	}
	if (a->score != b->score) {
		return a->score > b->score;
	}
	return a->sequence < b->sequence;
}

/* Duplicate identity: same provider type and case-insensitive
 * text/title/subtitle. The best-ranked copy wins (see topk_insert).
 * Order is cheapest/most-discriminating first: stable-id fast path
 * (ids are unique per registered candidate and synthesized ids 0 /
 * UINT64_MAX are excluded), then the short title, then text and
 * subtitle. Conjunction order does not change the meaning. */
static bool same_identity(const launcher_result *a, const launcher_result *b)
{
	if (a->type != b->type) {
		return false;
	}
	if (a->candidate_id != 0 && a->candidate_id != UINT64_MAX &&
	    a->candidate_id == b->candidate_id) {
		return true;
	}
	return launcher_str_eq_ignore_ascii_case(a->title, b->title) &&
	       launcher_str_eq_ignore_ascii_case(a->text, b->text) &&
	       launcher_str_eq_ignore_ascii_case(a->subtitle, b->subtitle);
}

static void topk_insert(launcher_result *results, size_t *count,
			size_t capacity, const launcher_result *candidate)
{
	size_t pos;
	size_t move_to;
	size_t i;

	/* O(1) rejection against the last incumbent: the list is
	 * kept sorted by ranks_before, so a candidate that does not
	 * rank before the last entry cannot enter a full list (nor
	 * replace a duplicate, which ranks before it). Broad-query
	 * scans mostly reject here instead of scanning every slot. */
	if (*count == capacity && *count > 0 &&
	    !ranks_before(candidate, &results[*count - 1])) {
		return;
	}

	/* Rank position first (numeric compares only): when the
	 * list is full and the candidate ranks after every
	 * incumbent it cannot enter the top-K — nor replace a
	 * duplicate, since any duplicate incumbent ranks before it
	 * by definition of the total order. Only candidates that
	 * can actually enter pay for string dedup. This is the
	 * broad-query fast path: once the top-K fills with strong
	 * matches, later matches are rejected in a few compares. */
	pos = *count;
	for (i = 0; i < *count; i++) {
		if (ranks_before(candidate, &results[i])) {
			pos = i;
			break;
		}
	}
	if (pos == *count && *count == capacity) {
		return;
	}

	/* Deduplicate against the current list: a better-ranked
	 * copy replaces the earlier one, a worse copy is dropped. */
	for (i = 0; i < *count; i++) {
		if (same_identity(candidate, &results[i])) {
			size_t j;

			if (!ranks_before(candidate, &results[i])) {
				return;
			}
			for (j = i; j + 1 < *count; j++) {
				results[j] = results[j + 1];
			}
			(*count)--;
			break;
		}
	}

	/* pos must be recomputed after any dedup removal. */
	pos = *count;
	for (i = 0; i < *count; i++) {
		if (ranks_before(candidate, &results[i])) {
			pos = i;
			break;
		}
	}
	move_to = *count < capacity ? *count : capacity - 1;
	for (i = move_to; i > pos; i--) {
		results[i] = results[i - 1];
	}
	results[pos] = *candidate;
	if (*count < capacity) {
		(*count)++;
	}
}

/*
 * Insert a synthesized result with special placement. Fallback web
 * results rank after all locals (comparator), so when the top-K is
 * full the last local is evicted to reserve the fallback slot.
 * Forced results (explicit "?" web, "dict " dictionary) go to the
 * front (user intent), evicting the last entry. An identical
 * already-registered result is left to the normal dedup logic in
 * topk_insert.
 */
static void insert_synthesized_result(launcher_result *results, size_t *count,
			      size_t capacity, const launcher_result *web,
			      bool forced_front)
{
	size_t i;

	for (i = 0; i < *count; i++) {
		if (same_identity(web, &results[i])) {
			topk_insert(results, count, capacity, web);
			return;
		}
	}
	if (forced_front) {
		size_t move_to = *count < capacity ? *count : capacity - 1;
		size_t j;

		for (j = move_to; j > 0; j--) {
			results[j] = results[j - 1];
		}
		results[0] = *web;
		if (*count < capacity) {
			(*count)++;
		}
		return;
	}
	if (*count == capacity) {
		(*count)--; /* reserve the last slot for the fallback */
	}
	topk_insert(results, count, capacity, web);
}

/* ---------------- worker ---------------- */

static bool generation_is_current(const struct launcher_search_engine *engine,
				  uint64_t generation)
{
	return !atomic_load(&engine->shutdown_requested) &&
	       atomic_load(&engine->latest_generation) == generation;
}

/* Pointer to the last path component of text (borrowed into text).
 * Trailing slashes are skipped so "docs/" has basename "docs/". */
static const char *basename_start(const char *text)
{
	const char *end = text + strlen(text);
	const char *p = end;
	const char *slash = NULL;
	const char *q;

	while (p > text && p[-1] == '/') {
		p--;
	}
	for (q = text; q < p; q++) {
		if (*q == '/') {
			slash = q;
		}
	}
	if (slash == NULL) {
		return text;
	}
	return slash + 1;
}

static double clamp_quality(double score)
{
	if (score > LAUNCHER_RANK_QUALITY_CAP) {
		return LAUNCHER_RANK_QUALITY_CAP;
	}
	if (score < -LAUNCHER_RANK_QUALITY_CAP) {
		return -LAUNCHER_RANK_QUALITY_CAP;
	}
	return score;
}

/* ---------------- token (word) matching ----------------
 * Tokens are runs of token characters (ASCII alphanumerics plus
 * non-ASCII bytes) split at separators (space, '-', '_', '/', '.',
 * ...), at lower->upper camel transitions, and at letter<->digit
 * transitions. A field has a token-prefix match when the query is a
 * case-insensitive prefix of the text starting at some token start
 * ("code" in "T3 Code", "terminal" in "Foot Terminal ...",
 * "report" in "bug_report.md"), and a token-exact match when a
 * whole token equals the query. Token scans are O(field length)
 * with a cheap first-byte reject per token start. */

enum {
	TOKEN_CLASS_OTHER = 0,
	TOKEN_CLASS_LOWER,
	TOKEN_CLASS_UPPER,
	TOKEN_CLASS_DIGIT,
	TOKEN_CLASS_NONASCII
};

static inline int token_char_class(unsigned char c)
{
	if (c >= 'a' && c <= 'z') {
		return TOKEN_CLASS_LOWER;
	}
	if (c >= 'A' && c <= 'Z') {
		return TOKEN_CLASS_UPPER;
	}
	if (c >= '0' && c <= '9') {
		return TOKEN_CLASS_DIGIT;
	}
	if (c >= 128) {
		return TOKEN_CLASS_NONASCII;
	}
	return TOKEN_CLASS_OTHER;
}

static inline bool token_start_from_classes(int prev, int cur)
{
	if (cur == TOKEN_CLASS_OTHER) {
		return false;
	}
	if (prev == TOKEN_CLASS_OTHER) {
		return true;
	}
	if (prev == TOKEN_CLASS_LOWER && cur == TOKEN_CLASS_UPPER) {
		return true;
	}
	if ((prev == TOKEN_CLASS_LOWER || prev == TOKEN_CLASS_UPPER ||
	     prev == TOKEN_CLASS_NONASCII) &&
	    cur == TOKEN_CLASS_DIGIT) {
		return true;
	}
	if (prev == TOKEN_CLASS_DIGIT &&
	    (cur == TOKEN_CLASS_LOWER || cur == TOKEN_CLASS_UPPER ||
	     cur == TOKEN_CLASS_NONASCII)) {
		return true;
	}
	return false;
}

static inline bool is_token_start(const char *field, size_t i)
{
	if (i == 0) {
		return true;
	}
	return token_start_from_classes(
		token_char_class((unsigned char)field[i - 1]),
		token_char_class((unsigned char)field[i]));
}

static bool field_token_prefix(const char *field, const char *query)
{
	size_t len = strlen(field);
	size_t i;
	int prev_class = TOKEN_CLASS_OTHER;

	if (len == 0) {
		return false;
	}
	/* Position 0 is always a candidate start (whole-field
	 * prefix), even when it is a separator byte. */
	if (starts_with_ignore_case(field, query)) {
		return true;
	}
	for (i = 0; i < len; i++) {
		int cur_class = token_char_class((unsigned char)field[i]);

		if (i > 0 && token_start_from_classes(prev_class, cur_class) &&
		    starts_with_ignore_case(field + i, query)) {
			return true;
		}
		prev_class = cur_class;
	}
	return false;
}

static bool equal_ignore_case_n(const char *a, const char *b, size_t n)
{
	size_t i;

	for (i = 0; i < n; i++) {
		if (ascii_lower((unsigned char)a[i]) !=
		    ascii_lower((unsigned char)b[i])) {
			return false;
		}
	}
	return true;
}

static bool field_token_exact(const char *field, const char *query)
{
	size_t len = strlen(field);
	size_t query_len = strlen(query);
	size_t i;
	size_t token_begin = SIZE_MAX;
	int prev_class = TOKEN_CLASS_OTHER;

	if (query_len == 0) {
		return false;
	}
	/* Single pass carrying the previous class: a token ends at
	 * the next token start, at a separator, or at end of field. */
	for (i = 0; i < len; i++) {
		int cur_class = token_char_class((unsigned char)field[i]);
		bool starts = cur_class != TOKEN_CLASS_OTHER &&
			      (i == 0 ||
			       token_start_from_classes(prev_class, cur_class));

		if (starts) {
			if (token_begin != SIZE_MAX &&
			    i - token_begin == query_len &&
			    equal_ignore_case_n(field + token_begin, query,
						query_len)) {
				return true;
			}
			token_begin = i;
		} else if (cur_class == TOKEN_CLASS_OTHER) {
			if (token_begin != SIZE_MAX &&
			    i - token_begin == query_len &&
			    equal_ignore_case_n(field + token_begin, query,
						query_len)) {
				return true;
			}
			token_begin = SIZE_MAX;
		}
		prev_class = cur_class;
	}
	return token_begin != SIZE_MAX && len - token_begin == query_len &&
	       equal_ignore_case_n(field + token_begin, query, query_len);
}

/*
 * Upper bound on the vendored fzy score for a needle of length
 * needle_len matched inside a haystack of length haystack_len
 * (constants from vendor/fzy/config.h: bonuses <= 0.9, consecutive
 * bonus 1.0, leading/trailing gaps -0.005, inner gaps -0.01). The
 * best alignment matches the first character with bonus at most
 * 0.9, every later character consecutively (at most 1.0), and pays
 * at least 0.005 for every haystack character that is not a matched
 * character (leading before the first match at -0.005, inner skips
 * at -0.01, trailing after the last match at -0.005), giving
 * 0.9 + (n-1)*1.0 - 0.005*(m-n). A small epsilon guards the
 * floating-point rounding gap between this closed form and the
 * DP's repeated additions. Exact-length matches score +infinity
 * in fzy and are handled by callers via the tier-3 path, never by
 * this bound (callers check field lengths themselves).
 */
static double fzy_score_upper_bound(size_t needle_len, size_t haystack_len)
{
	if (needle_len == 0 || haystack_len < needle_len) {
		return -INFINITY;
	}
	return 0.9 + (double)(needle_len - 1) -
	       0.005 * (double)(haystack_len - needle_len) + 1e-6;
}

/*
 * Evaluate one candidate against the query over its title, basename
 * and full text (plan §6.2 fields 1-3 and 6). False if no field is a
 * subsequence match. No allocation. Fields are evaluated
 * name-first (title, basename, then text): the short name fields
 * usually decide the match, and the long text field (a full path
 * or an application corpus) is then scored only when it can still
 * improve the tier or the best score (see the skip test inside).
 * Tier 2 is a whole-field prefix or a token-prefix in any field;
 * token_exact_name records a whole-token match in a name field.
 */
static bool evaluate_candidate(const struct launcher_search_engine *engine,
			       const char *query, uint64_t generation,
			       int64_t now_unix_ns,
			       const stored_candidate *cand,
			       launcher_result *out)
{
	const char *fields[3];
	bool is_name_field[3];
	struct {
		bool matched;
		double score;
	} matched_scores[3];
	bool any = false;
	bool best_is_name = false;
	bool token_exact_name = false;
	bool starts_with_name = false;
	/* Cached text-field prefix scans from the skip test below,
	 * reused by the tier computation for the same field. */
	bool text_scan_known = false;
	bool text_scan_starts = false;
	bool text_scan_token = false;
	int best_field = 0;
	double best_score = 0.0;
	double quality;
	int tier = 1;
	int f;
	int oi;
	size_t query_len = strlen(query);
	/* Name fields first (title, basename), full text last. */
	static const int field_order[3] = {1, 2, 0};

	fields[0] = cand->text;
	is_name_field[0] = false;
	fields[1] = cand->title;
	is_name_field[1] = true;
	fields[2] = cand->text + cand->basename_offset;
	is_name_field[2] = true;
	matched_scores[0].matched = false;
	matched_scores[0].score = 0.0;
	matched_scores[1].matched = false;
	matched_scores[1].score = 0.0;
	matched_scores[2].matched = false;
	matched_scores[2].score = 0.0;

	for (oi = 0; oi < 3; oi++) {
		double field_score = 0.0;
		bool field_matched = false;
		bool reused = false;

		f = field_order[oi];
		/* Reuse the score when a field repeats an already
		 * evaluated string (common: title == text,
		 * title == basename, or basename == whole text).
		 * Equality was computed once at registration
		 * (field_flags). The name-field bonus below still
		 * applies per field. */
		if (f == 2 && (cand->field_flags & 2U) != 0) {
			field_matched = matched_scores[1].matched;
			field_score = matched_scores[1].score;
			reused = true;
		} else if (f == 0 && (cand->field_flags & 1U) != 0) {
			field_matched = matched_scores[1].matched;
			field_score = matched_scores[1].score;
			reused = true;
		} else if (f == 0 && cand->basename_offset == 0) {
			field_matched = matched_scores[2].matched;
			field_score = matched_scores[2].score;
			reused = true;
		}
		/* Skip the long text field's DP when the name fields
		 * already matched and text provably cannot improve
		 * either the tier or the best score: its score is at
		 * most fzy_score_upper_bound(query_len, text_len), its
		 * tier at most the exact/token-prefix tier of text,
		 * and it earns no token-exact credit (only name fields
		 * do; the basename==text case took the reuse path
		 * above). An exact text field is tier 3 and never
		 * skipped unless the tier is already 3. */
		if (f == 0 && !reused && any) {
			bool text_cannot_help = false;

			if ((size_t)cand->text_len < query_len) {
				text_cannot_help = true;
			} else {
				int text_tier_ub;
				double text_score_ub;

				text_scan_starts = starts_with_ignore_case(
					fields[0], query);
				text_scan_token = false;
				text_scan_known = true;
				if ((size_t)cand->text_len == query_len &&
				    launcher_str_eq_ignore_ascii_case(query,
								      fields[0])) {
					text_tier_ub = 3;
				} else if (text_scan_starts || text_scan_token) {
					text_tier_ub = 2;
				} else {
					text_tier_ub = 1;
				}
				text_score_ub = fzy_score_upper_bound(
					query_len, cand->text_len);
				if (text_tier_ub < tier ||
				    (text_tier_ub == tier &&
				     text_score_ub <= best_score)) {
					text_cannot_help = true;
				}
			}
			if (text_cannot_help) {
				matched_scores[f].matched = false;
				matched_scores[f].score = 0.0;
				continue;
			}
		}
		if (!reused) {
			if (!launcher_matcher_score(query, fields[f],
						    &field_score)) {
				matched_scores[f].matched = false;
				matched_scores[f].score = 0.0;
				continue;
			}
			field_matched = true;
		}
		matched_scores[f].matched = field_matched;
		matched_scores[f].score = field_score;
		if (!matched_scores[f].matched) {
			continue;
		}
		/* Tier/token scans run once per distinct string: a
		 * reused field is byte-identical to the field its
		 * score came from, whose scans already applied. */
		if (!reused) {
			if (launcher_str_eq_ignore_ascii_case(query,
							      fields[f])) {
				tier = 3;
			} else if (tier < 2) {
				/* Token-prefix tier promotion comes from
				 * name fields (title/basename; for apps
				 * the basename is the whole corpus).
				 * A token match only in the long text
				 * field (a path component) stays tier 1
				 * and ranks by fzy quality there, which
				 * also keeps the top-K bound effective
				 * for path-token queries. Whole-field
				 * prefix counts from any field. */
				bool starts;
				bool token_prefix;

				if (f == 0 && text_scan_known) {
					starts = text_scan_starts;
					token_prefix = false;
				} else {
					starts = starts_with_ignore_case(
						fields[f], query);
					token_prefix =
						!starts && query_len >= 2 &&
						is_name_field[f] &&
						field_token_prefix(fields[f],
								   query);
				}
				if (starts || token_prefix) {
					tier = 2;
				}
			}
			/* Token-exact credit requires a multi-byte query
			 * for the same reason token-prefix tier does:
			 * a one-byte token match ("f" in "f0") is too
			 * common to discriminate (fzy's boundary bonus
			 * already credits it in quality). */
			if (query_len >= 2 && is_name_field[f] &&
			    !token_exact_name &&
			    field_token_exact(fields[f], query)) {
				token_exact_name = true;
			}
			/* Whole-field prefix (offset 0) in a name
			 * field outranks a mid-field token-prefix
			 * match at the same tier. Multi-byte only,
			 * like token-exact: a one-byte field start
			 * is too common to discriminate. The field
			 * matched above, so it is at least
			 * query_len long and the scan is in bounds. */
			if (query_len >= 2 && is_name_field[f] &&
			    !starts_with_name &&
			    starts_with_ignore_case(fields[f], query)) {
				starts_with_name = true;
			}
		}
		if (!any || field_score > best_score ||
		    (field_score == best_score && is_name_field[f] &&
		     !best_is_name)) {
			best_score = field_score;
			best_is_name = is_name_field[f];
			best_field = f;
		}
		any = true;
		/* An exact name-field match cannot be beaten: tier 3,
		 * exact quality and the name bonus are already maxed. */
		if (tier == 3 && best_is_name && best_score == INFINITY) {
			break;
		}
	}
	if (!any) {
		return false;
	}

	out->candidate_id = cand->id;
	out->type = cand->type;
	out->text = cand->text;
	out->title = cand->title;
	out->subtitle = cand->subtitle;
	out->score = best_score;
	out->rank_tier = tier;
	out->sequence = cand->sequence;
	out->generation = generation;
	quality = tier == 3 ? LAUNCHER_RANK_EXACT_QUALITY
			    : clamp_quality(best_score);
	/* Token-exact and field-start are two strengths of the same
	 * name-alignment signal; only the stronger applies, so an
	 * exact token at a field start does not double-count. */
	out->relevance_score =
		quality + (tier == 2 ? engine->ranking_weights.prefix_bonus : 0.0) +
		(token_exact_name
			 ? engine->ranking_weights.token_exact_bonus
			 : starts_with_name
				   ? engine->ranking_weights.starts_with_bonus
				   : 0.0) +
		(best_is_name ? engine->ranking_weights.name_bonus : 0.0) +
		engine->ranking_weights.type_bonus[cand->type];
	/* usage_score is identically 0 for never-used candidates
	 * (frequency term 0, recency gated on use_count > 0, and
	 * invalid/zero-cap weights also score 0): skip the call. */
	out->usage_score = cand->use_count == 0
				   ? 0.0
				   : launcher_ranking_usage_score(
					     &engine->ranking_weights,
					     cand->use_count,
					     cand->last_used_unix_ns,
					     now_unix_ns);
	out->match_field = best_field;
	out->match_positions = NULL; /* filled for finalists in run_search */
	out->match_count = 0;
	return true;
}

static int64_t wall_clock_unix_ns(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_REALTIME, &ts) != 0) {
		return 0;
	}
	return (int64_t)ts.tv_sec * INT64_C(1000000000) + (int64_t)ts.tv_nsec;
}

/*
 * Candidate pre-filter signature check. For a candidate to match,
 * some single field must contain the query as a subsequence, so
 * that field's folded alphanumeric counts are component-wise >=
 * the query's. The candidate signature sums text+title counts
 * (each >= any single field among text/title/basename, since the
 * basename is a substring of text), hence query counts exceeding
 * the signature prove no field can match. Counts are capped at
 * 3 on both sides, which preserves the implication (a capped
 * requirement above a capped count implies the true count is
 * below the true requirement). Non-alphanumeric query bytes are
 * ignored by the filter (they only weaken it, never falsify).
 */
typedef struct {
	uint8_t required[36]; /* capped at 3, index 0-25 letters, 26-35 digits */
	uint8_t distinct[36];
	size_t distinct_count;
} query_signature;

static void query_signature_build(const char *query, query_signature *out)
{
	const unsigned char *p = (const unsigned char *)query;
	size_t i;

	memset(out, 0, sizeof(*out));
	while (*p != '\0') {
		unsigned char folded = signature_fold(*p);
		size_t index = 36;

		if (folded >= 'a' && folded <= 'z') {
			index = (size_t)(folded - 'a');
		} else if (folded >= '0' && folded <= '9') {
			index = 26U + (size_t)(folded - '0');
		}
		if (index < 36 && out->required[index] < 3) {
			out->required[index]++;
		}
		p++;
	}
	for (i = 0; i < 36; i++) {
		if (out->required[i] > 0) {
			out->distinct[out->distinct_count++] = (uint8_t)i;
		}
	}
}

static bool query_signature_passes(const stored_candidate *cand,
				   const query_signature *signature)
{
	size_t i;

	for (i = 0; i < signature->distinct_count; i++) {
		size_t index = signature->distinct[i];
		uint64_t available;

		if (index < 26U) {
			available = (cand->letter_counts >> (index * 2U)) &
				    UINT64_C(3);
		} else {
			available = (cand->digit_counts >>
				     ((index - 26U) * 2U)) &
				    UINT64_C(3);
		}
		if (available < signature->required[index]) {
			return false;
		}
	}
	return true;
}

/*
 * Single-character top-K bound rejection.
 *
 * When the result list is full, most broad-query matches cannot
 * enter it. For a one-byte query we can prove that in O(1) from
 * registration-time metadata alone:
 *
 * - Exact fields (length 1, folded equal) are excluded up front;
 *   those candidates take the full evaluation path (their score
 *   is +infinity, tier 3).
 * - Otherwise the tier is 2 iff some field starts with the query
 *   byte (first chars only), else 1.
 * - The fzy score of any matched field of length m is at most
 *   U(m-1), where U is the upper envelope of the DP recurrence
 *   (bonus <= 0.9): U(-1) = -inf, U(k) = max(k*GAP_LEADING + 0.9,
 *   U(k-1) + GAP_TRAILING), computed with the identical double
 *   operations as the DP itself, so the bound holds bit-exactly
 *   (induction over the recurrence; FP + and * are monotone).
 *   The best field score is therefore at most U(min_len - 1)
 *   over the three field lengths, and relevance is at most
 *   clamp(that) + prefix bonus (if tier 2 possible) + name bonus
 *   + type bonus, added in evaluate_candidate's exact order.
 *
 * The candidate is skipped only when the tuple comparison
 * against the current last incumbent is decided by these bounds
 * (tier, then relevance, then exact usage, then score, then
 * sequence): if the actual tier is below the bound tier, or the
 * actual relevance/usage/score is below its bound, the candidate
 * still ranks after the incumbent, and a duplicate incumbent
 * ranks before it by the same total order. Anything undecided
 * falls through to full evaluation. Equivalence with the generic
 * path is pinned by a brute-force oracle test in test_search.
 */
static bool single_char_cannot_enter(
	const struct launcher_search_engine *engine,
	const stored_candidate *cand, const char *query,
	const double *ub_by_len, int64_t now_unix_ns,
	const launcher_result *last)
{
	unsigned char folded =
		(unsigned char)ascii_lower((unsigned char)query[0]);
	const char *basename = cand->text + cand->basename_offset;
	bool first_matches;
	int tier_ub;
	size_t min_len;
	double score_ub;
	double relevance_ub;
	double usage;

	if ((cand->text_len == 1 &&
	     (unsigned char)ascii_lower((unsigned char)cand->text[0]) ==
		     folded) ||
	    (cand->title_len == 1 &&
	     (unsigned char)ascii_lower((unsigned char)cand->title[0]) ==
		     folded) ||
	    (cand->basename_len == 1 &&
	     (unsigned char)ascii_lower((unsigned char)basename[0]) ==
		     folded)) {
		return false; /* exact field: full evaluation */
	}
	first_matches =
		(unsigned char)ascii_lower((unsigned char)cand->text[0]) ==
			folded ||
		(unsigned char)ascii_lower((unsigned char)cand->title[0]) ==
			folded ||
		(unsigned char)ascii_lower((unsigned char)basename[0]) ==
			folded;
	/* Tier 2 for one-byte queries is whole-field prefix only:
	 * a token-initial match ("some token starts with this
	 * byte") is too common to discriminate, and fzy's boundary
	 * bonus already credits it in the quality term. Keeping
	 * the tier definition at field-prefix here preserves the
	 * O(1) tier rejection this bound exists for (token-prefix
	 * tier promotion applies to queries of length >= 2 in
	 * evaluate_candidate / general_cannot_enter). */
	tier_ub = first_matches ? 2 : 1;
	if (tier_ub < last->rank_tier) {
		return true;
	}
	if (tier_ub > last->rank_tier) {
		return false;
	}
	min_len = cand->text_len;
	if (cand->title_len < min_len) {
		min_len = cand->title_len;
	}
	if (cand->basename_len < min_len) {
		min_len = cand->basename_len;
	}
	if (min_len == 0) {
		return false;
	}
	score_ub = ub_by_len[min_len > 1024 ? 1024 : min_len];
	/* No token-exact term: one-byte queries never earn it
	 * (see evaluate_candidate). */
	relevance_ub =
		clamp_quality(score_ub) +
		(tier_ub == 2 ? engine->ranking_weights.prefix_bonus : 0.0) +
		engine->ranking_weights.name_bonus +
		engine->ranking_weights.type_bonus[cand->type];
	if (relevance_ub < last->relevance_score) {
		return true;
	}
	if (relevance_ub > last->relevance_score &&
	    relevance_ub - last->relevance_score >= 0.01) {
		return false;
	}
	if (relevance_ub == last->relevance_score &&
	    score_ub > last->score && score_ub - last->score >= 0.01) {
		return false;
	}
	/* Close call (within a few ULPs): the envelope bound can sit
	 * 1-2 ULP above the true DP value (multiply vs repeated-add
	 * rounding), which would defeat the equality cascade below.
	 * Tighten rigorously: score the shortest field(s) exactly
	 * with the public matcher, and bound every longer field by
	 * the envelope at its length (at least ~0.005 below the
	 * shortest field's envelope, so no longer field can beat
	 * the exact shortest-field score by more than that gap). */
	{
		const char *fields[3];
		size_t lens[3];
		double tight = -INFINITY;
		size_t f;

		fields[0] = cand->text;
		lens[0] = cand->text_len;
		fields[1] = cand->title;
		lens[1] = cand->title_len;
		fields[2] = basename;
		lens[2] = cand->basename_len;
		{
			double exact_scores[3];
			bool exact_done[3] = {false, false, false};
			bool exact_matched[3] = {false, false, false};

			for (f = 0; f < 3; f++) {
				if (lens[f] != min_len) {
					continue;
				}
				/* Reuse an identical field's exact score
				 * (title==text / title==basename flags, or
				 * basename==whole text) instead of
				 * rescanning the same string. */
				if (f == 1 && (cand->field_flags & 1U) != 0 &&
				    exact_done[0]) {
					if (exact_matched[0] &&
					    exact_scores[0] > tight) {
						tight = exact_scores[0];
					}
					continue;
				}
				if (f == 2 && cand->basename_offset == 0 &&
				    exact_done[0]) {
					if (exact_matched[0] &&
					    exact_scores[0] > tight) {
						tight = exact_scores[0];
					}
					continue;
				}
				if (f == 2 &&
				    (cand->field_flags & 2U) != 0 &&
				    exact_done[1]) {
					if (exact_matched[1] &&
					    exact_scores[1] > tight) {
						tight = exact_scores[1];
					}
					continue;
				}
				exact_done[f] = true;
				exact_matched[f] = launcher_matcher_score(
					query, fields[f], &exact_scores[f]);
				if (exact_matched[f] &&
				    exact_scores[f] > tight) {
					tight = exact_scores[f];
				}
			}
		}
		for (f = 0; f < 3; f++) {
			if (lens[f] == min_len) {
				continue;
			} else {
				double bound =
					ub_by_len[lens[f] > 1024
						  ? 1024
						  : lens[f]];

				if (bound > tight) {
					tight = bound;
				}
			}
		}
		score_ub = tight;
		relevance_ub =
			clamp_quality(score_ub) +
			(tier_ub == 2 ? engine->ranking_weights.prefix_bonus
				      : 0.0) +
			engine->ranking_weights.name_bonus +
			engine->ranking_weights.type_bonus[cand->type];
		if (relevance_ub < last->relevance_score) {
			return true;
		}
		if (relevance_ub > last->relevance_score) {
			return false;
		}
	}
	usage = cand->use_count == 0
			? 0.0
			: launcher_ranking_usage_score(
				  &engine->ranking_weights, cand->use_count,
				  cand->last_used_unix_ns, now_unix_ns);
	if (usage < last->usage_score) {
		return true;
	}
	if (usage > last->usage_score) {
		return false;
	}
	if (score_ub < last->score) {
		return true;
	}
	if (score_ub > last->score) {
		return false;
	}
	return cand->sequence > last->sequence;
}

/*
 * Multi-character top-K bound rejection (the general-query analogue
 * of single_char_cannot_enter). When the result list is full, a
 * candidate can be skipped without any DP work when registration
 * metadata plus cheap token scans prove it ranks after the last
 * incumbent:
 *
 * - No field is at least query-length long -> no field can contain
 *   the query as a subsequence at all.
 * - Tier upper bound: 3 only when some field is exactly the query
 *   (length + case-insensitive equality, checked directly), else
 *   2 when text or title has a token-prefix match (basename tokens
 *   are a subset of text tokens), else 1. Below the incumbent's
 *   tier -> cannot enter.
 * - Score upper bound: fzy_score_upper_bound over the shortest
 *   field that could match gives the best possible fzy quality;
 *   relevance is then bounded by adding only the bonuses the
 *   candidate could possibly earn: prefix when tier_ub is 2,
 *   name/token-exact only when a name field actually contains
 *   the query as a subsequence (token-exact and field-start
 *   checked exactly), plus the type bonus. Exact-tier candidates use the exact
 *   quality constant.
 *
 * Rejection requires the relevance bound to fall strictly below
 * the incumbent's relevance with a 0.01 safety margin, so floating
 * point wobble in the bound can never flip a close call: anything
 * within the margin falls through to full evaluation. Like the
 * single-character path, a duplicate of an incumbent ranks after
 * it by the same total order, so bounding against the last entry
 * alone is sound.
 */
static bool general_cannot_enter(const struct launcher_search_engine *engine,
				 const stored_candidate *cand,
				 const char *query, size_t query_len,
				 const launcher_result *last)
{
	const char *basename = cand->text + cand->basename_offset;
	int tier_ub = 1;
	size_t shortest_usable = 0;
	bool have_usable = false;
	size_t lens[3];
	double score_ub;
	double quality_ub;
	double relevance_ub;
	int i;

	lens[0] = cand->text_len;
	lens[1] = cand->title_len;
	lens[2] = cand->basename_len;
	for (i = 0; i < 3; i++) {
		if (lens[i] >= query_len &&
		    (!have_usable || lens[i] < shortest_usable)) {
			shortest_usable = lens[i];
			have_usable = true;
		}
	}
	if (!have_usable) {
		return true; /* no field can contain the query */
	}
	if ((lens[0] == query_len &&
	     launcher_str_eq_ignore_ascii_case(query, cand->text)) ||
	    (lens[1] == query_len &&
	     launcher_str_eq_ignore_ascii_case(query, cand->title)) ||
	    (lens[2] == query_len &&
	     launcher_str_eq_ignore_ascii_case(query, basename))) {
		tier_ub = 3;
	} else if (starts_with_ignore_case(cand->text, query) ||
		   field_token_prefix(cand->title, query) ||
		   ((cand->field_flags & 2U) == 0 &&
		    field_token_prefix(basename, query))) {
		tier_ub = 2;
	}
	if (tier_ub < last->rank_tier) {
		return true;
	}
	if (tier_ub > last->rank_tier) {
		return false;
	}
	/* Name-field presence decides which bonuses are even
	 * possible: a path-only match (query subsequence only in
	 * the long text field) earns neither the name bonus nor
	 * token-exact credit, and its quality is bounded by the
	 * text length, not the shortest field. The has_match scans
	 * are O(field length) with a simple fold compare, still far
	 * cheaper than a DP evaluation. */
	{
		bool name_possible =
			launcher_matcher_has_match(query, cand->title) ||
			launcher_matcher_has_match(query, basename);
		size_t ub_len = shortest_usable;
		double name_bonus = engine->ranking_weights.name_bonus;
		double token_bonus = 0.0;
		double start_bonus = 0.0;

		if (!name_possible) {
			/* Text-only bound; whether text actually
			 * contains the subsequence is decided by the
			 * full evaluation (re-scanning here would
			 * duplicate its has_match pass). */
			ub_len = cand->text_len;
			name_bonus = 0.0;
		} else {
			if (field_token_exact(cand->title, query) ||
			    ((cand->field_flags & 2U) == 0 &&
			     field_token_exact(basename, query))) {
				token_bonus =
					engine->ranking_weights.token_exact_bonus;
			}
			/* Field-start bonus is possible exactly when
			 * a name field starts with the query
			 * (length-guarded scans, query_len >= 2
			 * as in evaluate_candidate). */
			if ((cand->title_len >= query_len &&
			     starts_with_ignore_case(cand->title, query)) ||
			    (cand->basename_len >= query_len &&
			     starts_with_ignore_case(basename, query))) {
				start_bonus =
					engine->ranking_weights.starts_with_bonus;
			}
		}
		score_ub = fzy_score_upper_bound(query_len, ub_len);
		quality_ub = tier_ub == 3 ? LAUNCHER_RANK_EXACT_QUALITY
					  : clamp_quality(score_ub);
		/* Token-exact and field-start do not stack (see
		 * evaluate_candidate): the bound adds the larger. */
		relevance_ub = quality_ub +
			       (tier_ub == 2
					? engine->ranking_weights.prefix_bonus
					: 0.0) +
			       (token_bonus > start_bonus ? token_bonus
							  : start_bonus) +
			       name_bonus +
			       engine->ranking_weights.type_bonus[cand->type];
	}
	return relevance_ub < last->relevance_score - 0.01;
}

typedef struct {
	struct launcher_search_engine *engine;
	uint64_t generation;
} dict_lookup_context;

static bool dict_generation_current(void *context)
{
	dict_lookup_context *lookup = context;

	return generation_is_current(lookup->engine, lookup->generation);
}

/* Scan the whole catalogue for the worker's current query. Fills
 * engine->worker_results/worker_count. Returns false if the search
 * was cancelled (obsolete or shutting down) part-way through. */
static bool run_search(struct launcher_search_engine *engine,
		       uint64_t generation)
{
	const stored_candidate *candidates = engine->candidates.data;
	size_t total = engine->candidates.len;
	const char *query = launcher_strbuf_cstr(&engine->worker_query);
	const char *local_query = query;
	const char *explicit_term = NULL;
	bool dict_query = false;
	bool dict_mode = false;
	int64_t now_unix_ns;
	size_t i;

	/* Explicit dictionary prefix: locals search the stripped
	 * term below the synthesized dictionary result; calculator
	 * and web synthesis are suppressed in dict mode. The worker
	 * buffer is ours, so terminate the trimmed term in place. */
	if (engine->dictionary_enabled) {
		const char *dict_term = NULL;
		size_t dict_len = 0;

		if (launcher_dictionary_is_dict_query(query, &dict_term,
						       &dict_len)) {
			dict_query = true;
			((char *)dict_term)[dict_len] = '\0';
			local_query = dict_term;
			dict_mode = dict_len > 0;
		}
	}
	/* Explicit web prefix: locals (and the calculator) search the
	 * stripped term; the web synthesis below reads the same range.
	 * The worker buffer is ours, so terminate the term in place. */
	if (!dict_query &&
	    launcher_web_is_explicit_query(query, &explicit_term)) {
		char *end = (char *)explicit_term + strlen(explicit_term);

		while (end > explicit_term &&
		       (end[-1] == ' ' || end[-1] == '\t')) {
			end--;
			*end = '\0';
		}
		local_query = explicit_term;
	}

	engine->worker_count = 0;
	if (local_query[0] == '\0') {
		return true; /* empty query: published empty result list */
	}
	{
		query_signature signature;
		double ub_by_len[1025];
		bool single_char =
			local_query[0] != '\0' && local_query[1] == '\0';
		size_t query_len = strlen(local_query);

		if (single_char) {
			double envelope = -INFINITY;
			size_t k;

			ub_by_len[0] = INFINITY;
			for (k = 0; k < 1024; k++) {
				double via_gap = envelope + -0.005;
				double score = (double)k * -0.005 + 0.9;

				envelope = score > via_gap ? score : via_gap;
				ub_by_len[k + 1] = envelope;
			}
		}
		query_signature_build(local_query, &signature);
		now_unix_ns = wall_clock_unix_ns();
		/* Adaptive general bound: if it rejects almost
		 * nothing over the first 4096 attempts (query shapes
		 * where incumbents sit within bound slack of the
		 * upper bound, e.g. common-token file queries), stop
		 * paying its scans for the rest of this query and go
		 * straight to evaluation. Results are identical
		 * either way (the bound is exactness-preserving);
		 * only the cost path changes. */
		size_t bound_attempts = 0;
		size_t bound_rejects = 0;
		bool bound_enabled = !single_char && query_len >= 2;

		for (i = 0; i < total; i++) {
			launcher_result result;

			if ((i & 255U) == 0 && i != 0 &&
			    !generation_is_current(engine, generation)) {
				return false;
			}
			if (!query_signature_passes(&candidates[i],
						    &signature)) {
				continue;
			}
			if (single_char &&
			    engine->worker_count == engine->max_results &&
			    single_char_cannot_enter(
				    engine, &candidates[i], local_query,
				    ub_by_len,
				    now_unix_ns,
				    &engine->worker_results[engine->worker_count -
							   1])) {
				continue;
			}
			if (bound_enabled &&
			    engine->worker_count == engine->max_results) {
				bool cannot = general_cannot_enter(
					engine, &candidates[i], local_query,
					query_len,
					&engine->worker_results[engine->worker_count -
							   1]);

				bound_attempts++;
				if (cannot) {
					bound_rejects++;
					continue;
				}
				if (bound_attempts == 4096 &&
				    bound_rejects * 10 < bound_attempts) {
					bound_enabled = false;
				}
			}
			if (!evaluate_candidate(engine, local_query,
						generation, now_unix_ns,
						&candidates[i], &result)) {
				continue;
			}
			topk_insert(engine->worker_results,
				    &engine->worker_count,
				    engine->max_results, &result);
		}
	}

	/* Highlight positions for finalist locals only: at most
	 * max_results positions computations per query, never per
	 * candidate. Segment pointers travel with their result
	 * struct through the synthesized insertions below. */
	if (engine->worker_count > 0) {
		size_t query_len = strlen(local_query);
		size_t needed = engine->worker_count * query_len;

		if (needed > engine->worker_positions_cap) {
			size_t *grown = realloc(engine->worker_positions,
						needed * sizeof(*grown));

			if (grown != NULL) {
				engine->worker_positions = grown;
				engine->worker_positions_cap = needed;
			}
		}
		if (needed <= engine->worker_positions_cap) {
			size_t result_index;

			for (result_index = 0;
			     result_index < engine->worker_count;
			     result_index++) {
				launcher_result *entry =
					&engine->worker_results[result_index];
				const char *field =
					entry->match_field == 1
						? entry->title
						: entry->match_field == 2
							? basename_start(
								  entry->text)
							: entry->text;
				double score = 0.0;
				size_t count = 0;
				size_t *segment =
					engine->worker_positions +
					result_index * query_len;

				entry->match_positions = NULL;
				entry->match_count = 0;
				if (field != NULL &&
				    launcher_matcher_score_with_positions(
					    local_query, field, &score,
					    segment, query_len, &count)) {
					entry->match_positions = segment;
					entry->match_count = count;
				}
			}
		}
	}

	/* Synthesized calculator result for live expressions. */
	if (engine->calculator_enabled && !dict_mode) {
		double value;

		if (launcher_calculator_parse_query(local_query, &value)) {
			char formatted[64];
			launcher_result calc;

			memset(&calc, 0, sizeof(calc));
			launcher_strbuf_clear(&engine->calculator_worker_text);
			launcher_strbuf_clear(&engine->calculator_worker_title);
			if (launcher_calculator_format_value(
				    value, formatted, sizeof(formatted)) &&
			    launcher_strbuf_append(&engine->calculator_worker_text,
						   local_query) &&
			    launcher_strbuf_append(
				    &engine->calculator_worker_title, formatted)) {
				calc.candidate_id = 0;
				calc.type = LAUNCHER_RESULT_CALCULATOR;
				calc.text =
					launcher_strbuf_cstr(&engine->calculator_worker_text);
				calc.title = launcher_strbuf_cstr(
					&engine->calculator_worker_title);
				calc.subtitle = "Calculator";
				calc.score = INFINITY;
				calc.rank_tier = 3;
				calc.sequence = UINT64_MAX;
				calc.generation = generation;
				calc.relevance_score =
					LAUNCHER_RANK_EXACT_QUALITY +
					engine->ranking_weights
						.type_bonus[LAUNCHER_RESULT_CALCULATOR];
				calc.usage_score = 0.0;
				topk_insert(engine->worker_results,
					    &engine->worker_count,
					    engine->max_results, &calc);
			}
		}
	}
	/* Synthesized Google fallback (local construction only). */
	if (engine->web_fallback_enabled && !dict_mode) {
		const char *term = NULL;
		bool explicit = launcher_web_is_explicit_query(query, &term);
		const char *term_start;
		const char *term_end;
		bool strong_local = false;
		size_t result_index;

		if (!explicit) {
			term = query;
		}
		term_start = term;
		while (*term_start == ' ' || *term_start == '\t') {
			term_start++;
		}
		term_end = term_start + strlen(term_start);
		while (term_end > term_start &&
		       (term_end[-1] == ' ' || term_end[-1] == '\t')) {
			term_end--;
		}
		for (result_index = 0; result_index < engine->worker_count;
		     result_index++) {
			const launcher_result *r =
				&engine->worker_results[result_index];

			if (r->type != LAUNCHER_RESULT_WEB && r->rank_tier >= 2) {
				strong_local = true;
				break;
			}
		}
		if (term_end > term_start && (explicit || !strong_local)) {
			launcher_result web;
			double score = 0.0;

			memset(&web, 0, sizeof(web));
			launcher_strbuf_clear(&engine->web_worker_text);
			launcher_strbuf_clear(&engine->web_worker_title);
			if (launcher_strbuf_append_n(&engine->web_worker_text,
						     term_start,
						     (size_t)(term_end - term_start)) &&
			    launcher_strbuf_append(&engine->web_worker_title,
						   "Search Google for \"") &&
			    launcher_strbuf_append_n(&engine->web_worker_title,
						     term_start,
						     (size_t)(term_end - term_start)) &&
			    launcher_strbuf_append_char(&engine->web_worker_title,
							'"')) {
				web.candidate_id = UINT64_MAX;
				web.type = LAUNCHER_RESULT_WEB;
				web.text = launcher_strbuf_cstr(
					&engine->web_worker_text);
				web.title = launcher_strbuf_cstr(
					&engine->web_worker_title);
				web.subtitle = "Google Search";
				web.sequence = UINT64_MAX - 1;
				web.generation = generation;
				if (explicit) {
					web.score = INFINITY;
					web.rank_tier = 3;
					web.relevance_score =
						LAUNCHER_RANK_EXACT_QUALITY +
						engine->ranking_weights
							.type_bonus[LAUNCHER_RESULT_WEB];
				} else {
					web.rank_tier = 1;
					if (!launcher_matcher_score(
						    web.text, web.title, &score)) {
						score = 0.0;
					}
					web.score = score;
					web.relevance_score =
						clamp_quality(score) +
						engine->ranking_weights
							.type_bonus[LAUNCHER_RESULT_WEB];
				}
				web.usage_score = 0.0;
				insert_synthesized_result(engine->worker_results,
						  &engine->worker_count,
						  engine->max_results, &web,
						  explicit);
			}
		}
	}
	/* Synthesized dictionary result for explicit "dict " queries:
	 * one bounded sdcv lookup on this worker (or the one-entry
	 * cache), forced to the front like explicit web. A lookup
	 * cancelled by a newer generation aborts this scan. */
	if (dict_mode) {
		launcher_result dict;
		launcher_dictionary_status status;
		bool cache_hit = engine->dictionary_cache_valid &&
				 strcmp(launcher_strbuf_cstr(
						&engine->dictionary_cache_term),
					local_query) == 0;
		bool built = true;

		launcher_strbuf_clear(&engine->dictionary_worker_text);
		launcher_strbuf_clear(&engine->dictionary_worker_title);
		launcher_strbuf_clear(&engine->dictionary_worker_subtitle);
		if (cache_hit) {
			status = engine->dictionary_cache_status;
			built = launcher_strbuf_append(
				&engine->dictionary_worker_subtitle,
				launcher_strbuf_cstr(
					&engine->dictionary_cache_subtitle));
		} else {
			char definition[LAUNCHER_DICTIONARY_MAX_DEFINITION];
			dict_lookup_context lookup_context;

			lookup_context.engine = engine;
			lookup_context.generation = generation;
			status = launcher_dictionary_lookup(
				local_query, definition, sizeof(definition),
				dict_generation_current, &lookup_context);
			if (status == LAUNCHER_DICT_CANCELLED) {
				return false; /* superseded mid-lookup */
			}
			if (status == LAUNCHER_DICT_FOUND) {
				built = launcher_strbuf_append(
					&engine->dictionary_worker_subtitle,
					definition);
			} else if (status == LAUNCHER_DICT_NOT_FOUND) {
				built = launcher_strbuf_append_format(
					&engine->dictionary_worker_subtitle,
					"No definition found for \"%s\" in "
					"local dictionaries",
					local_query);
			} else if (status == LAUNCHER_DICT_TIMEOUT) {
				built = launcher_strbuf_append(
					&engine->dictionary_worker_subtitle,
					"Dictionary lookup timed out");
			} else {
				built = launcher_strbuf_append(
					&engine->dictionary_worker_subtitle,
					"Dictionary unavailable (sdcv not "
					"found or unsupported output)");
			}
			if (built &&
			    (status == LAUNCHER_DICT_FOUND ||
			     status == LAUNCHER_DICT_NOT_FOUND) &&
			    generation_is_current(engine, generation)) {
				bool cached = true;

				launcher_strbuf_clear(
					&engine->dictionary_cache_term);
				launcher_strbuf_clear(
					&engine->dictionary_cache_subtitle);
				cached = launcher_strbuf_append(
						 &engine->dictionary_cache_term,
						 local_query) &&
					 launcher_strbuf_append(
						 &engine->dictionary_cache_subtitle,
						 launcher_strbuf_cstr(
							 &engine->dictionary_worker_subtitle));
				engine->dictionary_cache_status = status;
				engine->dictionary_cache_valid = cached;
			}
		}
		built = built &&
			launcher_strbuf_append(&engine->dictionary_worker_text,
					       local_query) &&
			launcher_strbuf_append(&engine->dictionary_worker_title,
					       local_query);
		if (built) {
			memset(&dict, 0, sizeof(dict));
			dict.candidate_id =
				status == LAUNCHER_DICT_FOUND
					? LAUNCHER_DICTIONARY_ID_FOUND
					: LAUNCHER_DICTIONARY_ID_UNAVAILABLE;
			dict.type = LAUNCHER_RESULT_DICTIONARY;
			dict.text = launcher_strbuf_cstr(
				&engine->dictionary_worker_text);
			dict.title = launcher_strbuf_cstr(
				&engine->dictionary_worker_title);
			dict.subtitle = launcher_strbuf_cstr(
				&engine->dictionary_worker_subtitle);
			dict.score = INFINITY;
			dict.rank_tier = 3;
			dict.sequence = UINT64_MAX - 2;
			dict.generation = generation;
			dict.relevance_score =
				LAUNCHER_RANK_EXACT_QUALITY +
				engine->ranking_weights
					.type_bonus[LAUNCHER_RESULT_DICTIONARY];
			dict.usage_score = 0.0;
			insert_synthesized_result(engine->worker_results,
						  &engine->worker_count,
						  engine->max_results, &dict,
						  true);
		}
	}
	return generation_is_current(engine, generation);
}

static void *worker_main(void *arg)
{
	struct launcher_search_engine *engine = arg;

	for (;;) {
		launcher_strbuf spare;
		uint64_t generation;
		bool completed;

		pthread_mutex_lock(&engine->mutex);
		while (!engine->has_pending && !engine->stopping) {
			pthread_cond_wait(&engine->work_cond, &engine->mutex);
		}
		if (engine->stopping) {
			pthread_mutex_unlock(&engine->mutex);
			break;
		}
		/* Take the pending query by swapping buffers: the worker's
		 * old buffer becomes the (empty) pending slot, reused by
		 * the next submit. No allocation, no copy. */
		spare = engine->pending_query;
		engine->pending_query = engine->worker_query;
		engine->worker_query = spare;
		generation = engine->pending_generation;
		engine->has_pending = false;
		engine->searching = true;
		pthread_mutex_unlock(&engine->mutex);

		completed = run_search(engine, generation);

		pthread_mutex_lock(&engine->mutex);
		engine->searching = false;
		if (completed && !engine->stopping &&
		    generation == engine->latest_generation_locked) {
			launcher_result *tmp = engine->published_results;
			size_t tmp_count = engine->published_count;
			launcher_strbuf spare_text;
			launcher_strbuf spare_title;

			engine->published_results = engine->worker_results;
			engine->published_count = engine->worker_count;
			engine->worker_results = tmp;
			engine->worker_count = tmp_count;
			{
				size_t *tmp_positions =
					engine->published_positions;
				size_t tmp_cap =
					engine->published_positions_cap;

				engine->published_positions =
					engine->worker_positions;
				engine->published_positions_cap =
					engine->worker_positions_cap;
				engine->worker_positions = tmp_positions;
				engine->worker_positions_cap = tmp_cap;
			}
			engine->published_generation = generation;
			spare_text = engine->calculator_published_text;
			engine->calculator_published_text =
				engine->calculator_worker_text;
			engine->calculator_worker_text = spare_text;
			spare_title = engine->calculator_published_title;
			engine->calculator_published_title =
				engine->calculator_worker_title;
			engine->calculator_worker_title = spare_title;
			spare_text = engine->web_published_text;
			engine->web_published_text = engine->web_worker_text;
			engine->web_worker_text = spare_text;
			spare_title = engine->web_published_title;
			engine->web_published_title = engine->web_worker_title;
			engine->web_worker_title = spare_title;
			spare_text = engine->dictionary_published_text;
			engine->dictionary_published_text =
				engine->dictionary_worker_text;
			engine->dictionary_worker_text = spare_text;
			spare_title = engine->dictionary_published_title;
			engine->dictionary_published_title =
				engine->dictionary_worker_title;
			engine->dictionary_worker_title = spare_title;
			spare_text = engine->dictionary_published_subtitle;
			engine->dictionary_published_subtitle =
				engine->dictionary_worker_subtitle;
			engine->dictionary_worker_subtitle = spare_text;
			/* Wake any poll()-based consumer (daemon serve
			 * loop) immediately. Level-triggered eventfd:
			 * the word stays queued until drained, so a
			 * publish landing between the consumer's result
			 * check and its poll() entry cannot be lost. */
			if (engine->notify_fd >= 0) {
				uint64_t word = 1;
				ssize_t ignored =
					write(engine->notify_fd, &word,
					      sizeof(word));
				(void)ignored;
			}
		}
		pthread_cond_broadcast(&engine->done_cond);
		pthread_mutex_unlock(&engine->mutex);
	}
	return NULL;
}

/* ---------------- lifecycle ---------------- */

launcher_search_engine *launcher_search_create(size_t max_results)
{
	return launcher_search_create_with_weights(max_results, NULL);
}

launcher_search_engine *launcher_search_create_with_weights(
	size_t max_results, const launcher_ranking_weights *weights)
{
	struct launcher_search_engine *engine;
	launcher_ranking_weights defaults;

	if (max_results == 0) {
		return NULL;
	}
	if (weights == NULL) {
		defaults = launcher_ranking_default_weights();
		weights = &defaults;
	}
	if (!launcher_ranking_weights_valid(weights)) {
		return NULL;
	}
	engine = calloc(1, sizeof(*engine));
	if (engine == NULL) {
		return NULL;
	}
	engine->max_results = max_results;
	engine->ranking_weights = *weights;
	engine->notify_fd =
		eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC); /* -1: poll fallback */
	atomic_init(&engine->latest_generation, 0);
	atomic_init(&engine->shutdown_requested, false);
	if (pthread_mutex_init(&engine->mutex, NULL) != 0) {
		free(engine);
		return NULL;
	}
	engine->mutex_ready = true;
	{
		/* Timed waits use CLOCK_MONOTONIC deadlines (see
		 * launcher_search_wait_results); the default condvar
		 * clock is CLOCK_REALTIME and would expire instantly. */
		pthread_condattr_t attr;

		if (pthread_condattr_init(&attr) != 0 ||
		    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC) != 0 ||
		    pthread_cond_init(&engine->work_cond, &attr) != 0 ||
		    pthread_cond_init(&engine->done_cond, &attr) != 0) {
			pthread_condattr_destroy(&attr);
			launcher_search_destroy(engine);
			return NULL;
		}
		pthread_condattr_destroy(&attr);
	}
	engine->conds_ready = true;
	if (!launcher_array_init(&engine->candidates,
				 sizeof(stored_candidate))) {
		launcher_search_destroy(engine);
		return NULL;
	}
	launcher_strbuf_init(&engine->pending_query);
	launcher_strbuf_init(&engine->worker_query);
	launcher_strbuf_init(&engine->calculator_worker_text);
	launcher_strbuf_init(&engine->calculator_worker_title);
	launcher_strbuf_init(&engine->calculator_published_text);
	launcher_strbuf_init(&engine->calculator_published_title);
	launcher_strbuf_init(&engine->web_worker_text);
	launcher_strbuf_init(&engine->web_worker_title);
	launcher_strbuf_init(&engine->web_published_text);
	launcher_strbuf_init(&engine->web_published_title);
	launcher_strbuf_init(&engine->dictionary_worker_text);
	launcher_strbuf_init(&engine->dictionary_worker_title);
	launcher_strbuf_init(&engine->dictionary_worker_subtitle);
	launcher_strbuf_init(&engine->dictionary_published_text);
	launcher_strbuf_init(&engine->dictionary_published_title);
	launcher_strbuf_init(&engine->dictionary_published_subtitle);
	launcher_strbuf_init(&engine->dictionary_cache_term);
	launcher_strbuf_init(&engine->dictionary_cache_subtitle);
	engine->worker_results = calloc(max_results, sizeof(launcher_result));
	engine->published_results =
		calloc(max_results, sizeof(launcher_result));
	if (engine->worker_results == NULL ||
	    engine->published_results == NULL) {
		launcher_search_destroy(engine);
		return NULL;
	}
	return engine;
}

void launcher_search_destroy(launcher_search_engine *engine)
{
	if (engine == NULL) {
		return;
	}
	if (engine->worker_started) {
		pthread_mutex_lock(&engine->mutex);
		engine->stopping = true;
		atomic_store(&engine->shutdown_requested, true);
		pthread_cond_broadcast(&engine->work_cond);
		pthread_cond_broadcast(&engine->done_cond);
		pthread_mutex_unlock(&engine->mutex);
		pthread_join(engine->worker, NULL);
		engine->worker_started = false;
	}
	if (engine->candidates.elem_size != 0) {
		stored_candidate *stored = engine->candidates.data;
		size_t i;

		for (i = 0; i < engine->candidates.len; i++) {
			free(stored[i].block);
		}
		launcher_array_deinit(&engine->candidates);
	}
	launcher_strbuf_deinit(&engine->pending_query);
	launcher_strbuf_deinit(&engine->worker_query);
	launcher_strbuf_deinit(&engine->calculator_worker_text);
	launcher_strbuf_deinit(&engine->calculator_worker_title);
	launcher_strbuf_deinit(&engine->calculator_published_text);
	launcher_strbuf_deinit(&engine->calculator_published_title);
	launcher_strbuf_deinit(&engine->web_worker_text);
	launcher_strbuf_deinit(&engine->web_worker_title);
	launcher_strbuf_deinit(&engine->web_published_text);
	launcher_strbuf_deinit(&engine->web_published_title);
	launcher_strbuf_deinit(&engine->dictionary_worker_text);
	launcher_strbuf_deinit(&engine->dictionary_worker_title);
	launcher_strbuf_deinit(&engine->dictionary_worker_subtitle);
	launcher_strbuf_deinit(&engine->dictionary_published_text);
	launcher_strbuf_deinit(&engine->dictionary_published_title);
	launcher_strbuf_deinit(&engine->dictionary_published_subtitle);
	launcher_strbuf_deinit(&engine->dictionary_cache_term);
	launcher_strbuf_deinit(&engine->dictionary_cache_subtitle);
	free(engine->worker_results);
	free(engine->published_results);
	free(engine->worker_positions);
	free(engine->published_positions);
	if (engine->notify_fd >= 0) {
		close(engine->notify_fd);
		engine->notify_fd = -1;
	}
	if (engine->conds_ready) {
		pthread_cond_destroy(&engine->work_cond);
		pthread_cond_destroy(&engine->done_cond);
	}
	if (engine->mutex_ready) {
		pthread_mutex_destroy(&engine->mutex);
	}
	free(engine);
}

bool launcher_search_start(launcher_search_engine *engine)
{
	int rc;

	if (engine == NULL) {
		return false;
	}
	pthread_mutex_lock(&engine->mutex);
	if (engine->worker_started || engine->stopping) {
		pthread_mutex_unlock(&engine->mutex);
		return false;
	}
	engine->worker_started = true;
	pthread_mutex_unlock(&engine->mutex);

	rc = pthread_create(&engine->worker, NULL, worker_main, engine);
	if (rc != 0) {
		pthread_mutex_lock(&engine->mutex);
		engine->worker_started = false;
		pthread_mutex_unlock(&engine->mutex);
		return false;
	}
	return true;
}

/* ---------------- registration ---------------- */

/* Copy one candidate spec into a fresh block and fill its
 * registration-time metadata. id/type/sequence/use fields are
 * left for the caller. False on overflow/OOM (nothing stored). */
static bool candidate_block_alloc(const launcher_candidate *spec,
				  stored_candidate *out)
{
	const char *text = spec->text != NULL ? spec->text : spec->title;
	const char *title = spec->title != NULL ? spec->title : spec->text;
	const char *subtitle = spec->subtitle != NULL ? spec->subtitle : "";
	size_t text_len = strlen(text) + 1;
	size_t title_len = strlen(title) + 1;
	size_t subtitle_len = strlen(subtitle) + 1;
	size_t total;
	char *cursor;

	if (text_len > SIZE_MAX - title_len ||
	    text_len + title_len > SIZE_MAX - subtitle_len) {
		return false;
	}
	total = text_len + title_len + subtitle_len;
	out->block = malloc(total);
	if (out->block == NULL) {
		return false;
	}
	cursor = out->block;
	memcpy(cursor, text, text_len);
	out->text = cursor;
	cursor += text_len;
	memcpy(cursor, title, title_len);
	out->title = cursor;
	cursor += title_len;
	memcpy(cursor, subtitle, subtitle_len);
	out->subtitle = cursor;
	out->basename_offset = basename_offset_of(out->text);
	out->text_len = text_len - 1 > UINT32_MAX ? UINT32_MAX
						  : (uint32_t)(text_len - 1);
	out->title_len = title_len - 1 > UINT32_MAX
				 ? UINT32_MAX
				 : (uint32_t)(title_len - 1);
	out->basename_len = out->text_len - (uint32_t)out->basename_offset;
	out->field_flags = 0;
	if (strcmp(out->title, out->text) == 0) {
		out->field_flags |= 1U;
	}
	if (strcmp(out->title, out->text + out->basename_offset) == 0) {
		out->field_flags |= 2U;
	}
	out->letter_counts = 0;
	out->digit_counts = 0;
	signature_add_text(out->text, &out->letter_counts,
			   &out->digit_counts);
	signature_add_text(out->title, &out->letter_counts,
			   &out->digit_counts);
	return true;
}

bool launcher_search_register_collection(
	struct launcher_search_engine *engine,
	const launcher_candidate *candidates, size_t count)
{
	size_t start_len;
	size_t i;

	if (engine == NULL || candidates == NULL || count == 0) {
		return false;
	}
	pthread_mutex_lock(&engine->mutex);
	if (engine->stopping || engine->searching) {
		pthread_mutex_unlock(&engine->mutex);
		return false;
	}
	for (i = 0; i < count; i++) {
		const launcher_candidate *spec = &candidates[i];

		if ((spec->text == NULL && spec->title == NULL) ||
		    (int)spec->type < (int)LAUNCHER_RESULT_APPLICATION ||
		    (int)spec->type >= (int)LAUNCHER_RESULT_TYPE_COUNT) {
			pthread_mutex_unlock(&engine->mutex);
			return false;
		}
	}

	start_len = engine->candidates.len;
	for (i = 0; i < count; i++) {
		const launcher_candidate *spec = &candidates[i];
		stored_candidate stored;

		memset(&stored, 0, sizeof(stored));
		if (!candidate_block_alloc(spec, &stored)) {
			goto rollback;
		}
		stored.id = spec->id;
		stored.type = spec->type;
		stored.sequence = engine->next_sequence;
		stored.use_count = spec->use_count;
		stored.last_used_unix_ns = spec->last_used_unix_ns;
		if (!launcher_array_push(&engine->candidates, &stored)) {
			free(stored.block);
			goto rollback;
		}
		engine->next_sequence++;
	}
	pthread_mutex_unlock(&engine->mutex);
	return true;

rollback:
	{
		stored_candidate *stored = engine->candidates.data;
		size_t j;

		for (j = start_len; j < engine->candidates.len; j++) {
			free(stored[j].block);
		}
		engine->candidates.len = start_len;
	}
	pthread_mutex_unlock(&engine->mutex);
	return false;
}

bool launcher_search_set_calculator_enabled(launcher_search_engine *engine,
					    bool enabled)
{
	if (engine == NULL) {
		return false;
	}
	pthread_mutex_lock(&engine->mutex);
	if (engine->stopping || engine->searching) {
		pthread_mutex_unlock(&engine->mutex);
		return false;
	}
	engine->calculator_enabled = enabled;
	pthread_mutex_unlock(&engine->mutex);
	return true;
}

bool launcher_search_set_web_fallback_enabled(launcher_search_engine *engine,
					      bool enabled)
{
	if (engine == NULL) {
		return false;
	}
	pthread_mutex_lock(&engine->mutex);
	if (engine->stopping || engine->searching) {
		pthread_mutex_unlock(&engine->mutex);
		return false;
	}
	engine->web_fallback_enabled = enabled;
	pthread_mutex_unlock(&engine->mutex);
	return true;
}

bool launcher_search_set_dictionary_enabled(launcher_search_engine *engine,
					    bool enabled)
{
	if (engine == NULL) {
		return false;
	}
	pthread_mutex_lock(&engine->mutex);
	if (engine->stopping || engine->searching) {
		pthread_mutex_unlock(&engine->mutex);
		return false;
	}
	engine->dictionary_enabled = enabled;
	pthread_mutex_unlock(&engine->mutex);
	return true;
}

bool launcher_search_clear_candidates(launcher_search_engine *engine)
{
	stored_candidate *stored;
	size_t i;

	if (engine == NULL) {
		return false;
	}
	pthread_mutex_lock(&engine->mutex);
	if (engine->stopping || engine->searching) {
		pthread_mutex_unlock(&engine->mutex);
		return false;
	}
	stored = engine->candidates.data;
	for (i = 0; i < engine->candidates.len; i++) {
		free(stored[i].block);
	}
	engine->candidates.len = 0;
	engine->next_sequence = 0;
	/* published results pointed into candidate storage: drop them */
	engine->published_count = 0;
	engine->worker_count = 0;
	engine->published_generation = engine->latest_generation_locked;
	engine->consumed_generation = engine->published_generation;
	pthread_cond_broadcast(&engine->done_cond);
	pthread_mutex_unlock(&engine->mutex);
	return true;
}

/* ---------------- catalogue delta ---------------- */

typedef struct {
	uint64_t id;
	int64_t value; /* -1 removal, >=0 prepared upsert index */
	bool occupied;
} delta_map_entry;

typedef struct {
	stored_candidate cand;
	bool used;
} prepared_candidate;

static size_t delta_map_slot(size_t table_size, uint64_t id)
{
	uint64_t hash = id * UINT64_C(0x9E3779B97F4A7C15);

	hash ^= hash >> 32;
	return (size_t)(hash & (uint64_t)(table_size - 1));
}

static void delta_map_put(delta_map_entry *table, size_t table_size,
			  uint64_t id, int64_t value)
{
	size_t slot = delta_map_slot(table_size, id);

	while (table[slot].occupied && table[slot].id != id) {
		slot = (slot + 1) % table_size;
	}
	table[slot].occupied = true;
	table[slot].id = id;
	table[slot].value = value;
}

static bool delta_map_get(const delta_map_entry *table, size_t table_size,
			  uint64_t id, int64_t *out_value)
{
	size_t slot = delta_map_slot(table_size, id);

	while (table[slot].occupied) {
		if (table[slot].id == id) {
			*out_value = table[slot].value;
			return true;
		}
		slot = (slot + 1) % table_size;
	}
	return false;
}

bool launcher_search_apply_catalogue_delta(
	struct launcher_search_engine *engine, const uint64_t *remove_ids,
	size_t remove_count, const launcher_candidate *upserts,
	size_t upsert_count)
{
	prepared_candidate *prepared = NULL;
	delta_map_entry *table = NULL;
	size_t table_size = 0;
	size_t i;
	bool invalidates_published = false;

	if (engine == NULL || (remove_count > 0 && remove_ids == NULL) ||
	    (upsert_count > 0 && upserts == NULL)) {
		return false;
	}
	for (i = 0; i < upsert_count; i++) {
		const launcher_candidate *spec = &upserts[i];

		if ((spec->text == NULL && spec->title == NULL) ||
		    (int)spec->type < (int)LAUNCHER_RESULT_APPLICATION ||
		    (int)spec->type >= (int)LAUNCHER_RESULT_TYPE_COUNT) {
			return false; /* validated before any change */
		}
	}
	if (remove_count == 0 && upsert_count == 0) {
		return true;
	}

	/* Prepare replacement blocks outside the lock (borrowed spec
	 * strings stay owned by the caller for the whole call). */
	if (upsert_count > 0) {
		prepared = calloc(upsert_count, sizeof(*prepared));
		if (prepared == NULL) {
			return false;
		}
		for (i = 0; i < upsert_count; i++) {
			const launcher_candidate *spec = &upserts[i];
			stored_candidate *slot = &prepared[i].cand;

			if (!candidate_block_alloc(spec, slot)) {
				goto fail_prepared;
			}
			slot->id = spec->id;
			slot->type = spec->type;
			slot->use_count = spec->use_count;
			slot->last_used_unix_ns = spec->last_used_unix_ns;
		}
	}
	table_size = 16;
	while (table_size < (remove_count + upsert_count) * 2U + 16U) {
		table_size *= 2;
	}
	table = calloc(table_size, sizeof(*table));
	if (table == NULL) {
		goto fail_prepared;
	}
	for (i = 0; i < remove_count; i++) {
		delta_map_put(table, table_size, remove_ids[i], -1);
	}
	for (i = 0; i < upsert_count; i++) {
		/* Later duplicates of an id win. */
		delta_map_put(table, table_size, prepared[i].cand.id,
			      (int64_t)i);
	}

	pthread_mutex_lock(&engine->mutex);
	if (engine->stopping || engine->searching) {
		pthread_mutex_unlock(&engine->mutex);
		goto fail_prepared;
	}
	if (!launcher_array_reserve(&engine->candidates, upsert_count)) {
		pthread_mutex_unlock(&engine->mutex);
		goto fail_prepared;
	}
	{
		stored_candidate *stored = engine->candidates.data;
		size_t write_index = 0;
		size_t read_index;

		for (read_index = 0; read_index < engine->candidates.len;
		     read_index++) {
			stored_candidate current = stored[read_index];
			int64_t mapped = -1;
			bool found = delta_map_get(table, table_size,
						   current.id, &mapped);

			if (found && mapped < 0) {
				free(current.block);
				invalidates_published = true;
				continue;
			}
			if (found) {
				prepared_candidate *prep =
					&prepared[(size_t)mapped];

				free(current.block);
				invalidates_published = true;
				current.block = prep->cand.block;
				current.text = prep->cand.text;
				current.title = prep->cand.title;
				current.subtitle = prep->cand.subtitle;
				current.type = prep->cand.type;
				current.use_count = prep->cand.use_count;
				current.last_used_unix_ns =
					prep->cand.last_used_unix_ns;
				current.basename_offset =
					prep->cand.basename_offset;
				current.field_flags = prep->cand.field_flags;
				current.letter_counts =
					prep->cand.letter_counts;
				current.digit_counts =
					prep->cand.digit_counts;
				current.text_len = prep->cand.text_len;
				current.title_len = prep->cand.title_len;
				current.basename_len =
					prep->cand.basename_len;
				prep->cand.block = NULL;
				prep->used = true;
			}
			stored[write_index++] = current;
		}
		engine->candidates.len = write_index;
	}
	for (i = 0; i < upsert_count; i++) {
		prepared_candidate *prep = &prepared[i];
		int64_t mapped = -1;
		bool found;
		stored_candidate *arr;

		if (prep->used) {
			continue;
		}
		found = delta_map_get(table, table_size, prep->cand.id,
				      &mapped);
		if (found && mapped != (int64_t)i) {
			free(prep->cand.block); /* superseded duplicate */
			prep->cand.block = NULL;
			continue;
		}
		prep->cand.sequence = engine->next_sequence++;
		arr = engine->candidates.data;
		arr[engine->candidates.len++] = prep->cand; /* reserved */
		prep->cand.block = NULL;
		prep->used = true;
	}
	if (invalidates_published) {
		/* Published results may point into freed blocks. */
		engine->published_count = 0;
		engine->worker_count = 0;
		engine->published_generation =
			engine->latest_generation_locked;
		engine->consumed_generation = engine->published_generation;
		pthread_cond_broadcast(&engine->done_cond);
	}
	pthread_mutex_unlock(&engine->mutex);
	free(table);
	free(prepared);
	return true;

fail_prepared:
	if (prepared != NULL) {
		for (i = 0; i < upsert_count; i++) {
			free(prepared[i].cand.block);
		}
	}
	free(prepared);
	free(table);
	return false;
}

/* ---------------- submit / collect ---------------- */

uint64_t launcher_search_submit(launcher_search_engine *engine,
				const char *query)
{
	uint64_t generation;
	size_t query_len;

	if (engine == NULL || query == NULL) {
		return 0;
	}
	query_len = strlen(query);
	pthread_mutex_lock(&engine->mutex);
	if (engine->stopping || engine->next_generation == UINT64_MAX) {
		pthread_mutex_unlock(&engine->mutex);
		return 0;
	}
	/* Replace the pending query in its reused buffer (previous
	 * pending query is superseded by definition). Capacity is kept,
	 * so steady-state submits allocate nothing. */
	launcher_strbuf_clear(&engine->pending_query);
	if (!launcher_strbuf_reserve(&engine->pending_query, query_len) ||
	    !launcher_strbuf_append(&engine->pending_query, query)) {
		pthread_mutex_unlock(&engine->mutex);
		return 0;
	}
	generation = ++engine->next_generation;
	engine->latest_generation_locked = generation;
	atomic_store(&engine->latest_generation, generation);
	engine->pending_generation = generation;
	engine->has_pending = true;
	pthread_cond_signal(&engine->work_cond);
	pthread_mutex_unlock(&engine->mutex);
	return generation;
}

bool launcher_search_wait_results(launcher_search_engine *engine,
				  launcher_result *out_results,
				  size_t out_capacity,
				  uint64_t *out_generation, size_t *out_count,
				  int timeout_ms)
{
	struct timespec deadline;
	bool has_deadline = timeout_ms > 0;
	bool infinite = timeout_ms < 0;

	if (engine == NULL || out_results == NULL || out_generation == NULL ||
	    out_count == NULL) {
		return false;
	}
	if (has_deadline) {
		clock_gettime(CLOCK_MONOTONIC, &deadline);
		deadline.tv_sec += timeout_ms / 1000;
		deadline.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
		if (deadline.tv_nsec >= 1000000000L) {
			deadline.tv_sec++;
			deadline.tv_nsec -= 1000000000L;
		}
	}

	pthread_mutex_lock(&engine->mutex);
	while (engine->published_generation <= engine->consumed_generation) {
		int rc;

		if (engine->stopping) {
			pthread_mutex_unlock(&engine->mutex);
			return false;
		}
		if (timeout_ms == 0) {
			pthread_mutex_unlock(&engine->mutex);
			return false;
		}
		if (infinite) {
			pthread_cond_wait(&engine->done_cond, &engine->mutex);
		} else {
			rc = pthread_cond_timedwait(&engine->done_cond,
						    &engine->mutex, &deadline);
			if (rc == ETIMEDOUT) {
				pthread_mutex_unlock(&engine->mutex);
				return false;
			}
		}
	}
	if (out_capacity < engine->published_count) {
		pthread_mutex_unlock(&engine->mutex);
		return false;
	}
	memcpy(out_results, engine->published_results,
	       engine->published_count * sizeof(*out_results));
	*out_generation = engine->published_generation;
	*out_count = engine->published_count;
	engine->consumed_generation = engine->published_generation;
	pthread_mutex_unlock(&engine->mutex);
	return true;
}

bool launcher_search_try_results(launcher_search_engine *engine,
				 launcher_result *out_results,
				 size_t out_capacity,
				 uint64_t *out_generation, size_t *out_count)
{
	return launcher_search_wait_results(engine, out_results, out_capacity,
					    out_generation, out_count, 0);
}

bool launcher_search_wait_idle(launcher_search_engine *engine)
{
	if (engine == NULL) {
		return false;
	}
	pthread_mutex_lock(&engine->mutex);
	if (!engine->worker_started) {
		bool idle = !engine->has_pending && !engine->searching;
		pthread_mutex_unlock(&engine->mutex);
		return idle;
	}
	while (engine->has_pending || engine->searching) {
		if (engine->stopping) {
			break;
		}
		pthread_cond_wait(&engine->done_cond, &engine->mutex);
	}
	pthread_mutex_unlock(&engine->mutex);
	return true;
}

size_t launcher_search_max_results(const launcher_search_engine *engine)
{
	return engine != NULL ? engine->max_results : 0;
}

size_t launcher_search_candidate_count(launcher_search_engine *engine)
{
	size_t count;

	if (engine == NULL) {
		return 0;
	}
	pthread_mutex_lock(&engine->mutex);
	count = engine->candidates.len;
	pthread_mutex_unlock(&engine->mutex);
	return count;
}

uint64_t launcher_search_latest_generation(
	const launcher_search_engine *engine)
{
	if (engine == NULL) {
		return 0;
	}
	return atomic_load(&engine->latest_generation);
}

int launcher_search_notification_fd(const launcher_search_engine *engine)
{
	return engine != NULL ? engine->notify_fd : -1;
}
