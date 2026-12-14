/*
 * Safe application launching: field-code expansion plus
 * posix_spawn/posix_spawnp. No shell is ever involved, and search
 * input is never executed (only an explicit launch call with a
 * parsed desktop entry reaches here).
 */

#include "applications_internal.h"

#include <spawn.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "launcher/memory.h"
#include "launcher/strbuf.h"

extern char **environ;

bool launcher_application_try_exec_ok(const char *try_exec)
{
	const char *path_env;
	const char *cursor;

	if (try_exec == NULL) {
		return true;
	}
	if (strchr(try_exec, '/') != NULL) {
		return access(try_exec, X_OK) == 0;
	}
	path_env = getenv("PATH");
	if (path_env == NULL) {
		path_env = "/usr/bin:/bin";
	}
	cursor = path_env;
	for (;;) {
		const char *colon = strchr(cursor, ':');
		size_t dir_len = colon != NULL ? (size_t)(colon - cursor)
					       : strlen(cursor);
		const char *dir = dir_len > 0 ? cursor : ".";
		size_t effective_len = dir_len > 0 ? dir_len : 1;
		size_t target_len = strlen(try_exec);
		char *candidate = malloc(effective_len + 1 + target_len + 1);

		if (candidate == NULL) {
			return false;
		}
		memcpy(candidate, dir, effective_len);
		candidate[effective_len] = '/';
		memcpy(candidate + effective_len + 1, try_exec, target_len + 1);
		if (access(candidate, X_OK) == 0) {
			free(candidate);
			return true;
		}
		free(candidate);
		if (colon == NULL) {
			break;
		}
		cursor = colon + 1;
	}
	return false;
}

/* Append an owned copy of text to a char* array. */
static bool push_copy(launcher_array *items, const char *text)
{
	char *copy = launcher_strdup(text);

	if (copy == NULL) {
		return false;
	}
	if (!launcher_array_push(items, &copy)) {
		free(copy);
		return false;
	}
	return true;
}

/*
 * Expand one raw Exec token into zero or more argv entries.
 * %f/%F/%u/%U take target (omitted when NULL), %i expands to
 * --icon <icon> as a whole token, %c/%k substitute name/desktop
 * file, %% is a literal %, deprecated codes are removed.
 * *target_consumed (when non-NULL) is set when a %f/%F/%u/%U code
 * in this token took the target.
 */
static bool expand_token(launcher_array *out, const char *token,
			 const char *icon, const char *name,
			 const char *desktop_file, const char *target,
			 bool *target_consumed)
{
	launcher_strbuf built;
	bool ok = true;
	size_t i;

	if (strcmp(token, "%i") == 0) {
		if (icon != NULL) {
			ok = push_copy(out, "--icon") && push_copy(out, icon);
		}
		return ok;
	}
	launcher_strbuf_init(&built);
	for (i = 0; token[i] != '\0' && ok; i++) {
		char c = token[i];

		if (c != '%' || token[i + 1] == '\0') {
			ok = launcher_strbuf_append_char(&built, c);
			continue;
		}
		i++; /* consume the code letter */
		switch (token[i]) {
		case '%':
			ok = launcher_strbuf_append_char(&built, '%');
			break;
		case 'f':
		case 'F':
		case 'u':
		case 'U':
			if (target != NULL) {
				ok = launcher_strbuf_append(&built, target);
				if (target_consumed != NULL) {
					*target_consumed = true;
				}
			}
			break;
		case 'c':
			if (name != NULL) {
				ok = launcher_strbuf_append(&built, name);
			}
			break;
		case 'k':
			if (desktop_file != NULL) {
				ok = launcher_strbuf_append(&built, desktop_file);
			}
			break;
		case 'i':
			if (icon != NULL) {
				ok = launcher_strbuf_append(&built, icon);
			}
			break;
		default:
			/* deprecated (%d %D %n %N %v %m) and unknown codes are removed */
			break;
		}
	}
	if (ok && built.len > 0) {
		ok = push_copy(out, launcher_strbuf_cstr(&built));
	}
	launcher_strbuf_deinit(&built);
	return ok;
}

static void free_expanded(launcher_array *items)
{
	size_t i;

	if (items->elem_size != 0) {
		char **values = items->data;

		for (i = 0; i < items->len; i++) {
			free(values[i]);
		}
		launcher_array_deinit(items);
	}
}

static bool launch_with_argv(const launcher_application *application,
			     const launcher_application_action *action,
			     const char *target,
			     const launcher_application_launch_options *options,
			     pid_t *out_pid)
{
	launcher_array expanded;
	char **argv = NULL;
	const char *icon;
	const char *name;
	char *const *template_argv;
	size_t template_argc;
	size_t i;
	bool ok = true;
	int spawn_rc;

	if (application == NULL ||
	    !launcher_application_try_exec_ok(application->try_exec)) {
		return false;
	}
	if (action != NULL) {
		template_argv = action->argv;
		template_argc = action->argc;
		icon = action->icon != NULL ? action->icon : application->icon;
		name = action->name != NULL ? action->name : application->name;
	} else {
		template_argv = application->argv;
		template_argc = application->argc;
		icon = application->icon;
		name = application->name;
	}
	if (template_argv == NULL || template_argc == 0) {
		return false;
	}
	if (application->terminal &&
	    (options == NULL || options->terminal_argv == NULL ||
	     options->terminal_argv_count == 0)) {
		return false; /* never guess a terminal emulator */
	}

	if (!launcher_array_init(&expanded, sizeof(char *))) {
		return false;
	}
	if (application->terminal) {
		for (i = 0; i < options->terminal_argv_count && ok; i++) {
			ok = push_copy(&expanded, options->terminal_argv[i]);
		}
	}
	{
		bool target_consumed = false;

		for (i = 0; i < template_argc && ok; i++) {
			ok = expand_token(&expanded, template_argv[i], icon,
					  name, application->desktop_file,
					  target, &target_consumed);
		}
		/* Target with no field code anywhere in Exec (e.g. an
		 * entry stripped of %U): append it as its own
		 * argument instead of silently dropping it. This is
		 * argv-only, never a shell string. */
		if (ok && target != NULL && !target_consumed) {
			ok = push_copy(&expanded, target);
		}
	}
	if (!ok || expanded.len == 0) {
		free_expanded(&expanded);
		return false;
	}

	argv = calloc(expanded.len + 1, sizeof(*argv));
	if (argv == NULL) {
		free_expanded(&expanded);
		return false;
	}
	memcpy(argv, expanded.data, expanded.len * sizeof(*argv));
	argv[expanded.len] = NULL;

	{
		pid_t pid = 0;
		bool has_slash = strchr(argv[0], '/') != NULL;

		/* Deliberately not waited for: the long-lived daemon owns
		 * SIGCHLD disposition; a short-lived client exits and the
		 * child is reparented. Arguments are copied by spawn. */
		spawn_rc = has_slash
				   ? posix_spawn(&pid, argv[0], NULL, NULL, argv,
						 environ)
				   : posix_spawnp(&pid, argv[0], NULL, NULL,
						  argv, environ);
		if (spawn_rc == 0 && out_pid != NULL) {
			*out_pid = pid;
		}
	}
	free(argv);
	free_expanded(&expanded);
	return spawn_rc == 0;
}

bool launcher_application_launch(const launcher_application *application,
				 const char *target,
				 const launcher_application_launch_options *options)
{
	return launch_with_argv(application, NULL, target, options, NULL);
}

bool launcher_application_launch_with_pid(
	const launcher_application *application, const char *target,
	const launcher_application_launch_options *options, pid_t *out_pid)
{
	return launch_with_argv(application, NULL, target, options, out_pid);
}

bool launcher_application_launch_action(
	const launcher_application *application, const char *action_id,
	const char *target,
	const launcher_application_launch_options *options)
{
	size_t i;

	if (application == NULL || action_id == NULL) {
		return false;
	}
	for (i = 0; i < application->action_count; i++) {
		const launcher_application_action *action =
			&application->actions[i];

		if (action->id != NULL && strcmp(action->id, action_id) == 0) {
			return launch_with_argv(application, action, target,
						options, NULL);
		}
	}
	return false;
}
