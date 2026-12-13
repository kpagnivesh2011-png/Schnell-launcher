#include "launcher/time_util.h"

#include <time.h>

launcher_time_point launcher_time_now(void)
{
	struct timespec ts;
	launcher_time_point point;

	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
		return (launcher_time_point){0};
	}
	point.monotonic_ns = (int64_t)ts.tv_sec * INT64_C(1000000000) +
			     (int64_t)ts.tv_nsec;
	return point;
}

int64_t launcher_time_elapsed_ns(launcher_time_point start,
				 launcher_time_point end)
{
	return end.monotonic_ns - start.monotonic_ns;
}

double launcher_time_elapsed_seconds(launcher_time_point start,
				     launcher_time_point end)
{
	return (double)launcher_time_elapsed_ns(start, end) / 1000000000.0;
}
