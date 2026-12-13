#ifndef LAUNCHER_STRING_UTIL_H
#define LAUNCHER_STRING_UTIL_H

#include <stdbool.h>
#include <stddef.h>

#include "launcher/common.h"

/*
 * Small string helpers. None of them allocate except
 * launcher_strndup(), whose owned result is released with free().
 * Predicates treat any NULL argument as "no match" (false).
 */

/* True if s begins with prefix (empty prefix always matches). */
bool launcher_starts_with(const char *s, const char *prefix);

/* True if s ends with suffix (empty suffix always matches). */
bool launcher_ends_with(const char *s, const char *suffix);

/*
 * ASCII-only case-insensitive equality (locale-independent; only
 * 'A'-'Z' fold). False if either argument is NULL.
 */
bool launcher_str_eq_ignore_ascii_case(const char *a, const char *b);

/*
 * Trim leading/trailing whitespace (isspace(), unsigned-char safe)
 * in place. Returns a pointer into s (advanced past leading space),
 * or NULL for NULL input. The end is NUL-terminated early; if s is
 * heap-owned the caller must still free the original pointer.
 */
char *launcher_trim(char *s);

/*
 * Copy at most n characters from s (fewer if s ends first), always
 * NUL-terminated. NULL input -> NULL. Owned result; free() it.
 */
char *launcher_strndup(const char *s, size_t n);

#endif /* LAUNCHER_STRING_UTIL_H */
