/* Tests for launcher/matcher.h (fzy-backed fuzzy matching). */

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "launcher/matcher.h"
#include "fzy/src/match.h" /* upstream oracle for single-char equivalence */

static int failures;

#define CHECK(condition)                                                   \
	do {                                                               \
		if (!(condition)) {                                      \
			fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__,    \
				__LINE__, #condition);                   \
			failures++;                                      \
		}                                                        \
	} while (0)

static double score_of(const char *query, const char *candidate)
{
	double score = 0.0;

	if (!launcher_matcher_score(query, candidate, &score)) {
		return -INFINITY;
	}
	return score;
}

/* Single-character equivalence oracle: for every byte query over
 * a deterministic corpus, launcher_matcher_score must agree with
 * the upstream fzy match() bit-for-bit (matched-ness follows the
 * wrapper's own ASCII has_match, as in production). */
static uint32_t lcg_state = 0x1234567u;

static uint32_t lcg_next(void)
{
	lcg_state = lcg_state * 1664525u + 1013904223u;
	return lcg_state >> 16;
}

static void test_single_char_oracle(void)
{
	static const char alphabet[] = "aAbBfFzZ09/-_. xXqQ";
	char corpus[40][1100];
	size_t corpus_count = 0;
	size_t lengths[] = {0, 1, 2, 3, 5, 17, 64, 300, 1023, 1024, 1025};
	size_t li;
	size_t i;
	int byte_value;

	for (li = 0; li < sizeof(lengths) / sizeof(lengths[0]); li++) {
		size_t len = lengths[li];
		char *slot = corpus[corpus_count++];

		for (i = 0; i < len; i++) {
			slot[i] = alphabet[lcg_next() %
					   (sizeof(alphabet) - 1)];
		}
		slot[len] = '\0';
	}
	/* structured corpora: repeated char, all separators, exact hits */
	{
		char *slot = corpus[corpus_count++];

		memset(slot, 'f', 100);
		slot[100] = '\0';
		slot = corpus[corpus_count++];
		strcpy(slot, "a/b-c_d.e fF0zZ9");
		slot = corpus[corpus_count++];
		strcpy(slot, "F");
		slot = corpus[corpus_count++];
		strcpy(slot, "x");
		slot = corpus[corpus_count++];
		strcpy(slot, "/a/B");
	}

	for (byte_value = 1; byte_value < 256; byte_value++) {
		char query[2];

		query[0] = (char)byte_value;
		query[1] = '\0';
		for (i = 0; i < corpus_count; i++) {
			const char *candidate = corpus[i];
			bool want_matched =
				launcher_matcher_has_match(query, candidate);
			double got = 77.0;
			bool matched = launcher_matcher_score(query, candidate,
							      &got);

			CHECK(matched == want_matched);
			if (want_matched) {
				double want = match(query, candidate);

				CHECK(got == want);
			} else {
				CHECK(got == 77.0); /* untouched */
			}
		}
	}
}

int main(void)
{
	double score;
	double sentinel;
	size_t positions[8];
	size_t count;
	char long_candidate[2048];

	test_single_char_oracle();

	/* --- has_match: subsequence, case-insensitive, both directions --- */
	CHECK(launcher_matcher_has_match("firefox", "firefox"));
	CHECK(launcher_matcher_has_match("fb", "foo/bar"));
	CHECK(launcher_matcher_has_match("FB", "foo/bar"));
	CHECK(launcher_matcher_has_match("Fire", "FIREFOX"));
	CHECK(launcher_matcher_has_match("f", "firefox"));
	CHECK(!launcher_matcher_has_match("z", "firefox"));
	CHECK(!launcher_matcher_has_match("firefox!", "firefox"));
	CHECK(!launcher_matcher_has_match("fi", "f"));
	CHECK(launcher_matcher_has_match("", "anything"));
	CHECK(launcher_matcher_has_match("", ""));
	CHECK(!launcher_matcher_has_match("f", ""));
	CHECK(!launcher_matcher_has_match(NULL, "x"));
	CHECK(!launcher_matcher_has_match("x", NULL));

	/* --- score: ranking properties of fzy --- */
	CHECK(score_of("firefox", "firefox") >
	      score_of("firefox", "firefox-esr")); /* exact beats extended */
	CHECK(score_of("fire", "firefox") >
	      score_of("fire", "fxxixxrxxe")); /* consecutive/substring wins */
	CHECK(score_of("ab", "xab") > score_of("ab", "xaxxb"));
	CHECK(score_of("b", "a-b") > score_of("b", "ab")); /* word bonus */
	CHECK(score_of("b", "a/b") > score_of("b", "ab")); /* slash bonus */
	CHECK(score_of("b", "aB") > score_of("b", "ab"));  /* capital bonus */
	CHECK(score_of("main", "src/main.c") >
	      score_of("main", "remainx")); /* boundary in path wins */
	CHECK(score_of("fire", "FIREFOX") == score_of("fire", "firefox"));
	CHECK(score_of("f", "firefox") > score_of("f", "xfx"));

	/* empty query: matched, neutral finite score (documented) */
	score = -123.0;
	CHECK(launcher_matcher_score("", "anything", &score));
	CHECK(score == 0.0);

	/* no match / bad args: false, out_score untouched */
	sentinel = 77.0;
	score = sentinel;
	CHECK(!launcher_matcher_score("z", "firefox", &score));
	CHECK(score == sentinel);
	CHECK(!launcher_matcher_score(NULL, "x", &score));
	CHECK(!launcher_matcher_score("x", NULL, &score));
	CHECK(!launcher_matcher_score("x", "x", NULL));
	CHECK(score == sentinel);

	/* overlong candidate (> MATCH_MAX_LEN): still a match, lowest score */
	memset(long_candidate, 'a', sizeof(long_candidate) - 1);
	long_candidate[sizeof(long_candidate) - 1] = '\0';
	CHECK(launcher_matcher_has_match("aa", long_candidate));
	score = sentinel;
	CHECK(launcher_matcher_score("aa", long_candidate, &score));
	CHECK(score == -INFINITY);

	/* --- positions for highlighting --- */
	for (size_t i = 0; i < 8; i++) {
		positions[i] = 99;
	}
	count = 99;
	CHECK(launcher_matcher_score_with_positions("fb", "foo/bar", &score,
						    positions, 8, &count));
	CHECK(count == 2);
	CHECK(positions[0] == 0 && positions[1] == 4);

	CHECK(launcher_matcher_score_with_positions("oo", "foo", &score,
						    positions, 8, &count));
	CHECK(count == 2 && positions[0] == 1 && positions[1] == 2);

	CHECK(launcher_matcher_score_with_positions("FB", "foo/bar", &score,
						    positions, 8, &count));
	CHECK(count == 2 && positions[0] == 0 && positions[1] == 4);

	CHECK(launcher_matcher_score_with_positions("fire", "firefox", &score,
						    positions, 8, &count));
	CHECK(count == 4 && positions[0] == 0 && positions[3] == 3);

	/* exact-length match reports identity positions */
	CHECK(launcher_matcher_score_with_positions("fire", "fire", &score,
						    positions, 8, &count));
	CHECK(count == 4 && positions[0] == 0 && positions[1] == 1 &&
	      positions[2] == 2 && positions[3] == 3);

	/* empty query: no positions */
	CHECK(launcher_matcher_score_with_positions("", "anything", &score,
						    positions, 8, &count));
	CHECK(count == 0 && score == 0.0);
	CHECK(launcher_matcher_score_with_positions("", "anything", &score,
						    NULL, 0, &count));
	CHECK(count == 0);

	/* too-small positions buffer: false, outputs untouched */
	sentinel = 55.0;
	score = sentinel;
	count = 66;
	positions[0] = 77;
	CHECK(!launcher_matcher_score_with_positions("fire", "firefox", &score,
						     positions, 3, &count));
	CHECK(score == sentinel && count == 66 && positions[0] == 77);
	CHECK(!launcher_matcher_score_with_positions("fire", "firefox", &score,
						     NULL, 8, &count));

	/* no match: false, outputs untouched */
	CHECK(!launcher_matcher_score_with_positions("z", "firefox", &score,
						     positions, 8, &count));
	CHECK(score == sentinel && count == 66);

	/* overlong candidate: positions unavailable */
	CHECK(!launcher_matcher_score_with_positions("aa", long_candidate,
						     &score, positions, 8,
						     &count));

	if (failures != 0) {
		fprintf(stderr, "test_matcher: %d check(s) failed\n", failures);
		return 1;
	}
	printf("test_matcher: all checks passed\n");
	return 0;
}
