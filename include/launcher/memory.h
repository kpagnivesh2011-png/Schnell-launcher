#ifndef LAUNCHER_MEMORY_H
#define LAUNCHER_MEMORY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "launcher/common.h"

/*
 * Allocation wrappers that add safety over raw malloc/realloc:
 * checked size arithmetic and a strdup that handles NULL.
 *
 * All of these return NULL on failure and never abort. Returned
 * pointers are owned by the caller and released with free().
 * launcher_reallocarray follows realloc semantics: on failure the
 * original block is unchanged and still owned by the caller.
 */

/* *out = a * b; false (out unchanged) on overflow or NULL out. */
bool launcher_mul_overflow(size_t a, size_t b, size_t *out);

/* calloc with overflow-checked count*size. NULL on failure/overflow. */
void *launcher_calloc(size_t count, size_t size);

/*
 * realloc for count elements of size bytes, with overflow checking.
 * NULL (errno = ENOMEM, original block untouched) on overflow/failure.
 */
void *launcher_reallocarray(void *ptr, size_t count, size_t size);

/* Copy a string. NULL input -> NULL. Owned result; free() it. */
char *launcher_strdup(const char *s);

#endif /* LAUNCHER_MEMORY_H */
