#ifndef LAUNCHER_WEB_H
#define LAUNCHER_WEB_H

#include <stdbool.h>
#include <stddef.h>

/*
 * Google search fallback (plan §3.5, §10, §13.5, Milestone 5).
 * Local URL construction only: building a URL never touches the
 * network, and no suggestions are ever fetched while typing. The
 * browser opens only when the user explicitly activates the
 * fallback result.
 *
 * Encoding: every byte outside the RFC 3986 unreserved set
 * (A-Z a-z 0-9 - _ . ~) is percent-encoded as %XX (uppercase hex),
 * including space (%20), so UTF-8 terms encode byte-by-byte.
 * Leading/trailing whitespace is trimmed from the term.
 *
 * Explicit web-search prefix: a query whose first non-space
 * character is '?' forces a web result for the remainder of the
 * query (see launcher_web_is_explicit_query).
 */

/* Build "https://www.google.com/search?q=<encoded term>".
 * False on NULL/empty-after-trim term or too-small buffer. */
bool launcher_web_build_google_url(const char *query, char *buffer,
				   size_t buffer_size);

/*
 * True when query is an explicit web search ("?…"): *out_term (may
 * be NULL) receives a pointer into query at the term (after '?'
 * and following spaces), NUL-terminated by the query's own end.
 */
bool launcher_web_is_explicit_query(const char *query, const char **out_term);

/* Open an http(s) URL with the system browser (xdg-open via
 * posix_spawnp, argument-vector only, never a shell). The child is
 * not waited for. False for non-http(s) input. */
bool launcher_web_open_url(const char *url);

/* Build and open a Google search URL for term (see above). */
bool launcher_web_open_google_search(const char *term);

#endif /* LAUNCHER_WEB_H */
