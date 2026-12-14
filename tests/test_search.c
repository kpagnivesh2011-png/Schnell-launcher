/* Tests for launcher/search.h asynchronous live-search engine. */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "launcher/config.h"
#include "launcher/matcher.h"
#include "launcher/string_util.h"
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
		/* fire-notes.txt wins on a token-exact basename match
		 * ("fire" is a whole token) over Firefox's token-prefix
		 * match (see test_benchmark_regression in
		 * test_ranking.c). */
		CHECK(results[0].candidate_id == 3);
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

/* ---- brute-force oracle for ranking equivalence ---- */

typedef struct {
	const launcher_candidate *spec;
	size_t sequence;
	int tier;
	double relevance;
	double usage;
	double score;
} oracle_entry;

static char ascii_fold_oracle(unsigned char c)
{
	return (char)(c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c);
}

static bool starts_with_ci_oracle(const char *s, const char *prefix)
{
	while (*prefix != '\0') {
		if (ascii_fold_oracle((unsigned char)*s) !=
		    ascii_fold_oracle((unsigned char)*prefix)) {
			return false;
		}
		s++;
		prefix++;
	}
	return true;
}

/* Token helpers mirroring the engine spec (src/search/engine.c):
 * tokens split at separators, lower->upper transitions and
 * letter<->digit transitions. */
enum {
	TC_OTHER_O = 0,
	TC_LOWER_O,
	TC_UPPER_O,
	TC_DIGIT_O,
	TC_NONASCII_O
};

static int token_class_oracle(unsigned char c)
{
	if (c >= 'a' && c <= 'z') {
		return TC_LOWER_O;
	}
	if (c >= 'A' && c <= 'Z') {
		return TC_UPPER_O;
	}
	if (c >= '0' && c <= '9') {
		return TC_DIGIT_O;
	}
	if (c >= 128) {
		return TC_NONASCII_O;
	}
	return TC_OTHER_O;
}

static bool is_token_start_oracle(const char *field, size_t i)
{
	int prev;
	int cur;

	if (i == 0) {
		return true;
	}
	prev = token_class_oracle((unsigned char)field[i - 1]);
	cur = token_class_oracle((unsigned char)field[i]);
	if (cur == TC_OTHER_O) {
		return false;
	}
	if (prev == TC_OTHER_O) {
		return true;
	}
	if (prev == TC_LOWER_O && cur == TC_UPPER_O) {
		return true;
	}
	if ((prev == TC_LOWER_O || prev == TC_UPPER_O ||
	     prev == TC_NONASCII_O) &&
	    cur == TC_DIGIT_O) {
		return true;
	}
	if (prev == TC_DIGIT_O &&
	    (cur == TC_LOWER_O || cur == TC_UPPER_O ||
	     cur == TC_NONASCII_O)) {
		return true;
	}
	return false;
}

static bool field_token_prefix_oracle(const char *field, const char *query)
{
	size_t len = strlen(field);
	size_t i;

	for (i = 0; i < len; i++) {
		if (is_token_start_oracle(field, i) &&
		    starts_with_ci_oracle(field + i, query)) {
			return true;
		}
	}
	return false;
}

static bool field_token_exact_oracle(const char *field, const char *query)
{
	size_t len = strlen(field);
	size_t query_len = strlen(query);
	size_t i;

	if (query_len == 0) {
		return false;
	}
	for (i = 0; i < len; i++) {
		size_t end;

		if (token_class_oracle((unsigned char)field[i]) == TC_OTHER_O ||
		    !is_token_start_oracle(field, i)) {
			continue;
		}
		end = i + 1;
		while (end < len &&
		       token_class_oracle((unsigned char)field[end]) !=
			       TC_OTHER_O &&
		       !is_token_start_oracle(field, end)) {
			end++;
		}
		if (end - i == query_len) {
			size_t k;
			bool equal = true;

			for (k = 0; k < query_len; k++) {
				if (ascii_fold_oracle(
					    (unsigned char)field[i + k]) !=
				    ascii_fold_oracle(
					    (unsigned char)query[k])) {
					equal = false;
					break;
				}
			}
			if (equal) {
				return true;
			}
		}
	}
	return false;
}

static const char *basename_oracle(const char *text)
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
	return slash != NULL ? slash + 1 : text;
}

static double clamp_oracle(double score)
{
	if (score > LAUNCHER_RANK_QUALITY_CAP) {
		return LAUNCHER_RANK_QUALITY_CAP;
	}
	if (score < -LAUNCHER_RANK_QUALITY_CAP) {
		return -LAUNCHER_RANK_QUALITY_CAP;
	}
	return score;
}

static int oracle_cmp(const void *a, const void *b)
{
	const oracle_entry *ea = a;
	const oracle_entry *eb = b;

	if (ea->tier != eb->tier) {
		return ea->tier < eb->tier ? 1 : -1;
	}
	if (ea->relevance != eb->relevance) {
		return ea->relevance < eb->relevance ? 1 : -1;
	}
	if (ea->usage != eb->usage) {
		return ea->usage < eb->usage ? 1 : -1;
	}
	if (ea->score != eb->score) {
		return ea->score < eb->score ? 1 : -1;
	}
	return ea->sequence < eb->sequence ? -1 : 1;
}

static bool oracle_same_identity(const launcher_candidate *a,
				 const launcher_candidate *b)
{
	return a->type == b->type &&
	       launcher_str_eq_ignore_ascii_case(a->text, b->text) &&
	       launcher_str_eq_ignore_ascii_case(a->title, b->title) &&
	       launcher_str_eq_ignore_ascii_case(a->subtitle, b->subtitle);
}

/* Compare the engine's complete top-8 against a brute-force
 * reimplementation of the documented ranking (all locals; usage
 * is now-independent here because every last_used is 0). */
static void check_oracle_query(launcher_search_engine *engine,
			       const launcher_candidate *specs, size_t count,
			       const char *query)
{
	launcher_ranking_weights weights =
		launcher_ranking_default_weights();
	oracle_entry *entries = calloc(count, sizeof(*entries));
	launcher_result results[8];
	uint64_t generation = 0;
	size_t entry_count = 0;
	size_t kept = 0;
	size_t i;
	size_t f;

	CHECK(entries != NULL);
	if (entries == NULL) {
		return;
	}
	for (i = 0; i < count; i++) {
		const launcher_candidate *spec = &specs[i];
		const char *fields[3];
		bool is_name[3];
		bool any = false;
		bool best_is_name = false;
		bool token_exact_name = false;
		bool starts_with_name = false;
		int best_field = 0;
		double best_score = 0.0;
		int tier = 1;
		double quality;
		oracle_entry *entry;

		fields[0] = spec->text;
		is_name[0] = false;
		fields[1] = spec->title;
		is_name[1] = true;
		fields[2] = basename_oracle(spec->text);
		is_name[2] = true;
		for (f = 0; f < 3; f++) {
			double field_score = 0.0;

			if (!launcher_matcher_score(query, fields[f],
						    &field_score)) {
				continue;
			}
			if (launcher_str_eq_ignore_ascii_case(query,
							      fields[f])) {
				tier = 3;
			} else if (tier < 2 &&
				   (starts_with_ci_oracle(fields[f], query) ||
				    (strlen(query) >= 2 && is_name[f] &&
				     field_token_prefix_oracle(fields[f],
							       query)))) {
				tier = 2;
			}
			if (strlen(query) >= 2 && is_name[f] &&
			    !token_exact_name &&
			    field_token_exact_oracle(fields[f], query)) {
				token_exact_name = true;
			}
			if (strlen(query) >= 2 && is_name[f] &&
			    !starts_with_name &&
			    starts_with_ci_oracle(fields[f], query)) {
				starts_with_name = true;
			}
			if (!any || field_score > best_score ||
			    (field_score == best_score && is_name[f] &&
			     !best_is_name)) {
				best_score = field_score;
				best_is_name = is_name[f];
				best_field = (int)f;
			}
			(void)best_field;
			any = true;
		}
		if (!any) {
			continue;
		}
		entry = &entries[entry_count++];
		entry->spec = spec;
		entry->sequence = i;
		entry->tier = tier;
		entry->score = best_score;
		quality = tier == 3 ? LAUNCHER_RANK_EXACT_QUALITY
				    : clamp_oracle(best_score);
		entry->relevance =
			quality +
			(tier == 2 ? weights.prefix_bonus : 0.0) +
			(token_exact_name
				 ? weights.token_exact_bonus
				 : starts_with_name
				       ? weights.starts_with_bonus
				       : 0.0) +
			(best_is_name ? weights.name_bonus : 0.0) +
			weights.type_bonus[spec->type];
		entry->usage = launcher_ranking_usage_score(
			&weights, spec->use_count, spec->last_used_unix_ns,
			INT64_C(1700000000000000000));
	}
	qsort(entries, entry_count, sizeof(*entries), oracle_cmp);
	/* dedup (first = best-ranked copy wins), then truncate to 8 */
	{
		size_t write_index = 0;

		for (i = 0; i < entry_count; i++) {
			size_t j;
			bool duplicate = false;

			for (j = 0; j < write_index; j++) {
				if (oracle_same_identity(entries[i].spec,
							 entries[j].spec)) {
					duplicate = true;
					break;
				}
			}
			if (!duplicate) {
				entries[write_index++] = entries[i];
			}
		}
		entry_count = write_index;
	}
	if (entry_count > 8) {
		entry_count = 8;
	}

	CHECK(launcher_search_submit(engine, query) != 0);
	CHECK(launcher_search_wait_results(engine, results, 8, &generation,
					   &kept, 10000));
	/* kept temporarily holds the engine count for the CHECK below */
	CHECK(kept == entry_count);
	for (i = 0; i < kept && i < entry_count; i++) {
		if (results[i].candidate_id != entries[i].spec->id ||
		    results[i].relevance_score != entries[i].relevance ||
		    results[i].score != entries[i].score) {
			fprintf(stderr,
				"oracle mismatch query=%s pos=%zu engine(id=%llu rel=%.6f score=%.6f tier=%d text=%s title=%s) oracle(id=%llu rel=%.6f score=%.6f tier=%d text=%s title=%s)\n",
				query, i,
				(unsigned long long)results[i].candidate_id,
				results[i].relevance_score, results[i].score,
				results[i].rank_tier, results[i].text,
				results[i].title,
				(unsigned long long)entries[i].spec->id,
				entries[i].relevance, entries[i].score,
				entries[i].tier, entries[i].spec->text,
				entries[i].spec->title);
		}
		CHECK(results[i].candidate_id == entries[i].spec->id);
		CHECK(results[i].type == entries[i].spec->type);
		CHECK(results[i].rank_tier == entries[i].tier);
		CHECK(results[i].relevance_score == entries[i].relevance);
		CHECK(results[i].usage_score == entries[i].usage);
		CHECK(results[i].score == entries[i].score);
	}
	free(entries);
}

static void test_single_char_oracle(void)
{
	enum { N = 3000 };
	static const char *const exacts[] = {"a", "f", "z", "1", "/"};
	static const char *const queries[] = {
		"f", "a", "z", "1", "/", "F", "fi", "file", "FILE", "aa",
		"\xc3\xa9", /* é: two-byte query, generic path */
	};
	launcher_candidate *specs = calloc((size_t)N, sizeof(*specs));
	char **owned = calloc((size_t)N * 3, sizeof(*owned));
	launcher_search_engine *engine;
	size_t i;
	size_t q;

	CHECK(specs != NULL && owned != NULL);
	if (specs == NULL || owned == NULL) {
		free(specs);
		free(owned);
		return;
	}
	for (i = 0; i < (size_t)N; i++) {
		char text[128];
		char title[128];
		char subtitle[128];

		switch (i % 6) {
		case 0:
			snprintf(text, 64, "file-%04zu.txt", i);
			snprintf(title, sizeof(title), "%s", text);
			subtitle[0] = '\0';
			break;
		case 1:
			snprintf(text, 64, "dir%02zu/sub/file-%04zu.txt",
				 i % 97, i);
			snprintf(title, 64, "%s", text + strlen(text) - 12);
			snprintf(subtitle, 64, "dir%02zu/sub", i % 97);
			break;
		case 2:
			snprintf(text, 64, "%s", exacts[(i / 6) % 5]);
			snprintf(title, sizeof(title), "%s", text);
			snprintf(subtitle, 64, "exact");
			break;
		case 3: {
			size_t run = 40 + (i % 50);
			size_t k;

			memset(text, 'x', run > 60 ? 60 : run);
			text[run > 60 ? 60 : run] = '\0';
			snprintf(text + strlen(text), 32, "/tail-%zu", i);
			snprintf(title, 64, "tail-%zu", i);
			snprintf(subtitle, 64, "deep");
			(void)k;
			break;
		}
		case 4:
			snprintf(text, 64, "/opt/Thing-%zu.bin", i);
			snprintf(title, 64, "Nice %zu", i);
			snprintf(subtitle, 64, "opt");
			break;
		default:
			snprintf(text, 64, "FILE-%04zu.TXT", i);
			snprintf(title, sizeof(title), "%s", text);
			subtitle[0] = '\0';
			break;
		}
		specs[i].id = (uint64_t)i + 1;
		specs[i].text = owned[i * 3] = launcher_strdup(text);
		specs[i].title = owned[i * 3 + 1] = launcher_strdup(title);
		specs[i].subtitle = owned[i * 3 + 2] =
			launcher_strdup(subtitle);
		specs[i].type = (launcher_result_type)(i % 3);
		specs[i].use_count = (i % 7 == 0) ? 50 : (i % 5 == 0) ? 3 : 0;
		specs[i].last_used_unix_ns = 0;
		CHECK(specs[i].text != NULL && specs[i].title != NULL &&
		      specs[i].subtitle != NULL);
	}
	/* duplicates of specs[42]: one strong (usage), one weak, and
	 * one differing only by subtitle */
	free((void *)specs[100].text);
	free((void *)specs[100].title);
	free((void *)specs[100].subtitle);
	specs[100].text = launcher_strdup(specs[42].text);
	specs[100].title = launcher_strdup(specs[42].title);
	specs[100].subtitle = launcher_strdup(specs[42].subtitle);
	specs[100].type = specs[42].type;
	specs[100].use_count = 999;
	owned[100 * 3] = (char *)specs[100].text;
	owned[100 * 3 + 1] = (char *)specs[100].title;
	owned[100 * 3 + 2] = (char *)specs[100].subtitle;
	free((void *)specs[2000].text);
	free((void *)specs[2000].title);
	free((void *)specs[2000].subtitle);
	specs[2000].text = launcher_strdup(specs[42].text);
	specs[2000].title = launcher_strdup(specs[42].title);
	specs[2000].subtitle = launcher_strdup(specs[42].subtitle);
	specs[2000].type = specs[42].type;
	specs[2000].use_count = 0;
	owned[2000 * 3] = (char *)specs[2000].text;
	owned[2000 * 3 + 1] = (char *)specs[2000].title;
	owned[2000 * 3 + 2] = (char *)specs[2000].subtitle;
	free((void *)specs[2001].text);
	free((void *)specs[2001].title);
	free((void *)specs[2001].subtitle);
	specs[2001].text = launcher_strdup(specs[42].text);
	specs[2001].title = launcher_strdup(specs[42].title);
	specs[2001].subtitle = launcher_strdup("elsewhere");
	specs[2001].type = specs[42].type;
	owned[2001 * 3] = (char *)specs[2001].text;
	owned[2001 * 3 + 1] = (char *)specs[2001].title;
	owned[2001 * 3 + 2] = (char *)specs[2001].subtitle;
	/* one overlong candidate (score -inf when matched) */
	free((void *)specs[2999].text);
	free((void *)specs[2999].title);
	{
		char *big = malloc(1101);

		CHECK(big != NULL);
		if (big != NULL) {
			memset(big, 'a', 1100);
			big[1100] = '\0';
			specs[2999].text = big;
			specs[2999].title = launcher_strdup(big);
			owned[2999 * 3] = big;
			owned[2999 * 3 + 1] = (char *)specs[2999].title;
		}
	}

	engine = launcher_search_create(8);
	CHECK(engine != NULL);
	CHECK(launcher_search_register_collection(engine, specs, (size_t)N));
	CHECK(launcher_search_start(engine));
	for (q = 0; q < sizeof(queries) / sizeof(queries[0]); q++) {
		check_oracle_query(engine, specs, (size_t)N, queries[q]);
	}
	launcher_search_destroy(engine);
	for (i = 0; i < (size_t)N * 3; i++) {
		free(owned[i]);
	}
	free(specs);
	free(owned);
}

int main(void)
{
	test_small_engine();
	test_rapid_supersede();
	test_large_and_deterministic();
	test_catalogue_delta_and_positions();
	test_single_char_oracle();

	if (failures != 0) {
		fprintf(stderr, "test_search: %d check(s) failed\n", failures);
		return 1;
	}
	printf("test_search: all checks passed\n");
	return 0;
}
