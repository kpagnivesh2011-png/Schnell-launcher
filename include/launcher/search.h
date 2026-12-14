#ifndef LAUNCHER_SEARCH_H
#define LAUNCHER_SEARCH_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "launcher/common.h"
#include "launcher/result.h"

/*
 * Asynchronous live-search engine (plan §3.1, §4.7, §6).
 *
 * One long-lived search worker thread scans registered candidate
 * collections; the calling thread only submits queries and collects
 * published results, so searching never blocks the caller. There is
 * no thread-per-keystroke and no GUI dependency.
 *
 * Query lifecycle: every submit() copies the query text (into reused
 * engine buffers — no allocation in steady state) and returns a
 * monotonically increasing generation. The pending slot has depth
 * one: a newer submit supersedes an unstarted older query. A running
 * search checks several times per scan whether its generation is
 * still latest and abandons obsolete work cooperatively. Results
 * are published only if their generation is still the latest when
 * the scan finishes, so stale results can never replace newer ones.
 * Publishing swaps preallocated buffers; collecting results copies
 * at most max_results structs into the caller's array.
 *
 * Ranking (deterministic, plan §6.2/§3.7): web candidates always
 * follow local ones; then rank_tier (exact > prefix > subsequence,
 * over the best of title/basename/full text, where prefix includes
 * a whole-token prefix match inside a name field — title or
 * basename, which for applications is the searchable corpus — for
 * multi-byte queries), then a relevance score (capped fzy quality
 * + prefix/name/token-exact/type bonuses from
 * launcher_ranking_weights; a name-field token exactly equal to
 * the query earns the token-exact bonus), then a capped usage
 * score (recency and frequency, strictly below max_usage_boost and
 * only consulted after relevance — never enough to cross a tier),
 * then raw fzy score, then registration sequence. Duplicates (same
 * type and case-insensitive text/title/subtitle) collapse to the
 * best-ranked copy. The result list is a bounded top-K
 * (max_results from create), maintained incrementally without
 * sorting or allocating per candidate.
 *
 * Empty queries publish an empty result list under their generation.
 *
 * Threading/lifetime contract:
 * - submit/collect may be called from the UI thread while the worker
 *   runs; results are consumed through a single-consumer watermark
 *   (one waiter at a time is assumed).
 * - register_collection() copies candidate strings into engine
 *   storage and may be called any time except while a search is
 *   actively scanning; then it fails (false) rather than racing.
 *   It briefly holds the engine lock, so do it outside keystroke
 *   handling when possible (daemon catalogue publishing does this
 *   at batch boundaries in a later milestone).
 * - destroy() stops and joins the worker; call it from outside the
 *   worker. Candidate/result string pointers stay valid until then.
 */
typedef struct launcher_search_engine launcher_search_engine;

/* Candidate supplied by a provider at registration. Strings are
 * borrowed only for the call and copied by the engine. `text` is the
 * searchable string; NULL text falls back to title, NULL title falls
 * back to text, NULL subtitle means "". At least one of text/title
 * must be non-NULL. `id` is the stable result id echoed in results. */
typedef struct {
	uint64_t id;
	const char *text;
	const char *title;
	const char *subtitle;
	launcher_result_type type;
	uint64_t use_count;	   /* usage frequency; 0 = never used */
	int64_t last_used_unix_ns; /* last use; 0 = never (recency) */
} launcher_candidate;

/*
 * Internal ranking weights (plan §6.2 starting rules; defaults in
 * launcher/config.h). Bonuses must be finite and >= 0; the usage
 * boost is the hard cap on recency+frequency influence.
 * type_bonus is indexed by launcher_result_type.
 */
typedef struct {
	double prefix_bonus;
	double starts_with_bonus; /* name field starts with the query;
				  * not stacked with token_exact_bonus */
	double token_exact_bonus;
	double name_bonus;
	double type_bonus[LAUNCHER_RESULT_TYPE_COUNT];
	double max_usage_boost;
	int64_t recency_half_life_seconds;
} launcher_ranking_weights;

launcher_ranking_weights launcher_ranking_default_weights(void);
bool launcher_ranking_weights_valid(const launcher_ranking_weights *weights);

/*
 * Bounded usage score in [0, max_usage_boost]: half from frequency
 * (use_count/(use_count+1), diminishing), half from recency
 * (exponential decay with the configured half-life; 0 if never
 * used). Invalid weights or never-used candidates score 0.
 */
double launcher_ranking_usage_score(const launcher_ranking_weights *weights,
				    uint64_t use_count,
				    int64_t last_used_unix_ns,
				    int64_t now_unix_ns);

/* Create an engine keeping at most max_results results per query
 * (> 0 required). The worker is not started yet; submits before
 * start() are queued (latest only) and run once started. */
launcher_search_engine *launcher_search_create(size_t max_results);

/* As create(), with explicit ranking weights (NULL = defaults from
 * launcher/config.h). Invalid weights -> NULL. */
launcher_search_engine *launcher_search_create_with_weights(
	size_t max_results, const launcher_ranking_weights *weights);

/* Stop/join the worker if running and free everything. NULL-safe. */
void launcher_search_destroy(launcher_search_engine *engine);

/* Append a copied batch of candidates (atomic: all or none).
 * False on bad args or while a search is actively scanning. */
bool launcher_search_register_collection(launcher_search_engine *engine,
					 const launcher_candidate *candidates,
					 size_t count);

/* Spawn the single search worker. False if already started. */
bool launcher_search_start(launcher_search_engine *engine);

/*
 * Enable/disable synthesized calculator results: when enabled, a
 * query that launcher_calculator_parse_query() accepts also yields
 * a CALCULATOR result (title = formatted value, candidate_id 0)
 * updated on every keystroke. Disabled by default. False while a
 * search is actively scanning. Note the calculator result's
 * text/title point into alternating engine buffers (swapped with
 * each publish), unlike registered candidates whose strings stay
 * valid until clear/destroy.
 */
bool launcher_search_set_calculator_enabled(launcher_search_engine *engine,
					    bool enabled);

/*
 * Enable/disable the synthesized Google fallback result. When
 * enabled, a query with no sufficiently relevant local result
 * (no exact/prefix-tier local match) also yields a WEB result
 * ("Search Google for \"…\"") ranked after all local results; an
 * explicit '?' prefix forces the web result to the front instead.
 * Only the URL/text is constructed locally — never any network
 * activity. Disabled by default; false while scanning. Like
 * calculator results, the web result's text/title point into
 * alternating engine buffers swapped per publish: copy them
 * before submitting the next query.
 */
bool launcher_search_set_web_fallback_enabled(launcher_search_engine *engine,
					      bool enabled);

/*
 * Enable/disable synthesized inline dictionary results. When
 * enabled, a query with an explicit "dict " prefix (see
 * launcher/dictionary.h) searches locals for the stripped term and
 * forces one DICTIONARY result to the front; its subtitle is the
 * first definition looked up with one short-lived sdcv process on
 * the worker (killed if the generation goes stale), or an
 * explanatory line when sdcv/the entry is unavailable. Calculator
 * and web synthesis are suppressed for dict queries. Disabled by
 * default; false while scanning. Like calculator/web results, the
 * dictionary result's strings point into alternating engine buffers
 * swapped per publish: copy them before submitting the next query.
 * candidate_id is LAUNCHER_DICTIONARY_ID_FOUND when the subtitle
 * is a real definition, else LAUNCHER_DICTIONARY_ID_UNAVAILABLE.
 */
bool launcher_search_set_dictionary_enabled(launcher_search_engine *engine,
					    bool enabled);

/*
 * Remove every registered candidate (and any published results,
 * which referenced them). For catalogue refreshes (e.g. a rescanned
 * application index). False while a search is actively scanning.
 * Registration sequences restart from 0 afterwards.
 */
bool launcher_search_clear_candidates(launcher_search_engine *engine);

/*
 * Apply a catalogue delta atomically (one lock hold; the daemon
 * feeds it incremental index changes instead of clearing and
 * re-registering the whole catalogue on every file change).
 * Candidates whose id is in remove_ids are dropped; each upsert
 * replaces the strings/type/usage of the candidate with that id
 * (registration sequence preserved) or appends a new candidate
 * when the id is unknown. Unknown removal ids are ignored.
 * Removals settle before upserts for the same id (callers should
 * keep the sets disjoint). If a replacement/removal frees blocks
 * that published results pointed into, the published list is
 * dropped (mirroring clear_candidates) and the caller re-submits
 * its current query. False without changes while a search is
 * actively scanning (retry when idle), on bad args, or on OOM
 * during preparation.
 */
bool launcher_search_apply_catalogue_delta(
	struct launcher_search_engine *engine, const uint64_t *remove_ids,
	size_t remove_count, const launcher_candidate *upserts,
	size_t upsert_count);

/*
 * Submit a new query (the live-search entry point: call on every
 * keystroke, no Enter needed). Returns its generation (> 0), or 0 on
 * error (NULL args, allocation failure, engine stopping). The query
 * string is copied; the caller may reuse/free it immediately after.
 */
uint64_t launcher_search_submit(launcher_search_engine *engine,
				const char *query);

/*
 * Collect the newest published results not yet consumed.
 * timeout_ms: -1 waits indefinitely, 0 polls, >0 waits at most that
 * long. out_results must hold at least the published count (allocate
 * launcher_search_max_results() entries). On success the watermark
 * advances: superseded generations are never delivered. False on
 * timeout (no new results), bad args, or too-small out_results.
 */
bool launcher_search_wait_results(launcher_search_engine *engine,
				  launcher_result *out_results,
				  size_t out_capacity,
				  uint64_t *out_generation,
				  size_t *out_count, int timeout_ms);

/* Non-blocking form of launcher_search_wait_results(). */
bool launcher_search_try_results(launcher_search_engine *engine,
				 launcher_result *out_results,
				 size_t out_capacity,
				 uint64_t *out_generation,
				 size_t *out_count);

/* Block until no query is pending and no search is scanning.
 * Requires a started worker to make progress with pending work;
 * on an unstarted engine returns whether nothing is pending. */
bool launcher_search_wait_idle(launcher_search_engine *engine);

size_t launcher_search_max_results(const launcher_search_engine *engine);
size_t launcher_search_candidate_count(launcher_search_engine *engine);
uint64_t launcher_search_latest_generation(
	const launcher_search_engine *engine);

/*
 * Notification fd for poll(): becomes readable whenever the worker
 * publishes new results (and stays readable until drained with
 * read()). Lets a serving loop sleep in poll() on the client socket
 * plus this fd instead of waking on a timer to check for results.
 * Draining is level-triggered-safe: read 8-byte words until EAGAIN.
 * Returns -1 when notifications are unavailable (callers then fall
 * back to their normal poll timeout). The fd is owned by the engine
 * and must not be used after launcher_search_destroy().
 */
int launcher_search_notification_fd(
	const launcher_search_engine *engine);

#endif /* LAUNCHER_SEARCH_H */
