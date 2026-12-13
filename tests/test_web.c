/* Tests for launcher/web.h Google fallback + engine integration. */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "launcher/search.h"
#include "launcher/web.h"

static int failures;

#define CHECK(condition)                                                   \
	do {                                                               \
		if (!(condition)) {                                      \
			fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__,    \
				__LINE__, #condition);                   \
			failures++;                                      \
		}                                                        \
	} while (0)

static void check_url(const char *query, const char *expected_suffix)
{
	char url[1024];
	char expected[1100];

	snprintf(expected, sizeof(expected),
		 "https://www.google.com/search?q=%s", expected_suffix);
	CHECK(launcher_web_build_google_url(query, url, sizeof(url)));
	CHECK(strcmp(url, expected) == 0);
	if (strcmp(url, expected) != 0) {
		fprintf(stderr, "  query=%s got=%s want=%s\n", query, url,
			expected);
	}
}

static void test_url_encoding(void)
{
	char tiny[8];

	check_url("firefox", "firefox");
	check_url("hello world", "hello%20world");
	check_url("a+b & c/d?", "a%2Bb%20%26%20c%2Fd%3F");
	check_url("100% sure #1=1", "100%25%20sure%20%231%3D1");
	check_url("café ☕", "caf%C3%A9%20%E2%98%95");
	check_url("a-b_c.d~e", "a-b_c.d~e");
	check_url("  spaced  ", "spaced");
	check_url("quote\"x", "quote%22x");

	CHECK(!launcher_web_build_google_url("", tiny, sizeof(tiny)));
	CHECK(!launcher_web_build_google_url("   ", tiny, sizeof(tiny)));
	CHECK(!launcher_web_build_google_url(NULL, tiny, sizeof(tiny)));
	CHECK(!launcher_web_build_google_url("firefox", NULL, 16));
	CHECK(!launcher_web_build_google_url("firefox", tiny, sizeof(tiny)));

	/* opening validates the URL before spawning anything */
	CHECK(!launcher_web_open_url(""));
	CHECK(!launcher_web_open_url("not a url"));
	CHECK(!launcher_web_open_url("javascript:alert(1)"));
	CHECK(!launcher_web_open_google_search("   "));
}

static void test_explicit_prefix_detection(void)
{
	const char *term = NULL;

	CHECK(launcher_web_is_explicit_query("?firefox", &term));
	CHECK(term != NULL && strcmp(term, "firefox") == 0);
	CHECK(launcher_web_is_explicit_query("? firefox", &term));
	CHECK(term != NULL && strcmp(term, "firefox") == 0);
	CHECK(launcher_web_is_explicit_query("  ?firefox", &term));
	CHECK(term != NULL && strcmp(term, "firefox") == 0);
	CHECK(launcher_web_is_explicit_query("?", &term));
	CHECK(term != NULL && strcmp(term, "") == 0);
	CHECK(!launcher_web_is_explicit_query("fire?", &term));
	CHECK(!launcher_web_is_explicit_query("firefox", &term));
	CHECK(!launcher_web_is_explicit_query(NULL, &term));
	CHECK(launcher_web_is_explicit_query("?x", NULL));
}

static bool any_web(launcher_result *results, size_t count)
{
	size_t i;

	for (i = 0; i < count; i++) {
		if (results[i].type == LAUNCHER_RESULT_WEB) {
			return true;
		}
	}
	return false;
}

static size_t run_engine_query(launcher_search_engine *engine,
			       const char *query, launcher_result *results)
{
	uint64_t generation = 0;
	size_t count = 0;

	CHECK(launcher_search_submit(engine, query) != 0);
	CHECK(launcher_search_wait_results(engine, results, 8, &generation,
					   &count, 5000));
	return count;
}

static void test_engine_fallback_absent_local(void)
{
	launcher_search_engine *engine = launcher_search_create(8);
	launcher_result results[8];
	size_t count;
	char url[1024];

	CHECK(engine != NULL);
	if (engine == NULL) {
		return;
	}
	CHECK(launcher_search_set_web_fallback_enabled(engine, true));
	CHECK(launcher_search_start(engine));

	/* absent local matches expose the fallback */
	count = run_engine_query(engine, "zxqwabsent", results);
	CHECK(count == 1);
	CHECK(count >= 1 && results[0].type == LAUNCHER_RESULT_WEB);
	CHECK(count >= 1 &&
	      strcmp(results[0].title,
		     "Search Google for \"zxqwabsent\"") == 0);
	if (count >= 1) {
		CHECK(launcher_web_build_google_url(results[0].text, url,
						    sizeof(url)));
		CHECK(strcmp(url,
			     "https://www.google.com/search?q=zxqwabsent") == 0);
	}

	/* per-character updates to the fallback term */
	count = run_engine_query(engine, "?f", results);
	CHECK(count >= 1 && results[0].type == LAUNCHER_RESULT_WEB);
	CHECK(count >= 1 && strcmp(results[0].text, "f") == 0);
	count = run_engine_query(engine, "?firefox", results);
	CHECK(count >= 1 && results[0].type == LAUNCHER_RESULT_WEB);
	CHECK(count >= 1 && strcmp(results[0].text, "firefox") == 0);

	launcher_search_destroy(engine);
}

static void test_engine_strong_suppresses_and_weak_exposes(void)
{
	launcher_search_engine *engine = launcher_search_create(8);
	launcher_result results[8];
	size_t count;
	static const launcher_candidate cands[] = {
		{.id = 1, .text = "Firefox", .title = "Firefox",
		 .type = LAUNCHER_RESULT_APPLICATION},
		{.id = 2, .text = "fxxox", .title = "fxxox",
		 .type = LAUNCHER_RESULT_FILE},
		{.id = 3, .text = "firefox-notes.txt", .title = "firefox-notes.txt",
		 .type = LAUNCHER_RESULT_FILE},
	};

	CHECK(engine != NULL);
	if (engine == NULL) {
		return;
	}
	CHECK(launcher_search_register_collection(engine, cands, 3));
	CHECK(launcher_search_set_web_fallback_enabled(engine, true));
	CHECK(launcher_search_start(engine));

	/* strong exact local: no fallback */
	count = run_engine_query(engine, "firefox", results);
	CHECK(count >= 1);
	CHECK(!any_web(results, count));

	/* weak scattered local only: fallback appears, last */
	count = run_engine_query(engine, "fox", results);
	/* "fox" also prefix/exact-matches parts of the other candidates'
	 * fields through title matching; at minimum a local result and
	 * (unless a tier>=2 local matched) the fallback may appear */
	CHECK(count >= 1);
	{
		/* dedicated weak query against the scattered candidate only */
		launcher_search_engine *weak = launcher_search_create(8);
		static const launcher_candidate weak_cand = {
			.id = 7, .text = "fxxox", .title = "fxxox",
			.type = LAUNCHER_RESULT_FILE};

		CHECK(weak != NULL);
		CHECK(launcher_search_register_collection(weak, &weak_cand, 1));
		CHECK(launcher_search_set_web_fallback_enabled(weak, true));
		CHECK(launcher_search_start(weak));
		count = run_engine_query(weak, "fox", results);
		CHECK(count == 2);
		if (count == 2) {
			CHECK(results[0].type == LAUNCHER_RESULT_FILE);
			CHECK(results[1].type == LAUNCHER_RESULT_WEB);
		}
		launcher_search_destroy(weak);
	}

	/* explicit prefix forces web to the front despite strong locals */
	count = run_engine_query(engine, "?firefox", results);
	CHECK(count >= 2);
	CHECK(count >= 1 && results[0].type == LAUNCHER_RESULT_WEB);
	CHECK(count >= 1 && strcmp(results[0].text, "firefox") == 0);

	/* explicit prefix alone (empty term) yields no web result */
	count = run_engine_query(engine, "?", results);
	CHECK(!any_web(results, count));

	launcher_search_destroy(engine);
}

static void test_engine_disabled_by_default(void)
{
	launcher_search_engine *engine = launcher_search_create(8);
	launcher_result results[8];
	size_t count;

	CHECK(engine != NULL);
	if (engine == NULL) {
		return;
	}
	CHECK(launcher_search_start(engine));
	count = run_engine_query(engine, "zxqwabsent", results);
	CHECK(count == 0);
	launcher_search_destroy(engine);
}

int main(void)
{
	test_url_encoding();
	test_explicit_prefix_detection();
	test_engine_fallback_absent_local();
	test_engine_strong_suppresses_and_weak_exposes();
	test_engine_disabled_by_default();

	if (failures != 0) {
		fprintf(stderr, "test_web: %d check(s) failed\n", failures);
		return 1;
	}
	printf("test_web: all checks passed\n");
	return 0;
}
