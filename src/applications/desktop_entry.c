/*
 * Desktop Entry Specification parser: group/key structure,
 * localised keys, string escapes, semicolon lists and Exec
 * quoting. See launcher/applications.h for the wider contract.
 */

#include "applications_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "launcher/memory.h"
#include "launcher/strbuf.h"

typedef struct {
	char *key;	 /* owned */
	char *value; /* owned, untrimmed escapes resolved later per type */
} entry_kv;

typedef struct {
	char *name;		 /* owned */
	launcher_array entries; /* of entry_kv */
} entry_group;

static void group_clear(entry_group *group)
{
	size_t i;

	if (group->entries.elem_size != 0) {
		entry_kv *items = group->entries.data;

		for (i = 0; i < group->entries.len; i++) {
			free(items[i].key);
			free(items[i].value);
		}
		launcher_array_deinit(&group->entries);
	}
	free(group->name);
	memset(group, 0, sizeof(*group));
}

static void groups_free(launcher_array *groups)
{
	size_t i;

	if (groups->elem_size != 0) {
		entry_group *items = groups->data;

		for (i = 0; i < groups->len; i++) {
			group_clear(&items[i]);
		}
		launcher_array_deinit(groups);
	}
}

/* Trim spaces/tabs in place; returns the first kept char. */
static char *trim_in_place(char *text)
{
	char *end;

	while (*text == ' ' || *text == '\t') {
		text++;
	}
	end = text + strlen(text);
	while (end > text && (end[-1] == ' ' || end[-1] == '\t')) {
		end--;
		*end = '\0';
	}
	return text;
}

static entry_group *groups_find_or_add(launcher_array *groups,
				       const char *name)
{
	size_t i;

	for (i = 0; i < groups->len; i++) {
		entry_group *group = &((entry_group *)groups->data)[i];

		if (strcmp(group->name, name) == 0) {
			return group;
		}
	}
	{
		entry_group group;

		memset(&group, 0, sizeof(group));
		group.name = launcher_strdup(name);
		if (group.name == NULL ||
		    !launcher_array_init(&group.entries, sizeof(entry_kv)) ||
		    !launcher_array_push(groups, &group)) {
			group_clear(&group);
			return NULL;
		}
	}
	return &((entry_group *)groups->data)[groups->len - 1];
}

static bool parse_groups(const char *path, launcher_array *out_groups)
{
	FILE *fp;
	char *line = NULL;
	size_t line_cap = 0;
	entry_group *current = NULL;
	bool ok = true;

	memset(out_groups, 0, sizeof(*out_groups));
	if (!launcher_array_init(out_groups, sizeof(entry_group))) {
		return false;
	}
	fp = fopen(path, "r");
	if (fp == NULL) {
		launcher_array_deinit(out_groups);
		memset(out_groups, 0, sizeof(*out_groups));
		return false;
	}
	while (getline(&line, &line_cap, fp) >= 0 && ok) {
		size_t len = strlen(line);
		char *text;

		while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
			line[--len] = '\0';
		}
		text = trim_in_place(line);
		if (text[0] == '\0' || text[0] == '#') {
			continue;
		}
		if (text[0] == '[') {
			char *close = strchr(text, ']');
			char *name;

			if (close == NULL) {
				continue; /* malformed header: skip line */
			}
			*close = '\0';
			name = trim_in_place(text + 1);
			current = groups_find_or_add(out_groups, name);
			ok = current != NULL;
			continue;
		}
		if (current == NULL) {
			continue; /* key before any group */
		}
		{
			char *equals = strchr(text, '=');
			char *key;
			char *value;
			entry_kv kv;

			if (equals == NULL) {
				continue; /* malformed line: skip, keep parsing */
			}
			*equals = '\0';
			key = trim_in_place(text);
			value = trim_in_place(equals + 1);
			if (key[0] == '\0' || strchr(key, ' ') != NULL ||
			    strchr(key, '\t') != NULL) {
				continue;
			}
			kv.key = launcher_strdup(key);
			kv.value = launcher_strdup(value);
			if (kv.key == NULL || kv.value == NULL ||
			    !launcher_array_push(&current->entries, &kv)) {
				free(kv.key);
				free(kv.value);
				ok = false;
			}
		}
	}
	free(line);
	fclose(fp);
	if (!ok) {
		groups_free(out_groups);
	}
	return ok;
}

static entry_group *find_group(launcher_array *groups, const char *name)
{
	size_t i;

	for (i = 0; i < groups->len; i++) {
		entry_group *group = &((entry_group *)groups->data)[i];

		if (strcmp(group->name, name) == 0) {
			return group;
		}
	}
	return NULL;
}

/* Last definition wins (duplicate keys are tolerated). */
static const char *group_get(entry_group *group, const char *key)
{
	size_t i;

	if (group == NULL) {
		return NULL;
	}
	for (i = group->entries.len; i > 0; i--) {
		entry_kv *kv = &((entry_kv *)group->entries.data)[i - 1];

		if (strcmp(kv->key, key) == 0) {
			return kv->value;
		}
	}
	return NULL;
}

static bool valid_locale_at(const char *text, size_t len)
{
	size_t i;

	if (len == 0) {
		return false;
	}
	for (i = 0; i < len; i++) {
		char c = text[i];

		if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
		      c == '_' || c == '@' || c == '-')) {
			return false;
		}
	}
	return true;
}

/* Localised lookup: full locale, language_COUNTRY, language, plain. */
static const char *group_get_localised(entry_group *group, const char *base,
				       const char *locale)
{
	char normalised[128];
	char language[64];
	const char *candidates[3];
	size_t len;
	size_t i;

	if (group == NULL) {
		return NULL;
	}
	if (locale == NULL || locale[0] == '\0' || strcmp(locale, "C") == 0 ||
	    strcmp(locale, "POSIX") == 0) {
		return group_get(group, base);
	}
	len = strlen(locale);
	if (len >= sizeof(normalised)) {
		len = sizeof(normalised) - 1;
	}
	memcpy(normalised, locale, len);
	normalised[len] = '\0';
	for (i = 0; i < len; i++) {
		if (normalised[i] == '.' || normalised[i] == '@') {
			normalised[i] = '\0';
			break;
		}
	}
	{
		const char *underscore = strchr(normalised, '_');
		size_t lang_len = underscore != NULL
					  ? (size_t)(underscore - normalised)
					  : strlen(normalised);

		if (lang_len >= sizeof(language)) {
			lang_len = sizeof(language) - 1;
		}
		memcpy(language, normalised, lang_len);
		language[lang_len] = '\0';
	}
	candidates[0] = normalised;
	candidates[1] = language;
	candidates[2] = NULL;
	for (i = 0; i < 2; i++) {
		char key_buffer[256];
		int written = snprintf(key_buffer, sizeof(key_buffer), "%s[%s]",
				       base, candidates[i]);

		if (written < 0 || (size_t)written >= sizeof(key_buffer)) {
			continue;
		}
		{
			const char *value = group_get(group, key_buffer);

			if (value != NULL) {
				return value;
			}
		}
		(void)valid_locale_at(candidates[i], strlen(candidates[i]));
	}
	return group_get(group, base);
}

/* Desktop Entry string escapes: \n \t \r \s \\ (others keep the char). */
static char *unescape_string(const char *value)
{
	launcher_strbuf sb = {0};
	size_t i;

	launcher_strbuf_init(&sb);
	for (i = 0; value[i] != '\0'; i++) {
		char c = value[i];

		if (c == '\\' && value[i + 1] != '\0') {
			char next = value[++i];

			switch (next) {
			case 'n':
				c = '\n';
				break;
			case 't':
				c = '\t';
				break;
			case 'r':
				c = '\r';
				break;
			case 's':
				c = ' ';
				break;
			default:
				c = next;
				break;
			}
		}
		if (!launcher_strbuf_append_char(&sb, c)) {
			launcher_strbuf_deinit(&sb);
			return NULL;
		}
	}
	if (sb.data == NULL) {
		return launcher_strdup("");
	}
	return sb.data; /* transfer ownership of the buffer */
}

static bool parse_bool(const char *value)
{
	return value != NULL && strcmp(value, "true") == 0;
}

/* Semicolon list with \; escapes; empty items (incl. trailing ;) dropped. */
static bool split_list(const char *value, char ***out_items, size_t *out_count)
{
	launcher_array items;
	const char *cursor = value;

	*out_items = NULL;
	*out_count = 0;
	if (value == NULL) {
		return true;
	}
	if (!launcher_array_init(&items, sizeof(char *))) {
		return false;
	}
	while (cursor != NULL) {
		const char *semi = cursor;
		char *segment_end;
		launcher_strbuf raw = {0};
		char *segment;
		char *item;

		launcher_strbuf_init(&raw);
		while (*semi != '\0' && *semi != ';') {
			if (semi[0] == '\\' && semi[1] == ';') {
				if (!launcher_strbuf_append_char(&raw, ';')) {
					launcher_strbuf_deinit(&raw);
					goto fail;
				}
				semi += 2;
			} else {
				if (!launcher_strbuf_append_char(&raw, *semi)) {
					launcher_strbuf_deinit(&raw);
					goto fail;
				}
				semi++;
			}
		}
		segment = raw.data != NULL ? raw.data : launcher_strdup("");
		if (segment == NULL) {
			goto fail;
		}
		/* trim, then unescape without double-processing \; */
		{
			char *trimmed = segment;

			while (*trimmed == ' ' || *trimmed == '\t') {
				trimmed++;
			}
			segment_end = trimmed + strlen(trimmed);
			while (segment_end > trimmed &&
			       (segment_end[-1] == ' ' || segment_end[-1] == '\t')) {
				segment_end--;
				*segment_end = '\0';
			}
			item = unescape_string(trimmed);
		}
		free(segment);
		if (item == NULL) {
			goto fail;
		}
		if (item[0] != '\0' &&
		    !launcher_array_push(&items, &item)) {
			free(item);
			goto fail;
		}
		if (item[0] == '\0') {
			free(item);
		}
		cursor = *semi == ';' ? semi + 1 : NULL;
	}
	{
		char **flat = calloc(items.len + 1, sizeof(*flat));
		size_t count = items.len;

		if (flat == NULL) {
			goto fail;
		}
		if (count > 0) {
			memcpy(flat, items.data, count * sizeof(*flat));
		}
		launcher_array_deinit(&items); /* buffer only; strings moved */
		*out_items = flat;
		*out_count = count;
		return true;
	}
fail:
	{
		char **items_data = items.data;
		size_t i;

		for (i = 0; i < items.len; i++) {
			free(items_data[i]);
		}
		launcher_array_deinit(&items);
		return false;
	}
}

static void free_string_list(char **items, size_t count)
{
	size_t i;

	if (items == NULL) {
		return;
	}
	for (i = 0; i < count; i++) {
		free(items[i]);
	}
	free(items);
}

/*
 * Exec tokenizer (Desktop Entry quoting, not shell): whitespace
 * separates outside double quotes; backslash escapes the next
 * character; double quotes group (and are removed). Field codes
 * stay raw for launch-time expansion. Unbalanced quotes or a
 * trailing backslash are malformed.
 */
static bool parse_exec(const char *exec, char ***out_argv, size_t *out_argc)
{
	launcher_array tokens;
	launcher_strbuf current;
	bool in_token = false;
	bool in_quotes = false;
	size_t i;
	bool ok = true;

	*out_argv = NULL;
	*out_argc = 0;
	if (!launcher_array_init(&tokens, sizeof(char *))) {
		return false;
	}
	launcher_strbuf_init(&current);

	for (i = 0; exec[i] != '\0' && ok; i++) {
		char c = exec[i];

		if (c == '\\') {
			if (exec[i + 1] == '\0') {
				ok = false;
				break;
			}
			ok = launcher_strbuf_append_char(&current, exec[++i]);
			in_token = true;
		} else if (c == '"') {
			in_quotes = !in_quotes;
			in_token = true;
		} else if ((c == ' ' || c == '\t') && !in_quotes) {
			if (in_token) {
				char *token =
					launcher_strdup(launcher_strbuf_cstr(&current));

				if (token == NULL ||
				    !launcher_array_push(&tokens, &token)) {
					free(token);
					ok = false;
				}
				launcher_strbuf_clear(&current);
				in_token = false;
			}
		} else {
			ok = launcher_strbuf_append_char(&current, c);
			in_token = true;
		}
	}
	if (ok && in_quotes) {
		ok = false;
	}
	if (ok && in_token) {
		char *token = launcher_strdup(launcher_strbuf_cstr(&current));

		if (token == NULL || !launcher_array_push(&tokens, &token)) {
			free(token);
			ok = false;
		}
	}
	launcher_strbuf_deinit(&current);
	if (!ok || tokens.len == 0) {
		char **items = tokens.data;
		size_t j;

		for (j = 0; j < tokens.len; j++) {
			free(items[j]);
		}
		launcher_array_deinit(&tokens);
		return false;
	}
	{
		char **flat = calloc(tokens.len + 1, sizeof(*flat));

		if (flat == NULL) {
			char **items = tokens.data;
			size_t j;

			for (j = 0; j < tokens.len; j++) {
				free(items[j]);
			}
			launcher_array_deinit(&tokens);
			return false;
		}
		memcpy(flat, tokens.data, tokens.len * sizeof(*flat));
		*out_argc = tokens.len;
		launcher_array_deinit(&tokens); /* buffer only; strings moved */
		*out_argv = flat;
	}
	return true;
}

static void free_argv(char **argv, size_t argc)
{
	size_t i;

	if (argv == NULL) {
		return;
	}
	for (i = 0; i < argc; i++) {
		free(argv[i]);
	}
	free(argv);
}

void launcher_application_record_clear(launcher_application *record)
{
	size_t i;

	if (record == NULL) {
		return;
	}
	free(record->desktop_id);
	free(record->desktop_file);
	free(record->name);
	free(record->generic_name);
	free(record->comment);
	free(record->icon);
	free_string_list(record->keywords, record->keyword_count);
	free_string_list(record->categories, record->category_count);
	free_argv(record->argv, record->argc);
	free(record->try_exec);
	free_string_list(record->only_show_in, record->only_show_in_count);
	free_string_list(record->not_show_in, record->not_show_in_count);
	for (i = 0; i < record->action_count; i++) {
		free(record->actions[i].id);
		free(record->actions[i].name);
		free(record->actions[i].icon);
		free_argv(record->actions[i].argv, record->actions[i].argc);
	}
	free(record->actions);
	memset(record, 0, sizeof(*record));
}

static char *dup_localised_string(entry_group *group, const char *base,
				  const char *locale)
{
	const char *raw = group_get_localised(group, base, locale);

	return raw != NULL ? unescape_string(raw) : NULL;
}

bool launcher_desktop_entry_parse(const char *path, const char *desktop_id,
				  const char *locale,
				  launcher_application *out_record)
{
	launcher_array groups;
	entry_group *main_group;
	const char *type;
	const char *name_raw;
	const char *exec_raw;
	size_t gi;
	bool ok = false;

	memset(out_record, 0, sizeof(*out_record));
	if (!parse_groups(path, &groups)) {
		return false;
	}
	main_group = find_group(&groups, "Desktop Entry");
	type = group_get(main_group, "Type");
	name_raw = group_get_localised(main_group, "Name", locale);
	exec_raw = group_get(main_group, "Exec");
	if (main_group == NULL || type == NULL || strcmp(type, "Application") != 0 ||
	    name_raw == NULL || exec_raw == NULL) {
		goto done;
	}

	out_record->desktop_id = launcher_strdup(desktop_id);
	out_record->desktop_file = launcher_strdup(path);
	out_record->name = unescape_string(name_raw);
	out_record->generic_name = dup_localised_string(main_group, "GenericName", locale);
	out_record->comment = dup_localised_string(main_group, "Comment", locale);
	{
		const char *icon = group_get(main_group, "Icon");

		out_record->icon = icon != NULL ? unescape_string(icon) : NULL;
	}
	if (!split_list(group_get_localised(main_group, "Keywords", locale),
			&out_record->keywords, &out_record->keyword_count) ||
	    !split_list(group_get(main_group, "Categories"),
			&out_record->categories, &out_record->category_count) ||
	    !split_list(group_get(main_group, "OnlyShowIn"),
			&out_record->only_show_in, &out_record->only_show_in_count) ||
	    !split_list(group_get(main_group, "NotShowIn"),
			&out_record->not_show_in, &out_record->not_show_in_count) ||
	    !parse_exec(exec_raw, &out_record->argv, &out_record->argc)) {
		goto done;
	}
	{
		const char *try_exec = group_get(main_group, "TryExec");

		out_record->try_exec =
			try_exec != NULL ? unescape_string(try_exec) : NULL;
	}
	out_record->terminal = parse_bool(group_get(main_group, "Terminal"));
	out_record->hidden = parse_bool(group_get(main_group, "Hidden"));
	out_record->no_display = parse_bool(group_get(main_group, "NoDisplay"));

	/* desktop actions */
	for (gi = 0; gi < groups.len; gi++) {
		entry_group *group = &((entry_group *)groups.data)[gi];
		static const char prefix[] = "Desktop Action ";
		launcher_application_action action;
		const char *action_exec;
		char *action_name;
		launcher_application_action *grown;

		if (strncmp(group->name, prefix, sizeof(prefix) - 1) != 0) {
			continue;
		}
		action_exec = group_get(group, "Exec");
		if (action_exec == NULL) {
			continue;
		}
		memset(&action, 0, sizeof(action));
		action.id = launcher_strdup(group->name + sizeof(prefix) - 1);
		action_name = dup_localised_string(group, "Name", locale);
		action.name = action_name != NULL ? action_name : launcher_strdup(action.id);
		{
			const char *icon = group_get(group, "Icon");

			action.icon = icon != NULL ? unescape_string(icon) : NULL;
		}
		if (action.id == NULL || action.name == NULL ||
		    !parse_exec(action_exec, &action.argv, &action.argc)) {
			free(action.id);
			free(action.name);
			free(action.icon);
			free_argv(action.argv, action.argc);
			continue;
		}
		grown = realloc(out_record->actions,
				(out_record->action_count + 1) * sizeof(*grown));
		if (grown == NULL) {
			free(action.id);
			free(action.name);
			free(action.icon);
			free_argv(action.argv, action.argc);
			goto done;
		}
		out_record->actions = grown;
		out_record->actions[out_record->action_count++] = action;
	}

	if (out_record->desktop_id == NULL || out_record->desktop_file == NULL ||
	    out_record->name == NULL || out_record->name[0] == '\0' ||
	    out_record->argc == 0) {
		goto done;
	}
	ok = true;

done:
	groups_free(&groups);
	if (!ok) {
		launcher_application_record_clear(out_record);
	}
	return ok;
}
