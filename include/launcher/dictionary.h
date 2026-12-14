#ifndef LAUNCHER_DICTIONARY_H
#define LAUNCHER_DICTIONARY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * Inline dictionary lookup for "dict <word>" queries. The search
 * worker (only when the prefix matches and dictionary results are
 * enabled) runs one short-lived sdcv process per lookup:
 * `sdcv -n -e -j --utf8-output -- <term>`, term as a single argv
 * entry after "--" (never a shell, never a network request), stdout
 * read through a pipe. The JSON form (-j, sdcv >= 0.5.2) is parsed
 * for its first definition; plain-text output from older sdcv is
 * accepted as a fallback. Lookups are cancelled promptly when the
 * caller's generation goes stale (callback polled while reading)
 * and bounded by LAUNCHER_DICTIONARY_TIMEOUT_MS.
 *
 * Definitions are normalised to a single line (whitespace runs
 * collapsed) and capped at LAUNCHER_DICTIONARY_MAX_DEFINITION
 * bytes, UTF-8-truncation safe.
 */

#define LAUNCHER_DICTIONARY_MAX_DEFINITION 1024
#define LAUNCHER_DICTIONARY_TIMEOUT_MS 2000
#define LAUNCHER_DICTIONARY_MAX_OUTPUT 65536u

/* Synthesized-result candidate ids (engine-internal contract with
 * the daemon: only ID_FOUND rows carry a copyable definition). */
#define LAUNCHER_DICTIONARY_ID_FOUND UINT64_C(18446744073709551614)
#define LAUNCHER_DICTIONARY_ID_UNAVAILABLE \
	UINT64_C(18446744073709551613)

typedef enum {
	LAUNCHER_DICT_FOUND = 0,	 /* buffer holds the definition */
	LAUNCHER_DICT_NOT_FOUND,	 /* sdcv ran, no entry matched */
	LAUNCHER_DICT_UNAVAILABLE,	 /* sdcv missing/unsupported output */
	LAUNCHER_DICT_CANCELLED,	 /* stale generation; child killed */
	LAUNCHER_DICT_TIMEOUT		 /* deadline hit; child killed */
} launcher_dictionary_status;

/* Polled while a lookup runs; false stops it (child killed).
 * NULL callback means "never stale". */
typedef bool (*launcher_dictionary_still_current_fn)(void *context);

/*
 * True when query is a dict query: optional leading spaces/tabs,
 * case-insensitive "dict", then whitespace (or end of query).
 * *out_term (may be NULL) receives a pointer into query at the term
 * after "dict" and following spaces; *out_term_len (may be NULL)
 * receives its length with trailing spaces/tabs trimmed. A bare
 * "dict" with nothing after it reports the term "" only when
 * whitespace followed ("dict "), never for the plain word "dict".
 */
bool launcher_dictionary_is_dict_query(const char *query,
				       const char **out_term,
				       size_t *out_term_len);

/*
 * Parse captured sdcv stdout for `term` into buffer (normalised
 * single-line definition, capped). False only on bad arguments;
 * *out_status (may be NULL) otherwise receives the outcome class.
 * An empty JSON array is NOT_FOUND even though sdcv exits nonzero.
 */
bool launcher_dictionary_parse_output(const char *output, const char *term,
				      char *buffer, size_t buffer_size,
				      launcher_dictionary_status *out_status);

/*
 * Run one sdcv lookup for term (single argv entry after "--").
 * buffer receives the normalised definition on FOUND (contents
 * unspecified otherwise, but NUL-terminated when size > 0).
 * still_current (may be NULL) is polled while reading; when it
 * turns false the child is killed and CANCELLED is returned.
 * Spawn failure (no sdcv on PATH) returns UNAVAILABLE.
 */
launcher_dictionary_status launcher_dictionary_lookup(
	const char *term, char *buffer, size_t buffer_size,
	launcher_dictionary_still_current_fn still_current, void *context);

#endif /* LAUNCHER_DICTIONARY_H */
