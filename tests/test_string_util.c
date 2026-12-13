/* Tests for launcher/string_util.h string helpers. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

int main(void)
{
	char padded[] = " \t hello world \n";
	char only_space[] = "   ";
	char empty[] = "";
	char untouched[] = "hi";
	char *result;
	char *dup;

	/* starts_with / ends_with */
	CHECK(launcher_starts_with("hello", "he"));
	CHECK(launcher_starts_with("hello", "hello"));
	CHECK(launcher_starts_with("hello", ""));
	CHECK(!launcher_starts_with("hello", "lo"));
	CHECK(!launcher_starts_with("he", "hello"));
	CHECK(launcher_ends_with("hello", "lo"));
	CHECK(launcher_ends_with("hello", "hello"));
	CHECK(launcher_ends_with("hello", ""));
	CHECK(!launcher_ends_with("hello", "he"));
	CHECK(!launcher_ends_with("lo", "hello"));
	/* NULL never matches */
	CHECK(!launcher_starts_with(NULL, "x"));
	CHECK(!launcher_starts_with("x", NULL));
	CHECK(!launcher_ends_with(NULL, "x"));
	CHECK(!launcher_ends_with("x", NULL));

	/* ASCII case-insensitive equality */
	CHECK(launcher_str_eq_ignore_ascii_case("FireFox", "firefox"));
	CHECK(launcher_str_eq_ignore_ascii_case("", ""));
	CHECK(!launcher_str_eq_ignore_ascii_case("abc", "abd"));
	CHECK(!launcher_str_eq_ignore_ascii_case("abc", "abcd"));
	CHECK(!launcher_str_eq_ignore_ascii_case(NULL, "x"));
	CHECK(!launcher_str_eq_ignore_ascii_case("x", NULL));
	CHECK(!launcher_str_eq_ignore_ascii_case(NULL, NULL));

	/* trim in place: returns pointer into (possibly shifted) input */
	result = launcher_trim(padded);
	CHECK(result != NULL && strcmp(result, "hello world") == 0);
	result = launcher_trim(only_space);
	CHECK(result != NULL && strcmp(result, "") == 0);
	result = launcher_trim(empty);
	CHECK(result != NULL && strcmp(result, "") == 0);
	CHECK(launcher_trim(untouched) == untouched);
	CHECK(launcher_trim(NULL) == NULL);

	/* strndup copies at most n chars, always NUL-terminated */
	dup = launcher_strndup("hello world", 5);
	CHECK(dup != NULL && strcmp(dup, "hello") == 0);
	free(dup);
	dup = launcher_strndup("hi", 100);
	CHECK(dup != NULL && strcmp(dup, "hi") == 0);
	free(dup);
	dup = launcher_strndup("abc", 0);
	CHECK(dup != NULL && strcmp(dup, "") == 0);
	free(dup);
	CHECK(launcher_strndup(NULL, 3) == NULL);

	if (failures != 0) {
		fprintf(stderr, "test_string_util: %d check(s) failed\n", failures);
		return 1;
	}
	printf("test_string_util: all checks passed\n");
	return 0;
}
