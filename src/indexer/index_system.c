/*
 * Persistent indexing subsystem coordinator. See
 * launcher/index_system.h for the lifecycle contract.
 */

#include "launcher/index_system.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "launcher/database.h"
#include "launcher/memory.h"
#include "launcher/time_util.h"
#include "launcher/watcher.h"

struct launcher_index_system {
	char *db_path; /* owned */
	launcher_scan_config scan_config; /* owned roots/excludes */
	bool refresh_on_start;
	launcher_scan_progress_callback user_progress;
	void *user_context;
	launcher_index_system_change_callback change_callback;
	void *change_context;

	launcher_database *db;
	launcher_watcher *watcher;
	bool initialized;

	pthread_mutex_t mutex; /* counters/flags below */
	bool mutex_ready;
	size_t indexed_entries; /* DB row count at last bump/init */
	uint64_t snapshot_generation;
	bool restored_existing_index;
	bool scan_completed;
	launcher_scan_stats last_scan;
	int64_t scan_duration_ns;

	pthread_t worker;
	bool worker_started; /* owned by start/stop caller */
	_Atomic bool stop_requested;
	_Atomic int state;
	_Atomic size_t errors;
	_Atomic size_t p_scanned;
	_Atomic bool scan_in_progress;
};

/* ---------------- small helpers ---------------- */

static char **dup_string_array(const char **strings, size_t count)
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

static void free_string_array(char **strings, size_t count)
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

static char *dup_normalised(const char *path)
{
	char *copy = launcher_strdup(path);
	size_t len;

	if (copy == NULL) {
		return NULL;
	}
	len = strlen(copy);
	while (len > 1 && copy[len - 1] == '/') {
		copy[--len] = '\0';
	}
	return copy;
}

static int64_t wall_now_ns(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_REALTIME, &ts) != 0) {
		return 0;
	}
	return (int64_t)ts.tv_sec * INT64_C(1000000000) + (int64_t)ts.tv_nsec;
}

static void set_state(launcher_index_system *system,
		      launcher_index_system_state state)
{
	atomic_store(&system->state, (int)state);
}

static void progress_trampoline(void *context,
				const launcher_scan_progress *progress,
				const char *current_path)
{
	launcher_index_system *system = context;

	atomic_store(&system->p_scanned, progress->entries_scanned);
	if (system->user_progress != NULL) {
		system->user_progress(system->user_context, progress,
				      current_path);
	}
}

/* ---------------- snapshot publishing ---------------- */

struct publish_capture {
	launcher_array entries;
	bool failed;
};

static void capture_entry(void *ctx, const launcher_file_record *record)
{
	struct publish_capture *capture = ctx;
	launcher_index_entry entry;
	char *path_copy;
	const char *slash;

	if (capture->failed || record->path == NULL) {
		capture->failed = true;
		return;
	}
	path_copy = launcher_strdup(record->path);
	if (path_copy == NULL) {
		capture->failed = true;
		return;
	}
	slash = strrchr(path_copy, '/');
	entry.path = path_copy;
	entry.basename = (char *)(slash != NULL ? slash + 1 : path_copy);
	entry.kind = record->kind;
	entry.hidden = entry.basename[0] == '.';
	entry.size_bytes = record->size_bytes;
	entry.mtime_ns = record->mtime_ns;
	entry.device_id = record->device_id;
	entry.inode_number = record->inode_number;
	entry.id = record->id;
	if (!launcher_array_push(&capture->entries, &entry)) {
		free(path_copy);
		capture->failed = true;
	}
}

/*
 * Load every database row into out_entries (caller-owned).
 * Audit finding: listing all rows costs ~180 ms at 100k entries,
 * so this runs only when a caller explicitly snapshots — never
 * per watcher batch (see bump_generation).
 */
static bool load_entries_from_db(launcher_database *db,
				 launcher_array *out_entries)
{
	struct publish_capture capture;

	memset(&capture, 0, sizeof(capture));
	if (!launcher_array_init(&capture.entries,
				 sizeof(launcher_index_entry)) ||
	    !launcher_database_list(db, capture_entry, &capture) ||
	    capture.failed) {
		if (capture.entries.elem_size != 0) {
			launcher_scan_results_free(&capture.entries);
		}
		return false;
	}
	*out_entries = capture.entries;
	return true;
}

/* Record that the database changed: bump the generation and refresh
 * the cached row count (one indexed COUNT(*) query). */
static void bump_generation(launcher_index_system *system)
{
	size_t count = 0;
	uint64_t generation = 0;

	if (launcher_database_count(system->db, &count)) {
		pthread_mutex_lock(&system->mutex);
		system->indexed_entries = count;
		pthread_mutex_unlock(&system->mutex);
	}
	pthread_mutex_lock(&system->mutex);
	system->snapshot_generation++;
	generation = system->snapshot_generation;
	pthread_mutex_unlock(&system->mutex);
	if (system->change_callback != NULL) {
		system->change_callback(system->change_context, generation);
	}
}

struct path_capture {
	launcher_array paths; /* of char * */
	bool failed;
};

static void capture_path(void *ctx, const launcher_file_record *record)
{
	struct path_capture *capture = ctx;
	char *copy = launcher_strdup(record->path != NULL ? record->path : "");

	if (copy == NULL || !launcher_array_push(&capture->paths, &copy)) {
		free(copy);
		capture->failed = true;
	}
}

/* Delete DB rows whose paths are absent from a completed scan.
 * *out_deleted (may be NULL) receives the stale row count. */
static bool delete_stale(launcher_index_system *system,
			 const launcher_array *scanned,
			 size_t *out_deleted)
{
	struct path_capture db_paths;
	char **stale = NULL;
	size_t stale_count = 0;
	size_t stale_cap = 0;
	size_t db_index = 0;
	size_t scan_index = 0;
	bool ok = true;

	memset(&db_paths, 0, sizeof(db_paths));
	if (!launcher_array_init(&db_paths.paths, sizeof(char *)) ||
	    !launcher_database_list(system->db, capture_path, &db_paths) ||
	    db_paths.failed) {
		ok = false;
		goto out;
	}
	while (db_index < db_paths.paths.len) {
		char *db_path = ((char **)db_paths.paths.data)[db_index];
		const char *scan_path = NULL;
		int cmp;

		if (scan_index < scanned->len) {
			const launcher_index_entry *entry =
				&((const launcher_index_entry *)scanned->data)[scan_index];

			scan_path = entry->path;
		}
		cmp = scan_path != NULL ? strcmp(db_path, scan_path) : 1;
		if (cmp == 0) {
			db_index++;
			scan_index++;
		} else if (scan_path == NULL || cmp < 0) {
			if (stale_count == stale_cap) {
				size_t new_cap = stale_cap != 0 ? stale_cap * 2 : 64;
				char **grown = realloc(stale,
						      new_cap * sizeof(*grown));

				if (grown == NULL) {
					ok = false;
					break;
				}
				stale = grown;
				stale_cap = new_cap;
			}
			stale[stale_count++] = db_path;
			db_index++;
		} else {
			scan_index++;
		}
	}
	if (ok && stale_count > 0) {
		ok = launcher_database_delete_many(
			system->db, (const char *const *)stale, stale_count);
	}
	if (out_deleted != NULL) {
		*out_deleted = ok ? stale_count : 0;
	}
out:
	free(stale);
	if (db_paths.paths.elem_size != 0) {
		size_t i;

		for (i = 0; i < db_paths.paths.len; i++) {
			free(((char **)db_paths.paths.data)[i]);
		}
		launcher_array_deinit(&db_paths.paths);
	}
	return ok;
}

/* Lite DB row for the reconcile merge (path-sorted both sides). */
typedef struct {
	char *path; /* owned */
	launcher_entry_kind kind;
	int64_t size_bytes;
	int64_t mtime_ns;
	uint64_t device_id;
	uint64_t inode_number;
} db_row_lite;

struct db_row_capture {
	launcher_array rows; /* of db_row_lite */
	bool failed;
};

static void capture_db_row(void *ctx, const launcher_file_record *record)
{
	struct db_row_capture *capture = ctx;
	db_row_lite row;

	if (capture->failed || record->path == NULL) {
		capture->failed = true;
		return;
	}
	row.path = launcher_strdup(record->path);
	row.kind = record->kind;
	row.size_bytes = record->size_bytes;
	row.mtime_ns = record->mtime_ns;
	row.device_id = record->device_id;
	row.inode_number = record->inode_number;
	if (row.path == NULL ||
	    !launcher_array_push(&capture->rows, &row)) {
		free(row.path);
		capture->failed = true;
	}
}

static void db_rows_free(launcher_array *rows)
{
	size_t i;

	if (rows->elem_size == 0) {
		return;
	}
	for (i = 0; i < rows->len; i++) {
		free(((db_row_lite *)rows->data)[i].path);
	}
	launcher_array_deinit(rows);
}

/*
 * Upsert only scanned entries that are new or whose metadata
 * changed vs the DB (warm-start reconciliation: an unchanged
 * 100k tree costs a scan + merge, not a 100k-row rewrite).
 * Both lists are path-sorted. Stale-row deletion stays with
 * delete_stale(). *out_changed receives the upsert count.
 */
static bool upsert_changed_entries(launcher_index_system *system,
				   const launcher_array *scanned,
				   size_t *out_changed)
{
	struct db_row_capture capture;
	launcher_array changed = {0};
	size_t db_index = 0;
	size_t scan_index = 0;
	bool ok = true;

	if (out_changed != NULL) {
		*out_changed = 0;
	}
	memset(&capture, 0, sizeof(capture));
	if (!launcher_array_init(&capture.rows, sizeof(db_row_lite)) ||
	    !launcher_database_list(system->db, capture_db_row, &capture) ||
	    capture.failed ||
	    !launcher_array_init(&changed, sizeof(launcher_index_entry))) {
		ok = false;
		goto out;
	}
	while (ok &&
	       (db_index < capture.rows.len || scan_index < scanned->len)) {
		const db_row_lite *db_row =
			db_index < capture.rows.len
				? &((db_row_lite *)capture.rows.data)[db_index]
				: NULL;
		const launcher_index_entry *entry =
			scan_index < scanned->len
				? &((launcher_index_entry *)scanned->data)[scan_index]
				: NULL;
		int cmp = 0;

		if (db_row != NULL && entry != NULL) {
			cmp = strcmp(db_row->path, entry->path);
		} else if (db_row != NULL) {
			cmp = -1; /* DB-only row: stale, handled later */
		} else {
			cmp = 1; /* scan-only entry: new */
		}
		if (cmp < 0) {
			db_index++;
		} else if (cmp > 0) {
			ok = launcher_array_push(&changed, entry);
			scan_index++;
		} else {
			bool differs =
				db_row->kind != entry->kind ||
				db_row->size_bytes != entry->size_bytes ||
				db_row->mtime_ns != entry->mtime_ns ||
				db_row->device_id != entry->device_id ||
				db_row->inode_number != entry->inode_number;

			if (differs) {
				ok = launcher_array_push(&changed, entry);
			}
			db_index++;
			scan_index++;
		}
	}
	if (ok && changed.len > 0) {
		ok = launcher_database_upsert_entries(system->db, &changed,
						      wall_now_ns());
	}
	if (ok && out_changed != NULL) {
		*out_changed = changed.len;
	}
out:
	if (changed.elem_size != 0) {
		launcher_array_deinit(&changed); /* shallow: paths owned
						    by the scan results */
	}
	db_rows_free(&capture.rows);
	return ok;
}

/* ---------------- coordinator worker ---------------- */

static void *worker_main(void *arg)
{
	launcher_index_system *system = arg;
	size_t i;
	int rc;

	set_state(system, LAUNCHER_INDEX_SYSTEM_SCANNING);
	atomic_store(&system->scan_in_progress, true);

	/* Watches first: changes during the scan queue in inotify and
	 * are applied right after it. */
	for (i = 0; i < system->scan_config.root_count; i++) {
		launcher_watcher_register_tree(system->watcher,
					       system->scan_config.roots[i]);
	}

	pthread_mutex_lock(&system->mutex);
	system->scan_completed = false;
	pthread_mutex_unlock(&system->mutex);

	if (system->refresh_on_start) {
		launcher_array scanned = {0};
		launcher_scan_stats scan_stats;
		launcher_time_point start = launcher_time_now();
		launcher_time_point end;
		bool scan_ok = launcher_scan(&system->scan_config, &scanned,
					     &scan_stats);

		end = launcher_time_now();
		pthread_mutex_lock(&system->mutex);
		system->last_scan = scan_stats;
		system->scan_duration_ns =
			launcher_time_elapsed_ns(start, end);
		system->scan_completed = scan_ok;
		pthread_mutex_unlock(&system->mutex);
		atomic_store(&system->scan_in_progress, false);

		if (scan_ok && !atomic_load(&system->stop_requested)) {
			/* Warm reconciliation: upsert only new/changed
			 * rows (an unchanged tree rewrites nothing and
			 * does not bump the generation, so consumers
			 * see no spurious catalogue refresh). A
			 * cancelled scan (stop during traversal)
			 * reaches here with scan_ok == false and
			 * commits nothing. */
			size_t changed = 0;
			size_t deleted = 0;
			bool applied = upsert_changed_entries(system,
							      &scanned,
							      &changed);

			if (applied && scan_stats.roots_failed == 0) {
				applied = delete_stale(system, &scanned,
						       &deleted);
			}
			if (applied && (changed > 0 || deleted > 0)) {
				bump_generation(system);
			}
			/* events queued during the scan */
			{
				int drained = 0;
				int step;

				while ((step = launcher_watcher_poll(
						     system->watcher, 0)) > 0) {
					drained += step;
				}
				if (drained > 0) {
					bump_generation(system);
				}
			}
		}
		launcher_scan_results_free(&scanned);
	} else {
		atomic_store(&system->scan_in_progress, false);
		pthread_mutex_lock(&system->mutex);
		system->scan_completed = true;
		pthread_mutex_unlock(&system->mutex);
	}

	set_state(system, LAUNCHER_INDEX_SYSTEM_WATCHING);
	while (!atomic_load(&system->stop_requested)) {
		rc = launcher_watcher_poll(system->watcher, 50);
		if (rc > 0) {
			bump_generation(system);
		} else if (rc < 0) {
			atomic_fetch_add(&system->errors, 1);
		}
	}
	set_state(system, LAUNCHER_INDEX_SYSTEM_STOPPED);
	return NULL;
}

/* ---------------- lifecycle ---------------- */

launcher_index_system *launcher_index_system_create(
	const launcher_index_system_config *config)
{
	launcher_index_system *system;
	size_t i;

	if (config == NULL || config->db_path == NULL ||
	    config->scan.roots == NULL || config->scan.root_count == 0) {
		return NULL;
	}
	for (i = 0; i < config->scan.root_count; i++) {
		if (config->scan.roots[i] == NULL) {
			return NULL;
		}
	}
	for (i = 0; i < config->scan.exclude_count; i++) {
		if (config->scan.exclude_patterns[i] == NULL) {
			return NULL;
		}
	}
	system = calloc(1, sizeof(*system));
	if (system == NULL) {
		return NULL;
	}
	atomic_init(&system->stop_requested, false);
	atomic_init(&system->state, LAUNCHER_INDEX_SYSTEM_STOPPED);
	atomic_init(&system->errors, 0);
	atomic_init(&system->p_scanned, 0);
	atomic_init(&system->scan_in_progress, false);
	if (pthread_mutex_init(&system->mutex, NULL) != 0) {
		free(system);
		return NULL;
	}
	system->mutex_ready = true;

	system->db_path = launcher_strdup(config->db_path);
	system->scan_config = config->scan;
	/* owned copies are installed below; until then destroy must not
	 * free the caller's original arrays */
	system->scan_config.roots = NULL;
	system->scan_config.exclude_patterns = NULL;
	system->refresh_on_start = config->refresh_on_start;
	system->user_progress = config->scan.progress;
	system->user_context = config->scan.progress_context;
	system->scan_config.progress = progress_trampoline;
	system->scan_config.progress_context = system;
	/* The coordinator's scans are cancellable via its stop flag
	 * (prompt shutdown during a large initial scan). */
	system->scan_config.cancel_requested = &system->stop_requested;
	system->change_callback = config->change_callback;
	system->change_context = config->change_context;

	{
		char **roots = dup_string_array(config->scan.roots,
						config->scan.root_count);
		char **excludes = dup_string_array(
			config->scan.exclude_patterns, config->scan.exclude_count);

		if (system->db_path == NULL || roots == NULL ||
		    (config->scan.exclude_count > 0 && excludes == NULL)) {
			free_string_array(roots, config->scan.root_count);
			free_string_array(excludes, config->scan.exclude_count);
			launcher_index_system_destroy(system);
			return NULL;
		}
		for (i = 0; i < config->scan.root_count; i++) {
			char *normalised = dup_normalised(roots[i]);

			if (normalised == NULL) {
				free_string_array(roots, config->scan.root_count);
				free_string_array(excludes,
						  config->scan.exclude_count);
				launcher_index_system_destroy(system);
				return NULL;
			}
			free(roots[i]);
			roots[i] = normalised;
		}
		system->scan_config.roots = (const char **)roots;
		system->scan_config.exclude_patterns = (const char **)excludes;
	}
	return system;
}

bool launcher_index_system_init(launcher_index_system *system)
{
	size_t count = 0;

	if (system == NULL || system->initialized) {
		return false;
	}
	system->db = launcher_database_open(system->db_path);
	if (system->db == NULL) {
		return false;
	}
	system->watcher = launcher_watcher_create(&system->scan_config);
	if (system->watcher == NULL ||
	    !launcher_watcher_attach_database(system->watcher, system->db)) {
		launcher_watcher_destroy(system->watcher);
		system->watcher = NULL;
		launcher_database_close(system->db);
		system->db = NULL;
		return false;
	}
	if (!launcher_database_count(system->db, &count)) {
		launcher_watcher_destroy(system->watcher);
		system->watcher = NULL;
		launcher_database_close(system->db);
		system->db = NULL;
		return false;
	}
	pthread_mutex_lock(&system->mutex);
	system->indexed_entries = count;
	system->snapshot_generation = 1;
	system->restored_existing_index = count > 0;
	system->initialized = true;
	pthread_mutex_unlock(&system->mutex);
	set_state(system, LAUNCHER_INDEX_SYSTEM_READY);
	return true;
}

bool launcher_index_system_start(launcher_index_system *system)
{
	if (system == NULL || !system->initialized || system->worker_started) {
		return false;
	}
	atomic_store(&system->stop_requested, false);
	system->worker_started = true;
	if (pthread_create(&system->worker, NULL, worker_main, system) != 0) {
		system->worker_started = false;
		return false;
	}
	return true;
}

void launcher_index_system_stop(launcher_index_system *system)
{
	if (system == NULL || !system->worker_started) {
		return;
	}
	atomic_store(&system->stop_requested, true);
	pthread_join(system->worker, NULL);
	system->worker_started = false;
	set_state(system, LAUNCHER_INDEX_SYSTEM_STOPPED);
}

void launcher_index_system_destroy(launcher_index_system *system)
{
	if (system == NULL) {
		return;
	}
	launcher_index_system_stop(system);
	launcher_watcher_destroy(system->watcher);
	launcher_database_close(system->db);
	free_string_array((char **)system->scan_config.roots,
			  system->scan_config.root_count);
	free_string_array((char **)system->scan_config.exclude_patterns,
			  system->scan_config.exclude_count);
	free(system->db_path);
	if (system->mutex_ready) {
		pthread_mutex_destroy(&system->mutex);
	}
	free(system);
}

/* ---------------- snapshot + status ---------------- */

bool launcher_index_system_snapshot(launcher_index_system *system,
				    launcher_array *out_entries)
{
	launcher_array loaded = {0};
	bool ok;

	if (system == NULL || out_entries == NULL || !system->initialized) {
		return false;
	}
	if (out_entries->elem_size != 0 &&
	    out_entries->elem_size != sizeof(launcher_index_entry)) {
		return false;
	}
	/* Load the current database contents on demand (one consistent
	 * SELECT). The caller owns the entries; appending to a caller
	 * array that already holds entries is not supported. */
	ok = load_entries_from_db(system->db, &loaded);
	if (!ok) {
		return false;
	}
	if (out_entries->elem_size == 0) {
		*out_entries = loaded;
	} else {
		/* caller supplied an initialised empty array: move ours in
		 * only when it is still empty, else free ours and fail */
		if (out_entries->len != 0) {
			launcher_scan_results_free(&loaded);
			return false;
		}
		*out_entries = loaded;
	}
	return true;
}

static uint64_t process_rss_bytes(void)
{
	FILE *fp = fopen("/proc/self/statm", "r");
	long total_pages = 0;
	long resident_pages = 0;
	long page_size;

	if (fp == NULL) {
		return 0;
	}
	if (fscanf(fp, "%ld %ld", &total_pages, &resident_pages) != 2) {
		resident_pages = 0;
	}
	fclose(fp);
	page_size = sysconf(_SC_PAGESIZE);
	if (resident_pages <= 0 || page_size <= 0) {
		return 0;
	}
	return (uint64_t)resident_pages * (uint64_t)page_size;
}

static double process_cpu_seconds(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts) != 0) {
		return 0.0;
	}
	return (double)ts.tv_sec + (double)ts.tv_nsec / 1000000000.0;
}

static uint64_t database_bytes(const char *db_path)
{
	static const char *const suffixes[] = {"", "-wal", "-shm"};
	uint64_t total = 0;
	size_t i;

	for (i = 0; i < 3; i++) {
		char *candidate;
		struct stat st;
		size_t len = db_path != NULL ? strlen(db_path) : 0;

		if (db_path == NULL) {
			return 0;
		}
		candidate = malloc(len + strlen(suffixes[i]) + 1);
		if (candidate == NULL) {
			continue;
		}
		memcpy(candidate, db_path, len);
		memcpy(candidate + len, suffixes[i], strlen(suffixes[i]) + 1);
		if (stat(candidate, &st) == 0) {
			total += (uint64_t)st.st_size;
		}
		free(candidate);
	}
	return total;
}

uint64_t launcher_index_system_snapshot_generation(
	launcher_index_system *system)
{
	uint64_t generation = 0;

	if (system == NULL) {
		return 0;
	}
	pthread_mutex_lock(&system->mutex);
	generation = system->snapshot_generation;
	pthread_mutex_unlock(&system->mutex);
	return generation;
}

size_t launcher_index_system_indexed_entries(launcher_index_system *system)
{
	size_t entries = 0;

	if (system == NULL) {
		return 0;
	}
	pthread_mutex_lock(&system->mutex);
	entries = system->indexed_entries;
	pthread_mutex_unlock(&system->mutex);
	return entries;
}

bool launcher_index_system_current_revision(launcher_index_system *system,
					    uint64_t *out_revision)
{
	if (system == NULL || !system->initialized || system->db == NULL) {
		return false;
	}
	return launcher_database_current_revision(system->db, out_revision);
}

bool launcher_index_system_changes_since(
	launcher_index_system *system, uint64_t since_seq,
	launcher_database_change_callback callback, void *context)
{
	if (system == NULL || !system->initialized || system->db == NULL) {
		return false;
	}
	return launcher_database_changes_since(system->db, since_seq,
					       callback, context);
}

bool launcher_index_system_prune_changes(launcher_index_system *system,
					 uint64_t upto_seq)
{
	if (system == NULL || !system->initialized || system->db == NULL) {
		return false;
	}
	return launcher_database_prune_changes(system->db, upto_seq);
}

struct lookup_capture {
	launcher_index_system_entry_info info;
	bool found;
	bool failed;
};

static void capture_lookup(void *ctx, const launcher_file_record *record)
{
	struct lookup_capture *capture = ctx;

	capture->info.path =
		launcher_strdup(record->path != NULL ? record->path : "");
	capture->info.basename = launcher_strdup(
		record->basename != NULL ? record->basename : "");
	capture->info.id = record->id;
	capture->info.kind = record->kind;
	capture->found = capture->info.path != NULL &&
			 capture->info.basename != NULL;
	capture->failed = !capture->found;
}

bool launcher_index_system_lookup(launcher_index_system *system,
				  const char *path,
				  launcher_index_system_entry_info *out_info)
{
	struct lookup_capture capture;

	if (system == NULL || !system->initialized || system->db == NULL ||
	    path == NULL || out_info == NULL) {
		return false;
	}
	memset(&capture, 0, sizeof(capture));
	launcher_database_get(system->db, path, capture_lookup, &capture);
	if (!capture.found) {
		free(capture.info.path);
		free(capture.info.basename);
		return false;
	}
	*out_info = capture.info;
	return true;
}

void launcher_index_system_entry_info_clear(
	launcher_index_system_entry_info *info)
{
	if (info == NULL) {
		return;
	}
	free(info->path);
	free(info->basename);
	memset(info, 0, sizeof(*info));
}

bool launcher_index_system_get_status(launcher_index_system *system,
				      launcher_index_system_status *out_status)
{
	launcher_watcher_stats watcher_stats;

	if (system == NULL || out_status == NULL) {
		return false;
	}
	memset(out_status, 0, sizeof(*out_status));
	pthread_mutex_lock(&system->mutex);
	out_status->initialized = system->initialized;
	out_status->restored_existing_index = system->restored_existing_index;
	out_status->scan_completed = system->scan_completed;
	out_status->snapshot_entries = system->indexed_entries;
	out_status->indexed_entries = system->indexed_entries;
	out_status->snapshot_generation = system->snapshot_generation;
	out_status->last_scan = system->last_scan;
	out_status->scan_duration_ns = system->scan_duration_ns;
	pthread_mutex_unlock(&system->mutex);

	out_status->state =
		(launcher_index_system_state)atomic_load(&system->state);
	out_status->scan_in_progress = atomic_load(&system->scan_in_progress);
	out_status->errors = atomic_load(&system->errors);
	out_status->schema_version =
		system->db != NULL
			? launcher_database_schema_version(system->db)
			: -1;
	out_status->recovered_corruption =
		system->db != NULL &&
		launcher_database_recovered_corruption(system->db);
	if (system->watcher != NULL &&
	    launcher_watcher_get_stats(system->watcher, &watcher_stats)) {
		out_status->watches_active = watcher_stats.watches_active;
	}
	if (out_status->scan_duration_ns > 0 &&
	    out_status->last_scan.entries_indexed > 0) {
		out_status->scan_entries_per_second =
			(double)out_status->last_scan.entries_indexed /
			((double)out_status->scan_duration_ns / 1000000000.0);
	}
	out_status->process_rss_bytes = process_rss_bytes();
	out_status->process_cpu_seconds = process_cpu_seconds();
	out_status->database_bytes = database_bytes(system->db_path);
	return true;
}
