/* Tests for launcher/search.h asynchronous live-search engine. */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "launcher/matcher.h"
#include "launcher/memory.h"
#include "launcher/search.h"

static int failures;

#define CHECK(condition)                                                   \
	do {                                                               \
		if (!(condition)) {                                      \
			fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__,    \
				__LINE__, #condition);                   \
			failures++;                                      \
		}                                                        \
	} while (0)

static const launcher_candidate small_candidates[] = {
	{.id = 1, .text = "Firefox", .title = "Firefox",
	 .subtitle = "Web browser", .type = LAUNCHER_RESULT_APPLICATION},
	{.id = 2, .text = "firefox-esr", .title = "firefox-esr",
	 .subtitle = "Extended support", .type = LAUNCHER_RESULT_APPLICATION},
	{.id = 3, .text = "documents/fire-notes.txt", .title = "fire-notes.txt",
	 .subtitle = "documents/fire-notes.txt", .type = LAUNCHER_RESULT_FILE},
	{.id = 4, .text = "xfx", .title = "xfx", .subtitle = "",
	 .type = LAUNCHER_RESULT_FILE},
	{.id = 5, .text = "notes", .title = "notes", .subtitle = "documents",
	 .type = LAUNCHER_RESULT_DIRECTORY},
	{.id = 6, .text = "File Browser", .title = "File Browser",
	 .subtitle = "Browse files", .type = LAUNCHER_RESULT_APPLICATION},
};

/* Wait for the next published results into a caller buffer. */
static bool next_results(launcher_search_engine *engine,
			 launcher_result *results, size_t capacity,
			 uint64_t *generation, size_t *count)
{
	return launcher_search_wait_results(engine, results, capacity,
					    generation, count, 5000);
}

static void test_small_engine(void)
{
	launcher_search_engine *engine = launcher_search_create(3);
	launcher_result results[3];
	uint64_t generation = 0;
	uint64_t gen_fire = 0;
	size_t count = 99;
	size_t i;

	CHECK(engine != NULL);
	CHECK(launcher_search_max_results(engine) == 3);
	CHECK(!launcher_search_register_collection(engine, NULL, 1));
	CHECK(!launcher_search_register_collection(NULL, small_candidates, 1));
	CHECK(launcher_search_register_collection(engine, small_candidates,
				       sizeof(small_candidates) /
					       sizeof(small_candidates[0])));
	CHECK(launcher_search_candidate_count(engine) == 6);
	CHECK(launcher_search_submit(engine, "fire") == 1); /* before start */
	CHECK(launcher_search_start(engine));
	CHECK(next_results(engine, results, 3, &generation, &count));
	CHECK(generation == 1);
	CHECK(count >= 1 && count <= 3);
	if (count >= 1) {
		CHECK(results[0].candidate_id == 1); /* Firefox, best prefix */
	}
	gen_fire = generation;

	/* try_results with no new publish reports nothing new */
	CHECK(!launcher_search_try_results(engine, results, 3, &generation,
					   &count));

	/* empty query: published, zero results */
	CHECK(launcher_search_submit(engine, "") == gen_fire + 1);
	CHECK(next_results(engine, results, 3, &generation, &count));
	CHECK(generation == gen_fire + 1 && count == 0);

	/* case-insensitive exact match ranks first */
	CHECK(launcher_search_submit(engine, "FIREFOX") == generation + 1);
	CHECK(next_results(engine, results, 3, &generation, &count));
	CHECK(count >= 2);
	if (count >= 1) {
		CHECK(results[0].candidate_id == 1);
		CHECK(results[0].rank_tier == 3);
	}

	/* no match */
	CHECK(launcher_search_submit(engine, "zxqw-absent") ==
	      generation + 1);
	CHECK(next_results(engine, results, 3, &generation, &count));
	CHECK(count == 0);

	/* result limit: query "f" matches many, capped at max_results */
	CHECK(launcher_search_submit(engine, "f") == generation + 1);
	CHECK(next_results(engine, results, 3, &generation, &count));
	CHECK(count == 3);
	if (count == 3) {
		for (i = 0; i < count; i++) {
			CHECK(launcher_matcher_has_match("f", results[i].text));
		}
	}

	/* invalid submits */
	CHECK(launcher_search_submit(engine, NULL) == 0);
	CHECK(launcher_search_submit(NULL, "x") == 0);

	launcher_search_destroy(engine);
	launcher_search_destroy(NULL); /* safe */
}

static void test_rapid_supersede(void)
{
	launcher_search_engine *engine = launcher_search_create(8);
	launcher_result results[8];
	uint64_t generation = 0;
	uint64_t last = 0;
	size_t count = 0;
	int i;

	CHECK(engine != NULL);
	CHECK(launcher_search_register_collection(engine, small_candidates,
				       sizeof(small_candidates) /
					       sizeof(small_candidates[0])));
	CHECK(launcher_search_start(engine));

	/* Hammer the engine without waiting: only the last query may be
	 * published with its generation; earlier ones are superseded. */
	for (i = 0; i < 200; i++) {
		last = launcher_search_submit(engine,
					      (i % 2) ? "fi" : "firefox");
		CHECK(last == (uint64_t)i + 1);
	}
	last = launcher_search_submit(engine, "notes");
	CHECK(last == 201);
	/* Intermediate generations may legitimately publish before being
	 * superseded; consume until the final generation arrives. */
	{
		int tries;

		for (tries = 0; tries < 300; tries++) {
			CHECK(next_results(engine, results, 8, &generation,
					   &count));
			if (generation == 201) {
				break;
			}
		}
	}
	CHECK(generation == 201);
	CHECK(count >= 1);
	if (count >= 1) {
		CHECK(results[0].candidate_id == 5); /* exact "notes" */
	}

	launcher_search_destroy(engine);
}

static char *dup_printf(const char *fmt, size_t value)
{
	char buf[256];
	int written = snprintf(buf, sizeof(buf), fmt, value);

	if (written < 0 || (size_t)written >= sizeof(buf)) {
		return NULL;
	}
	return launcher_strdup(buf);
}

static void test_large_and_deterministic(void)
{
	enum { N = 100000 };
	launcher_candidate *specs;
	char **owned;
	launcher_search_engine *first;
	launcher_search_engine *second;
	launcher_result results_a[8];
	launcher_result results_b[8];
	uint64_t generation = 0;
	uint64_t last = 0;
	size_t count_a = 0;
	size_t count_b = 0;
	size_t i;

	owned = calloc((size_t)N, sizeof(*owned));
	specs = calloc((size_t)N, sizeof(*specs));
	CHECK(owned != NULL && specs != NULL);
	if (owned == NULL || specs == NULL) {
		free(owned);
		free(specs);
		return;
	}
	for (i = 0; i < (size_t)N; i++) {
		owned[i] = dup_printf("projects/project-%zu.txt", i);
		CHECK(owned[i] != NULL);
		specs[i].id = (uint64_t)i + 1;
		specs[i].text = owned[i];
		specs[i].title = owned[i];
		specs[i].subtitle = "projects";
		specs[i].type = LAUNCHER_RESULT_FILE;
	}
	/* known target at a known id */
	free(owned[99999]);
	owned[99999] = launcher_strdup("projects/project-99999.txt");
	specs[99999].text = owned[99999];
	specs[99999].title = owned[99999];

	first = launcher_search_create(8);
	second = launcher_search_create(8);
	CHECK(first != NULL && second != NULL);
	CHECK(launcher_search_register_collection(first, specs, (size_t)N));
	CHECK(launcher_search_register_collection(second, specs, (size_t)N));
	CHECK(launcher_search_candidate_count(first) == (size_t)N);
	/* engine copied the strings: caller may free its own copies now */
	for (i = 0; i < (size_t)N; i++) {
		free(owned[i]);
	}
	free(owned);
	free(specs);

	CHECK(launcher_search_start(first));
	CHECK(launcher_search_start(second));

	/* rapid-fire on 100k candidates, ending at the target query */
	for (i = 0; i < 50; i++) {
		last = launcher_search_submit(first, "proj");
	}
	last = launcher_search_submit(first, "project-99999");
	CHECK(last == 51);
	CHECK(next_results(first, results_a, 8, &generation, &count_a));
	CHECK(generation == 51);
	CHECK(count_a >= 1 && count_a <= 8);
	if (count_a >= 1) {
		CHECK(results_a[0].candidate_id == 100000);
	}
	for (i = 0; i < count_a; i++) {
		CHECK(launcher_matcher_has_match("project-99999",
						 results_a[i].text));
	}

	/* determinism: identical catalogue + query => identical ordering */
	CHECK(launcher_search_submit(second, "project-99999") == 1);
	CHECK(next_results(second, results_b, 8, &generation, &count_b));
	CHECK(count_b == count_a);
	for (i = 0; i < count_a && i < count_b; i++) {
		CHECK(results_a[i].candidate_id == results_b[i].candidate_id);
		CHECK(results_a[i].score == results_b[i].score);
		CHECK(results_a[i].rank_tier == results_b[i].rank_tier);
	}

	launcher_search_destroy(first);
	launcher_search_destroy(second);
}

static void test_catalogue_delta_and_positions(void)
{
	launcher_search_engine *engine = launcher_search_create(8);
	launcher_result results[8];
	uint64_t generation = 0;
	size_t count = 0;
	size_t i;
	uint64_t removals[] = {1}; /* Firefox */
	launcher_candidate replacements[] = {
		{.id = 6, .text = "Zebra Browser", .title = "Zebra Browser",
		 .subtitle = "Stripes", .type = LAUNCHER_RESULT_APPLICATION},
		{.id = 7, .text = "docs/brandnew.txt", .title = "brandnew.txt",
		 .subtitle = "docs", .type = LAUNCHER_RESULT_FILE},
	};
	uint64_t unknown[] = {9999};

	CHECK(engine != NULL);
	CHECK(launcher_search_register_collection(
		engine, small_candidates,
		sizeof(small_candidates) / sizeof(small_candidates[0])));
	CHECK(launcher_search_start(engine));

	/* Highlight positions: one per query byte, strictly
	 * increasing, inside the reported match field. */
	CHECK(launcher_search_submit(engine, "fire") != 0);
	CHECK(next_results(engine, results, 8, &generation, &count));
	CHECK(count >= 1);
	if (count >= 1) {
		const char *field = results[0].match_field == 1
					    ? results[0].title
					    : results[0].match_field == 2
						      ? results[0].text
						      : results[0].text;
		size_t field_len = strlen(field);

		CHECK(results[0].match_count == 4);
		for (i = 0; i < results[0].match_count && i < 4; i++) {
			CHECK(results[0].match_positions[i] < field_len);
			if (i > 0) {
				CHECK(results[0].match_positions[i] >
				      results[0].match_positions[i - 1]);
			}
		}
	}

	/* Delta: remove id 1, replace id 6 in place, append id 7. */
	CHECK(launcher_search_wait_idle(engine));
	CHECK(launcher_search_apply_catalogue_delta(engine, removals, 1,
						    replacements, 2));
	CHECK(launcher_search_candidate_count(engine) == 6);
	CHECK(launcher_search_apply_catalogue_delta(engine, unknown, 1,
						    NULL, 0));
	CHECK(launcher_search_candidate_count(engine) == 6);

	/* Removed candidate no longer matches; replacement text does;
	 * appended candidate is searchable. */
	CHECK(launcher_search_submit(engine, "firefox") != 0);
	CHECK(next_results(engine, results, 8, &generation, &count));
	for (i = 0; i < count; i++) {
		CHECK(results[i].candidate_id != 1);
	}
	CHECK(launcher_search_submit(engine, "zebra") != 0);
	CHECK(next_results(engine, results, 8, &generation, &count));
	CHECK(count >= 1 && results[0].candidate_id == 6);
	CHECK(launcher_search_submit(engine, "brandnew") != 0);
	CHECK(next_results(engine, results, 8, &generation, &count));
	CHECK(count >= 1 && results[0].candidate_id == 7);

	launcher_search_destroy(engine);
}

int main(void)
{
	test_small_engine();
	test_rapid_supersede();
	test_large_and_deterministic();
	test_catalogue_delta_and_positions();

	if (failures != 0) {
		fprintf(stderr, "test_search: %d check(s) failed\n", failures);
		return 1;
	}
	printf("test_search: all checks passed\n");
	return 0;
}
