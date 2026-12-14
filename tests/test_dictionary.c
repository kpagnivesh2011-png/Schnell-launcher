/* Tests for launcher/dictionary.h inline "dict <word>" lookup:
 * prefix detection, sdcv output parsing, subprocess lookup against
 * a fake sdcv on PATH, and search-engine integration. */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "launcher/dictionary.h"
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

/* ---------------- prefix detection ---------------- */

static void check_term(const char *query, const char *expected)
{
	const char *term = NULL;
	size_t len = 0;

	CHECK(launcher_dictionary_is_dict_query(query, &term, &len));
	CHECK(term != NULL && len == strlen(expected) &&
	      strncmp(term, expected, len) == 0);
}

static void test_prefix_detection(void)
{
	const char *term = NULL;
	size_t len = 0;

	check_term("dict serene", "serene");
	check_term("dict  hello world  ", "hello world");
	check_term("Dict Serene", "Serene");
	check_term("  dict\tcalm", "calm");
	check_term("dict ", "");

	/* "dict" with no following whitespace/term is not a dict query */
	CHECK(!launcher_dictionary_is_dict_query("dict", &term, &len));
	CHECK(!launcher_dictionary_is_dict_query("dictionary", &term,
						 &len));
	CHECK(!launcher_dictionary_is_dict_query("dictx serene", &term,
						 &len));
	CHECK(!launcher_dictionary_is_dict_query("serene", &term, &len));
	CHECK(!launcher_dictionary_is_dict_query("?dict serene", &term,
						 &len));
	CHECK(!launcher_dictionary_is_dict_query(NULL, &term, &len));
	CHECK(!launcher_dictionary_is_dict_query("", &term, &len));
	CHECK(launcher_dictionary_is_dict_query("dict serene", NULL, NULL));
}

/* ---------------- output parsing ---------------- */

static void check_parse(const char *output, const char *term,
			launcher_dictionary_status want_status,
			const char *want_definition)
{
	char buffer[1200];
	launcher_dictionary_status status = LAUNCHER_DICT_UNAVAILABLE;

	memset(buffer, 0, sizeof(buffer));
	CHECK(launcher_dictionary_parse_output(output, term, buffer,
					       sizeof(buffer), &status));
	CHECK(status == want_status);
	if (want_definition != NULL) {
		CHECK(strcmp(buffer, want_definition) == 0);
		if (strcmp(buffer, want_definition) != 0) {
			fprintf(stderr, "  got=\"%s\" want=\"%s\"\n", buffer,
				want_definition);
		}
	}
}

static void test_parse_output(void)
{
	/* JSON: first dictionary wins, escapes decoded, whitespace
	 * collapsed (format captured from sdcv 0.5.5 -j). */
	check_parse("[{\"dict\": \"WordNet (test fixture)\","
		    "\"word\":\"serene\",\"definition\":\"\\ncalm, "
		    "peaceful, and\\nuntroubled.  Second \\\"quoted\\\" "
		    "line.\"}]",
		    "serene", LAUNCHER_DICT_FOUND,
		    "calm, peaceful, and untroubled. Second \"quoted\" "
		    "line.");
	check_parse("[{\"dict\":\"A\",\"word\":\"x\",\"definition\":"
		    "\"caf\\u00e9 \\u2014 ok\"},"
		    "{\"dict\":\"B\",\"word\":\"x\",\"definition\":"
		    "\"second dict\"}]",
		    "x", LAUNCHER_DICT_FOUND, "café — ok");

	/* JSON empty array (sdcv exits 2) = not found. */
	check_parse("[]", "nonexistentword", LAUNCHER_DICT_NOT_FOUND, NULL);
	check_parse("  [ ]\n", "x", LAUNCHER_DICT_NOT_FOUND, NULL);

	/* Plain-text fallback (older sdcv without -j). */
	check_parse("Found 1 items, similar to serene.\n"
		    "-->WordNet (test fixture)\n"
		    "-->serene\n"
		    "\n"
		    "calm, peaceful, and untroubled.\n"
		    "Second line here.\n"
		    "\n",
		    "serene", LAUNCHER_DICT_FOUND,
		    "calm, peaceful, and untroubled. Second line here.");
	check_parse("Nothing similar to nonexistentword, sorry :(\n",
		    "nonexistentword", LAUNCHER_DICT_NOT_FOUND, NULL);

	/* Garbage / unsupported shapes = unavailable. */
	check_parse("total garbage", "x", LAUNCHER_DICT_UNAVAILABLE, NULL);
	check_parse("[{\"word\":\"x\"}]", "x", LAUNCHER_DICT_UNAVAILABLE,
		    NULL);
	check_parse("", "x", LAUNCHER_DICT_UNAVAILABLE, NULL);

	/* Bad args. */
	{
		char buffer[16];
		launcher_dictionary_status status;

		CHECK(!launcher_dictionary_parse_output(NULL, "x", buffer,
							sizeof(buffer),
							&status));
		CHECK(!launcher_dictionary_parse_output("[]", "x", NULL, 16,
							&status));
		CHECK(!launcher_dictionary_parse_output("[]", NULL, buffer,
							sizeof(buffer),
							&status));
	}
}

/* ---------------- fake sdcv subprocess ---------------- */

static char fake_dir[256];
static char argv_file[512];
static char saved_path[4096];

static const char fake_sdcv_script[] =
	"#!/bin/sh\n"
	"for a in \"$@\"; do printf '%s\\n' \"$a\"; done >> "
	"\"$FAKE_SDCV_ARGV\"\n"
	"term=\"\"\n"
	"for a in \"$@\"; do term=\"$a\"; done\n"
	"case \"$term\" in\n"
	"serene|Serene)\n"
	"  printf '%s' '[{\"dict\":\"FakeDict\",\"word\":\"serene\","
	"\"definition\":\"\\ncalm, peaceful, and untroubled.\"}]'\n"
	"  ;;\n"
	"'hello world')\n"
	"  printf '%s' '[{\"dict\":\"FakeDict\",\"word\":\"hello world\","
	"\"definition\":\"\\nA greeting.\"}]'\n"
	"  ;;\n"
	"slow)\n"
	"  sleep 5\n"
	"  printf '%s' '[]'\n"
	"  ;;\n"
	"*)\n"
	"  printf '%s' '[]'\n"
	"  exit 2\n"
	"  ;;\n"
	"esac\n";

static void write_file(const char *path, const char *content)
{
	FILE *fp = fopen(path, "w");

	CHECK(fp != NULL);
	if (fp == NULL) {
		return;
	}
	CHECK(fputs(content, fp) >= 0);
	CHECK(fclose(fp) == 0);
}

static void setup_fake_sdcv(void)
{
	char script_path[512];
	char path_value[8192];

	snprintf(fake_dir, sizeof(fake_dir),
		 "/tmp/launcher-dict-test-XXXXXX");
	CHECK(mkdtemp(fake_dir) != NULL);
	snprintf(script_path, sizeof(script_path), "%s/sdcv", fake_dir);
	write_file(script_path, fake_sdcv_script);
	CHECK(chmod(script_path, 0755) == 0);
	snprintf(argv_file, sizeof(argv_file), "%s/argv.txt", fake_dir);
	CHECK(setenv("FAKE_SDCV_ARGV", argv_file, 1) == 0);

	snprintf(saved_path, sizeof(saved_path), "%s", getenv("PATH") != NULL
							  ? getenv("PATH")
							  : "");
	snprintf(path_value, sizeof(path_value), "%s:%s", fake_dir,
		 saved_path);
	CHECK(setenv("PATH", path_value, 1) == 0);
}

static void teardown_fake_sdcv(void)
{
	char command[1024];

	CHECK(setenv("PATH", saved_path, 1) == 0);
	snprintf(command, sizeof(command), "rm -rf %s", fake_dir);
	CHECK(system(command) == 0);
}

static size_t count_sdcv_invocations(void)
{
	FILE *fp = fopen(argv_file, "r");
	size_t count = 0;
	char line[256];

	if (fp == NULL) {
		return 0;
	}
	while (fgets(line, sizeof(line), fp) != NULL) {
		if (strcmp(line, "--utf8-output\n") == 0) {
			count++;
		}
	}
	fclose(fp);
	return count;
}

static bool argv_file_contains(const char *needle)
{
	FILE *fp = fopen(argv_file, "r");
	char line[256];
	bool found = false;

	if (fp == NULL) {
		return false;
	}
	while (fgets(line, sizeof(line), fp) != NULL) {
		line[strcspn(line, "\n")] = '\0';
		if (strcmp(line, needle) == 0) {
			found = true;
		}
	}
	fclose(fp);
	return found;
}

struct cancel_context {
	int calls;
};

static bool cancel_after_two_calls(void *context)
{
	struct cancel_context *cancel = context;

	return ++cancel->calls <= 2;
}

static void test_lookup_subprocess(void)
{
	char buffer[LAUNCHER_DICTIONARY_MAX_DEFINITION];

	/* Found via fake sdcv; term passed as one argv after "--". */
	CHECK(launcher_dictionary_lookup("serene", buffer, sizeof(buffer),
					 NULL, NULL) == LAUNCHER_DICT_FOUND);
	CHECK(strcmp(buffer, "calm, peaceful, and untroubled.") == 0);
	CHECK(count_sdcv_invocations() >= 1);
	CHECK(argv_file_contains("--"));
	CHECK(argv_file_contains("serene"));

	/* Multi-word term is a single argv entry. */
	CHECK(launcher_dictionary_lookup("hello world", buffer,
					 sizeof(buffer), NULL,
					 NULL) == LAUNCHER_DICT_FOUND);
	CHECK(strcmp(buffer, "A greeting.") == 0);
	CHECK(argv_file_contains("hello world"));

	/* Dash-leading term reaches sdcv as a word, not an option. */
	CHECK(launcher_dictionary_lookup("-serene", buffer, sizeof(buffer),
					 NULL, NULL) == LAUNCHER_DICT_NOT_FOUND);
	CHECK(argv_file_contains("-serene"));

	/* Absent word: fake prints [] and exits 2. */
	CHECK(launcher_dictionary_lookup("nonexistentword", buffer,
					 sizeof(buffer), NULL,
					 NULL) == LAUNCHER_DICT_NOT_FOUND);

	/* Stale generation: callback flips false, slow child killed. */
	{
		struct cancel_context cancel = {0};
		launcher_dictionary_status status;

		status = launcher_dictionary_lookup(
			"slow", buffer, sizeof(buffer), cancel_after_two_calls,
			&cancel);
		CHECK(status == LAUNCHER_DICT_CANCELLED);
		CHECK(cancel.calls >= 3);
	}

	/* Bad args never spawn. */
	CHECK(launcher_dictionary_lookup(NULL, buffer, sizeof(buffer), NULL,
					 NULL) == LAUNCHER_DICT_UNAVAILABLE);
	CHECK(launcher_dictionary_lookup("serene", NULL, 0, NULL,
					 NULL) == LAUNCHER_DICT_UNAVAILABLE);
}

static void test_lookup_timeout(void)
{
	char buffer[LAUNCHER_DICTIONARY_MAX_DEFINITION];
	launcher_dictionary_status status;
	double elapsed_ms;
	struct timespec start;
	struct timespec end;

	clock_gettime(CLOCK_MONOTONIC, &start);
	status = launcher_dictionary_lookup("slow", buffer, sizeof(buffer),
					    NULL, NULL);
	clock_gettime(CLOCK_MONOTONIC, &end);
	elapsed_ms = (double)(end.tv_sec - start.tv_sec) * 1000.0 +
		     (double)(end.tv_nsec - start.tv_nsec) / 1000000.0;
	CHECK(status == LAUNCHER_DICT_TIMEOUT);
	CHECK(elapsed_ms >= 1500.0 && elapsed_ms < 4500.0);
}

static void test_lookup_missing_binary(void)
{
	char buffer[LAUNCHER_DICTIONARY_MAX_DEFINITION];
	const char *path_before = getenv("PATH");
	char *saved = NULL;

	CHECK(path_before != NULL);
	saved = strdup(path_before);
	CHECK(saved != NULL);
	CHECK(setenv("PATH", "/nonexistent-launcher-dict-dir", 1) == 0);
	CHECK(launcher_dictionary_lookup("serene", buffer, sizeof(buffer),
					 NULL, NULL) ==
	      LAUNCHER_DICT_UNAVAILABLE);
	CHECK(setenv("PATH", saved != NULL ? saved : "", 1) == 0);
	free(saved);
}

/* ---------------- engine integration ---------------- */

static size_t run_engine_query(launcher_search_engine *engine,
			       const char *query, launcher_result *results)
{
	uint64_t generation = 0;
	size_t count = 0;

	CHECK(launcher_search_submit(engine, query) != 0);
	CHECK(launcher_search_wait_results(engine, results, 8, &generation,
					   &count, 10000));
	return count;
}

static bool any_dictionary(launcher_result *results, size_t count)
{
	size_t i;

	for (i = 0; i < count; i++) {
		if (results[i].type == LAUNCHER_RESULT_DICTIONARY) {
			return true;
		}
	}
	return false;
}

static void test_engine_dictionary_enabled(void)
{
	launcher_search_engine *engine = launcher_search_create(8);
	launcher_result results[8];
	size_t count;
	size_t invocations_before;
	static const launcher_candidate cands[] = {
		{.id = 1, .text = "Serene Browser", .title = "Serene Browser",
		 .type = LAUNCHER_RESULT_APPLICATION},
	};

	CHECK(engine != NULL);
	if (engine == NULL) {
		return;
	}
	CHECK(launcher_search_register_collection(engine, cands, 1));
	CHECK(launcher_search_set_dictionary_enabled(engine, true));
	CHECK(launcher_search_start(engine));

	/* Dict row first, locals for the stripped term below. */
	count = run_engine_query(engine, "dict serene", results);
	CHECK(count >= 2);
	CHECK(results[0].type == LAUNCHER_RESULT_DICTIONARY);
	CHECK(strcmp(results[0].title, "serene") == 0);
	CHECK(strcmp(results[0].text, "serene") == 0);
	CHECK(strstr(results[0].subtitle, "calm, peaceful") != NULL);
	CHECK(results[0].candidate_id ==
	      (uint64_t)LAUNCHER_DICTIONARY_ID_FOUND);

	/* Same query again: one-entry cache, no second spawn. */
	invocations_before = count_sdcv_invocations();
	count = run_engine_query(engine, "dict serene", results);
	CHECK(count >= 1 &&
	      results[0].type == LAUNCHER_RESULT_DICTIONARY);
	CHECK(count_sdcv_invocations() == invocations_before);

	/* Not-found still shows an explanatory first row. */
	count = run_engine_query(engine, "dict nonexistentword", results);
	CHECK(count >= 1 &&
	      results[0].type == LAUNCHER_RESULT_DICTIONARY);
	CHECK(results[0].candidate_id ==
	      (uint64_t)LAUNCHER_DICTIONARY_ID_UNAVAILABLE);
	CHECK(strstr(results[0].subtitle, "No definition") != NULL);

	/* Plain word / near-prefix words: no dict row, no spawn. */
	invocations_before = count_sdcv_invocations();
	count = run_engine_query(engine, "serene", results);
	CHECK(!any_dictionary(results, count));
	count = run_engine_query(engine, "dictionary", results);
	CHECK(!any_dictionary(results, count));
	count = run_engine_query(engine, "dict", results);
	CHECK(!any_dictionary(results, count));
	count = run_engine_query(engine, "dict ", results);
	CHECK(!any_dictionary(results, count));
	CHECK(count_sdcv_invocations() == invocations_before);

	launcher_search_destroy(engine);
}

static void test_engine_dictionary_disabled_by_default(void)
{
	launcher_search_engine *engine = launcher_search_create(8);
	launcher_result results[8];
	size_t count;
	size_t invocations_before = count_sdcv_invocations();

	CHECK(engine != NULL);
	if (engine == NULL) {
		return;
	}
	CHECK(launcher_search_start(engine));
	count = run_engine_query(engine, "dict serene", results);
	CHECK(!any_dictionary(results, count));
	CHECK(count_sdcv_invocations() == invocations_before);
	launcher_search_destroy(engine);
}

int main(void)
{
	test_prefix_detection();
	test_parse_output();

	setup_fake_sdcv();
	test_lookup_subprocess();
	test_lookup_timeout();
	test_engine_dictionary_enabled();
	test_engine_dictionary_disabled_by_default();
	teardown_fake_sdcv();

	test_lookup_missing_binary();

	if (failures != 0) {
		fprintf(stderr, "test_dictionary: %d check(s) failed\n",
			failures);
		return 1;
	}
	printf("test_dictionary: all checks passed\n");
	return 0;
}
