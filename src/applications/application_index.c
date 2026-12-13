/*
 * Application index container: config ownership, lookup, and
 * registration of available applications with the search engine.
 */

#include "applications_internal.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "launcher/memory.h"
#include "launcher/strbuf.h"
#include "launcher/string_util.h"

static char **dup_strings(const char *const *strings, size_t count)
{
	char **copy;
	size_t i;

	if (count == 0) {
		return NULL;
	}
	copy = calloc(count, sizeof(*copy));
	if (copy == NULL) {
		return NULL;
	}
	for (i = 0; i < count; i++) {
		if (strings[i] == NULL) {
			continue;
		}
		copy[i] = launcher_strdup(strings[i]);
		if (copy[i] == NULL) {
			while (i > 0) {
				free(copy[--i]);
			}
			free(copy);
			return NULL;
		}
	}
	return copy;
}

static void free_strings(char **strings, size_t count)
{
	size_t i;

	if (strings == NULL) {
		return;
	}
	for (i = 0; i < count; i++) {
		free(strings[i]);
	}
	free(strings);
}

launcher_applications *launcher_applications_create(
	const launcher_applications_config *config)
{
	launcher_applications *index;
	launcher_applications_config empty_config;
	size_t i;

	if (config == NULL) {
		memset(&empty_config, 0, sizeof(empty_config));
		config = &empty_config;
	}
	index = calloc(1, sizeof(*index));
	if (index == NULL) {
		return NULL;
	}
	if (!launcher_array_init(&index->records, sizeof(launcher_application))) {
		free(index);
		return NULL;
	}
	index->application_dirs =
		dup_strings(config->application_dirs, config->application_dir_count);
	index->application_dir_count = config->application_dir_count;
	index->current_desktop =
		config->current_desktop != NULL
			? launcher_strdup(config->current_desktop)
			: NULL;
	index->locale =
		config->locale != NULL ? launcher_strdup(config->locale) : NULL;
	index->alias_count = config->alias_count;
	if (config->alias_count > 0) {
		index->alias_names = calloc(config->alias_count, sizeof(char *));
		index->alias_targets =
			calloc(config->alias_count, sizeof(char *));
		if (index->alias_names != NULL && index->alias_targets != NULL) {
			for (i = 0; i < config->alias_count; i++) {
				index->alias_names[i] =
					launcher_strdup(config->aliases[i].alias);
				index->alias_targets[i] =
					launcher_strdup(config->aliases[i].target);
				if (index->alias_names[i] == NULL ||
				    index->alias_targets[i] == NULL) {
					launcher_applications_destroy(index);
					return NULL;
				}
			}
		}
	}
	if ((config->application_dir_count > 0 &&
	     index->application_dirs == NULL) ||
	    (config->current_desktop != NULL && index->current_desktop == NULL) ||
	    (config->locale != NULL && index->locale == NULL) ||
	    (config->alias_count > 0 &&
	     (index->alias_names == NULL || index->alias_targets == NULL))) {
		launcher_applications_destroy(index);
		return NULL;
	}
	return index;
}

void launcher_applications_destroy(launcher_applications *index)
{
	size_t i;

	if (index == NULL) {
		return;
	}
	if (index->records.elem_size != 0) {
		launcher_application *records = index->records.data;

		for (i = 0; i < index->records.len; i++) {
			launcher_application_record_clear(&records[i]);
		}
		launcher_array_deinit(&index->records);
	}
	free_strings(index->application_dirs, index->application_dir_count);
	free(index->current_desktop);
	free(index->locale);
	free_strings(index->alias_names, index->alias_count);
	free_strings(index->alias_targets, index->alias_count);
	free(index);
}

const launcher_application *launcher_applications_find(
	const launcher_applications *index, const char *desktop_id)
{
	size_t i;

	if (index == NULL || desktop_id == NULL) {
		return NULL;
	}
	for (i = 0; i < index->records.len; i++) {
		const launcher_application *record =
			&((const launcher_application *)index->records.data)[i];

		if (record->desktop_id != NULL &&
		    strcmp(record->desktop_id, desktop_id) == 0) {
			return record;
		}
	}
	return NULL;
}

size_t launcher_applications_count(const launcher_applications *index)
{
	return index != NULL ? index->records.len : 0;
}

const launcher_application *launcher_applications_get(
	const launcher_applications *index, size_t position)
{
	if (index == NULL || position >= index->records.len) {
		return NULL;
	}
	return &((const launcher_application *)index->records.data)[position];
}

static bool append_word(launcher_strbuf *sb, const char *word)
{
	if (word == NULL || word[0] == '\0') {
		return true;
	}
	if (sb->len > 0 && sb->data[sb->len - 1] != ' ') {
		if (!launcher_strbuf_append_char(sb, ' ')) {
			return false;
		}
	}
	return launcher_strbuf_append(sb, word);
}

static bool append_range(launcher_strbuf *sb, const char *start, size_t len)
{
	if (len == 0) {
		return true;
	}
	if (sb->len > 0 && sb->data[sb->len - 1] != ' ') {
		if (!launcher_strbuf_append_char(sb, ' ')) {
			return false;
		}
	}
	return launcher_strbuf_append_n(sb, start, len);
}

static uint64_t hash_desktop_id(const char *desktop_id)
{
	uint64_t hash = UINT64_C(1469598103934665603);
	const unsigned char *p = (const unsigned char *)desktop_id;

	while (*p != '\0') {
		hash ^= (uint64_t)*p++;
		hash *= UINT64_C(1099511628211);
	}
	return hash != 0 ? hash : 1;
}

static bool alias_targets_record(const launcher_application *record,
				 const char *target)
{
	if (target == NULL) {
		return false;
	}
	return strcmp(target, record->desktop_id) == 0 ||
	       launcher_str_eq_ignore_ascii_case(target, record->name);
}

bool launcher_applications_register_into_engine(launcher_applications *index,
						launcher_search_engine *engine)
{
	launcher_candidate *specs = NULL;
	char **corpora = NULL;
	size_t available = 0;
	size_t out_index = 0;
	size_t i;
	bool ok = false;

	if (index == NULL || engine == NULL) {
		return false;
	}
	for (i = 0; i < index->records.len; i++) {
		const launcher_application *record =
			&((const launcher_application *)index->records.data)[i];

		if (record->available) {
			available++;
		}
	}
	if (available == 0) {
		return false;
	}
	specs = calloc(available, sizeof(*specs));
	corpora = calloc(available, sizeof(*corpora));
	if (specs == NULL || corpora == NULL) {
		goto out;
	}

	for (i = 0; i < index->records.len; i++) {
		const launcher_application *record =
			&((const launcher_application *)index->records.data)[i];
		launcher_strbuf sb = {0};
		size_t a;
		bool record_ok = true;

		if (!record->available) {
			continue;
		}
		launcher_strbuf_init(&sb);
		/* aliases first so alias queries prefix-match the corpus */
		for (a = 0; a < index->alias_count && record_ok; a++) {
			if (alias_targets_record(record,
						 index->alias_targets[a])) {
				record_ok =
					append_word(&sb, index->alias_names[a]);
			}
		}
		record_ok = record_ok && append_word(&sb, record->name) &&
			    append_word(&sb, record->generic_name) &&
			    append_word(&sb, record->comment);
		for (a = 0; a < record->keyword_count && record_ok; a++) {
			record_ok = append_word(&sb, record->keywords[a]);
		}
		if (record_ok && record->argc > 0) {
			const char *base = strrchr(record->argv[0], '/');

			record_ok = append_word(&sb, base != NULL ? base + 1
								  : record->argv[0]);
		}
		if (record_ok && record->desktop_id != NULL) {
			size_t len = strlen(record->desktop_id);

			if (len > 8 &&
			    strcmp(record->desktop_id + len - 8, ".desktop") == 0) {
				len -= 8;
			}
			record_ok = append_range(&sb, record->desktop_id, len);
		}
		if (!record_ok) {
			launcher_strbuf_deinit(&sb);
			goto out;
		}
		corpora[out_index] =
			sb.data != NULL ? sb.data : launcher_strdup("");
		sb.data = NULL;
		sb.len = 0;
		sb.cap = 0;
		launcher_strbuf_deinit(&sb);
		if (corpora[out_index] == NULL) {
			goto out;
		}
		specs[out_index].id = hash_desktop_id(record->desktop_id);
		specs[out_index].text = corpora[out_index];
		specs[out_index].title = record->name;
		specs[out_index].subtitle =
			record->generic_name != NULL ? record->generic_name
			: record->comment != NULL ? record->comment
						  : "";
		specs[out_index].type = LAUNCHER_RESULT_APPLICATION;
		out_index++;
	}
	ok = launcher_search_register_collection(engine, specs, available);

out:
	if (corpora != NULL) {
		for (i = 0; i < available; i++) {
			free(corpora[i]);
		}
	}
	free(corpora);
	free(specs);
	return ok;
}
