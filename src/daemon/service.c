/*
 * Daemon service: index system + applications + search engine
 * behind the IPC server (see service.h). Follows the wiring
 * pattern of tools/launcher_cli.c; the daemon is the only
 * consumer of engine results, and the only launcher of
 * applications/files (the UI client never searches locally).
 */

#include "service.h"

#include <errno.h>
#include <fcntl.h>
#include <malloc.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/eventfd.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "launcher/applications.h"
#include "launcher/array.h"
#include "launcher/config.h"
#include "launcher/dictionary.h"
#include "launcher/index_system.h"
#include "launcher/indexer.h"
#include "launcher/logging.h"
#include "launcher/memory.h"
#include "launcher/recent_history.h"
#include "launcher/search.h"
#include "launcher/strbuf.h"
#include "launcher/time_util.h"
#include "launcher/web.h"

extern char **environ;

#define SERVICE_MAX_RESULTS LAUNCHER_DEFAULT_VISIBLE_RESULTS
#define SERVICE_PENDING_DEPTH 4 /* pipelined catalogue deltas */

typedef struct {
	launcher_result_type type;
	uint64_t candidate_id;
	char *title;	/* display title (owned) */
	char *subtitle; /* display subtitle (owned) */
	char *text;	/* action payload (owned) */
} cached_result;

/* File-catalogue mirror entry: mirrors what the engine has (or,
 * with a pending delta, will have) registered for files.
 * path is owned; id is the stable database row id. */
typedef struct {
	uint64_t id;
	char *path;
	launcher_entry_kind kind;
} mirrored_entry;

/* One prepared catalogue upsert (strings owned until applied). */
typedef struct {
	uint64_t id;
	launcher_result_type type;
	char *text;     /* owned: full path */
	char *title;    /* owned copy, or borrowed into text */
	char *subtitle; /* owned copy, or borrowed (== text) */
	bool title_owned;
	bool subtitle_owned;
} pending_upsert_entry;

struct launcher_daemon_service {
	launcher_index_system *index_system;
	launcher_applications *apps;
	launcher_search_engine *engine;
	launcher_result *results; /* engine collect buffer */

	char *db_path;
	char **roots;
	size_t root_count;
	char **application_dirs;
	size_t application_dir_count;

	uint64_t loaded_generation;
	bool has_loaded_generation;

	/* Latest client query (generation mapping, one client). */
	char *current_query; /* owned, NULL when none submitted */
	bool has_current_query;
	uint64_t latest_client_generation;
	uint64_t latest_engine_generation;
	uint64_t sent_engine_generation;
	/* Catalogue state last encoded into RESULTS for this
	 * session; a change re-runs the current query so the
	 * client learns about completeness transitions (including
	 * the final not-partial RESULTS after paging finishes). */
	uint32_t notified_catalogue_state;
	bool has_notified_catalogue_state;

	/* Last RESULTS sent to the client (for ACTIVATE validation). */
	cached_result cache[SERVICE_MAX_RESULTS];
	size_t cache_count;
	uint64_t cache_generation;
	bool cache_valid;

	/* Recent activity (see launcher/recent_history.h): the
	 * persisted store plus an in-memory MRU mirror, newest
	 * first, so the empty query never touches SQL. Entries
	 * are resolved live at display time (gone apps/files are
	 * skipped). sent_recent_generation dedups empty-query
	 * RESULTS per client generation like the engine path's
	 * sent_engine_generation. */
	launcher_recent_history *recent_history;
	char *recent_db_path; /* owned */
	struct {
		launcher_recent_kind kind;
		char *key; /* owned: desktop id or absolute path */
		int64_t last_used_ns;
	} recent[LAUNCHER_RECENT_MAX_STORED];
	size_t recent_count;
	uint64_t sent_recent_generation;
	bool has_sent_recent;

	int notify_fd; /* catalogue-delta eventfd; -1 if unavailable */

	/* Background catalogue synchronisation: the sync thread
	 * turns DB changelog entries into a pending delta off the
	 * serving thread; the serving thread applies it between
	 * searches. mirror/last_rev are owned by the sync thread
	 * (after initial load); pending fields are handed over via
	 * sync_mutex + the pending ring. */
	mirrored_entry *mirror;
	size_t mirror_len;
	size_t mirror_cap;
	uint64_t last_rev;    /* DB rev the mirror reflects */
	uint64_t applied_rev; /* rev applied to the engine */
	/* Pipelined pending deltas (ring, sync -> serve handover):
	 * the sync thread may prepare ahead while the serving
	 * thread applies, so page builds overlap engine applies. */
	struct {
		uint64_t *removals;
		size_t remove_count;
		pending_upsert_entry *upserts;
		size_t upsert_count;
		uint64_t rev;
	} pending_slots[SERVICE_PENDING_DEPTH];
	size_t pending_head;
	size_t pending_tail;
	size_t pending_depth;
	_Atomic bool initial_loading; /* sync thread: paging the warm DB */
	char *initial_cursor; /* sync thread: last paged path */
	_Atomic bool force_snapshot;  /* sync thread: rebuild via merge */
	/* Catalogue completeness (see launcher_catalogue_state in
	 * ipc.h): written by the sync thread at load transitions and
	 * by the serving thread when deltas apply; read via atomics
	 * on the serving/status paths. */
	_Atomic bool catalogue_initial_done;
	_Atomic bool catalogue_failed;
	_Atomic bool catalogue_any_files;
	_Atomic uint32_t catalogue_state;
	/* True when the DB held rows at startup: paging those rows
	 * in completes the catalogue (the coordinator's reconcile
	 * scan is background verification). Fresh/empty DBs are
	 * READY only once the first coordinator scan finishes. */
	bool catalogue_warm_db;
	bool index_started;   /* sync thread: coordinator started */

	pthread_mutex_t sync_mutex;
	pthread_cond_t sync_cond;
	bool sync_mutex_ready;
	bool sync_cond_ready;
	pthread_t sync_thread;
	bool sync_started;
	bool sync_stopping;
	bool sync_wakeup;

	bool session_active;
};

/* ---------------- small helpers ---------------- */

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

static char *join2(const char *a, const char *b)
{
	size_t total = strlen(a) + strlen(b) + 2;
	char *result = malloc(total);

	if (result != NULL) {
		snprintf(result, total, "%s/%s", a, b);
	}
	return result;
}

static bool ensure_parent_dir(const char *path)
{
	char *copy;
	char *slash;

	copy = launcher_strdup(path);
	if (copy == NULL) {
		return false;
	}
	for (slash = copy + 1; *slash != '\0'; slash++) {
		if (*slash == '/') {
			*slash = '\0';
			if (mkdir(copy, 0755) != 0 && errno != EEXIST) {
				free(copy);
				return false;
			}
			*slash = '/';
		}
	}
	free(copy);
	return true;
}

static char *default_db_path(void)
{
	const char *cache = getenv("XDG_CACHE_HOME");
	const char *home = getenv("HOME");
	char *base = NULL;
	char *path = NULL;

	if (cache != NULL && cache[0] != '\0') {
		base = launcher_strdup(cache);
	} else if (home != NULL) {
		char *home_cache = join2(home, ".cache");

		base = home_cache;
	}
	if (base != NULL) {
		path = join2(base, "launcher/index.sqlite");
		free(base);
	}
	return path;
}

static char **dup_string_list(const char *const *strings, size_t count,
			      size_t *out_count)
{
	char **copy;
	size_t i;

	*out_count = 0;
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
			for (size_t j = 0; j < i; j++) {
				free(copy[j]);
			}
			free(copy);
			return NULL;
		}
	}
	*out_count = count;
	return copy;
}

static void free_string_list(char **strings, size_t count)
{
	size_t i;

	for (i = 0; i < count; i++) {
		free(strings[i]);
	}
	free(strings);
}

static char *parent_path_of(const char *path)
{
	const char *slash;
	char *copy;
	size_t len;

	if (path == NULL) {
		return launcher_strdup("");
	}
	slash = strrchr(path, '/');
	if (slash == NULL) {
		return launcher_strdup("");
	}
	if (slash == path) {
		return launcher_strdup("/");
	}
	len = (size_t)(slash - path);
	copy = malloc(len + 1);
	if (copy == NULL) {
		return NULL;
	}
	memcpy(copy, path, len);
	copy[len] = '\0';
	return copy;
}

static bool spawn_argv0(const char *file, char *const argv[])
{
	pid_t pid;

	return posix_spawnp(&pid, file, NULL, NULL, argv, environ) == 0;
}

static bool open_with_default_app(const char *path)
{
	char *const argv[] = {(char *)"xdg-open", (char *)path, NULL};

	return spawn_argv0("xdg-open", argv);
}

/* Run a niri msg command to completion, capturing its combined
 * stdout+stderr (up to `cap` bytes) into the caller's initialized
 * strbuf. The daemon ignores SIGCHLD (children auto-reap, so
 * waitpid status is unavailable once the pipe drains — verified:
 * it returns ECHILD), hence completion is signalled by pipe EOF
 * within a 2 s deadline (the dictionary lookup's pattern) and
 * success is interpreted from the captured output by the caller:
 * `niri msg action` prints nothing on success and an
 * "Error: ..." report on failure; `niri msg -j windows` prints a
 * JSON array (verified on niri 26.04). argv only, never a shell.
 * False when the command cannot spawn (e.g. niri not on PATH),
 * the socket is unreachable (surfaces as captured error output
 * or a parse failure at the caller), or the deadline passes. */
static bool niri_run_capture(char *const argv[], launcher_strbuf *output,
			     size_t cap)
{
	int pipe_fds[2] = {-1, -1};
	posix_spawn_file_actions_t actions;
	pid_t pid = 0;
	launcher_time_point started;
	bool timed_out = false;
	bool eof = false;

	/* pipe2() is unavailable under the project's feature macros;
	 * pipe + FD_CLOEXEC on both ends is the equivalent. */
	if (pipe(pipe_fds) != 0 ||
	    fcntl(pipe_fds[0], F_SETFD, FD_CLOEXEC) != 0 ||
	    fcntl(pipe_fds[1], F_SETFD, FD_CLOEXEC) != 0) {
		if (pipe_fds[0] >= 0) {
			close(pipe_fds[0]);
		}
		if (pipe_fds[1] >= 0) {
			close(pipe_fds[1]);
		}
		return false;
	}
	if (posix_spawn_file_actions_init(&actions) != 0) {
		close(pipe_fds[0]);
		close(pipe_fds[1]);
		return false;
	}
	(void)posix_spawn_file_actions_adddup2(&actions, pipe_fds[1],
					       STDOUT_FILENO);
	(void)posix_spawn_file_actions_adddup2(&actions, pipe_fds[1],
					       STDERR_FILENO);
	(void)posix_spawn_file_actions_addclose(&actions, pipe_fds[0]);
	(void)posix_spawn_file_actions_addclose(&actions, pipe_fds[1]);
	{
		int spawn_rc = posix_spawnp(&pid, argv[0], &actions, NULL,
					    argv, environ);

		if (spawn_rc != 0) {
			(void)posix_spawn_file_actions_destroy(&actions);
			close(pipe_fds[0]);
			close(pipe_fds[1]);
			LAUNCHER_LOG_ERROR("service: failed to run %s: %s",
					   argv[0], strerror(spawn_rc));
			return false;
		}
	}
	(void)posix_spawn_file_actions_destroy(&actions);
	close(pipe_fds[1]);
	started = launcher_time_now();
	while (!eof) {
		struct pollfd pfd;
		char chunk[512];
		ssize_t got;
		int rc;

		pfd.fd = pipe_fds[0];
		pfd.events = POLLIN;
		pfd.revents = 0;
		rc = poll(&pfd, 1, 50);
		if (rc < 0 && errno != EINTR) {
			break;
		}
		if (rc > 0 &&
		    (pfd.revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
			got = read(pipe_fds[0], chunk, sizeof(chunk));
			if (got > 0) {
				if (output->len < cap) {
					size_t room = cap - output->len;
					size_t take =
						(size_t)got < room
							? (size_t)got
							: room;

					(void)launcher_strbuf_append_n(
						output, chunk, take);
				}
			} else if (got == 0) {
				eof = true;
			} else if (errno != EINTR && errno != EAGAIN) {
				break;
			}
		}
		if (!eof && !timed_out &&
		    launcher_time_elapsed_ns(started,
					     launcher_time_now()) /
				    INT64_C(1000000) >
			    2000) {
			timed_out = true;
			(void)kill(pid, SIGKILL);
		}
	}
	close(pipe_fds[0]);
	if (!eof) {
		(void)kill(pid, SIGKILL);
	}
	{
		/* Best-effort reap (with SIGCHLD ignored this is
		 * normally ECHILD and the status is gone; the
		 * caller judges success from the output). */
		int status = 0;

		(void)waitpid(pid, &status, WNOHANG);
	}
	return eof && !timed_out;
}

/* Run a `niri msg action ...` command; success is a silent,
 * drained pipe (see niri_run_capture). Logs the captured
 * output on failure. */
static bool niri_action_ok(char *const argv[])
{
	launcher_strbuf output = {0};
	bool completed;
	bool ok;

	launcher_strbuf_init(&output);
	completed = niri_run_capture(argv, &output, 4096);
	ok = completed && output.len == 0;
	if (!ok) {
		LAUNCHER_LOG_ERROR("service: niri command failed: %s",
				   launcher_strbuf_cstr(&output));
	}
	launcher_strbuf_deinit(&output);
	return ok;
}

/* One window row parsed from `niri msg -j windows`. The core
 * links no JSON library, so parsing is a tolerant scan for the
 * fields niri emits per window object (in order: "id", "title",
 * "app_id", "pid", ...). A title containing a literal
 * "\"app_id\"" sequence would confuse it; that only occurs in
 * self-inflicted adversarial titles. */
typedef struct {
	uint64_t id;
	uint64_t pid;
	uint64_t workspace_id;
	char app_id[128];
} niri_window_info;

static const char *find_last_before(const char *begin, const char *end,
				    const char *needle)
{
	const char *hit = NULL;
	const char *cursor = begin;
	size_t needle_len = strlen(needle);

	while (cursor < end) {
		const char *found = strstr(cursor, needle);

		if (found == NULL || found >= end) {
			break;
		}
		hit = found;
		cursor = found + needle_len;
	}
	return hit;
}

static bool parse_u64_after(const char *p, uint64_t *out)
{
	unsigned long long value;
	char *endp = NULL;

	while (*p == ' ' || *p == '\t') {
		p++;
	}
	value = strtoull(p, &endp, 10);
	if (endp == p) {
		return false;
	}
	*out = (uint64_t)value;
	return true;
}

static size_t parse_niri_windows(const char *json,
				 niri_window_info *windows, size_t capacity)
{
	static const char app_id_key[] = "\"app_id\"";
	const char *cursor = json;
	size_t count = 0;

	while (count < capacity) {
		const char *hit = strstr(cursor, app_id_key);
		const char *p;
		const char *id_hit;
		const char *pid_hit;
		const char *next_hit;
		niri_window_info *window;
		size_t app_len = 0;

		if (hit == NULL) {
			break;
		}
		p = hit + strlen(app_id_key);
		while (*p == ' ' || *p == '\t') {
			p++;
		}
		if (*p != ':') {
			cursor = hit + 1;
			continue;
		}
		p++;
		while (*p == ' ' || *p == '\t') {
			p++;
		}
		if (*p != '"') {
			cursor = hit + 1;
			continue;
		}
		p++;
		window = &windows[count];
		window->id = 0;
		window->pid = 0;
		window->workspace_id = 0;
		window->app_id[0] = '\0';
		while (*p != '\0' && *p != '"') {
			char c = *p++;

			if (c == '\\' && *p != '\0') {
				c = *p++;
			}
			if (app_len + 1 < sizeof(window->app_id)) {
				window->app_id[app_len++] = c;
			}
		}
		if (*p != '"') {
			break;
		}
		window->app_id[app_len] = '\0';
		p++;
		id_hit = find_last_before(json, hit, "\"id\":");
		if (id_hit != NULL) {
			(void)parse_u64_after(id_hit + 5, &window->id);
		}
		pid_hit = strstr(p, "\"pid\":");
		next_hit = strstr(p, app_id_key);
		if (pid_hit != NULL && (next_hit == NULL ||
					pid_hit < next_hit)) {
			(void)parse_u64_after(pid_hit + 6, &window->pid);
		}
		pid_hit = strstr(p, "\"workspace_id\":");
		if (pid_hit != NULL && (next_hit == NULL ||
					pid_hit < next_hit)) {
			(void)parse_u64_after(pid_hit + 15,
					      &window->workspace_id);
		}
		count++;
		cursor = p;
	}
	return count;
}

/* Snapshot the current window list. False when niri cannot be
 * run at all; a reached-but-unparseable reply is also false
 * (success output is a JSON array, starting with '['). */
static bool niri_list_windows(niri_window_info *windows, size_t capacity,
			      size_t *out_count)
{
	char *const argv[] = {(char *)"niri", (char *)"msg", (char *)"-j",
			      (char *)"windows", NULL};
	launcher_strbuf output = {0};
	bool completed;
	bool ok;

	*out_count = 0;
	launcher_strbuf_init(&output);
	completed = niri_run_capture(argv, &output, 65536);
	ok = completed && output.len > 0 &&
	     launcher_strbuf_cstr(&output)[0] == '[';
	if (ok) {
		*out_count = parse_niri_windows(launcher_strbuf_cstr(&output),
						windows, capacity);
	} else if (completed) {
		LAUNCHER_LOG_ERROR("service: unexpected niri windows "
				   "reply: %s",
				   launcher_strbuf_cstr(&output));
	}
	launcher_strbuf_deinit(&output);
	return ok;
}

/* One workspace row parsed from `niri msg -j workspaces`
 * (per object, in order: "id", "idx", ..., "is_focused"; same
 * tolerant-scan approach as parse_niri_windows). */
typedef struct {
	uint64_t id;
	uint64_t idx;
	bool is_focused;
} niri_workspace_info;

static size_t parse_niri_workspaces(const char *json,
				    niri_workspace_info *workspaces,
				    size_t capacity)
{
	static const char idx_key[] = "\"idx\":";
	const char *cursor = json;
	size_t count = 0;

	while (count < capacity) {
		const char *hit = strstr(cursor, idx_key);
		const char *id_hit;
		const char *next_hit;
		const char *focused_hit;
		niri_workspace_info *workspace;

		if (hit == NULL) {
			break;
		}
		workspace = &workspaces[count];
		workspace->id = 0;
		workspace->idx = 0;
		workspace->is_focused = false;
		(void)parse_u64_after(hit + 6, &workspace->idx);
		id_hit = find_last_before(json, hit, "\"id\":");
		if (id_hit != NULL) {
			(void)parse_u64_after(id_hit + 5, &workspace->id);
		}
		next_hit = strstr(hit + 6, idx_key);
		focused_hit = strstr(hit + 6, "\"is_focused\":");
		if (focused_hit != NULL &&
		    (next_hit == NULL || focused_hit < next_hit)) {
			const char *value = focused_hit + 13;

			while (*value == ' ' || *value == '\t') {
				value++;
			}
			workspace->is_focused =
				strncmp(value, "true", 4) == 0;
		}
		count++;
		cursor = hit + 6;
	}
	return count;
}

/* Snapshot the current workspace list (same success shape as
 * niri_list_windows). */
static bool niri_list_workspaces(niri_workspace_info *workspaces,
				 size_t capacity, size_t *out_count)
{
	char *const argv[] = {(char *)"niri", (char *)"msg", (char *)"-j",
			      (char *)"workspaces", NULL};
	launcher_strbuf output = {0};
	bool completed;
	bool ok;

	*out_count = 0;
	launcher_strbuf_init(&output);
	completed = niri_run_capture(argv, &output, 65536);
	ok = completed && output.len > 0 &&
	     launcher_strbuf_cstr(&output)[0] == '[';
	if (ok) {
		*out_count =
			parse_niri_workspaces(launcher_strbuf_cstr(&output),
					      workspaces, capacity);
	} else if (completed) {
		LAUNCHER_LOG_ERROR("service: unexpected niri workspaces "
				   "reply: %s",
				   launcher_strbuf_cstr(&output));
	}
	launcher_strbuf_deinit(&output);
	return ok;
}

static char *build_google_url_alloc(const char *term)
{
	size_t term_len = strlen(term);
	size_t capacity = term_len * 3 + 64;
	char *url = malloc(capacity);

	if (url == NULL) {
		return NULL;
	}
	if (!launcher_web_build_google_url(term, url, capacity)) {
		free(url);
		return NULL;
	}
	return url;
}

static void cache_clear(launcher_daemon_service *service)
{
	size_t i;

	for (i = 0; i < service->cache_count; i++) {
		free(service->cache[i].title);
		free(service->cache[i].subtitle);
		free(service->cache[i].text);
	}
	service->cache_count = 0;
	service->cache_valid = false;
}

/* Copy engine results into the cache with display shaping. */
static bool cache_store(launcher_daemon_service *service,
			const launcher_result *results, size_t count)
{
	size_t i;

	cache_clear(service);
	if (count > SERVICE_MAX_RESULTS) {
		count = SERVICE_MAX_RESULTS;
	}
	for (i = 0; i < count; i++) {
		const launcher_result *r = &results[i];
		cached_result *entry = &service->cache[i];

		entry->type = r->type;
		entry->candidate_id = r->candidate_id;
		entry->title = launcher_strdup(r->title != NULL ? r->title : "");
		entry->text = launcher_strdup(r->text != NULL ? r->text : "");
		entry->subtitle = NULL;
		if (r->type == LAUNCHER_RESULT_FILE ||
		    r->type == LAUNCHER_RESULT_DIRECTORY) {
			entry->subtitle = parent_path_of(r->text);
		} else if (r->type == LAUNCHER_RESULT_CALCULATOR) {
			/* Display: formatted value (title) over expression. */
			entry->subtitle =
				launcher_strdup(r->text != NULL ? r->text : "");
		} else if (r->type == LAUNCHER_RESULT_WEB) {
			entry->subtitle = launcher_strdup("");
		} else {
			entry->subtitle =
				launcher_strdup(r->subtitle != NULL
							? r->subtitle
							: "");
		}
		if (entry->title == NULL || entry->text == NULL ||
		    entry->subtitle == NULL) {
			service->cache_count = i;
			cache_clear(service);
			return false;
		}
	}
	service->cache_count = count;
	service->cache_generation = service->latest_client_generation;
	service->cache_valid = true;
	return true;
}

static bool encode_cached_results(launcher_daemon_service *service,
				  launcher_ipc_writer *out_body,
				  uint32_t catalogue_state,
				  uint64_t catalogue_revision,
				  uint32_t candidate_count)
{
	launcher_ipc_writer body;
	size_t i;

	launcher_ipc_writer_init(&body);
	if (!launcher_ipc_writer_put_u32be(&body,
					   (uint32_t)service->cache_count)) {
		launcher_ipc_writer_reset(&body);
		return false;
	}
	for (i = 0; i < service->cache_count; i++) {
		cached_result *entry = &service->cache[i];

		if (!launcher_ipc_writer_put_u8(&body, (uint8_t)entry->type) ||
		    !launcher_ipc_writer_put_u8(&body, 0) ||
		    !launcher_ipc_writer_put_u8(&body, 0) ||
		    !launcher_ipc_writer_put_u8(&body, 0) ||
		    !launcher_ipc_writer_put_u64be(&body,
						   entry->candidate_id) ||
		    !launcher_ipc_writer_put_string(&body, entry->title,
						    strlen(entry->title)) ||
		    !launcher_ipc_writer_put_string(&body, entry->subtitle,
						    strlen(entry->subtitle)) ||
		    !launcher_ipc_writer_put_string(&body, entry->text,
						    strlen(entry->text))) {
			launcher_ipc_writer_reset(&body);
			return false;
		}
	}
	/* v1 extension: catalogue completeness for this result set
	 * (older clients ignore the trailing fields). */
	if (!launcher_ipc_writer_put_u32be(&body, catalogue_state) ||
	    !launcher_ipc_writer_put_u64be(&body, catalogue_revision) ||
	    !launcher_ipc_writer_put_u32be(&body, candidate_count)) {
		launcher_ipc_writer_reset(&body);
		return false;
	}
	*out_body = body;
	return true;
}

/* ---------------- recent activity ---------------- */

static int64_t recent_wall_now_ns(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_REALTIME, &ts) != 0) {
		return 0;
	}
	return (int64_t)ts.tv_sec * INT64_C(1000000000) + (int64_t)ts.tv_nsec;
}

static void recent_mru_clear(launcher_daemon_service *service)
{
	size_t i;

	for (i = 0; i < service->recent_count; i++) {
		free(service->recent[i].key);
		service->recent[i].key = NULL;
	}
	service->recent_count = 0;
}

static void recent_load_cb(void *context, const launcher_recent_entry *entry)
{
	launcher_daemon_service *service = context;
	char *key;

	if (service->recent_count >= LAUNCHER_RECENT_MAX_STORED) {
		return;
	}
	key = launcher_strdup(entry->key);
	if (key == NULL) {
		return;
	}
	service->recent[service->recent_count].kind = entry->kind;
	service->recent[service->recent_count].key = key;
	service->recent[service->recent_count].last_used_ns =
		entry->last_used_ns;
	service->recent_count++;
}

/* Load the persisted MRU into memory (newest first as listed).
 * Best-effort: an unavailable store just means no recents. */
static void recent_mru_load(launcher_daemon_service *service)
{
	recent_mru_clear(service);
	if (service->recent_history == NULL) {
		return;
	}
	(void)launcher_recent_history_list(
		service->recent_history, LAUNCHER_RECENT_MAX_STORED,
		recent_load_cb, service);
}

/* Record one successful activation: persist (best-effort,
 * never fails the activation) and move-to-front in memory. */
static void service_recent_record(launcher_daemon_service *service,
				  launcher_recent_kind kind, const char *key)
{
	int64_t now_ns = recent_wall_now_ns();
	char *copy;
	size_t i;

	if (service == NULL || key == NULL || key[0] == '\0') {
		return;
	}
	if (service->recent_history != NULL &&
	    !launcher_recent_history_record(service->recent_history, kind,
					    key, now_ns,
					    LAUNCHER_RECENT_MAX_STORED)) {
		LAUNCHER_LOG_ERROR("daemon: recording recent activity "
				   "failed for %s",
				   key);
	}
	for (i = 0; i < service->recent_count; i++) {
		if (service->recent[i].kind == kind &&
		    strcmp(service->recent[i].key, key) == 0) {
			free(service->recent[i].key);
			memmove(&service->recent[i], &service->recent[i + 1],
				(service->recent_count - i - 1) *
					sizeof(service->recent[0]));
			service->recent_count--;
			break;
		}
	}
	if (service->recent_count >= LAUNCHER_RECENT_MAX_STORED) {
		service->recent_count--;
		free(service->recent[service->recent_count].key);
		service->recent[service->recent_count].key = NULL;
	}
	copy = launcher_strdup(key);
	if (copy == NULL) {
		return;
	}
	memmove(&service->recent[1], &service->recent[0],
		service->recent_count * sizeof(service->recent[0]));
	service->recent[0].kind = kind;
	service->recent[0].key = copy;
	service->recent[0].last_used_ns = now_ns;
	service->recent_count++;
}

/* Build the activation cache from recent activity for an
 * empty query. Entries are resolved live: applications by
 * desktop id (skipped when gone/unavailable), files by index
 * lookup (skipped when no longer indexed). Same ownership
 * and failure semantics as cache_store(). */
static bool cache_store_recent(launcher_daemon_service *service)
{
	size_t count = 0;
	size_t i;

	cache_clear(service);
	for (i = 0; i < service->recent_count &&
		    count < SERVICE_MAX_RESULTS;
	     i++) {
		cached_result *entry = &service->cache[count];
		bool ok = false;

		memset(entry, 0, sizeof(*entry));
		if (service->recent[i].kind ==
		    LAUNCHER_RECENT_APPLICATION) {
			const launcher_application *record =
				launcher_applications_find(
					service->apps,
					service->recent[i].key);

			if (record != NULL && record->available &&
			    record->desktop_id != NULL &&
			    record->name != NULL) {
				entry->type = LAUNCHER_RESULT_APPLICATION;
				entry->candidate_id =
					hash_desktop_id(record->desktop_id);
				entry->title = launcher_strdup(record->name);
				entry->text =
					launcher_strdup(record->desktop_id);
				entry->subtitle = launcher_strdup(
					record->generic_name != NULL
						? record->generic_name
						: record->comment != NULL
							  ? record->comment
							  : "");
				ok = entry->title != NULL &&
				     entry->subtitle != NULL &&
				     entry->text != NULL;
				if (!ok) {
					service->cache_count = count;
					cache_clear(service);
					return false;
				}
			}
		} else {
			launcher_index_system_entry_info info;

			memset(&info, 0, sizeof(info));
			if (launcher_index_system_lookup(
				    service->index_system,
				    service->recent[i].key, &info)) {
				entry->type =
					info.kind == LAUNCHER_ENTRY_DIRECTORY
						? LAUNCHER_RESULT_DIRECTORY
						: LAUNCHER_RESULT_FILE;
				entry->candidate_id = info.id;
				entry->title =
					launcher_strdup(info.basename != NULL
								? info.basename
								: "");
				entry->subtitle = parent_path_of(info.path);
				entry->text = launcher_strdup(info.path);
				ok = entry->title != NULL &&
				     entry->subtitle != NULL &&
				     entry->text != NULL;
				launcher_index_system_entry_info_clear(&info);
				if (!ok) {
					service->cache_count = count;
					cache_clear(service);
					return false;
				}
			}
		}
		if (ok) {
			count++;
		}
	}
	service->cache_count = count;
	service->cache_generation = service->latest_client_generation;
	service->cache_valid = true;
	return true;
}

/* ---------------- catalogue synchronisation ----------------
 * A background thread turns DB changelog entries into a pending
 * delta (mirror/shadow state below); the serving thread applies
 * it to the engine between searches. The DB snapshot/changelog
 * work never runs on the serving thread again. Mirror invariant:
 * mirror == engine catalogue + pending delta (once stored). */

static void signal_catalogue_notify(launcher_daemon_service *service)
{
	if (service->notify_fd >= 0) {
		uint64_t word = 1;
		ssize_t ignored = write(service->notify_fd, &word, sizeof(word));

		(void)ignored;
	}
}

static void service_index_changed(void *context, uint64_t generation)
{
	launcher_daemon_service *service = context;

	(void)generation;
	pthread_mutex_lock(&service->sync_mutex);
	service->sync_wakeup = true;
	pthread_cond_broadcast(&service->sync_cond);
	pthread_mutex_unlock(&service->sync_mutex);
}

static void pending_arrays_free(uint64_t *removals,
				pending_upsert_entry *upserts,
				size_t upsert_count)
{
	size_t i;

	for (i = 0; i < upsert_count; i++) {
		free(upserts[i].text);
		if (upserts[i].title_owned) {
			free(upserts[i].title);
		}
		if (upserts[i].subtitle_owned) {
			free(upserts[i].subtitle);
		}
	}
	free(upserts);
	free(removals);
}

/* Free every queued pending delta (destroy after the sync
 * thread joined; the serving thread frees slots it applies). */
static void pending_delta_clear(launcher_daemon_service *service)
{
	size_t i;

	for (i = 0; i < service->pending_depth; i++) {
		size_t slot = (service->pending_head + i) %
			      SERVICE_PENDING_DEPTH;

		pending_arrays_free(service->pending_slots[slot].removals,
				    service->pending_slots[slot].upserts,
				    service->pending_slots[slot].upsert_count);
		service->pending_slots[slot].removals = NULL;
		service->pending_slots[slot].upserts = NULL;
	}
	service->pending_head = 0;
	service->pending_tail = 0;
	service->pending_depth = 0;
}

static bool mirror_find_id(const launcher_daemon_service *service,
			   uint64_t id, size_t *out_index)
{
	size_t i;

	for (i = 0; i < service->mirror_len; i++) {
		if (service->mirror[i].id == id) {
			*out_index = i;
			return true;
		}
	}
	return false;
}

static bool mirror_reserve(launcher_daemon_service *service, size_t extra)
{
	size_t needed = service->mirror_len + extra;
	size_t capacity;
	mirrored_entry *grown;

	if (needed <= service->mirror_cap) {
		return true;
	}
	capacity = service->mirror_cap != 0 ? service->mirror_cap : 16;
	while (capacity < needed) {
		capacity *= 2;
	}
	grown = realloc(service->mirror, capacity * sizeof(*grown));
	if (grown == NULL) {
		return false;
	}
	service->mirror = grown;
	service->mirror_cap = capacity;
	return true;
}

static void mirrored_array_free(mirrored_entry *entries, size_t count)
{
	size_t i;

	for (i = 0; i < count; i++) {
		free(entries[i].path);
	}
	free(entries);
}

static int compare_mirrored_path(const void *a, const void *b)
{
	return strcmp(((const mirrored_entry *)a)->path,
		      ((const mirrored_entry *)b)->path);
}

static const char *path_basename(const char *path)
{
	const char *slash = strrchr(path, '/');

	return slash != NULL ? slash + 1 : path;
}

static launcher_result_type result_type_for_kind(launcher_entry_kind kind)
{
	return kind == LAUNCHER_ENTRY_DIRECTORY
		       ? LAUNCHER_RESULT_DIRECTORY
		       : LAUNCHER_RESULT_FILE;
}

static bool append_u64(uint64_t **arr, size_t *len, size_t *cap, uint64_t v)
{
	if (*len == *cap) {
		size_t capacity = *cap != 0 ? *cap * 2 : 16;
		uint64_t *grown = realloc(*arr, capacity * sizeof(*grown));

		if (grown == NULL) {
			return false;
		}
		*arr = grown;
		*cap = capacity;
	}
	(*arr)[(*len)++] = v;
	return true;
}

/* Append an upsert; text/title/subtitle are copied (title may be
 * the basename pointer inside some other owned string). */
static bool append_pending_upsert(pending_upsert_entry **arr, size_t *len,
				  size_t *cap, uint64_t id,
				  launcher_result_type type,
				  const char *text, const char *title,
				  const char *subtitle)
{
	pending_upsert_entry *entry;

	if (*len == *cap) {
		size_t capacity = *cap != 0 ? *cap * 2 : 16;
		pending_upsert_entry *grown =
			realloc(*arr, capacity * sizeof(*grown));

		if (grown == NULL) {
			return false;
		}
		*arr = grown;
		*cap = capacity;
	}
	entry = &(*arr)[*len];
	memset(entry, 0, sizeof(*entry));
	entry->id = id;
	entry->type = type;
	entry->text = launcher_strdup(text);
	entry->title = launcher_strdup(title);
	entry->subtitle = launcher_strdup(subtitle);
	entry->title_owned = true;
	entry->subtitle_owned = true;
	if (entry->text == NULL || entry->title == NULL ||
	    entry->subtitle == NULL) {
		free(entry->text);
		free(entry->title);
		free(entry->subtitle);
		memset(entry, 0, sizeof(*entry));
		return false;
	}
	(*len)++;
	return true;
}

/* Append an upsert stealing an owned path allocation: title
 * (basename pointer) and subtitle alias the text allocation, so
 * no extra copies are made. Takes ownership only on success. */
static bool append_pending_upsert_stolen(pending_upsert_entry **arr,
					 size_t *len, size_t *cap, uint64_t id,
					 launcher_result_type type,
					 char *text)
{
	pending_upsert_entry *entry;

	if (*len == *cap) {
		size_t capacity = *cap != 0 ? *cap * 2 : 16;
		pending_upsert_entry *grown =
			realloc(*arr, capacity * sizeof(*grown));

		if (grown == NULL) {
			return false;
		}
		*arr = grown;
		*cap = capacity;
	}
	entry = &(*arr)[*len];
	memset(entry, 0, sizeof(*entry));
	entry->id = id;
	entry->type = type;
	entry->text = text;
	entry->title = (char *)path_basename(text);
	entry->subtitle = text;
	entry->title_owned = false;
	entry->subtitle_owned = false;
	(*len)++;
	return true;
}

/* ---------------- delta overlay (small batches) ---------------- */

typedef struct {
	uint64_t id;
	bool present;
	char *path; /* owned, NULL when absent */
	launcher_entry_kind kind;
} overlay_entry;

typedef struct {
	overlay_entry *items;
	size_t len;
	size_t cap;
} delta_overlay;

static overlay_entry *overlay_find(delta_overlay *overlay, uint64_t id)
{
	size_t i;

	for (i = 0; i < overlay->len; i++) {
		if (overlay->items[i].id == id) {
			return &overlay->items[i];
		}
	}
	return NULL;
}

/* Takes ownership of `path` (may be NULL) only on success. */
static bool overlay_put(delta_overlay *overlay, uint64_t id, bool present,
			char *path, launcher_entry_kind kind)
{
	overlay_entry *entry = overlay_find(overlay, id);

	if (entry != NULL) {
		free(entry->path);
		entry->path = path;
		entry->present = present;
		entry->kind = kind;
		return true;
	}
	if (overlay->len == overlay->cap) {
		size_t capacity = overlay->cap != 0 ? overlay->cap * 2 : 16;
		overlay_entry *grown =
			realloc(overlay->items, capacity * sizeof(*grown));

		if (grown == NULL) {
			return false;
		}
		overlay->items = grown;
		overlay->cap = capacity;
	}
	entry = &overlay->items[overlay->len++];
	entry->id = id;
	entry->present = present;
	entry->path = path;
	entry->kind = kind;
	return true;
}

static void overlay_free(delta_overlay *overlay)
{
	size_t i;

	for (i = 0; i < overlay->len; i++) {
		free(overlay->items[i].path);
	}
	free(overlay->items);
	memset(overlay, 0, sizeof(*overlay));
}

static void overlay_reset(delta_overlay *overlay)
{
	size_t i;

	for (i = 0; i < overlay->len; i++) {
		free(overlay->items[i].path);
		overlay->items[i].path = NULL;
	}
	overlay->len = 0;
}

/* Who owns `path` in the virtual (mirror + overlay) state? */
static bool virtual_owner(const launcher_daemon_service *service,
			  delta_overlay *overlay, const char *path,
			  uint64_t *out_id)
{
	size_t i;

	for (i = 0; i < overlay->len; i++) {
		if (overlay->items[i].present &&
		    strcmp(overlay->items[i].path, path) == 0) {
			*out_id = overlay->items[i].id;
			return true;
		}
	}
	for (i = 0; i < service->mirror_len; i++) {
		if (strcmp(service->mirror[i].path, path) == 0) {
			overlay_entry *entry =
				overlay_find(overlay, service->mirror[i].id);

			if (entry != NULL &&
			    (!entry->present ||
			     strcmp(entry->path, path) != 0)) {
				return false;
			}
			*out_id = service->mirror[i].id;
			return true;
		}
	}
	return false;
}

/* Commit the overlay to the mirror. No allocation after the
 * caller reserved mirror capacity; path ownership moves. */
static void overlay_commit(launcher_daemon_service *service,
			   delta_overlay *overlay)
{
	size_t i;

	for (i = 0; i < overlay->len; i++) {
		overlay_entry *entry = &overlay->items[i];
		size_t index;

		if (entry->present) {
			if (mirror_find_id(service, entry->id, &index)) {
				free(service->mirror[index].path);
				service->mirror[index].path = entry->path;
				service->mirror[index].kind = entry->kind;
			} else {
				mirrored_entry *slot =
					&service->mirror[service->mirror_len++];

				slot->id = entry->id;
				slot->path = entry->path;
				slot->kind = entry->kind;
			}
			entry->path = NULL;
		} else if (mirror_find_id(service, entry->id, &index)) {
			free(service->mirror[index].path);
			service->mirror_len--;
			if (index != service->mirror_len) {
				service->mirror[index] =
					service->mirror[service->mirror_len];
			}
		}
	}
}

static bool build_pending_from_overlay(
	const launcher_daemon_service *service, delta_overlay *overlay,
	uint64_t **out_removals, size_t *out_remove_count,
	pending_upsert_entry **out_upserts, size_t *out_upsert_count)
{
	uint64_t *removals = NULL;
	size_t remove_count = 0;
	size_t remove_cap = 0;
	pending_upsert_entry *upserts = NULL;
	size_t upsert_count = 0;
	size_t upsert_cap = 0;
	size_t i;
	bool ok = true;

	for (i = 0; i < overlay->len && ok; i++) {
		overlay_entry *entry = &overlay->items[i];

		if (entry->present) {
			ok = append_pending_upsert(
				&upserts, &upsert_count, &upsert_cap, entry->id,
				result_type_for_kind(entry->kind), entry->path,
				path_basename(entry->path), entry->path);
		} else {
			size_t index;

			if (mirror_find_id(service, entry->id, &index)) {
				ok = append_u64(&removals, &remove_count,
						&remove_cap, entry->id);
			}
		}
	}
	if (!ok) {
		pending_arrays_free(removals, upserts, upsert_count);
		return false;
	}
	*out_removals = removals;
	*out_remove_count = remove_count;
	*out_upserts = upserts;
	*out_upsert_count = upsert_count;
	return true;
}

/* Store a prepared delta (sync thread) into the pending ring.
 * Takes ownership of the arrays (or frees them when there is
 * nothing to apply). Blocks only if the ring is full (the sync
 * thread normally waits for a free slot before preparing). */
static void store_pending_delta(launcher_daemon_service *service,
				uint64_t *removals, size_t remove_count,
				pending_upsert_entry *upserts,
				size_t upsert_count, uint64_t rev)
{
	bool has_ops = remove_count > 0 || upsert_count > 0;

	service->last_rev = rev;
	pthread_mutex_lock(&service->sync_mutex);
	if (!has_ops) {
		if (rev > service->applied_rev) {
			service->applied_rev = rev;
		}
		pthread_mutex_unlock(&service->sync_mutex);
		pending_arrays_free(removals, upserts, upsert_count);
		return;
	}
	while (service->pending_depth >= SERVICE_PENDING_DEPTH &&
	       !service->sync_stopping) {
		pthread_cond_wait(&service->sync_cond, &service->sync_mutex);
	}
	if (service->sync_stopping) {
		pthread_mutex_unlock(&service->sync_mutex);
		pending_arrays_free(removals, upserts, upsert_count);
		return;
	}
	{
		size_t slot = service->pending_tail;

		service->pending_slots[slot].removals = removals;
		service->pending_slots[slot].remove_count = remove_count;
		service->pending_slots[slot].upserts = upserts;
		service->pending_slots[slot].upsert_count = upsert_count;
		service->pending_slots[slot].rev = rev;
		service->pending_tail =
			(slot + 1) % SERVICE_PENDING_DEPTH;
		service->pending_depth++;
	}
	pthread_mutex_unlock(&service->sync_mutex);
	signal_catalogue_notify(service);
}

/* ---------------- changelog collection ---------------- */

typedef struct {
	uint64_t seq;
	char *path; /* owned */
	int deleted;
} collected_change;

typedef struct {
	collected_change *items;
	size_t len;
	size_t cap;
	bool failed;
} change_capture;

static void capture_change(void *context,
			   const launcher_database_change *change)
{
	change_capture *capture = context;
	collected_change *slot;

	if (capture->failed) {
		return;
	}
	if (capture->len == capture->cap) {
		size_t capacity = capture->cap != 0 ? capture->cap * 2 : 32;
		collected_change *grown =
			realloc(capture->items, capacity * sizeof(*grown));

		if (grown == NULL) {
			capture->failed = true;
			return;
		}
		capture->items = grown;
		capture->cap = capacity;
	}
	slot = &capture->items[capture->len];
	slot->path = launcher_strdup(change->path != NULL ? change->path
							   : "");
	if (slot->path == NULL) {
		capture->failed = true;
		return;
	}
	slot->seq = change->seq;
	slot->deleted = change->deleted;
	capture->len++;
}

static void changes_free(change_capture *capture)
{
	size_t i;

	for (i = 0; i < capture->len; i++) {
		free(capture->items[i].path);
	}
	free(capture->items);
	memset(capture, 0, sizeof(*capture));
}

static bool prepare_small_delta(launcher_daemon_service *service,
				change_capture *changes)
{
	delta_overlay overlay;
	uint64_t *removals = NULL;
	size_t remove_count = 0;
	pending_upsert_entry *upserts = NULL;
	size_t upsert_count = 0;
	size_t max_seq = service->last_rev;
	size_t present_count = 0;
	size_t i;
	bool ok = true;

	memset(&overlay, 0, sizeof(overlay));
	for (i = 0; i < changes->len && ok; i++) {
		collected_change *change = &changes->items[i];

		max_seq = change->seq;
		if (change->deleted == 2) {
			size_t m;

			overlay_reset(&overlay);
			for (m = 0; m < service->mirror_len && ok; m++) {
				ok = overlay_put(&overlay,
						 service->mirror[m].id, false,
						 NULL, LAUNCHER_ENTRY_FILE);
			}
		} else if (change->deleted == 1) {
			uint64_t owner = 0;

			if (virtual_owner(service, &overlay, change->path,
					  &owner)) {
				ok = overlay_put(&overlay, owner, false, NULL,
						 LAUNCHER_ENTRY_FILE);
			}
		} else {
			launcher_index_system_entry_info info;
			char *path_copy;
			uint64_t other = 0;

			if (!launcher_index_system_lookup(service->index_system,
							  change->path,
							  &info)) {
				/* Row already gone again: treat as a
				 * delete of whoever owned the path. */
				if (virtual_owner(service, &overlay,
						  change->path, &other)) {
					ok = overlay_put(&overlay, other, false,
							 NULL, LAUNCHER_ENTRY_FILE);
				}
				continue;
			}
			if (virtual_owner(service, &overlay, change->path,
					  &other) &&
			    other != info.id) {
				ok = overlay_put(&overlay, other, false, NULL,
						 LAUNCHER_ENTRY_FILE);
			}
			path_copy = launcher_strdup(change->path);
			if (path_copy == NULL) {
				ok = false;
			} else {
				ok = overlay_put(&overlay, info.id, true,
						 path_copy, info.kind);
				if (!ok) {
					free(path_copy);
				}
			}
			launcher_index_system_entry_info_clear(&info);
		}
	}
	if (!ok) {
		overlay_free(&overlay);
		return false;
	}
	if (!build_pending_from_overlay(service, &overlay, &removals,
					&remove_count, &upserts,
					&upsert_count)) {
		overlay_free(&overlay);
		return false;
	}
	for (i = 0; i < overlay.len; i++) {
		if (overlay.items[i].present) {
			present_count++;
		}
	}
	if (!mirror_reserve(service, present_count)) {
		pending_arrays_free(removals, upserts, upsert_count);
		overlay_free(&overlay);
		return false;
	}
	overlay_commit(service, &overlay);
	overlay_free(&overlay);
	store_pending_delta(service, removals, remove_count, upserts,
			    upsert_count, max_seq);
	return true;
}

/* Large-batch fallback: merge the mirror against a fresh DB
 * snapshot (both path-sorted) on this background thread. */
static bool prepare_snapshot_delta(launcher_daemon_service *service)
{
	uint64_t rev_before = 0;
	launcher_array entries = {0};
	mirrored_entry *new_mirror = NULL;
	size_t new_len = 0;
	size_t new_cap = 0;
	uint64_t *removals = NULL;
	size_t remove_count = 0;
	size_t remove_cap = 0;
	pending_upsert_entry *upserts = NULL;
	size_t upsert_count = 0;
	size_t upsert_cap = 0;
	size_t i = 0;
	size_t j = 0;
	bool ok = true;

	if (!launcher_index_system_current_revision(service->index_system,
						    &rev_before)) {
		return false;
	}
	if (!launcher_index_system_snapshot(service->index_system,
					    &entries)) {
		return false;
	}
	if (service->mirror_len > 1) {
		qsort(service->mirror, service->mirror_len,
		      sizeof(*service->mirror), compare_mirrored_path);
	}
	while (ok && (i < service->mirror_len || j < entries.len)) {
		mirrored_entry *current =
			i < service->mirror_len ? &service->mirror[i] : NULL;
		launcher_index_entry *entry =
			j < entries.len
				? &((launcher_index_entry *)entries.data)[j]
				: NULL;
		int cmp = 0;

		if (current != NULL && entry != NULL) {
			cmp = strcmp(current->path, entry->path);
		} else if (current != NULL) {
			cmp = -1;
		} else {
			cmp = 1;
		}
		if (cmp == 0) {
			mirrored_entry *slot;

			if (new_len == new_cap) {
				size_t capacity = new_cap != 0 ? new_cap * 2
							       : 1024;
				mirrored_entry *grown = realloc(
					new_mirror, capacity * sizeof(*grown));

				if (grown == NULL) {
					ok = false;
					break;
				}
				new_mirror = grown;
				new_cap = capacity;
			}
			slot = &new_mirror[new_len];
			slot->id = entry->id;
			slot->path = launcher_strdup(entry->path);
			slot->kind = entry->kind;
			if (slot->path == NULL) {
				ok = false;
				break;
			}
			new_len++;
			if (current->id != entry->id) {
				ok = append_u64(&removals, &remove_count,
						&remove_cap, current->id);
				if (ok) {
					ok = append_pending_upsert_stolen(
						&upserts, &upsert_count,
						&upsert_cap, entry->id,
						result_type_for_kind(
							entry->kind),
						entry->path);
				}
				if (ok) {
					entry->path = NULL; /* stolen */
				}
			} else if (current->kind != entry->kind) {
				ok = append_pending_upsert_stolen(
					&upserts, &upsert_count, &upsert_cap,
					entry->id,
					result_type_for_kind(entry->kind),
					entry->path);
				if (ok) {
					entry->path = NULL; /* stolen */
				}
			}
			i++;
			j++;
		} else if (cmp < 0) {
			ok = append_u64(&removals, &remove_count, &remove_cap,
					current->id);
			i++;
		} else {
			mirrored_entry *slot;

			if (new_len == new_cap) {
				size_t capacity = new_cap != 0 ? new_cap * 2
							       : 1024;
				mirrored_entry *grown = realloc(
					new_mirror, capacity * sizeof(*grown));

				if (grown == NULL) {
					ok = false;
					break;
				}
				new_mirror = grown;
				new_cap = capacity;
			}
			slot = &new_mirror[new_len];
			slot->id = entry->id;
			slot->path = launcher_strdup(entry->path);
			slot->kind = entry->kind;
			if (slot->path == NULL) {
				ok = false;
				break;
			}
			new_len++;
			ok = append_pending_upsert_stolen(
				&upserts, &upsert_count, &upsert_cap, entry->id,
				result_type_for_kind(entry->kind),
				entry->path);
			if (ok) {
				entry->path = NULL; /* stolen */
			}
			j++;
		}
	}
	launcher_scan_results_free(&entries);
	if (!ok) {
		mirrored_array_free(new_mirror, new_len);
		pending_arrays_free(removals, upserts, upsert_count);
		return false;
	}
	mirrored_array_free(service->mirror, service->mirror_len);
	service->mirror = new_mirror;
	service->mirror_len = new_len;
	service->mirror_cap = new_cap;
	store_pending_delta(service, removals, remove_count, upserts,
			    upsert_count, rev_before);
	if (upsert_count > 4096) {
		/* Release transient snapshot/pending arenas back to
		 * the OS instead of retaining 100k-entry copies. */
		malloc_trim(0);
	}
	return true;
}

#define CATALOGUE_SNAPSHOT_THRESHOLD 1024

/* ---------------- progressive initial load ----------------
 * Pages the warm DB in path order on the sync thread. Each page
 * becomes a pending delta (the same handover as incremental
 * updates), so the serve thread applies it between searches and
 * re-runs the current query: results grow progressively while
 * the apps-only catalogue serves immediately. Rows changed by
 * the coordinator during paging arrive again via the changelog
 * (baseline rev taken before the coordinator starts), and any
 * paging failure falls back to the snapshot merge. */

typedef struct {
	mirrored_entry *items;
	size_t len;
	size_t cap;
	bool failed;
} page_capture;

static void capture_page(void *context, const launcher_file_record *record)
{
	page_capture *capture = context;
	mirrored_entry *slot;

	if (capture->failed || record->path == NULL) {
		capture->failed = true;
		return;
	}
	if (capture->len == capture->cap) {
		size_t capacity = capture->cap != 0 ? capture->cap * 2 : 1024;
		mirrored_entry *grown =
			realloc(capture->items, capacity * sizeof(*grown));

		if (grown == NULL) {
			capture->failed = true;
			return;
		}
		capture->items = grown;
		capture->cap = capacity;
	}
	slot = &capture->items[capture->len];
	slot->id = record->id;
	slot->path = launcher_strdup(record->path);
	slot->kind = record->kind;
	if (slot->path == NULL) {
		capture->failed = true;
		return;
	}
	capture->len++;
}

#define INITIAL_PAGE_SIZE 8192

static void initial_load_step(launcher_daemon_service *service)
{
	page_capture page;
	pending_upsert_entry *upserts = NULL;
	size_t upsert_count = 0;
	size_t upsert_cap = 0;
	char *cursor = NULL;
	size_t saved_mirror_len = 0;
	size_t i;
	bool ok = true;

	memset(&page, 0, sizeof(page));
	ok = launcher_index_system_list_after(service->index_system,
					      service->initial_cursor,
					      INITIAL_PAGE_SIZE, capture_page,
					      &page) &&
	     !page.failed;
	if (!ok) {
		mirrored_array_free(page.items, page.len);
		service->force_snapshot = true;
		service->initial_loading = false;
		free(service->initial_cursor);
		service->initial_cursor = NULL;
		signal_catalogue_notify(service);
		return;
	}
	if (page.len == 0) {
		mirrored_array_free(page.items, 0);
		service->initial_loading = false;
		atomic_store(&service->catalogue_initial_done, true);
		free(service->initial_cursor);
		service->initial_cursor = NULL;
		signal_catalogue_notify(service);
		pthread_mutex_lock(&service->sync_mutex);
		service->sync_wakeup = true;
		pthread_mutex_unlock(&service->sync_mutex);
		return;
	}
	cursor = launcher_strdup(page.items[page.len - 1].path);
	saved_mirror_len = service->mirror_len;
	if (cursor == NULL) {
		ok = false;
	}
	if (ok) {
		/* Preallocate the pending array so the steal loop
		 * below cannot fail after ownership moves. */
		upserts = calloc(page.len, sizeof(*upserts));
		if (upserts == NULL) {
			ok = false;
		} else {
			upsert_cap = page.len;
		}
	}
	if (ok) {
		ok = mirror_reserve(service, page.len);
	}
	if (ok) {
		for (i = 0; i < page.len; i++) {
			mirrored_entry *slot =
				&service->mirror[service->mirror_len];

			slot->id = page.items[i].id;
			slot->path = launcher_strdup(page.items[i].path);
			slot->kind = page.items[i].kind;
			if (slot->path == NULL) {
				ok = false;
				break;
			}
			service->mirror_len++;
		}
	}
	if (ok) {
		for (i = 0; i < page.len; i++) {
			ok = append_pending_upsert_stolen(
				&upserts, &upsert_count, &upsert_cap,
				page.items[i].id,
				result_type_for_kind(page.items[i].kind),
				page.items[i].path);
			if (!ok) {
				break;
			}
			page.items[i].path = NULL; /* stolen */
		}
	}
	if (!ok) {
		/* Roll the mirror back to the pre-page state so the
		 * mirror == engine + pending invariant survives for
		 * the snapshot-merge recovery. */
		while (service->mirror_len > saved_mirror_len) {
			service->mirror_len--;
			free(service->mirror[service->mirror_len].path);
		}
		pending_arrays_free(NULL, upserts, upsert_count);
		mirrored_array_free(page.items, page.len);
		free(cursor);
		service->force_snapshot = true;
		service->initial_loading = false;
		free(service->initial_cursor);
		service->initial_cursor = NULL;
		signal_catalogue_notify(service);
		return;
	}
	atomic_store(&service->catalogue_any_files, true);
	store_pending_delta(service, NULL, 0, upserts, upsert_count,
			    service->last_rev);
	mirrored_array_free(page.items, page.len);
	free(service->initial_cursor);
	service->initial_cursor = cursor;
}

/* Catalogue-state bookkeeping for delta preparation outcomes
 * (sync thread): a successful snapshot merge completes the
 * initial load; any preparation failure marks the catalogue
 * FAILED (never silently ready) until a later delta succeeds. */
static void catalogue_note_snapshot_result(launcher_daemon_service *service,
					   bool ok)
{
	if (ok) {
		atomic_store(&service->catalogue_initial_done, true);
		atomic_store(&service->catalogue_failed, false);
	} else {
		atomic_store(&service->catalogue_failed, true);
		signal_catalogue_notify(service);
	}
}

static void catalogue_note_delta_result(launcher_daemon_service *service,
					bool ok)
{
	if (ok) {
		atomic_store(&service->catalogue_failed, false);
	} else {
		atomic_store(&service->catalogue_failed, true);
		signal_catalogue_notify(service);
	}
}

static void prepare_catalogue_delta(launcher_daemon_service *service)
{
	uint64_t applied;
	uint64_t current = 0;
	change_capture changes;

	memset(&changes, 0, sizeof(changes));
	pthread_mutex_lock(&service->sync_mutex);
	applied = service->applied_rev;
	pthread_mutex_unlock(&service->sync_mutex);
	if (applied > 0) {
		(void)launcher_index_system_prune_changes(
			service->index_system, applied);
	}
	if (service->force_snapshot) {
		service->force_snapshot = false;
		catalogue_note_snapshot_result(service,
					       prepare_snapshot_delta(service));
		return;
	}
	if (!launcher_index_system_current_revision(service->index_system,
						    &current)) {
		return;
	}
	if (current == service->last_rev) {
		return;
	}
	if (current - service->last_rev > CATALOGUE_SNAPSHOT_THRESHOLD) {
		/* Large delta: skip collecting (and strdup'ing) every
		 * changelog path just to discard it for the merge. */
		catalogue_note_snapshot_result(service,
					       prepare_snapshot_delta(service));
		return;
	}
	if (!launcher_index_system_changes_since(service->index_system,
						 service->last_rev,
						 capture_change, &changes) ||
	    changes.failed) {
		changes_free(&changes);
		return;
	}
	if (changes.len == 0) {
		service->last_rev = current;
		pthread_mutex_lock(&service->sync_mutex);
		service->applied_rev = current;
		pthread_mutex_unlock(&service->sync_mutex);
		atomic_store(&service->catalogue_failed, false);
		changes_free(&changes);
		return;
	}
	if (changes.len > CATALOGUE_SNAPSHOT_THRESHOLD) {
		changes_free(&changes);
		catalogue_note_snapshot_result(service,
					       prepare_snapshot_delta(service));
		return;
	}
	catalogue_note_delta_result(service,
				    prepare_small_delta(service, &changes));
	changes_free(&changes);
}

static void *catalogue_thread_main(void *arg)
{
	launcher_daemon_service *service = arg;

	pthread_mutex_lock(&service->sync_mutex);
	for (;;) {
		if (service->sync_stopping) {
			break;
		}
		if (service->pending_depth >= SERVICE_PENDING_DEPTH) {
			pthread_cond_wait(&service->sync_cond,
					  &service->sync_mutex);
			continue;
		}
		if (!service->sync_wakeup && !service->initial_loading) {
			struct timespec deadline;
			int rc;

			clock_gettime(CLOCK_REALTIME, &deadline);
			deadline.tv_nsec += 100000000L; /* 100 ms retry */
			if (deadline.tv_nsec >= 1000000000L) {
				deadline.tv_sec++;
				deadline.tv_nsec -= 1000000000L;
			}
			rc = pthread_cond_timedwait(&service->sync_cond,
						    &service->sync_mutex,
						    &deadline);
			if (rc == ETIMEDOUT) {
				/* fall through: cheap rev check below */
			} else if (!service->sync_wakeup &&
				   !service->sync_stopping) {
				continue;
			}
		}
		if (service->sync_stopping) {
			break;
		}
		service->sync_wakeup = false;
		pthread_mutex_unlock(&service->sync_mutex);
		if (service->initial_loading) {
			initial_load_step(service);
		} else {
			prepare_catalogue_delta(service);
		}
		/* Start the index coordinator only after the initial
		 * paging pass: its reconcile scan/list would otherwise
		 * contend for CPU and the DB mutex throughout loading.
		 * Changes during the window are caught by the
		 * coordinator's reconcile merge when it starts. */
		if (!service->initial_loading && !service->index_started) {
			service->index_started = true;
			if (!launcher_index_system_start(
				    service->index_system)) {
				LAUNCHER_LOG_ERROR("daemon: index start "
						   "failed");
			}
		}
		pthread_mutex_lock(&service->sync_mutex);
	}
	pthread_mutex_unlock(&service->sync_mutex);
	return NULL;
}

static void sync_thread_stop(launcher_daemon_service *service)
{
	if (!service->sync_started) {
		return;
	}
	pthread_mutex_lock(&service->sync_mutex);
	service->sync_stopping = true;
	pthread_cond_broadcast(&service->sync_cond);
	pthread_mutex_unlock(&service->sync_mutex);
	pthread_join(service->sync_thread, NULL);
	service->sync_started = false;
}

/* ---------------- lifecycle ---------------- */

launcher_daemon_service *launcher_daemon_service_create(
	const launcher_daemon_service_config *config)
{
	launcher_daemon_service_config empty;
	launcher_daemon_service *service;
	launcher_index_system_config index_config;
	launcher_applications_config app_config;
	const char *home_root;

	if (config == NULL) {
		memset(&empty, 0, sizeof(empty));
		config = &empty;
	}
	service = calloc(1, sizeof(*service));
	if (service == NULL) {
		return NULL;
	}
	service->notify_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
	atomic_init(&service->initial_loading, false);
	atomic_init(&service->force_snapshot, false);
	atomic_init(&service->catalogue_initial_done, false);
	atomic_init(&service->catalogue_failed, false);
	atomic_init(&service->catalogue_any_files, false);
	atomic_init(&service->catalogue_state,
		    (uint32_t)LAUNCHER_CATALOGUE_INITIALIZING);
	if (pthread_mutex_init(&service->sync_mutex, NULL) != 0) {
		free(service);
		return NULL;
	}
	service->sync_mutex_ready = true;
	if (pthread_cond_init(&service->sync_cond, NULL) != 0) {
		launcher_daemon_service_destroy(service);
		return NULL;
	}
	service->sync_cond_ready = true;
	service->session_active = true; /* direct-API legacy; the IPC
					       server resets per client */
	/* Spawned applications/files are not waited for; reaping them
	 * here prevents zombies for the daemon's whole lifetime. */
	signal(SIGCHLD, SIG_IGN);

	service->db_path = config->db_path != NULL
				   ? launcher_strdup(config->db_path)
				   : default_db_path();
	if (service->db_path == NULL) {
		LAUNCHER_LOG_ERROR("daemon: cannot determine database path");
		goto fail;
	}
	/* Recent-activity store next to the index DB by default.
	 * Best-effort: no parent/store means no recents, never a
	 * startup failure (the index DB above is the fatal one). */
	if (config->recent_db_path != NULL) {
		service->recent_db_path =
			launcher_strdup(config->recent_db_path);
	} else {
		size_t len = strlen(service->db_path) + strlen(".recent") + 1;

		service->recent_db_path = malloc(len);
		if (service->recent_db_path != NULL) {
			snprintf(service->recent_db_path, len, "%s.recent",
				 service->db_path);
		}
	}
	if (service->recent_db_path == NULL ||
	    !ensure_parent_dir(service->recent_db_path)) {
		LAUNCHER_LOG_ERROR("daemon: recent activity unavailable "
				   "(path); continuing without history");
		free(service->recent_db_path);
		service->recent_db_path = NULL;
	} else {
		service->recent_history = launcher_recent_history_open(
			service->recent_db_path);
		if (service->recent_history == NULL) {
			LAUNCHER_LOG_ERROR("daemon: recent activity "
					   "unavailable (open %s); "
					   "continuing without history",
					   service->recent_db_path);
		} else {
			recent_mru_load(service);
		}
	}
	if (!ensure_parent_dir(service->db_path)) {
		LAUNCHER_LOG_ERROR("daemon: cannot create database directory "
				   "for %s",
				   service->db_path);
		goto fail;
	}
	if (config->root_count > 0) {
		service->roots = dup_string_list(config->roots,
						 config->root_count,
						 &service->root_count);
		if (service->roots == NULL) {
			goto fail;
		}
	} else {
		home_root = getenv("HOME");
		if (home_root == NULL || home_root[0] == '\0') {
			home_root = ".";
		}
		{
			const char *single[] = {home_root};

			service->roots = dup_string_list(single, 1,
							 &service->root_count);
			if (service->roots == NULL) {
				goto fail;
			}
		}
	}
	if (config->application_dir_count > 0) {
		service->application_dirs = dup_string_list(
			config->application_dirs, config->application_dir_count,
			&service->application_dir_count);
		if (service->application_dirs == NULL) {
			goto fail;
		}
	}
	memset(&index_config, 0, sizeof(index_config));
	index_config.db_path = service->db_path;
	index_config.scan = launcher_scan_config_default();
	index_config.scan.roots = (const char **)service->roots;
	index_config.scan.root_count = service->root_count;
	index_config.refresh_on_start = true;
	index_config.change_callback = service_index_changed;
	index_config.change_context = service;

	service->index_system =
		launcher_index_system_create(&index_config);
	if (service->index_system == NULL ||
	    !launcher_index_system_init(service->index_system)) {
		LAUNCHER_LOG_ERROR("daemon: index initialisation failed (%s)",
				   service->db_path);
		goto fail;
	}
	service->catalogue_warm_db = launcher_index_system_indexed_entries(
					     service->index_system) > 0;

	memset(&app_config, 0, sizeof(app_config));
	if (service->application_dir_count > 0) {
		app_config.application_dirs =
			(const char *const *)service->application_dirs;
		app_config.application_dir_count =
			service->application_dir_count;
	}
	service->apps = launcher_applications_create(&app_config);
	if (service->apps == NULL ||
	    !launcher_applications_discover(service->apps, NULL)) {
		LAUNCHER_LOG_ERROR("daemon: application discovery failed");
		goto fail;
	}

	service->engine = launcher_search_create(SERVICE_MAX_RESULTS);
	service->results =
		calloc(SERVICE_MAX_RESULTS, sizeof(launcher_result));
	if (service->engine == NULL || service->results == NULL ||
	    !launcher_search_set_calculator_enabled(service->engine, true) ||
	    !launcher_search_set_web_fallback_enabled(service->engine,
						      true) ||
	    !launcher_search_set_dictionary_enabled(service->engine, true) ||
	    !launcher_search_start(service->engine)) {
		LAUNCHER_LOG_ERROR("daemon: search engine start failed");
		goto fail;
	}
	/* Apps are searchable immediately; the file catalogue streams
	 * in progressively on the sync thread (see initial_load_step),
	 * so create returns without waiting for a full snapshot. The
	 * changelog baseline is taken before the coordinator starts,
	 * so every later DB change is replayed as a delta. */
	launcher_applications_register_into_engine(service->apps,
						  service->engine);
	{
		uint64_t rev_before = 0;

		if (launcher_index_system_current_revision(
			    service->index_system, &rev_before)) {
			service->last_rev = rev_before;
			service->applied_rev = rev_before;
			(void)launcher_index_system_prune_changes(
				service->index_system, rev_before);
		}
	}
	service->loaded_generation =
		launcher_index_system_snapshot_generation(
			service->index_system);
	service->has_loaded_generation = true;
	service->initial_loading = true;
	service->sync_started =
		pthread_create(&service->sync_thread, NULL,
			       catalogue_thread_main, service) == 0;
	if (!service->sync_started) {
		LAUNCHER_LOG_ERROR("daemon: catalogue thread start failed");
		goto fail;
	}
	LAUNCHER_LOG_INFO("daemon: ready (db=%s, applications=%zu, "
			  "candidates=%zu)",
			  service->db_path, launcher_applications_count(service->apps),
			  launcher_search_candidate_count(service->engine));
	return service;

fail:
	launcher_daemon_service_destroy(service);
	return NULL;
}

void launcher_daemon_service_destroy(launcher_daemon_service *service)
{
	if (service == NULL) {
		return;
	}
	sync_thread_stop(service);
	launcher_index_system_stop(service->index_system);
	launcher_search_destroy(service->engine);
	launcher_applications_destroy(service->apps);
	launcher_index_system_destroy(service->index_system);
	pending_delta_clear(service);
	free(service->initial_cursor);
	mirrored_array_free(service->mirror, service->mirror_len);
	cache_clear(service);
	recent_mru_clear(service);
	launcher_recent_history_close(service->recent_history);
	service->recent_history = NULL;
	free(service->recent_db_path);
	service->recent_db_path = NULL;
	free(service->current_query);
	free(service->results);
	free(service->db_path);
	free_string_list(service->roots, service->root_count);
	free_string_list(service->application_dirs,
			 service->application_dir_count);
	if (service->notify_fd >= 0) {
		close(service->notify_fd);
	}
	if (service->sync_cond_ready) {
		pthread_cond_destroy(&service->sync_cond);
	}
	if (service->sync_mutex_ready) {
		pthread_mutex_destroy(&service->sync_mutex);
	}
	free(service);
}

int launcher_daemon_service_results_notification_fd(
	const launcher_daemon_service *service)
{
	return service != NULL
		       ? launcher_search_notification_fd(service->engine)
		       : -1;
}

int launcher_daemon_service_catalogue_notification_fd(
	const launcher_daemon_service *service)
{
	return service != NULL ? service->notify_fd : -1;
}

/* ---------------- client sessions ---------------- */

static void session_reset(launcher_daemon_service *service)
{
	cache_clear(service);
	free(service->current_query);
	service->current_query = NULL;
	service->has_current_query = false;
	service->latest_client_generation = 0;
	service->latest_engine_generation = 0;
	service->sent_engine_generation = 0;
	service->sent_recent_generation = 0;
	service->has_sent_recent = false;
	service->notified_catalogue_state =
		LAUNCHER_CATALOGUE_NOT_INITIALIZED;
	service->has_notified_catalogue_state = false;
}

void launcher_daemon_service_begin_session(launcher_daemon_service *service)
{
	if (service == NULL) {
		return;
	}
	session_reset(service);
	service->session_active = true;
}

void launcher_daemon_service_end_session(launcher_daemon_service *service)
{
	if (service == NULL) {
		return;
	}
	session_reset(service);
	service->session_active = false;
}

/* ---------------- query / results ---------------- */

bool launcher_daemon_service_query(launcher_daemon_service *service,
				   uint64_t client_generation,
				   const char *text)
{
	uint64_t engine_generation;
	char *copy;

	if (service == NULL || text == NULL || !service->session_active ||
	    strlen(text) > LAUNCHER_IPC_MAX_QUERY) {
		return false;
	}
	copy = launcher_strdup(text);
	if (copy == NULL) {
		return false;
	}
	if (text[0] == '\0') {
		/* Empty query: recent activity is served from
		 * memory in poll_results(); the engine (which
		 * publishes an empty list for "") is bypassed so
		 * opening/clearing costs no worker wakeup. */
		free(service->current_query);
		service->current_query = copy;
		service->has_current_query = true;
		service->latest_client_generation = client_generation;
		service->latest_engine_generation = 0;
		service->has_sent_recent = false;
		return true;
	}
	engine_generation = launcher_search_submit(service->engine, text);
	if (engine_generation == 0) {
		free(copy);
		return false;
	}
	free(service->current_query);
	service->current_query = copy;
	service->has_current_query = true;
	service->latest_client_generation = client_generation;
	service->latest_engine_generation = engine_generation;
	service->has_sent_recent = false;
	return true;
}

/* Derive the current catalogue completeness state (see
 * launcher_catalogue_state in ipc.h) and refresh the cached
 * atomic copy. Cheap: one brief sync_mutex lock for the pending
 * depth/applied revision plus atomic flag loads; called only on
 * the serving/status paths, never per candidate. */
static uint32_t service_derive_catalogue_state(
	launcher_daemon_service *service, uint64_t *out_revision,
	uint32_t *out_pending)
{
	uint32_t pending;
	uint64_t revision;
	uint32_t state;

	pthread_mutex_lock(&service->sync_mutex);
	pending = (uint32_t)service->pending_depth;
	revision = service->applied_rev;
	pthread_mutex_unlock(&service->sync_mutex);
	if (atomic_load(&service->catalogue_failed)) {
		state = LAUNCHER_CATALOGUE_FAILED;
	} else if (!atomic_load(&service->catalogue_initial_done)) {
		state = atomic_load(&service->catalogue_any_files)
				? LAUNCHER_CATALOGUE_PARTIAL
				: LAUNCHER_CATALOGUE_INITIALIZING;
	} else if (pending > 0 || atomic_load(&service->force_snapshot)) {
		state = atomic_load(&service->catalogue_any_files)
				? LAUNCHER_CATALOGUE_PARTIAL
				: LAUNCHER_CATALOGUE_INITIALIZING;
	} else if (!service->catalogue_warm_db) {
		/* Fresh DB: paging an empty DB proves nothing; ready
		 * only when the first coordinator scan completes
		 * (WATCHING) with nothing pending. */
		launcher_index_system_state index_state =
			launcher_index_system_get_state(service->index_system);

		if (index_state == LAUNCHER_INDEX_SYSTEM_ERROR) {
			state = LAUNCHER_CATALOGUE_FAILED;
		} else if (index_state == LAUNCHER_INDEX_SYSTEM_WATCHING) {
			state = LAUNCHER_CATALOGUE_READY;
		} else {
			state = atomic_load(&service->catalogue_any_files)
					? LAUNCHER_CATALOGUE_PARTIAL
					: LAUNCHER_CATALOGUE_INITIALIZING;
		}
	} else {
		state = LAUNCHER_CATALOGUE_READY;
	}
	atomic_store(&service->catalogue_state, state);
	if (out_revision != NULL) {
		*out_revision = revision;
	}
	if (out_pending != NULL) {
		*out_pending = pending;
	}
	return state;
}

uint32_t launcher_daemon_service_catalogue_state(
	const launcher_daemon_service *service)
{
	return service != NULL ? atomic_load(&service->catalogue_state)
			       : (uint32_t)LAUNCHER_CATALOGUE_NOT_INITIALIZED;
}

/* Apply a prepared catalogue delta between searches. The
 * expensive preparation already happened on the sync thread;
 * this only hands small borrowed-string specs to the engine
 * (which copies them) and re-runs the current query once after
 * draining the queue. While the engine is scanning, the head
 * delta is retained and retried on the next wakeup (the engine's
 * publish eventfd wakes the serve loop). */
static void apply_pending_delta(launcher_daemon_service *service)
{
	bool applied_any = false;

	for (;;) {
		uint64_t *removals;
		size_t remove_count;
		pending_upsert_entry *upserts;
		size_t upsert_count;
		uint64_t rev;
		launcher_candidate *specs = NULL;
		bool ok;
		size_t i;

		pthread_mutex_lock(&service->sync_mutex);
		if (service->pending_depth == 0) {
			pthread_mutex_unlock(&service->sync_mutex);
			break;
		}
		{
			size_t slot = service->pending_head;

			removals = service->pending_slots[slot].removals;
			remove_count =
				service->pending_slots[slot].remove_count;
			upserts = service->pending_slots[slot].upserts;
			upsert_count =
				service->pending_slots[slot].upsert_count;
			rev = service->pending_slots[slot].rev;
		}
		pthread_mutex_unlock(&service->sync_mutex);

		if (upsert_count > 0) {
			specs = calloc(upsert_count, sizeof(*specs));
			if (specs == NULL) {
				break; /* retried on the next wakeup */
			}
			for (i = 0; i < upsert_count; i++) {
				specs[i].id = upserts[i].id;
				specs[i].text = upserts[i].text;
				specs[i].title = upserts[i].title;
				specs[i].subtitle = upserts[i].subtitle;
				specs[i].type = upserts[i].type;
			}
		}
		ok = launcher_search_apply_catalogue_delta(
			service->engine, removals, remove_count, specs,
			upsert_count);
		free(specs);
		if (!ok) {
			break; /* engine busy: head delta retained */
		}
		pending_arrays_free(removals, upserts, upsert_count);
		if (upsert_count > 0) {
			atomic_store(&service->catalogue_any_files, true);
		}
		if (upsert_count > 4096) {
			malloc_trim(0);
		}
		pthread_mutex_lock(&service->sync_mutex);
		service->pending_head =
			(service->pending_head + 1) % SERVICE_PENDING_DEPTH;
		service->pending_depth--;
		if (rev > service->applied_rev) {
			service->applied_rev = rev;
		}
		pthread_cond_broadcast(&service->sync_cond);
		pthread_mutex_unlock(&service->sync_mutex);
		applied_any = true;
	}
	if (applied_any && service->has_current_query &&
	    service->current_query[0] != '\0') {
		uint64_t fresh = launcher_search_submit(
			service->engine, service->current_query);

		if (fresh != 0) {
			service->latest_engine_generation = fresh;
			service->sent_engine_generation = 0;
		}
	}
}

int launcher_daemon_service_poll_results(launcher_daemon_service *service,
					 launcher_ipc_writer *out_body,
					 uint64_t *out_client_generation)
{
	uint64_t engine_generation = 0;
	size_t count = 0;

	if (service == NULL || out_body == NULL ||
	    out_client_generation == NULL) {
		return -1;
	}
	/* Catalogue delta first (cheap when none is pending: one
	 * flag check). No index-status measurement of any kind on
	 * this path — expired status work is STATUS-only. */
	(void)apply_pending_delta(service);
	{
		/* Completeness transition (e.g. paging finished with
		 * no further delta to apply): re-run the current
		 * query once so the client receives results carrying
		 * the new state instead of stale partial ones. The
		 * client generation is unchanged, so generation
		 * safety is preserved. */
		uint32_t state = service_derive_catalogue_state(service, NULL,
								NULL);

		if (service->session_active && service->has_current_query &&
		    service->current_query[0] != '\0' &&
		    service->sent_engine_generation != 0 &&
		    service->has_notified_catalogue_state &&
		    state != service->notified_catalogue_state) {
			uint64_t fresh = launcher_search_submit(
				service->engine, service->current_query);

			if (fresh != 0) {
				service->latest_engine_generation = fresh;
				service->sent_engine_generation = 0;
			}
		}
	}
	if (!service->session_active || !service->has_current_query) {
		return 0; /* nothing deliverable to this session */
	}
	if (service->current_query[0] == '\0') {
		/* Recent activity: same RESULTS shape and cache
		 * semantics as the engine path, built from the
		 * in-memory MRU. Resent only for a new client
		 * generation or a catalogue-state transition
		 * (mirrors the engine resend rules above). */
		uint64_t revision = 0;
		uint32_t pending = 0;
		uint32_t state = service_derive_catalogue_state(
			service, &revision, &pending);

		(void)pending;
		if (service->has_sent_recent &&
		    service->sent_recent_generation ==
			    service->latest_client_generation &&
		    service->has_notified_catalogue_state &&
		    state == service->notified_catalogue_state) {
			return 0;
		}
		if (!cache_store_recent(service)) {
			return -1;
		}
		if (!encode_cached_results(
			    service, out_body, state, revision,
			    (uint32_t)launcher_search_candidate_count(
				    service->engine))) {
			return -1;
		}
		service->notified_catalogue_state = state;
		service->has_notified_catalogue_state = true;
		service->sent_recent_generation =
			service->latest_client_generation;
		service->has_sent_recent = true;
		*out_client_generation = service->latest_client_generation;
		return 1;
	}
	if (!launcher_search_try_results(service->engine, service->results,
					 SERVICE_MAX_RESULTS,
					 &engine_generation, &count)) {
		return 0;
	}
	if (engine_generation != service->latest_engine_generation ||
	    engine_generation == service->sent_engine_generation) {
		return 0; /* superseded, or already sent */
	}
	if (!cache_store(service, service->results, count)) {
		return -1;
	}
	{
		uint64_t revision = 0;
		uint32_t pending = 0;
		uint32_t state = service_derive_catalogue_state(
			service, &revision, &pending);

		(void)pending;
		if (!encode_cached_results(
			    service, out_body, state, revision,
			    (uint32_t)launcher_search_candidate_count(
				    service->engine))) {
			return -1;
		}
		service->notified_catalogue_state = state;
		service->has_notified_catalogue_state = true;
	}
	service->sent_engine_generation = engine_generation;
	*out_client_generation = service->latest_client_generation;
	return 1;
}

/* ---------------- activation ---------------- */

static int activate_error(char **out_message, uint32_t code,
			  const char *message, uint32_t *out_error)
{
	*out_error = code;
	*out_message = launcher_strdup(message);
	return 0;
}

static const launcher_application *find_application_by_candidate_id(
	launcher_daemon_service *service, uint64_t candidate_id)
{
	size_t i;

	for (i = 0; i < launcher_applications_count(service->apps); i++) {
		const launcher_application *record =
			launcher_applications_get(service->apps, i);

		if (record != NULL && record->desktop_id != NULL &&
		    hash_desktop_id(record->desktop_id) == candidate_id) {
			return record;
		}
	}
	return NULL;
}

static bool window_id_seen(const niri_window_info *windows, size_t count,
			   uint64_t id)
{
	size_t i;

	for (i = 0; i < count; i++) {
		if (windows[i].id == id) {
			return true;
		}
	}
	return false;
}

/* Find the spawned app's window in a snapshot: spawned pid
 * first, then app_id among windows not in the before-snapshot. */
static bool match_new_window(const niri_window_info *windows, size_t count,
			     const niri_window_info *before,
			     size_t before_count, pid_t app_pid,
			     const char *expected_app_id,
			     niri_window_info *out_match)
{
	size_t i;

	if (app_pid > 0) {
		for (i = 0; i < count; i++) {
			if (windows[i].pid == (uint64_t)app_pid) {
				*out_match = windows[i];
				return true;
			}
		}
	}
	for (i = 0; i < count; i++) {
		if (strcmp(windows[i].app_id, expected_app_id) == 0 &&
		    !window_id_seen(before, before_count, windows[i].id)) {
			*out_match = windows[i];
			return true;
		}
	}
	return false;
}

/* Alternate activation for an application: launch it, poll for
 * its window, move that window to the workspace below the spawn
 * workspace, and focus there. Focusing the workspace below
 * before launching proved racy in practice (verified live with
 * PPSSPP on niri 26.04): slow-starting apps map 1-2 s after
 * spawn, by when the UI has closed on ACK and keyboard focus
 * has fallen back to the original workspace, so the window
 * lands where the user started; SDL window recreation during
 * startup can also skip the focused workspace entirely. Moving
 * the mapped window is deterministic regardless of map timing.
 * The window is matched by spawned pid first, then by app_id
 * (desktop id without the ".desktop" suffix) among windows not
 * present before the spawn. The window is moved at first
 * sight; afterwards the view is verified/corrected for a few
 * polls (explicit focus-workspace by the window's workspace
 * index whenever they differ), which absorbs startup window
 * recreation in apps like PPSSPP without delaying the common
 * case. move-window-to-workspace-down creates the workspace
 * below when the spawn workspace is the last one. The view is
 * never put right with a blind focus-workspace-down, because
 * the move already switches the focused workspace in niri and
 * a further step down overshoots by one (verified live).
 * Appearance polling is bounded at 8 s; a windowless or slower
 * app errors here (the UI stays open; the app may still appear
 * on the spawn workspace afterwards). */
static int activate_application_secondary(launcher_daemon_service *service,
					  cached_result *entry,
					  char **out_payload,
					  uint32_t *out_error,
					  char **out_message)
{
	const launcher_application *record =
		find_application_by_candidate_id(service, entry->candidate_id);
	niri_window_info before[128];
	niri_window_info now[128];
	size_t before_count = 0;
	size_t now_count = 0;
	char expected_app_id[128];
	char id_arg[32];
	pid_t app_pid = 0;
	uint64_t window_id = 0;
	launcher_time_point started;

	if (record == NULL) {
		return activate_error(out_message, LAUNCHER_IPC_ERR_NOT_FOUND,
				      "application not found", out_error);
	}
	if (!record->available) {
		return activate_error(out_message, LAUNCHER_IPC_ERR_LAUNCH,
				      "failed to launch application",
				      out_error);
	}
	{
		size_t len = strlen(record->desktop_id);

		if (len > 8 &&
		    strcmp(record->desktop_id + len - 8, ".desktop") == 0) {
			len -= 8;
		}
		if (len >= sizeof(expected_app_id)) {
			len = sizeof(expected_app_id) - 1;
		}
		memcpy(expected_app_id, record->desktop_id, len);
		expected_app_id[len] = '\0';
	}
	if (!niri_list_windows(before, 128, &before_count)) {
		return activate_error(out_message, LAUNCHER_IPC_ERR_LAUNCH,
				      "failed to reach niri for a new "
				      "workspace",
				      out_error);
	}
	if (!launcher_application_launch_with_pid(record, NULL, NULL,
						  &app_pid)) {
		return activate_error(out_message, LAUNCHER_IPC_ERR_LAUNCH,
				      "failed to launch application",
				      out_error);
	}
	started = launcher_time_now();
	while (window_id == 0) {
		niri_window_info match;

		if (niri_list_windows(now, 128, &now_count) &&
		    match_new_window(now, now_count, before, before_count,
				     app_pid, expected_app_id, &match)) {
			window_id = match.id;
			break;
		}
		if (launcher_time_elapsed_ns(started,
					     launcher_time_now()) /
			    INT64_C(1000000) >
		    8000) {
			break;
		}
		{
			struct timespec pause = {0, 100 * 1000 * 1000};

			nanosleep(&pause, NULL);
		}
	}
	if (window_id == 0) {
		return activate_error(out_message, LAUNCHER_IPC_ERR_LAUNCH,
				      "application window did not appear "
				      "in time",
				      out_error);
	}
	snprintf(id_arg, sizeof(id_arg), "%llu",
		 (unsigned long long)window_id);
	{
		char *const focus_argv[] = {(char *)"niri",
					    (char *)"msg",
					    (char *)"action",
					    (char *)"focus-window",
					    (char *)"--id", id_arg, NULL};
		char *const move_argv[] = {
			(char *)"niri", (char *)"msg", (char *)"action",
			(char *)"move-window-to-workspace-down", NULL};

		if (!niri_action_ok(focus_argv) ||
		    !niri_action_ok(move_argv)) {
			return activate_error(out_message,
					      LAUNCHER_IPC_ERR_LAUNCH,
					      "failed to move application "
					      "to a new workspace",
					      out_error);
		}
	}
	/* Verify/correct the view for a few polls: the window's
	 * workspace must be the focused one, three polls in a
	 * row. Whenever they differ, focus the window's own
	 * workspace by explicit index (never a blind
	 * focus-workspace-down: the move already switches the
	 * focused workspace in niri, so a further step down
	 * overshoots by one — verified live: window on W2, view
	 * on W3). Absence of the window (mid-recreation in apps
	 * like PPSSPP) just keeps polling. The common case exits
	 * after ~3 polls (~0.3 s) with no correction needed. */
	{
		launcher_time_point place_started = launcher_time_now();
		bool placed = false;
		int ok_streak = 0;

		while (!placed) {
			niri_window_info current;
			niri_workspace_info workspaces[64];
			size_t workspace_count = 0;
			size_t i;
			bool have_current =
				niri_list_windows(now, 128, &now_count) &&
				match_new_window(now, now_count, before,
						 before_count, app_pid,
						 expected_app_id, &current);

			if (have_current &&
			    niri_list_workspaces(workspaces, 64,
						 &workspace_count)) {
				uint64_t focused_id = 0;
				uint64_t target_idx = 0;
				bool have_target = false;

				for (i = 0; i < workspace_count; i++) {
					if (workspaces[i].is_focused) {
						focused_id = workspaces[i].id;
					}
					if (workspaces[i].id ==
					    current.workspace_id) {
						target_idx = workspaces[i].idx;
						have_target = true;
					}
				}
				if (have_target &&
				    focused_id == current.workspace_id) {
					ok_streak++;
					if (ok_streak >= 3) {
						placed = true;
					}
				} else if (have_target) {
					char idx_arg[32];
					char *const focus_ws_argv[] = {
						(char *)"niri",
						(char *)"msg",
						(char *)"action",
						(char *)"focus-workspace",
						idx_arg, NULL};

					ok_streak = 0;
					snprintf(idx_arg, sizeof(idx_arg),
						 "%llu",
						 (unsigned long long)target_idx);
					if (!niri_action_ok(focus_ws_argv)) {
						break;
					}
				} else {
					ok_streak = 0;
				}
			} else {
				ok_streak = 0;
			}
			if (placed) {
				break;
			}
			if (launcher_time_elapsed_ns(place_started,
						     launcher_time_now()) /
				    INT64_C(1000000) >
			    4000) {
				break;
			}
			{
				struct timespec pause = {0, 100 * 1000 * 1000};

				nanosleep(&pause, NULL);
			}
		}
		if (!placed) {
			return activate_error(out_message,
					      LAUNCHER_IPC_ERR_LAUNCH,
					      "failed to move application "
					      "to a new workspace",
					      out_error);
		}
	}
	/* Launched and placed: a successful activation. */
	service_recent_record(service, LAUNCHER_RECENT_APPLICATION,
			      record->desktop_id);
	*out_payload = launcher_strdup(record->desktop_id);
	return *out_payload != NULL ? 1 : -1;
}

int launcher_daemon_service_activate(launcher_daemon_service *service,
				     uint64_t client_generation,
				     launcher_result_type type,
				     uint32_t index, uint64_t candidate_id,
				     const char *payload,
				     launcher_activation_action action,
				     launcher_result_type *out_type,
				     char **out_payload, uint32_t *out_error,
				     char **out_message)
{
	cached_result *entry = NULL;
	size_t i;

	(void)payload; /* the daemon acts on its own cached strings */
	if (service == NULL || out_type == NULL || out_payload == NULL ||
	    out_error == NULL || out_message == NULL) {
		return -1;
	}
	*out_type = type;
	*out_payload = NULL;
	*out_message = NULL;
	*out_error = LAUNCHER_IPC_ERR_NONE;

	if (action >= LAUNCHER_ACTIVATION_COUNT) {
		return activate_error(out_message, LAUNCHER_IPC_ERR_PROTOCOL,
				      "unknown activation action", out_error);
	}
	if (!service->cache_valid ||
	    client_generation != service->cache_generation) {
		return activate_error(out_message, LAUNCHER_IPC_ERR_STALE,
				      "stale generation", out_error);
	}
	if ((size_t)index < service->cache_count) {
		cached_result *candidate = &service->cache[index];

		if (candidate->type == type &&
		    candidate->candidate_id == candidate_id) {
			entry = candidate;
		}
	}
	if (entry == NULL) {
		for (i = 0; i < service->cache_count; i++) {
			if (service->cache[i].type == type &&
			    service->cache[i].candidate_id ==
				    candidate_id) {
				entry = &service->cache[i];
				break;
			}
		}
	}
	if (entry == NULL) {
		return activate_error(out_message,
				      LAUNCHER_IPC_ERR_NOT_FOUND,
				      "unknown result", out_error);
	}
	*out_type = entry->type;

	/* Alternate (Alt+Space) activation, dispatched by type
	 * before the normal switch: applications launch and have
	 * their window moved to the workspace below (see
	 * activate_application_secondary); files/directories
	 * open their containing folder; synthesized results have
	 * no alternate meaning. Plain (NORMAL) activation is the
	 * switch below, unchanged. */
	if (action == LAUNCHER_ACTIVATION_SECONDARY) {
		switch (entry->type) {
		case LAUNCHER_RESULT_APPLICATION:
			return activate_application_secondary(
				service, entry, out_payload, out_error,
				out_message);
		case LAUNCHER_RESULT_FILE:
		case LAUNCHER_RESULT_DIRECTORY: {
			char *parent = parent_path_of(entry->text);

			if (parent == NULL || parent[0] == '\0' ||
			    !open_with_default_app(parent)) {
				free(parent);
				return activate_error(
					out_message, LAUNCHER_IPC_ERR_LAUNCH,
					"failed to open containing folder",
					out_error);
			}
			*out_payload = parent;
			return 1;
		}
		default:
			return activate_error(
				out_message, LAUNCHER_IPC_ERR_PROTOCOL,
				"alternate activation not supported for "
				"this result type",
				out_error);
		}
	}

	switch (entry->type) {
	case LAUNCHER_RESULT_APPLICATION: {
		const launcher_application *record =
			find_application_by_candidate_id(service,
							 entry->candidate_id);

		if (record == NULL) {
			return activate_error(out_message,
					      LAUNCHER_IPC_ERR_NOT_FOUND,
					      "application not found",
					      out_error);
		}
		if (!record->available ||
		    !launcher_application_launch(record, NULL, NULL)) {
			return activate_error(out_message,
					      LAUNCHER_IPC_ERR_LAUNCH,
					      "failed to launch application",
					      out_error);
		}
		service_recent_record(service, LAUNCHER_RECENT_APPLICATION,
				      record->desktop_id);
		*out_payload = launcher_strdup(record->desktop_id);
		return *out_payload != NULL ? 1 : -1;
	}
	case LAUNCHER_RESULT_FILE:
	case LAUNCHER_RESULT_DIRECTORY:
		if (!open_with_default_app(entry->text)) {
			return activate_error(out_message,
					      LAUNCHER_IPC_ERR_LAUNCH,
					      "failed to open file", out_error);
		}
		service_recent_record(
			service,
			entry->type == LAUNCHER_RESULT_DIRECTORY
				? LAUNCHER_RECENT_DIRECTORY
				: LAUNCHER_RECENT_FILE,
			entry->text);
		*out_payload = launcher_strdup(entry->text);
		return *out_payload != NULL ? 1 : -1;
	case LAUNCHER_RESULT_CALCULATOR:
		/* ACK payload is the exact formatted value (title). */
		*out_payload = launcher_strdup(entry->title);
		return *out_payload != NULL ? 1 : -1;
	case LAUNCHER_RESULT_DICTIONARY:
		/* ACK payload is the definition (subtitle) for the UI
		 * to copy; status-only rows have nothing to copy. */
		if (entry->candidate_id != LAUNCHER_DICTIONARY_ID_FOUND) {
			return activate_error(
				out_message, LAUNCHER_IPC_ERR_NOT_FOUND,
				"no definition available", out_error);
		}
		*out_payload = launcher_strdup(entry->subtitle);
		return *out_payload != NULL ? 1 : -1;
	case LAUNCHER_RESULT_WEB: {
		char *url = build_google_url_alloc(entry->text);
		bool ok;

		if (url == NULL) {
			return activate_error(out_message,
					      LAUNCHER_IPC_ERR_INTERNAL,
					      "cannot build search URL",
					      out_error);
		}
		ok = launcher_web_open_url(url);
		if (!ok) {
			free(url);
			return activate_error(
				out_message, LAUNCHER_IPC_ERR_LAUNCH,
				"failed to open default browser", out_error);
		}
		*out_payload = url;
		return 1;
	}
	default:
		return activate_error(out_message, LAUNCHER_IPC_ERR_PROTOCOL,
				      "unsupported result type", out_error);
	}
}

void launcher_daemon_service_status(launcher_daemon_service *service,
				    launcher_ipc_status *out_status)
{
	launcher_index_system_status status;

	memset(out_status, 0, sizeof(*out_status));
	if (service == NULL) {
		return;
	}
	if (launcher_index_system_get_status(service->index_system,
					     &status)) {
		out_status->indexed_entries =
			(uint64_t)status.indexed_entries;
		out_status->snapshot_generation =
			status.snapshot_generation;
		out_status->index_state = (uint32_t)status.state;
		out_status->watch_count = (uint32_t)status.watches_active;
	}
	out_status->candidate_count =
		(uint32_t)launcher_search_candidate_count(service->engine);
	{
		uint64_t revision = 0;
		uint32_t pending = 0;

		out_status->catalogue_state = service_derive_catalogue_state(
			service, &revision, &pending);
		out_status->catalogue_revision = revision;
		out_status->pending_count = pending;
	}
}

size_t launcher_daemon_service_candidate_count(
	const launcher_daemon_service *service)
{
	if (service == NULL) {
		return 0;
	}
	return launcher_search_candidate_count(
		(launcher_search_engine *)service->engine);
}
