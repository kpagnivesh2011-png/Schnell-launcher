#ifndef LAUNCHER_APPLICATIONS_H
#define LAUNCHER_APPLICATIONS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include "launcher/array.h"
#include "launcher/common.h"
#include "launcher/search.h"

/*
 * Linux application discovery and launching from XDG desktop
 * entries (plan §3.2, §8, Milestone 4), following the Freedesktop
 * Desktop Entry Specification:
 *
 * - files are discovered under <dir>/applications for each data
 *   dir in precedence order (XDG_DATA_HOME, then XDG_DATA_DIRS;
 *   defaults ~/.local/share, /usr/local/share, /usr/share);
 * - the desktop ID is the slash-to-dash relative path, and the
 *   highest-precedence file with an ID wins (duplicates skipped);
 * - parsing is a real group/key parser (localized keys, escapes,
 *   lists, Exec quoting) — never string splitting;
 * - Hidden and NoDisplay entries are excluded, OnlyShowIn /
 *   NotShowIn are honoured against the current desktop
 *   (XDG_CURRENT_DESKTOP), and TryExec gates availability;
 * - launching uses posix_spawn/posix_spawnp with an argv built by
 *   expanding field codes (%f %F %u %U %i %c %k %%), never a shell.
 *   Terminal=true applications launch only through an explicitly
 *   configured terminal prefix — no terminal is ever guessed.
 *
 * Records are owned by the index; pointers from find/list stay
 * valid until the next discover() or destroy(). Search input is
 * only ever matched as text, never executed.
 */
typedef struct launcher_applications launcher_applications;

typedef struct {
	char *id;	/* action id, e.g. "new-window" */
	char *name;	/* display name (localised) */
	char *icon;	/* may be NULL */
	char **argv;	/* owned, NULL-terminated Exec tokens (raw field codes) */
	size_t argc;
} launcher_application_action;

typedef struct {
	char *desktop_id;   /* e.g. "firefox.desktop", "sub-myapp.desktop" */
	char *desktop_file; /* absolute/relative path it was loaded from */
	char *name;	    /* localised Name */
	char *generic_name; /* localised, may be NULL */
	char *comment;	    /* localised, may be NULL */
	char *icon;	    /* may be NULL */
	char **keywords;
	size_t keyword_count;
	char **categories;
	size_t category_count;
	char **argv; /* owned, NULL-terminated Exec tokens */
	size_t argc;
	char *try_exec; /* may be NULL */
	bool terminal;
	bool hidden;
	bool no_display;
	char **only_show_in;
	size_t only_show_in_count;
	char **not_show_in;
	size_t not_show_in_count;
	bool available; /* TryExec (when present) resolves to executable */
	launcher_application_action *actions;
	size_t action_count;
} launcher_application;

typedef struct {
	const char *alias;  /* searchable alias, e.g. "browser" */
	const char *target; /* desktop ID, or app name (case-insensitive) */
} launcher_application_alias;

typedef struct {
	/* Explicit XDG data dirs in precedence order (each is searched
	 * at <dir>/applications); NULL/0 builds the standard XDG list
	 * from the environment at discover time. */
	const char *const *application_dirs;
	size_t application_dir_count;
	const char *current_desktop; /* NULL -> $XDG_CURRENT_DESKTOP */
	const char *locale;	   /* NULL -> $LC_ALL / $LANG / "C" */
	const launcher_application_alias *aliases;
	size_t alias_count;
} launcher_applications_config;

typedef struct {
	size_t files_seen;
	size_t loaded;
	size_t duplicates_skipped;
	size_t hidden_skipped;
	size_t no_display_skipped;
	size_t desktop_filtered; /* OnlyShowIn / NotShowIn */
	size_t invalid_skipped;  /* malformed, wrong Type, bad Exec */
	size_t tryexec_unavailable;
	size_t actions_loaded;
} launcher_applications_stats;

/* Launch options. terminal_argv is an explicit terminal command
 * prefix (e.g. {"xterm", "-e"} or {"kitty"}) used only for
 * Terminal=true entries; borrowed for the call. */
typedef struct {
	const char *const *terminal_argv;
	size_t terminal_argv_count;
} launcher_application_launch_options;

launcher_applications *launcher_applications_create(
	const launcher_applications_config *config);
void launcher_applications_destroy(launcher_applications *index);

/*
 * (Re)discover applications: replaces all previously loaded records.
 * out_stats may be NULL. False only on allocation failure.
 */
bool launcher_applications_discover(launcher_applications *index,
				    launcher_applications_stats *out_stats);

/* Borrowed record by desktop ID, or NULL. */
const launcher_application *launcher_applications_find(
	const launcher_applications *index, const char *desktop_id);

size_t launcher_applications_count(const launcher_applications *index);

/* Borrowed record by position (discovery order), or NULL. */
const launcher_application *launcher_applications_get(
	const launcher_applications *index, size_t position);

/*
 * Register every available application with the search engine as an
 * APPLICATION candidate: searchable text includes aliases resolving
 * to this app, name, generic name, comment, keywords, executable
 * basename and desktop ID; title is the localised name. False when
 * there is nothing available to register.
 */
bool launcher_applications_register_into_engine(launcher_applications *index,
						launcher_search_engine *engine);

/*
 * Launch an application (never via a shell). `target` (may be NULL)
 * feeds %f/%F/%u/%U field codes; when the Exec line consumes the
 * target through no field code at all, the target is appended as
 * its own final argument (argv only). options may be NULL unless
 * the entry has Terminal=true, which then fails. Does not wait for
 * the child: the daemon owns SIGCHLD disposition in the long run.
 */
bool launcher_application_launch(const launcher_application *application,
				 const char *target,
				 const launcher_application_launch_options *options);

/* As launcher_application_launch, but when the spawn succeeds and
 * out_pid is non-NULL, *out_pid receives the spawned child's pid
 * so callers can correlate the child with the window it maps
 * (e.g. polling the compositor for the new window). The child is
 * not waited for, exactly as for launch. */
bool launcher_application_launch_with_pid(
	const launcher_application *application, const char *target,
	const launcher_application_launch_options *options, pid_t *out_pid);

/* Launch one desktop action of an application by action id. */
bool launcher_application_launch_action(
	const launcher_application *application, const char *action_id,
	const char *target,
	const launcher_application_launch_options *options);

#endif /* LAUNCHER_APPLICATIONS_H */
