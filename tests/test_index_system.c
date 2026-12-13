/* Integration tests for launcher/index_system.h (scanner+DB+watcher). */

#include <dirent.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "launcher/database.h"
#include "launcher/index_system.h"
#include "launcher/indexer.h"
#include "launcher/memory.h"
#include "launcher/search.h"

static int failures;

#define CHECK(condition)                                                   \
	do {                                                               \
		if (!(condition)) {                                      \
			fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__,    \
				__LINE__, #condition);                   \
			failures++;                                      \
		}                                                        \
	} while (0)

static char *join2(const char *a, const char *b)
{
	size_t total = strlen(a) + strlen(b) + 2;
	char *result = malloc(total);

	if (result != NULL) {
		snprintf(result, total, "%s/%s", a, b);
	}
	return result;
}

static char *with_suffix(const char *path, const char *suffix)
{
	size_t total = strlen(path) + strlen(suffix) + 1;
	char *result = malloc(total);

	if (result != NULL) {
		snprintf(result, total, "%s%s", path, suffix);
	}
	return result;
}

static char *make_temp_dir(const char *prefix)
{
	char templ[128];
	int written = snprintf(templ, sizeof(templ), "/tmp/opencode/%sXXXXXX",
			       prefix);

	if (written < 0 || (size_t)written >= sizeof(templ) ||
	    mkdtemp(templ) == NULL) {
		return NULL;
	}
	return launcher_strdup(templ);
}

static void make_file(const char *root, const char *rel, const char *content)
{
	char *path = join2(root, rel);
	FILE *fp = fopen(path, "w");

	CHECK(fp != NULL);
	if (fp != NULL) {
		fputs(content, fp);
		fclose(fp);
	}
	free(path);
}

static void make_dirs(const char *root, const char *rel)
{
	char *path = join2(root, rel);
	char *p;

	for (p = path + strlen(root) + 1; *p != '\0'; p++) {
		if (*p == '/') {
			*p = '\0';
			CHECK(mkdir(path, 0755) == 0);
			*p = '/';
		}
	}
	CHECK(mkdir(path, 0755) == 0);
	free(path);
}

static void remove_tree(const char *path)
{
	struct stat st;

	if (lstat(path, &st) != 0) {
		return;
	}
	if (S_ISDIR(st.st_mode)) {
		DIR *dir = opendir(path);

		if (dir != NULL) {
			struct dirent *entry;

			while ((entry = readdir(dir)) != NULL) {
				char *child;

				if (strcmp(entry->d_name, ".") == 0 ||
				    strcmp(entry->d_name, "..") == 0) {
					continue;
				}
				child = join2(path, entry->d_name);
				remove_tree(child);
				free(child);
			}
			closedir(dir);
		}
		rmdir(path);
	} else {
		unlink(path);
	}
}

static void remove_db_files(const char *db_path)
{
	char *wal = with_suffix(db_path, "-wal");
	char *shm = with_suffix(db_path, "-shm");
	char *corrupt = with_suffix(db_path, ".corrupt");

	unlink(wal);
	unlink(shm);
	unlink(corrupt);
	free(wal);
	free(shm);
	free(corrupt);
	unlink(db_path);
}

static bool snapshot_has(launcher_array *entries, const char *root,
			 const char *rel)
{
	char *suffix = join2(root, rel);
	size_t suffix_len = strlen(suffix);
	size_t i;
	bool found = false;

	if (entries->elem_size == sizeof(launcher_index_entry)) {
		launcher_index_entry *items = entries->data;

		for (i = 0; i < entries->len; i++) {
			size_t len = strlen(items[i].path);

			if (len >= suffix_len &&
			    strcmp(items[i].path + len - suffix_len, suffix) == 0) {
				found = true;
				break;
			}
		}
	}
	free(suffix);
	return found;
}

static const launcher_index_entry *snapshot_find(launcher_array *entries,
						 const char *root,
						 const char *rel)
{
	char *suffix = join2(root, rel);
	size_t suffix_len = strlen(suffix);
	size_t i;
	const launcher_index_entry *found = NULL;

	if (entries->elem_size == sizeof(launcher_index_entry)) {
		launcher_index_entry *items = entries->data;

		for (i = 0; i < entries->len; i++) {
			size_t len = strlen(items[i].path);

			if (len >= suffix_len &&
			    strcmp(items[i].path + len - suffix_len, suffix) == 0) {
				found = &items[i];
				break;
			}
		}
	}
	free(suffix);
	return found;
}

static bool wait_for_snapshot(launcher_index_system *system, const char *root,
			      const char *rel, bool want_present, int tries)
{
	int i;

	for (i = 0; i < tries; i++) {
		launcher_array entries = {0};
		struct timespec ts = {0, 10 * 1000 * 1000};
		bool present;

		if (!launcher_index_system_snapshot(system, &entries)) {
			return false;
		}
		present = snapshot_has(&entries, root, rel);
		launcher_scan_results_free(&entries);
		if (present == want_present) {
			return true;
		}
		nanosleep(&ts, NULL);
	}
	return false;
}

static bool wait_for_size(launcher_index_system *system, const char *root,
			  const char *rel, int64_t want_size, int tries)
{
	int i;

	for (i = 0; i < tries; i++) {
		launcher_array entries = {0};
		struct timespec ts = {0, 10 * 1000 * 1000};
		const launcher_index_entry *entry;
		bool ready = false;

		if (!launcher_index_system_snapshot(system, &entries)) {
			return false;
		}
		entry = snapshot_find(&entries, root, rel);
		ready = entry != NULL && entry->size_bytes == want_size;
		launcher_scan_results_free(&entries);
		if (ready) {
			return true;
		}
		nanosleep(&ts, NULL);
	}
	return false;
}

static bool wait_for_state(launcher_index_system *system,
			   launcher_index_system_state want, int tries)
{
	int i;

	for (i = 0; i < tries; i++) {
		launcher_index_system_status status;
		struct timespec ts = {0, 10 * 1000 * 1000};

		CHECK(launcher_index_system_get_status(system, &status));
		if (status.state == want) {
			return true;
		}
		nanosleep(&ts, NULL);
	}
	return false;
}

static bool engine_finds_snapshot(launcher_array *entries, const char *query,
				  const char *path_suffix)
{
	launcher_search_engine *engine = launcher_search_create(8);
	launcher_candidate *specs;
	launcher_result results[8];
	uint64_t generation = 0;
	uint64_t id = 1;
	size_t count = 0;
	size_t i;
	bool found = false;

	if (engine == NULL || entries->elem_size != sizeof(launcher_index_entry)) {
		launcher_search_destroy(engine);
		return false;
	}
	specs = calloc(entries->len > 0 ? entries->len : 1, sizeof(*specs));
	if (specs == NULL) {
		launcher_search_destroy(engine);
		return false;
	}
	for (i = 0; i < entries->len; i++) {
		launcher_index_entry *entry =
			&((launcher_index_entry *)entries->data)[i];

		specs[i].id = id++;
		specs[i].text = entry->path;
		specs[i].title = entry->basename;
		specs[i].type = entry->kind == LAUNCHER_ENTRY_DIRECTORY
					? LAUNCHER_RESULT_DIRECTORY
					: LAUNCHER_RESULT_FILE;
	}
	if (!launcher_search_register_collection(engine, specs, entries->len) ||
	    !launcher_search_start(engine) ||
	    launcher_search_submit(engine, query) == 0 ||
	    !launcher_search_wait_results(engine, results, 8, &generation,
					  &count, 5000)) {
		free(specs);
		launcher_search_destroy(engine);
		return false;
	}
	for (i = 0; i < count; i++) {
		size_t len = strlen(results[i].text);
		size_t suffix_len = strlen(path_suffix);

		if (len >= suffix_len &&
		    strcmp(results[i].text + len - suffix_len, path_suffix) == 0) {
			found = true;
		}
	}
	free(specs);
	launcher_search_destroy(engine);
	return found;
}

static launcher_index_system_config system_config(const char *root,
						  const char *db_path)
{
	launcher_index_system_config config;
	const char **roots = malloc(sizeof(*roots));

	memset(&config, 0, sizeof(config));
	CHECK(roots != NULL);
	roots[0] = root;
	config.scan = launcher_scan_config_default();
	config.scan.roots = roots;
	config.scan.root_count = 1;
	config.db_path = db_path;
	config.refresh_on_start = true;
	return config;
}

static void free_system_config(launcher_index_system_config *config)
{
	free((void *)config->scan.roots);
	free((void *)config->scan.exclude_patterns);
}

int main(void)
{
	char *root = make_temp_dir("launcher-sys-tree-");
	char *db_dir = make_temp_dir("launcher-sys-db-");
	char *db_path;
	launcher_database *db;
	launcher_index_system *system;
	launcher_index_system_config config;
	launcher_index_system_status status;
	launcher_array entries = {0};
	const launcher_index_entry *entry;
	char *path;

	CHECK(root != NULL && db_dir != NULL);
	if (root == NULL || db_dir == NULL) {
		return 1;
	}
	db_path = join2(db_dir, "index.sqlite");
	CHECK(db_path != NULL);

	make_dirs(root, "sub");
	make_file(root, "a.txt", "alpha");
	make_file(root, "sub/b.txt", "beta");
	make_file(root, ".gitignore", "*.log\n");
	make_file(root, "skip.log", "nope");
	/* on disk but missing from the pre-existing DB: background scan
	 * must add it */
	make_file(root, "late.txt", "late-arriving");

	/* pre-populate a previous run's index, incl. a stale ghost row */
	db = launcher_database_open(db_path);
	CHECK(db != NULL);
	{
		char *a_path = join2(root, "a.txt");
		char *b_path = join2(root, "sub/b.txt");
		char *ghost_path = join2(root, "ghost.txt");
		launcher_file_record records[] = {
			{.path = a_path, .basename = "a.txt", .parent_path = root,
			 .extension = "txt", .kind = LAUNCHER_ENTRY_FILE,
			 .size_bytes = 5, .mtime_ns = 10, .device_id = 1,
			 .inode_number = 11, .indexed_at_ns = 100},
			{.path = b_path, .basename = "b.txt",
			 .parent_path = NULL, .extension = "txt",
			 .kind = LAUNCHER_ENTRY_FILE, .size_bytes = 4,
			 .mtime_ns = 20, .device_id = 1, .inode_number = 12,
			 .indexed_at_ns = 100},
			{.path = ghost_path, .basename = "ghost.txt",
			 .parent_path = root, .extension = "txt",
			 .kind = LAUNCHER_ENTRY_FILE, .size_bytes = 3,
			 .mtime_ns = 30, .device_id = 1, .inode_number = 13,
			 .indexed_at_ns = 100},
		};

		/* parent_path for b must not be NULL (validated): fill it */
		records[1].parent_path = join2(root, "sub");
		CHECK(launcher_database_upsert_many(db, records, 3));
		free((void *)records[1].parent_path);
		free(a_path);
		free(b_path);
		free(ghost_path);
	}
	launcher_database_close(db);

	/* --- init: existing index available before any scan/start --- */
	config = system_config(root, db_path);
	system = launcher_index_system_create(&config);
	CHECK(system != NULL);
	CHECK(launcher_index_system_init(system));
	CHECK(launcher_index_system_get_status(system, &status));
	CHECK(status.state == LAUNCHER_INDEX_SYSTEM_READY);
	CHECK(status.initialized);
	CHECK(status.restored_existing_index);
	CHECK(!status.scan_completed);
	CHECK(launcher_index_system_snapshot(system, &entries));
	CHECK(entries.len == 3); /* a, b, ghost from the old DB */
	CHECK(snapshot_has(&entries, root, "a.txt"));
	CHECK(snapshot_has(&entries, root, "ghost.txt"));
	CHECK(!snapshot_has(&entries, root, "late.txt"));
	launcher_scan_results_free(&entries);
	CHECK(status.database_bytes > 0);
	CHECK(status.process_rss_bytes > 0);

	/* --- start: background scan fills the gaps, removes the ghost --- */
	CHECK(launcher_index_system_start(system));
	CHECK(wait_for_state(system, LAUNCHER_INDEX_SYSTEM_WATCHING, 1000));
	CHECK(launcher_index_system_get_status(system, &status));
	CHECK(status.scan_completed);
	CHECK(status.scan_duration_ns > 0);
	CHECK(status.watches_active >= 2); /* root + sub */
	CHECK(launcher_index_system_snapshot(system, &entries));
	CHECK(snapshot_has(&entries, root, "late.txt"));
	CHECK(snapshot_has(&entries, root, "a.txt"));
	CHECK(!snapshot_has(&entries, root, "ghost.txt"));
	CHECK(!snapshot_has(&entries, root, "skip.log"));
	launcher_scan_results_free(&entries);

	/* --- incremental changes become searchable without restart --- */
	make_file(root, "sub/new.txt", "new!");
	CHECK(wait_for_snapshot(system, root, "sub/new.txt", true, 500));
	CHECK(launcher_index_system_snapshot(system, &entries));
	CHECK(engine_finds_snapshot(&entries, "new.txt", "sub/new.txt"));
	launcher_scan_results_free(&entries);

	make_file(root, "a.txt", "alpha-longer");
	CHECK(wait_for_size(system, root, "a.txt", 12, 500));
	CHECK(launcher_index_system_snapshot(system, &entries));
	entry = snapshot_find(&entries, root, "a.txt");
	CHECK(entry != NULL && entry->size_bytes == 12);
	launcher_scan_results_free(&entries);

	path = join2(root, "sub/b.txt");
	CHECK(unlink(path) == 0);
	free(path);
	CHECK(wait_for_snapshot(system, root, "sub/b.txt", false, 500));

	path = join2(root, "a.txt");
	{
		char *renamed = join2(root, "renamed.txt");

		CHECK(rename(path, renamed) == 0);
		free(renamed);
	}
	free(path);
	CHECK(wait_for_snapshot(system, root, "renamed.txt", true, 500));
	CHECK(wait_for_snapshot(system, root, "a.txt", false, 500));

	/* status reports live resource consumption */
	CHECK(launcher_index_system_get_status(system, &status));
	CHECK(status.indexed_entries >= 3);
	CHECK(status.process_cpu_seconds >= 0.0);
	CHECK(status.database_bytes > 0);
	CHECK(status.snapshot_generation >= 2);

	/* graceful stop (twice), then restart preserves the index */
	launcher_index_system_stop(system);
	launcher_index_system_stop(system);
	CHECK(launcher_index_system_get_status(system, &status));
	CHECK(status.state == LAUNCHER_INDEX_SYSTEM_STOPPED);
	launcher_index_system_destroy(system);
	system = NULL;
	free_system_config(&config);

	config = system_config(root, db_path);
	system = launcher_index_system_create(&config);
	CHECK(system != NULL);
	CHECK(launcher_index_system_init(system));
	CHECK(launcher_index_system_snapshot(system, &entries));
	CHECK(snapshot_has(&entries, root, "renamed.txt"));
	CHECK(snapshot_has(&entries, root, "sub/new.txt"));
	CHECK(!snapshot_has(&entries, root, "sub/b.txt"));
	CHECK(!snapshot_has(&entries, root, "a.txt"));
	launcher_scan_results_free(&entries);
	launcher_index_system_destroy(system);
	free_system_config(&config);

	remove_db_files(db_path);
	remove_tree(root);
	remove_tree(db_dir);
	free(db_path);
	free(db_dir);
	free(root);

	if (failures != 0) {
		fprintf(stderr, "test_index_system: %d check(s) failed\n", failures);
		return 1;
	}
	printf("test_index_system: all checks passed\n");
	return 0;
}
