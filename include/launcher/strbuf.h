#ifndef LAUNCHER_STRBUF_H
#define LAUNCHER_STRBUF_H

#include <stdbool.h>
#include <stddef.h>

#include "launcher/common.h"

/*
 * Growable string buffer with a simple invariant: whenever data is
 * allocated, data[len] == '\0' and cap > len.
 *
 * Ownership: the buffer owns `data`. launcher_strbuf_cstr() returns a
 * borrowed pointer ("" for an empty/uninitialised buffer, NULL only
 * for a NULL buffer) that is invalidated by the next mutating call.
 * Mutating calls may realloc; on failure they return false and leave
 * the previous contents, length and NUL termination unchanged.
 */
typedef struct {
	char *data; /* owned buffer, NULL when cap == 0 */
	size_t len; /* characters stored, excluding the NUL */
	size_t cap; /* allocated bytes, including room for the NUL */
} launcher_strbuf;

/* Reset to the zero state (no allocation). NULL-safe no-op. */
void launcher_strbuf_init(launcher_strbuf *sb);

/* Free the buffer and reset to zero. Safe on NULL/repeat. */
void launcher_strbuf_deinit(launcher_strbuf *sb);

/* Append n bytes from s (may contain embedded NULs). NULL s with
 * n > 0 fails; NULL s with n == 0 is a no-op success. */
bool launcher_strbuf_append_n(launcher_strbuf *sb, const char *s, size_t n);

/* Append the NUL-terminated string s. NULL s fails. */
bool launcher_strbuf_append(launcher_strbuf *sb, const char *s);

/* Append one character. */
bool launcher_strbuf_append_char(launcher_strbuf *sb, char c);

/* Append formatted text (printf semantics; '.' decimal locale aside,
 * callers control the format). False on NULL format/alloc failure. */
bool launcher_strbuf_append_format(launcher_strbuf *sb, const char *fmt, ...);

/* Ensure room for `additional` more characters plus the NUL. */
bool launcher_strbuf_reserve(launcher_strbuf *sb, size_t additional);

/* len = 0 (data[0] = '\0' if allocated), capacity kept. NULL-safe. */
void launcher_strbuf_clear(launcher_strbuf *sb);

/* Borrowed, always NUL-terminated view; "" when empty, NULL only
 * when sb itself is NULL. Invalidated by any mutating call. */
const char *launcher_strbuf_cstr(const launcher_strbuf *sb);

#endif /* LAUNCHER_STRBUF_H */
