/* Tests for launcher/memory.h allocation wrappers. */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "launcher/memory.h"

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
	size_t out;
	int *ints;
	char *copy;
	const char *original = "abc";

	/* launcher_mul_overflow */
	out = 42;
	CHECK(launcher_mul_overflow(3, 4, &out));
	CHECK(out == 12);
	CHECK(launcher_mul_overflow(0, SIZE_MAX, &out));
	CHECK(out == 0);
	out = 42; /* sentinel: must be left unchanged on overflow */
	CHECK(!launcher_mul_overflow(SIZE_MAX, 2, &out));
	CHECK(out == 42);
	CHECK(!launcher_mul_overflow(2, 3, NULL));

	/* launcher_calloc zeroes memory */
	ints = launcher_calloc(3, sizeof(*ints));
	CHECK(ints != NULL);
	if (ints != NULL) {
		CHECK(ints[0] == 0 && ints[1] == 0 && ints[2] == 0);
	}
	/* launcher_calloc rejects count*size overflow */
	CHECK(launcher_calloc(SIZE_MAX / 2 + 1, 2) == NULL);
	free(ints);

	/* launcher_reallocarray preserves data, keeps old block on failure */
	ints = launcher_calloc(2, sizeof(*ints));
	CHECK(ints != NULL);
	if (ints != NULL) {
		ints[0] = 10;
		ints[1] = 20;
		CHECK(launcher_reallocarray(ints, SIZE_MAX / 2 + 1, 2) == NULL);
		CHECK(ints[0] == 10 && ints[1] == 20);
		ints = launcher_reallocarray(ints, 4, sizeof(*ints));
		CHECK(ints != NULL);
	}
	if (ints != NULL) {
		CHECK(ints[0] == 10 && ints[1] == 20);
		ints[2] = 30;
		ints[3] = 40;
		CHECK(ints[2] == 30 && ints[3] == 40);
	}
	free(ints);

	/* launcher_strdup copies, does not alias, rejects NULL */
	copy = launcher_strdup(original);
	CHECK(copy != NULL);
	if (copy != NULL) {
		CHECK(strcmp(copy, original) == 0);
		CHECK(copy != original);
		copy[0] = 'z';
		CHECK(strcmp(original, "abc") == 0);
	}
	free(copy);
	CHECK(launcher_strdup(NULL) == NULL);
	copy = launcher_strdup("");
	CHECK(copy != NULL && copy[0] == '\0');
	free(copy);

	if (failures != 0) {
		fprintf(stderr, "test_memory: %d check(s) failed\n", failures);
		return 1;
	}
	printf("test_memory: all checks passed\n");
	return 0;
}
