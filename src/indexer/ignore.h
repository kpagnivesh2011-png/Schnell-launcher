#ifndef LAUNCHER_IGNORE_H
#define LAUNCHER_IGNORE_H

#include <stdbool.h>
#include <stddef.h>

#include "launcher/array.h"

/*
 * Internal .gitignore/.ignore rule handling (not public API).
 *
 * Supported semantics (enough for plan §3.3, unit-tested via scans):
 * comments (#) and blank lines, negation (!), directory-only
 * patterns (trailing /), anchored patterns (leading / or any
 * internal slash, matched relative to the ignore file's directory),
 * unanchored basename patterns, and wildcards *, ?, [set], ** as a
 * whole path component. Last matching rule wins; deeper ignore
 * files override shallower ones. There is no support for re-including
 * files inside an already-excluded directory (same as git).
 */
typedef struct {
	char *pattern;	 /* owned, leading ! and / stripped, trailing / stripped */
	bool negate;
	bool dir_only;
	bool anchored;
} launcher_ignore_rule;

typedef struct launcher_ignore_file launcher_ignore_file;

struct launcher_ignore_file {
	char *base_path;	 /* owned directory the file lives in */
	launcher_array rules;	 /* of launcher_ignore_rule */
	launcher_ignore_file *next_registry;
};

launcher_ignore_file *launcher_ignore_parse_file(const char *base_path,
						 const char *full_path);
void launcher_ignore_file_free(launcher_ignore_file *file);

/*
 * Evaluate an ordered stack (shallowest first). Returns true if any
 * rule matched, with *out_ignored set accordingly (last match wins).
 */
bool launcher_ignore_stack_decides(launcher_ignore_file **files, size_t count,
				   const char *path, const char *entry_name,
				   bool is_dir, bool *out_ignored);

/*
 * Match one configured exclude pattern (no negation): anchored when
 * it contains a slash, otherwise basename-matched.
 */
bool launcher_ignore_configured_matches(const char *pattern,
					const char *root_relative_path,
					const char *entry_name, bool is_dir);

#endif /* LAUNCHER_IGNORE_H */
