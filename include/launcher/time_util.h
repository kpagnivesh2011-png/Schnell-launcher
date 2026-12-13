#ifndef LAUNCHER_TIME_UTIL_H
#define LAUNCHER_TIME_UTIL_H

#include <stdint.h>

#include "launcher/common.h"

/*
 * Monotonic timing for performance measurements (plan §14 benchmarks).
 * launcher_time_now() uses CLOCK_MONOTONIC: it never moves backwards
 * and is unaffected by system-clock changes. Treat the struct as
 * opaque; only the functions below read it. No allocation happens.
 */
typedef struct {
	int64_t monotonic_ns; /* nanoseconds since an unspecified epoch */
} launcher_time_point;

/* Current monotonic time; all-zero point if the clock ever fails.
 * The result is not a valid pointer/context, just a timestamp. */
launcher_time_point launcher_time_now(void);

/* end - start in nanoseconds (negative if end precedes start). */
int64_t launcher_time_elapsed_ns(launcher_time_point start,
				 launcher_time_point end);

/* end - start in seconds. */
double launcher_time_elapsed_seconds(launcher_time_point start,
				     launcher_time_point end);

#endif /* LAUNCHER_TIME_UTIL_H */
