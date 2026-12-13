#ifndef LAUNCHER_APPLICATIONS_INTERNAL_H
#define LAUNCHER_APPLICATIONS_INTERNAL_H

#include <stdbool.h>
#include <stddef.h>

#include "launcher/applications.h"
#include "launcher/array.h"

/* Index object shared by discovery.c and application_index.c. */
struct launcher_applications {
	launcher_array records; /* of launcher_application */

	char **application_dirs; /* owned copies, may be NULL */
	size_t application_dir_count;
	char *current_desktop; /* owned copy or NULL (=env at discover) */
	char *locale;	   /* owned copy or NULL (=env at discover) */

	char **alias_names; /* owned, parallel arrays */
	char **alias_targets;
	size_t alias_count;
};

/* Free every owned string/array in a record and zero it. */
void launcher_application_record_clear(launcher_application *record);

/* Parse a .desktop file into a zeroed record (id/file set from the
 * arguments). False when the file is not a usable Application
 * entry (missing group/Type/Name/Exec, malformed Exec); on failure
 * the record is left zeroed. Locale selects localised strings. */
bool launcher_desktop_entry_parse(const char *path, const char *desktop_id,
				  const char *locale,
				  launcher_application *out_record);

/* True when try_exec is NULL or resolves to an executable file
 * (direct path, or via PATH search). */
bool launcher_application_try_exec_ok(const char *try_exec);

#endif /* LAUNCHER_APPLICATIONS_INTERNAL_H */
