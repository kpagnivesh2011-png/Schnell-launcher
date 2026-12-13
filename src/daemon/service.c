/*
 * Daemon service: index system + applications + search engine
 * behind the IPC server (see service.h). Follows the wiring
 * pattern of tools/launcher_cli.c; the daemon is the only
 * consumer of engine results, and the only launcher of
 * applications/files (the UI client never searches locally).
 */

#include "service.h"

#include <errno.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "launcher/applications.h"
#include "launcher/array.h"
#include "launcher/config.h"
#include "launcher/index_system.h"
#include "launcher/indexer.h"
#include "launcher/logging.h"
#include "launcher/memory.h"
#include "launcher/search.h"
#include "launcher/strbuf.h"
#include "launcher/web.h"

extern char **environ;

#define SERVICE_MAX_RESULTS LAUNCHER_DEFAULT_VISIBLE_RESULTS

typedef struct {
	launcher_result_type type;
	uint64_t candidate_id;
	char *title;	/* display title (owned) */
	char *subtitle; /* display subtitle (owned) */
	char *text;	/* action payload (owned) */
} cached_result;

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
	char *helium_desktop_id;

	uint64_t loaded_generation;
	bool has_loaded_generation;

	/* Latest client query (generation mapping, one client). */
	char *current_query; /* owned, NULL when none submitted */
	bool has_current_query;
	uint64_t latest_client_generation;
	uint64_t latest_engine_generation;
	uint64_t sent_engine_generation;

	/* Last RESULTS sent to the client (for ACTIVATE validation). */
	cached_result cache[SERVICE_MAX_RESULTS];
	size_t cache_count;
	uint64_t cache_generation;
	bool cache_valid;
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

/* Helium-only Google launch. Returns false only when every Helium
 * avenue failed; never falls back to a different browser. */
static bool launch_helium_url(launcher_daemon_service *service,
			      const char *url)
{
	const launcher_application *record =
		launcher_applications_find(service->apps,
					   service->helium_desktop_id);

	if (record != NULL && record->available &&
	    launcher_application_launch(record, url, NULL)) {
		return true;
	}
	{
		char *const argv_browser[] = {(char *)"helium-browser",
					      (char *)url, NULL};
		char *const argv_plain[] = {(char *)"helium", (char *)url,
					    NULL};

		if (spawn_argv0("helium-browser", argv_browser)) {
			return true;
		}
		if (spawn_argv0("helium", argv_plain)) {
			return true;
		}
	}
	return false;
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
				  launcher_ipc_writer *out_body)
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
	*out_body = body;
	return true;
}

/* Reload candidates when the index snapshot generation changed
 * (same pattern as tools/launcher_cli.c reload_candidates). */
static bool reload_candidates(launcher_daemon_service *service)
{
	launcher_array entries = {0};
	launcher_candidate *specs = NULL;
	launcher_index_system_status status;
	size_t i;
	bool ok = false;

	if (!launcher_index_system_get_status(service->index_system,
					      &status)) {
		return false;
	}
	if (service->has_loaded_generation &&
	    status.snapshot_generation == service->loaded_generation) {
		return true;
	}
	if (!launcher_index_system_snapshot(service->index_system, &entries)) {
		return false;
	}
	if (!launcher_search_clear_candidates(service->engine)) {
		launcher_scan_results_free(&entries);
		return false;
	}
	if (entries.len > 0) {
		launcher_index_entry *items = entries.data;
		bool registered;

		specs = calloc(entries.len, sizeof(*specs));
		if (specs == NULL) {
			launcher_scan_results_free(&entries);
			return false;
		}
		for (i = 0; i < entries.len; i++) {
			specs[i].id = (uint64_t)i + 1;
			specs[i].text = items[i].path;
			specs[i].title = items[i].basename;
			specs[i].subtitle = items[i].path;
			specs[i].type =
				items[i].kind == LAUNCHER_ENTRY_DIRECTORY
					? LAUNCHER_RESULT_DIRECTORY
					: LAUNCHER_RESULT_FILE;
		}
		registered = launcher_search_register_collection(
			service->engine, specs, entries.len);
		free(specs);
		specs = NULL;
		if (!registered) {
			launcher_scan_results_free(&entries);
			return false;
		}
	}
	launcher_applications_register_into_engine(service->apps,
						  service->engine);
	launcher_scan_results_free(&entries);
	service->loaded_generation = status.snapshot_generation;
	service->has_loaded_generation = true;
	ok = true;
	return ok;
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
	service->helium_desktop_id =
		launcher_strdup(config->helium_desktop_id != NULL
					? config->helium_desktop_id
					: "helium.desktop");
	if (service->helium_desktop_id == NULL) {
		goto fail;
	}

	memset(&index_config, 0, sizeof(index_config));
	index_config.db_path = service->db_path;
	index_config.scan = launcher_scan_config_default();
	index_config.scan.roots = (const char **)service->roots;
	index_config.scan.root_count = service->root_count;
	index_config.refresh_on_start = true;

	service->index_system =
		launcher_index_system_create(&index_config);
	if (service->index_system == NULL ||
	    !launcher_index_system_init(service->index_system)) {
		LAUNCHER_LOG_ERROR("daemon: index initialisation failed (%s)",
				   service->db_path);
		goto fail;
	}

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
	    !launcher_search_start(service->engine)) {
		LAUNCHER_LOG_ERROR("daemon: search engine start failed");
		goto fail;
	}
	if (!reload_candidates(service)) {
		LAUNCHER_LOG_ERROR("daemon: initial candidate load failed");
		goto fail;
	}
	if (!launcher_index_system_start(service->index_system)) {
		LAUNCHER_LOG_ERROR("daemon: index start failed");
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
	launcher_index_system_stop(service->index_system);
	launcher_search_destroy(service->engine);
	launcher_applications_destroy(service->apps);
	launcher_index_system_destroy(service->index_system);
	cache_clear(service);
	free(service->current_query);
	free(service->results);
	free(service->db_path);
	free_string_list(service->roots, service->root_count);
	free_string_list(service->application_dirs,
			 service->application_dir_count);
	free(service->helium_desktop_id);
	free(service);
}

/* ---------------- query / results ---------------- */

bool launcher_daemon_service_query(launcher_daemon_service *service,
				   uint64_t client_generation,
				   const char *text)
{
	uint64_t engine_generation;
	char *copy;

	if (service == NULL || text == NULL ||
	    strlen(text) > LAUNCHER_IPC_MAX_QUERY) {
		return false;
	}
	copy = launcher_strdup(text);
	if (copy == NULL) {
		return false;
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
	return true;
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
	/* Index refresh pickup (retried while the engine is busy;
	 * reload failures simply defer to the next poll cycle). */
	{
		launcher_index_system_status status;

		if (launcher_index_system_get_status(service->index_system,
						     &status) &&
		    (!service->has_loaded_generation ||
		     status.snapshot_generation >
			     service->loaded_generation)) {
			if (reload_candidates(service) &&
			    service->has_current_query) {
				uint64_t fresh = launcher_search_submit(
					service->engine, service->current_query);

				if (fresh != 0) {
					service->latest_engine_generation = fresh;
					service->sent_engine_generation = 0;
				}
			}
		}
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
	if (!encode_cached_results(service, out_body)) {
		return -1;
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

int launcher_daemon_service_activate(launcher_daemon_service *service,
				     uint64_t client_generation,
				     launcher_result_type type,
				     uint32_t index, uint64_t candidate_id,
				     const char *payload,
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

	switch (entry->type) {
	case LAUNCHER_RESULT_APPLICATION: {
		size_t app_i;

		for (app_i = 0;
		     app_i < launcher_applications_count(service->apps);
		     app_i++) {
			const launcher_application *record =
				launcher_applications_get(service->apps, app_i);

			if (record != NULL && record->desktop_id != NULL &&
			    hash_desktop_id(record->desktop_id) ==
				    entry->candidate_id) {
				if (!record->available ||
				    !launcher_application_launch(record, NULL,
								 NULL)) {
					return activate_error(
						out_message,
						LAUNCHER_IPC_ERR_LAUNCH,
						"failed to launch application",
						out_error);
				}
				*out_payload =
					launcher_strdup(record->desktop_id);
				return *out_payload != NULL ? 1 : -1;
			}
		}
		return activate_error(out_message,
				      LAUNCHER_IPC_ERR_NOT_FOUND,
				      "application not found", out_error);
	}
	case LAUNCHER_RESULT_FILE:
	case LAUNCHER_RESULT_DIRECTORY:
		if (!open_with_default_app(entry->text)) {
			return activate_error(out_message,
					      LAUNCHER_IPC_ERR_LAUNCH,
					      "failed to open file", out_error);
		}
		*out_payload = launcher_strdup(entry->text);
		return *out_payload != NULL ? 1 : -1;
	case LAUNCHER_RESULT_CALCULATOR:
		/* ACK payload is the exact formatted value (title). */
		*out_payload = launcher_strdup(entry->title);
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
		ok = launch_helium_url(service, url);
		if (!ok) {
			free(url);
			return activate_error(
				out_message, LAUNCHER_IPC_ERR_LAUNCH,
				"Helium is not available", out_error);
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
