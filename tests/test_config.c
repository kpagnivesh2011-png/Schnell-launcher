/*
 * Tests for the central configuration header (include/launcher/config.h).
 *
 * This is the only unit that exists in the skeleton, so it is the only
 * test file so far. Feature tests (matcher, calculator, ...) are added
 * alongside their modules in later milestones.
 */

#include <stdio.h>
#include <string.h>

#include "launcher/config.h"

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
	char expected[32];
	int written;

	/* Version numbers and the version string must agree. */
	written = snprintf(expected, sizeof(expected), "%d.%d.%d",
			   LAUNCHER_VERSION_MAJOR, LAUNCHER_VERSION_MINOR,
			   LAUNCHER_VERSION_PATCH);
	CHECK(written > 0 && (size_t)written < sizeof(expected));
	CHECK(strcmp(expected, LAUNCHER_VERSION_STRING) == 0);

	/* Plan §6.4: the UI initially shows around 6-8 results. */
	CHECK(LAUNCHER_DEFAULT_VISIBLE_RESULTS >= 6);
	CHECK(LAUNCHER_DEFAULT_VISIBLE_RESULTS <= 8);

	if (failures != 0) {
		fprintf(stderr, "test_config: %d check(s) failed\n", failures);
		return 1;
	}

	printf("test_config: all checks passed\n");
	return 0;
}
