/*
 * XDG application discovery: walk applications directories in
 * precedence order, derive desktop IDs, handle duplicates, and
 * filter Hidden/NoDisplay/OnlyShowIn/NotShowIn/TryExec.
 */

#include "applications_internal.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "launcher/memory.h"
#include "launcher/strbuf.h"

static char *join_path(const char *dir, const char *name)
{
	size_t dir_len = strlen(dir);
	size_t name_len = strlen(name);
	bool need_slash = dir_len > 0 && dir[dir_len - 1] != '/';
	char *result;

	if (name_len > SIZE_MAX - dir_len - 2) {
		return NULL;
	}
	result = malloc(dir_len + (need_slash ? 1 : 0) + name_len + 1);
	if (result == NULL) {
		return NULL;
	}
	memcpy(result, dir, dir_len);
	if (need_slash) {
		result[dir_len++] = '/';
	}
	memcpy(result + dir_len, name, name_len + 1);
	return result;
}

static int compare_strings(const void *a, const void *b)
{
	const char *const *sa = a;
	const char *const *sb = b;

	return strcmp(*sa, *sb);
}

/* Collect relative paths of .desktop files under dir (recursive,
 * physical subdirectories only). rel_prefix is "" or "sub/…". */
static bool collect_desktop_files(const char *dir, const char *rel_prefix,
				  launcher_array *out_rel_paths)
{
	DIR *handle = opendir(dir);
	launcher_array names = {0};
	struct dirent *entry;
	size_t i;
	bool ok = true;

	if (handle == NULL) {
		return true; /* missing dir: no entries, not an error */
	}
	if (!launcher_array_init(&names, sizeof(char *))) {
		closedir(handle);
		return false;
	}
	while ((entry = readdir(handle)) != NULL) {
		char *name;

		if (strcmp(entry->d_name, ".") == 0 ||
		    strcmp(entry->d_name, "..") == 0) {
			continue;
		}
		name = launcher_strdup(entry->d_name);
		if (name == NULL || !launcher_array_push(&names, &name)) {
			free(name);
			ok = false;
			break;
		}
	}
	closedir(handle);
	if (ok && names.len > 1) {
		qsort(names.data, names.len, sizeof(char *), compare_strings);
	}
	for (i = 0; ok && i < names.len; i++) {
		char *name = ((char **)names.data)[i];
		char *full = join_path(dir, name);
		char *rel = rel_prefix[0] != '\0' ? join_path(rel_prefix, name)
						 : launcher_strdup(name);
		struct stat st;

		if (full == NULL || rel == NULL ||
		    lstat(full, &st) != 0) {
			free(full);
			free(rel);
			ok = false;
			break;
		}
		if (S_ISDIR(st.st_mode)) {
			/* rel is this directory's relative path; recurse with
			 * it (slash-terminated) as the child prefix. */
			char *child_prefix = malloc(strlen(rel) + 2);

			if (child_prefix == NULL) {
				free(full);
				free(rel);
				ok = false;
				break;
			}
			memcpy(child_prefix, rel, strlen(rel));
			child_prefix[strlen(rel)] = '/';
			child_prefix[strlen(rel) + 1] = '\0';
			ok = collect_desktop_files(full, child_prefix, out_rel_paths);
			free(child_prefix);
		} else {
			struct stat target;
			size_t len = strlen(name);

			if (stat(full, &target) == 0 && S_ISREG(target.st_mode) &&
			    len > 8 && strcmp(name + len - 8, ".desktop") == 0) {
				if (!launcher_array_push(out_rel_paths, &rel)) {
					ok = false;
				}
				rel = NULL;
			}
		}
		free(full);
		free(rel);
	}
	if (names.elem_size != 0) {
		char **items = names.data;

		for (i = 0; i < names.len; i++) {
			free(items[i]);
		}
		launcher_array_deinit(&names);
	}
	return ok;
}

static char *desktop_id_from_relative(const char *rel)
{
	char *id = launcher_strdup(rel);
	size_t i;

	if (id == NULL) {
		return NULL;
	}
	for (i = 0; id[i] != '\0'; i++) {
		if (id[i] == '/') {
			id[i] = '-';
		}
	}
	return id;
}

static bool string_list_contains(launcher_array *seen, const char *id)
{
	size_t i;

	for (i = 0; i < seen->len; i++) {
		if (strcmp(((char **)seen->data)[i], id) == 0) {
			return true;
		}
	}
	return false;
}

static bool current_desktop_matches(char **items, size_t count,
				    const char *current_desktop)
{
	const char *cursor;

	if (current_desktop == NULL || current_desktop[0] == '\0') {
		return false;
	}
	cursor = current_desktop;
	for (;;) {
		const char *colon = strchr(cursor, ':');
		size_t len = colon != NULL ? (size_t)(colon - cursor)
					   : strlen(cursor);
		size_t i;

		for (i = 0; i < count; i++) {
			if (strlen(items[i]) == len &&
			    strncmp(items[i], cursor, len) == 0) {
				return true;
			}
		}
		if (colon == NULL) {
			break;
		}
		cursor = colon + 1;
	}
	return false;
}

static char *env_or_default(const char *name, const char *fallback)
{
	const char *value = getenv(name);

	return value != NULL && value[0] != '\0'
		       ? launcher_strdup(value)
		       : launcher_strdup(fallback);
}

/* Build the standard XDG applications dirs in precedence order.
 * Returns a malloc'd array of strings (caller frees each + array). */
static char **build_xdg_application_dirs(size_t *out_count)
{
	launcher_array dirs;
	char *data_home;
	char *data_dirs;
	char *cursor;
	bool ok = true;

	*out_count = 0;
	if (!launcher_array_init(&dirs, sizeof(char *))) {
		return NULL;
	}
	data_home = getenv("XDG_DATA_HOME");
	if (data_home == NULL || data_home[0] == '\0') {
		const char *home = getenv("HOME");

		data_home = home != NULL ? join_path(home, ".local/share") : NULL;
	} else {
		data_home = launcher_strdup(data_home);
	}
	if (data_home != NULL) {
		if (!launcher_array_push(&dirs, &data_home)) {
			free(data_home);
			ok = false;
		}
	}
	data_dirs = env_or_default("XDG_DATA_DIRS", "/usr/local/share:/usr/share");
	if (ok && data_dirs != NULL) {
		cursor = data_dirs;
		for (;;) {
			char *colon = strchr(cursor, ':');
			size_t len = colon != NULL ? (size_t)(colon - cursor)
						   : strlen(cursor);
			char *entry = malloc(len + 1);

			if (entry == NULL) {
				ok = false;
				break;
			}
			memcpy(entry, cursor, len);
			entry[len] = '\0';
			if (len == 0) {
				free(entry);
			} else if (!launcher_array_push(&dirs, &entry)) {
				free(entry);
				ok = false;
				break;
			}
			if (colon == NULL) {
				break;
			}
			cursor = colon + 1;
		}
	}
	free(data_dirs);
	if (!ok) {
		char **items = dirs.data;
		size_t i;

		for (i = 0; i < dirs.len; i++) {
			free(items[i]);
		}
		launcher_array_deinit(&dirs);
		return NULL;
	}
	*out_count = dirs.len;
	return dirs.data; /* array buffer ownership transfers to caller */
}

static void free_application_dirs(char **dirs, size_t count)
{
	size_t i;

	if (dirs == NULL) {
		return;
	}
	for (i = 0; i < count; i++) {
		free(dirs[i]);
	}
	free(dirs);
}

bool launcher_applications_discover(launcher_applications *index,
				    launcher_applications_stats *out_stats)
{
	launcher_applications_stats stats;
	char **dirs;
	size_t dir_count;
	bool built_dirs = false;
	const char *locale;
	const char *current_desktop;
	launcher_array seen = {0};
	size_t d;
	bool ok = true;

	memset(&stats, 0, sizeof(stats));
	if (index == NULL) {
		return false;
	}

	/* clear previous records */
	if (index->records.elem_size != 0) {
		launcher_application *records = index->records.data;
		size_t i;

		for (i = 0; i < index->records.len; i++) {
			launcher_application_record_clear(&records[i]);
		}
		index->records.len = 0;
	}

	if (index->application_dir_count > 0) {
		dirs = index->application_dirs;
		dir_count = index->application_dir_count;
	} else {
		dirs = build_xdg_application_dirs(&dir_count);
		built_dirs = true;
	}
	locale = index->locale != NULL ? index->locale
				       : getenv("LC_ALL") != NULL &&
					 getenv("LC_ALL")[0] != '\0'
					 ? getenv("LC_ALL")
					 : getenv("LANG") != NULL &&
						   getenv("LANG")[0] != '\0'
					 ? getenv("LANG")
					 : "C";
	current_desktop = index->current_desktop != NULL
				  ? index->current_desktop
				  : getenv("XDG_CURRENT_DESKTOP");

	if (!launcher_array_init(&seen, sizeof(char *))) {
		if (built_dirs) {
			free_application_dirs(dirs, dir_count);
		}
		return false;
	}

	for (d = 0; d < dir_count && ok; d++) {
		launcher_array rel_paths = {0};
		char *apps_dir = join_path(dirs[d], "applications");
		size_t i;

		if (apps_dir == NULL ||
		    !launcher_array_init(&rel_paths, sizeof(char *)) ||
		    !collect_desktop_files(apps_dir, "", &rel_paths)) {
			free(apps_dir);
			if (rel_paths.elem_size != 0) {
				char **items = rel_paths.data;

				for (i = 0; i < rel_paths.len; i++) {
					free(items[i]);
				}
				launcher_array_deinit(&rel_paths);
			}
			ok = false;
			break;
		}
		if (rel_paths.len > 1) {
			qsort(rel_paths.data, rel_paths.len, sizeof(char *),
			      compare_strings);
		}
		for (i = 0; i < rel_paths.len && ok; i++) {
			char *rel = ((char **)rel_paths.data)[i];
			char *desktop_id = desktop_id_from_relative(rel);
			char *full;
			launcher_application record;

			stats.files_seen++;
			if (desktop_id == NULL) {
				ok = false;
				break;
			}
			if (string_list_contains(&seen, desktop_id)) {
				stats.duplicates_skipped++;
				free(desktop_id);
				continue;
			}
			full = join_path(apps_dir, rel);
			if (full == NULL ||
			    !launcher_desktop_entry_parse(full, desktop_id,
							  locale, &record)) {
				free(full);
				free(desktop_id);
				stats.invalid_skipped++;
				continue;
			}
			free(full);
			/* successfully parsed Application: ID is taken */
			if (!launcher_array_push(&seen, &desktop_id)) {
				launcher_application_record_clear(&record);
				free(desktop_id);
				ok = false;
				break;
			}
			desktop_id = NULL;

			if (record.hidden) {
				stats.hidden_skipped++;
				launcher_application_record_clear(&record);
				continue;
			}
			if (record.no_display) {
				stats.no_display_skipped++;
				launcher_application_record_clear(&record);
				continue;
			}
			if ((record.only_show_in_count > 0 &&
			     !current_desktop_matches(record.only_show_in,
						      record.only_show_in_count,
						      current_desktop)) ||
			    (record.not_show_in_count > 0 &&
			     current_desktop_matches(record.not_show_in,
						     record.not_show_in_count,
						     current_desktop))) {
				stats.desktop_filtered++;
				launcher_application_record_clear(&record);
				continue;
			}
			record.available =
				launcher_application_try_exec_ok(record.try_exec);
			if (!record.available) {
				stats.tryexec_unavailable++;
			}
			stats.actions_loaded += record.action_count;
			if (!launcher_array_push(&index->records, &record)) {
				launcher_application_record_clear(&record);
				ok = false;
				break;
			}
			stats.loaded++;
		}
		if (rel_paths.elem_size != 0) {
			char **items = rel_paths.data;
			size_t j;

			for (j = 0; j < rel_paths.len; j++) {
				free(items[j]);
			}
			launcher_array_deinit(&rel_paths);
		}
		free(apps_dir);
	}
	if (built_dirs) {
		free_application_dirs(dirs, dir_count);
	}
	if (seen.elem_size != 0) {
		char **items = seen.data;
		size_t i;

		for (i = 0; i < seen.len; i++) {
			free(items[i]);
		}
		launcher_array_deinit(&seen);
	}
	if (out_stats != NULL) {
		*out_stats = stats;
	}
	return ok;
}
