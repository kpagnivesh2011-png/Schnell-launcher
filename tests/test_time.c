/* Tests for launcher/time_util.h timing utilities. */

#include <stdio.h>
#include <time.h>

#include "launcher/time_util.h"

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
	launcher_time_point start;
	launcher_time_point end;
	launcher_time_point a = {100};
	launcher_time_point b = {250};
	struct timespec sleep_ts = {0, 2 * 1000 * 1000}; /* 2 ms */

	/* exact arithmetic on synthetic points */
	CHECK(launcher_time_elapsed_ns(a, b) == 150);
	CHECK(launcher_time_elapsed_ns(b, a) == -150);
	CHECK(launcher_time_elapsed_ns(a, a) == 0);
	CHECK(launcher_time_elapsed_seconds(a, b) > 0.0 &&
	      launcher_time_elapsed_seconds(a, b) < 0.001);

	/* now() is monotonic non-decreasing */
	start = launcher_time_now();
	end = launcher_time_now();
	CHECK(launcher_time_elapsed_ns(start, end) >= 0);

	/* a real 2 ms sleep shows up as at least ~1 ms elapsed */
	start = launcher_time_now();
	(void)nanosleep(&sleep_ts, NULL);
	end = launcher_time_now();
	CHECK(launcher_time_elapsed_ns(start, end) >= 1000 * 1000);
	CHECK(launcher_time_elapsed_seconds(start, end) >= 0.001);

	if (failures != 0) {
		fprintf(stderr, "test_time: %d check(s) failed\n", failures);
		return 1;
	}
	printf("test_time: all checks passed\n");
	return 0;
}
