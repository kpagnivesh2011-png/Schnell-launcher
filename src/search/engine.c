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
#include <time.h>

#include "launcher/array.h"
#include "launcher/calculator.h"
#include "launcher/config.h"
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

	_Atomic uint64_t latest_generation;
	_Atomic bool shutdown_requested;
};

/* ---------------- ranking (bounded top-K, no allocation) ---------------- */

static char ascii_lower(unsigned char c)
{
	if (c >= 'A' && c <= 'Z') {
		return (char)(c + ('a' - 'A'));
	}
	return (char)c;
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
 * text/title/subtitle. The best-ranked copy wins (see topk_insert). */
static bool same_identity(const launcher_result *a, const launcher_result *b)
{
	return a->type == b->type &&
	       launcher_str_eq_ignore_ascii_case(a->text, b->text) &&
	       launcher_str_eq_ignore_ascii_case(a->title, b->title) &&
	       launcher_str_eq_ignore_ascii_case(a->subtitle, b->subtitle);
}

static void topk_insert(launcher_result *results, size_t *count,
			size_t capacity, const launcher_result *candidate)
{
	size_t pos;
	size_t move_to;
	size_t i;

	/* Deduplicate against the current list first: a better-ranked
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

	/* pos must be computed after any dedup removal changed *count. */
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
 * Insert a synthesized web result. Fallback web results rank after
 * all locals (comparator), so when the top-K is full the last local
 * is evicted to reserve the fallback slot. Explicit web results
 * are forced to the front (user intent), evicting the last entry.
 * An identical already-registered web result is left to the normal
 * dedup logic in topk_insert.
 */
static void insert_web_result(launcher_result *results, size_t *count,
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

/*
 * Evaluate one candidate against the query over its title, basename
 * and full text (plan §6.2 fields 1-3 and 6). False if no field is a
 * subsequence match. No allocation.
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
	double best_score = 0.0;
	double quality;
	int tier = 1;
	int f;

	fields[0] = cand->text;
	is_name_field[0] = false;
	fields[1] = cand->title;
	is_name_field[1] = true;
	fields[2] = basename_start(cand->text);
	is_name_field[2] = true;

	for (f = 0; f < 3; f++) {
		double field_score = 0.0;
		bool field_matched = false;
		int p;

		/* Reuse the score when a field repeats an earlier string
		 * (common: title == text, or title == basename). The
		 * name-field bonus below still applies per field. */
		for (p = 0; p < f; p++) {
			if (strcmp(fields[p], fields[f]) == 0) {
				field_matched = matched_scores[p].matched;
				field_score = matched_scores[p].score;
				break;
			}
		}
		if (p == f) {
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
		if (launcher_str_eq_ignore_ascii_case(query, fields[f])) {
			tier = 3;
		} else if (tier < 2 &&
			   starts_with_ignore_case(fields[f], query)) {
			tier = 2;
		}
		if (!any || field_score > best_score ||
		    (field_score == best_score && is_name_field[f] &&
		     !best_is_name)) {
			best_score = field_score;
			best_is_name = is_name_field[f];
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
	out->relevance_score =
		quality + (tier == 2 ? engine->ranking_weights.prefix_bonus : 0.0) +
		(best_is_name ? engine->ranking_weights.name_bonus : 0.0) +
		engine->ranking_weights.type_bonus[cand->type];
	out->usage_score = launcher_ranking_usage_score(
		&engine->ranking_weights, cand->use_count,
		cand->last_used_unix_ns, now_unix_ns);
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
	int64_t now_unix_ns;
	size_t i;

	/* Explicit web prefix: locals (and the calculator) search the
	 * stripped term; the web synthesis below reads the same range.
	 * The worker buffer is ours, so terminate the term in place. */
	if (launcher_web_is_explicit_query(query, &explicit_term)) {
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
	now_unix_ns = wall_clock_unix_ns();
	for (i = 0; i < total; i++) {
		launcher_result result;

		if ((i & 255U) == 0 && i != 0 &&
		    !generation_is_current(engine, generation)) {
			return false;
		}
		if (!evaluate_candidate(engine, local_query, generation, now_unix_ns,
					&candidates[i], &result)) {
			continue;
		}
		topk_insert(engine->worker_results, &engine->worker_count,
			    engine->max_results, &result);
	}

	/* Synthesized calculator result for live expressions. */
	if (engine->calculator_enabled) {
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
	if (engine->web_fallback_enabled) {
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
				insert_web_result(engine->worker_results,
						  &engine->worker_count,
						  engine->max_results, &web,
						  explicit);
			}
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
	free(engine->worker_results);
	free(engine->published_results);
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
		const char *text = spec->text != NULL ? spec->text : spec->title;
		const char *title =
			spec->title != NULL ? spec->title : spec->text;
		const char *subtitle = spec->subtitle != NULL ? spec->subtitle : "";
		size_t text_len = strlen(text) + 1;
		size_t title_len = strlen(title) + 1;
		size_t subtitle_len = strlen(subtitle) + 1;
		size_t total;
		stored_candidate stored;
		char *cursor;

		if (text_len > SIZE_MAX - title_len ||
		    text_len + title_len > SIZE_MAX - subtitle_len) {
			goto rollback;
		}
		total = text_len + title_len + subtitle_len;
		stored.block = malloc(total);
		if (stored.block == NULL) {
			goto rollback;
		}
		cursor = stored.block;
		memcpy(cursor, text, text_len);
		stored.text = cursor;
		cursor += text_len;
		memcpy(cursor, title, title_len);
		stored.title = cursor;
		cursor += title_len;
		memcpy(cursor, subtitle, subtitle_len);
		stored.subtitle = cursor;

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
