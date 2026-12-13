/* Dedicated tests for unified ranking (launcher/search.h ranking). */

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "launcher/matcher.h"
#include "launcher/search.h"
#include "launcher/string_util.h"

static int failures;

#define CHECK(condition)                                                   \
	do {                                                               \
		if (!(condition)) {                                      \
			fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__,    \
				__LINE__, #condition);                   \
			failures++;                                      \
		}                                                        \
	} while (0)

enum { MAXR = 16 };

static launcher_search_engine *make_engine(const launcher_ranking_weights *weights,
					   const launcher_candidate *cands, size_t count)
{
	launcher_search_engine *engine =
		launcher_search_create_with_weights(MAXR, weights);

	CHECK(engine != NULL);
	if (engine == NULL) {
		return NULL;
	}
	CHECK(launcher_search_register_collection(engine, cands, count));
	CHECK(launcher_search_start(engine));
	return engine;
}

static size_t run_query(launcher_search_engine *engine, const char *query,
			launcher_result *results)
{
	uint64_t generation = 0;
	size_t count = 0;

	CHECK(engine != NULL);
	if (engine == NULL) {
		return 0;
	}
	CHECK(launcher_search_submit(engine, query) != 0);
	CHECK(launcher_search_wait_results(engine, results, MAXR, &generation,
					   &count, 5000));
	CHECK(generation != 0);
	return count;
}

static int find_id(const launcher_result *results, size_t count, uint64_t id)
{
	size_t i;

	for (i = 0; i < count; i++) {
		if (results[i].candidate_id == id) {
			return (int)i;
		}
	}
	return -1;
}

static bool same_identity(const launcher_result *a, const launcher_result *b)
{
	return a->type == b->type &&
	       launcher_str_eq_ignore_ascii_case(a->text, b->text) &&
	       launcher_str_eq_ignore_ascii_case(a->title, b->title) &&
	       launcher_str_eq_ignore_ascii_case(a->subtitle, b->subtitle);
}

static void test_tiers_and_types(void)
{
	static const launcher_candidate cands[] = {
		{.id = 10, .text = "fxxixrxxe", .title = "fxxixrxxe",
		 .type = LAUNCHER_RESULT_FILE},
		{.id = 11, .text = "firefox", .title = "firefox",
		 .type = LAUNCHER_RESULT_APPLICATION},
		{.id = 12, .text = "fire", .title = "fire",
		 .type = LAUNCHER_RESULT_FILE},
		{.id = 13, .text = "Fire", .title = "Fire",
		 .type = LAUNCHER_RESULT_APPLICATION},
		{.id = 14, .text = "f-i-r-e", .title = "f-i-r-e",
		 .type = LAUNCHER_RESULT_CALCULATOR},
	};
	launcher_result results[MAXR];
	launcher_result again[MAXR];
	size_t count;
	size_t count2;
	size_t i;
	launcher_search_engine *engine = make_engine(NULL, cands, 5);

	if (engine == NULL) {
		return;
	}
	count = run_query(engine, "fire", results);
	CHECK(count == 5);
	if (count == 5) {
		/* exact app (type bonus) > exact file > prefix > the two
		 * tier-1 subsequence matches (file and calculator) */
		CHECK(results[0].candidate_id == 13);
		CHECK(results[1].candidate_id == 12);
		CHECK(results[2].candidate_id == 11);
		CHECK(results[0].rank_tier == 3 && results[2].rank_tier == 2);
		CHECK(results[3].rank_tier == 1 && results[4].rank_tier == 1);
		CHECK(results[3].candidate_id == 10 ||
		      results[3].candidate_id == 14);
		CHECK(results[4].candidate_id == 10 ||
		      results[4].candidate_id == 14);
		/* applications and files coexist in one list */
		CHECK(find_id(results, count, 11) >= 0 &&
		      find_id(results, count, 12) >= 0);
	}

	/* determinism: same query again -> identical ids and scores */
	count2 = run_query(engine, "fire", again);
	CHECK(count2 == count);
	for (i = 0; i < count && i < count2; i++) {
		CHECK(again[i].candidate_id == results[i].candidate_id);
		CHECK(again[i].score == results[i].score);
		CHECK(again[i].relevance_score == results[i].relevance_score);
		CHECK(again[i].rank_tier == results[i].rank_tier);
	}
	launcher_search_destroy(engine);
}

static void test_path_and_name_relevance(void)
{
	static const launcher_candidate cands[] = {
		{.id = 40, .text = "documents/notes.txt", .title = "notes.txt",
		 .subtitle = "documents", .type = LAUNCHER_RESULT_FILE},
		{.id = 41, .text = "notes/archive.txt", .title = "archive.txt",
		 .subtitle = "notes", .type = LAUNCHER_RESULT_FILE},
		{.id = 42, .text = "src/main.c", .title = "main.c",
		 .type = LAUNCHER_RESULT_FILE},
		{.id = 43, .text = "main/README", .title = "README",
		 .type = LAUNCHER_RESULT_FILE},
	};
	launcher_result results[MAXR];
	size_t count;
	launcher_search_engine *engine = make_engine(NULL, cands, 4);

	if (engine == NULL) {
		return;
	}
	/* name (title/basename) match beats path-only match */
	count = run_query(engine, "notes", results);
	CHECK(find_id(results, count, 40) >= 0 && find_id(results, count, 41) >= 0);
	CHECK(find_id(results, count, 40) < find_id(results, count, 41));

	count = run_query(engine, "main", results);
	CHECK(find_id(results, count, 42) >= 0 && find_id(results, count, 43) >= 0);
	CHECK(find_id(results, count, 42) < find_id(results, count, 43));

	launcher_search_destroy(engine);
}

static void test_calculator_and_web_priorities(void)
{
	static const launcher_candidate calc_cands[] = {
		{.id = 30, .text = "2+2", .title = "2+2",
		 .type = LAUNCHER_RESULT_FILE},
		{.id = 31, .text = "2+2", .title = "2+2",
		 .type = LAUNCHER_RESULT_APPLICATION},
		{.id = 32, .text = "2+2", .title = "4",
		 .subtitle = "Calculator", .type = LAUNCHER_RESULT_CALCULATOR},
	};
	static const launcher_candidate web_cands[] = {
		{.id = 20, .text = "Firefox", .title = "Firefox",
		 .type = LAUNCHER_RESULT_APPLICATION},
		{.id = 21, .text = "f-i-r-e-f-o-x", .title = "f-i-r-e-f-o-x",
		 .type = LAUNCHER_RESULT_FILE},
		{.id = 22, .text = "Search Google for \"firefox\"",
		 .title = "Search Google for \"firefox\"",
		 .type = LAUNCHER_RESULT_WEB},
	};
	launcher_result results[MAXR];
	size_t count;
	launcher_search_engine *engine;

	/* within the same exact tier: calculator > application > file */
	engine = make_engine(NULL, calc_cands, 3);
	if (engine != NULL) {
		count = run_query(engine, "2+2", results);
		CHECK(count == 3);
		if (count == 3) {
			CHECK(results[0].candidate_id == 32);
			CHECK(results[1].candidate_id == 31);
			CHECK(results[2].candidate_id == 30);
		}
		launcher_search_destroy(engine);
	}

	/* web fallback never displaces a local result */
	engine = make_engine(NULL, web_cands, 3);
	if (engine != NULL) {
		count = run_query(engine, "firefox", results);
		CHECK(count == 3);
		if (count == 3) {
			CHECK(results[0].candidate_id == 20);
			CHECK(results[1].candidate_id == 21);
			CHECK(results[2].candidate_id == 22);
			CHECK(results[2].type == LAUNCHER_RESULT_WEB);
		}
		launcher_search_destroy(engine);
	}
}

static int64_t now_unix_ns(void)
{
	return (int64_t)time(NULL) * INT64_C(1000000000);
}

static void test_usage_is_bounded_tiebreak(void)
{
	int64_t now = now_unix_ns();
	const int64_t month_ns = INT64_C(2592000000000000); /* 30 days */
	launcher_ranking_weights weights = launcher_ranking_default_weights();
	int64_t half_life_ns;

	/* direct usage_score contract */
	CHECK(launcher_ranking_weights_valid(&weights));
	CHECK(weights.max_usage_boost > 0.0);
	CHECK(launcher_ranking_usage_score(&weights, 0, 0, now) == 0.0);
	CHECK(launcher_ranking_usage_score(NULL, 10, now, now) == 0.0);
	{
		double heavy = launcher_ranking_usage_score(&weights, 1000000, now, now);
		double recent = launcher_ranking_usage_score(&weights, 10, now, now);
		double old = launcher_ranking_usage_score(
			&weights, 10,
			now - weights.recency_half_life_seconds * INT64_C(1000000000),
			now);

		CHECK(heavy > 0.0 && heavy <= weights.max_usage_boost);
		CHECK(recent > old);
		half_life_ns = weights.recency_half_life_seconds * INT64_C(1000000000);
		CHECK(half_life_ns > 0);
	}

	{
		launcher_candidate cands[] = {
			{.id = 50, .text = "notes", .title = "notes",
			 .subtitle = "never", .type = LAUNCHER_RESULT_FILE},
			{.id = 51, .text = "notes", .title = "notes",
			 .subtitle = "frequent", .type = LAUNCHER_RESULT_FILE,
			 .use_count = 1000, .last_used_unix_ns = now},
			{.id = 52, .text = "notes", .title = "notes",
			 .subtitle = "old", .type = LAUNCHER_RESULT_FILE,
			 .use_count = 10, .last_used_unix_ns = now - month_ns},
			{.id = 53, .text = "notes", .title = "notes",
			 .subtitle = "recent", .type = LAUNCHER_RESULT_FILE,
			 .use_count = 10, .last_used_unix_ns = now},
		};
		launcher_result results[MAXR];
		size_t count;
		launcher_search_engine *engine = make_engine(NULL, cands, 4);

		if (engine != NULL) {
			count = run_query(engine, "notes", results);
			CHECK(count == 4);
			/* identical relevance: frequent+recent first, then
			 * recent (10 uses), then old (10 uses), then never */
			if (count == 4) {
				CHECK(results[0].candidate_id == 51);
				CHECK(results[1].candidate_id == 53);
				CHECK(results[2].candidate_id == 52);
				CHECK(results[3].candidate_id == 50);
				CHECK(results[0].usage_score >
				      results[3].usage_score);
				CHECK(results[3].usage_score == 0.0);
			}
			launcher_search_destroy(engine);
		}
	}

	/* usage must not overwhelm a tier gap (exact beats prefix) */
	{
		launcher_candidate cands[] = {
			{.id = 54, .text = "fox", .title = "fox",
			 .type = LAUNCHER_RESULT_APPLICATION},
			{.id = 55, .text = "foxnews", .title = "foxnews",
			 .type = LAUNCHER_RESULT_APPLICATION,
			 .use_count = 1000000, .last_used_unix_ns = now},
		};
		launcher_result results[MAXR];
		size_t count;
		launcher_search_engine *engine = make_engine(NULL, cands, 2);

		if (engine != NULL) {
			count = run_query(engine, "fox", results);
			CHECK(count == 2);
			if (count == 2) {
				CHECK(results[0].candidate_id == 54);
				CHECK(results[1].candidate_id == 55);
				CHECK(results[1].usage_score >
				      results[0].usage_score);
			}
			launcher_search_destroy(engine);
		}
	}
}

static void test_deduplication(void)
{
	int64_t now = now_unix_ns();
	launcher_candidate cands[] = {
		{.id = 60, .text = "documents/notes.txt", .title = "notes.txt",
		 .subtitle = "documents", .type = LAUNCHER_RESULT_FILE},
		{.id = 61, .text = "documents/notes.txt", .title = "notes.txt",
		 .subtitle = "documents", .type = LAUNCHER_RESULT_FILE,
		 .use_count = 1000, .last_used_unix_ns = now},
		{.id = 62, .text = "documents/notes.txt", .title = "notes.txt",
		 .subtitle = "documents", .type = LAUNCHER_RESULT_APPLICATION},
		{.id = 63, .text = "documents/notes.txt", .title = "notes.txt",
		 .subtitle = "other", .type = LAUNCHER_RESULT_FILE},
	};
	launcher_result results[MAXR];
	size_t count;
	size_t i;
	size_t j;
	launcher_search_engine *engine = make_engine(NULL, cands, 4);

	if (engine == NULL) {
		return;
	}
	count = run_query(engine, "notes", results);
	CHECK(count == 3);
	CHECK(find_id(results, count, 60) < 0); /* weaker duplicate dropped */
	CHECK(find_id(results, count, 61) >= 0); /* best duplicate kept */
	CHECK(find_id(results, count, 62) >= 0); /* different type kept */
	CHECK(find_id(results, count, 63) >= 0); /* different subtitle kept */
	for (i = 0; i < count; i++) {
		for (j = i + 1; j < count; j++) {
			CHECK(!same_identity(&results[i], &results[j]));
		}
	}
	launcher_search_destroy(engine);
}

static void test_configurable_weights(void)
{
	static const launcher_candidate cands[] = {
		{.id = 70, .text = "calc", .title = "calc",
		 .type = LAUNCHER_RESULT_FILE},
		{.id = 71, .text = "calc", .title = "calc",
		 .type = LAUNCHER_RESULT_APPLICATION},
	};
	launcher_ranking_weights custom;
	launcher_result results[MAXR];
	size_t count;
	int t;
	launcher_search_engine *engine;

	{
		launcher_search_engine *tmp =
			launcher_search_create_with_weights(4, NULL);

		CHECK(tmp != NULL);
		launcher_search_destroy(tmp);
	}
	launcher_search_destroy(launcher_search_create_with_weights(4, NULL));

	custom = launcher_ranking_default_weights();
	for (t = 0; t < (int)LAUNCHER_RESULT_TYPE_COUNT; t++) {
		custom.type_bonus[t] = 0.0;
	}

	/* defaults: application type bonus puts the app first */
	engine = make_engine(NULL, cands, 2);
	if (engine != NULL) {
		count = run_query(engine, "calc", results);
		CHECK(count == 2);
		if (count >= 1) {
			CHECK(results[0].candidate_id == 71);
		}
		launcher_search_destroy(engine);
	}

	/* zeroed type bonuses: registration sequence decides instead */
	engine = make_engine(&custom, cands, 2);
	if (engine != NULL) {
		count = run_query(engine, "calc", results);
		CHECK(count == 2);
		if (count >= 1) {
			CHECK(results[0].candidate_id == 70);
		}
		launcher_search_destroy(engine);
	}

	/* invalid weights are rejected */
	custom = launcher_ranking_default_weights();
	custom.prefix_bonus = -1.0;
	CHECK(launcher_search_create_with_weights(4, &custom) == NULL);
	custom = launcher_ranking_default_weights();
	custom.recency_half_life_seconds = 0;
	CHECK(launcher_search_create_with_weights(4, &custom) == NULL);
	custom = launcher_ranking_default_weights();
	custom.name_bonus = NAN;
	CHECK(launcher_search_create_with_weights(4, &custom) == NULL);
	CHECK(!launcher_ranking_weights_valid(NULL));
}

/* Broad one-character query over a few hundred candidates:
 * early top-K rejection must preserve exact-first ordering,
 * uniqueness and tiers (regression for the F5 fast path), and
 * the signature pre-filter must never drop a true match. */
static void test_broad_query(void)
{
	enum { N = 300 };
	launcher_candidate *cands = calloc((size_t)N + 2, sizeof(*cands));
	char (*texts)[64] = calloc((size_t)N + 2, sizeof(*texts));
	launcher_result results[MAXR];
	size_t count;
	size_t i;
	size_t j;
	launcher_search_engine *engine;

	CHECK(cands != NULL && texts != NULL);
	if (cands == NULL || texts == NULL) {
		free(cands);
		free(texts);
		return;
	}
	for (i = 0; i < (size_t)N; i++) {
		snprintf(texts[i], sizeof(texts[i]), "files/item-%03zu.txt", i);
		cands[i].id = (uint64_t)i + 1;
		cands[i].text = texts[i];
		cands[i].title = texts[i] + 6; /* basename */
		cands[i].subtitle = "files";
		cands[i].type = LAUNCHER_RESULT_FILE;
	}
	/* later duplicate of item-000 (registration sequence loses) */
	snprintf(texts[N], sizeof(texts[N]), "files/item-000.txt");
	cands[N].id = 9001;
	cands[N].text = texts[N];
	cands[N].title = texts[N] + 6;
	cands[N].subtitle = "files";
	cands[N].type = LAUNCHER_RESULT_FILE;
	/* exact match for the broad query */
	snprintf(texts[N + 1], sizeof(texts[N + 1]), "f");
	cands[N + 1].id = 9002;
	cands[N + 1].text = texts[N + 1];
	cands[N + 1].title = texts[N + 1];
	cands[N + 1].subtitle = "";
	cands[N + 1].type = LAUNCHER_RESULT_FILE;

	engine = make_engine(NULL, cands, (size_t)N + 2);
	free(cands);
	free(texts);
	if (engine == NULL) {
		return;
	}

	count = run_query(engine, "f", results);
	CHECK(count == MAXR);
	if (count >= 1) {
		CHECK(results[0].candidate_id == 9002); /* exact tier 3 */
		CHECK(results[0].rank_tier == 3);
	}
	for (i = 0; i < count; i++) {
		CHECK(launcher_matcher_has_match("f", results[i].text) ||
		      launcher_matcher_has_match("f", results[i].title));
		if (i > 0) {
			/* tiers never increase down the list (all local) */
			CHECK(results[i].rank_tier <= results[i - 1].rank_tier);
		}
		for (j = i + 1; j < count; j++) {
			CHECK(results[j].candidate_id != results[i].candidate_id);
			CHECK(!same_identity(&results[i], &results[j]));
		}
	}

	/* Narrow query still finds its target through the filter,
	 * and the weaker later duplicate is deduplicated away. */
	count = run_query(engine, "item-000", results);
	CHECK(count >= 1);
	CHECK(find_id(results, count, 1) >= 0);
	CHECK(find_id(results, count, 9001) < 0);

	/* Signature-filter safety spot checks. */
	count = run_query(engine, "ITEM-299", results);
	CHECK(count >= 1 && find_id(results, count, 300) >= 0);
	count = run_query(engine, "zzzz", results);
	CHECK(count == 0);
	count = run_query(engine, "item-042/item", results);
	CHECK(count == 0); /* no field contains it as a subsequence */

	launcher_search_destroy(engine);
}

int main(void)
{
	test_tiers_and_types();
	test_path_and_name_relevance();
	test_calculator_and_web_priorities();
	test_usage_is_bounded_tiebreak();
	test_deduplication();
	test_configurable_weights();
	test_broad_query();

	if (failures != 0) {
		fprintf(stderr, "test_ranking: %d check(s) failed\n", failures);
		return 1;
	}
	printf("test_ranking: all checks passed\n");
	return 0;
}
