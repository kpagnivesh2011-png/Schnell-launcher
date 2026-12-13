/* Tests for launcher/watcher.h inotify incremental updates. */

#include <dirent.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "launcher/database.h"
#include "launcher/indexer.h"
#include "launcher/memory.h"
#include "launcher/search.h"
#include "launcher/watcher.h"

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

struct get_capture {
	bool found;
	int64_t size_bytes;
	launcher_entry_kind kind;
	uint64_t inode_number;
};

static void capture_get(void *ctx, const launcher_file_record *record)
{
	struct get_capture *cap = ctx;

	cap->found = true;
	cap->size_bytes = record->size_bytes;
	cap->kind = record->kind;
	cap->inode_number = record->inode_number;
}

static bool db_has(launcher_database *db, const char *root, const char *rel,
		   struct get_capture *cap)
{
	char *path = join2(root, rel);
	bool found;

	memset(cap, 0, sizeof(*cap));
	found = launcher_database_get(db, path, capture_get, cap);
	free(path);
	return found;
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

/* Build a search engine from the live database contents: the
 * "searchable without restarting" check (watcher and DB stay up). */
struct engine_load {
	char **texts;
	char **titles;
	launcher_result_type *types;
	size_t count;
};

static void capture_for_engine(void *ctx, const launcher_file_record *record)
{
	struct engine_load *load = ctx;
	char **texts = realloc(load->texts, (load->count + 1) * sizeof(*texts));
	char **titles =
		realloc(load->titles, (load->count + 1) * sizeof(*titles));
	launcher_result_type *types = realloc(
		load->types, (load->count + 1) * sizeof(*types));

	if (texts == NULL || titles == NULL || types == NULL) {
		free(texts);
		free(titles);
		free(types);
		return;
	}
	load->texts = texts;
	load->titles = titles;
	load->types = types;
	load->texts[load->count] = launcher_strdup(record->path);
	load->titles[load->count] = launcher_strdup(record->basename);
	load->types[load->count] =
		record->kind == LAUNCHER_ENTRY_DIRECTORY
			? LAUNCHER_RESULT_DIRECTORY
			: LAUNCHER_RESULT_FILE;
	load->count++;
}

static void engine_load_free(struct engine_load *load)
{
	size_t i;

	for (i = 0; i < load->count; i++) {
		free(load->texts[i]);
		free(load->titles[i]);
	}
	free(load->texts);
	free(load->titles);
	free(load->types);
	memset(load, 0, sizeof(*load));
}

static bool engine_finds(launcher_database *db, const char *query,
			 const char *path_suffix)
{
	struct engine_load load = {0};
	launcher_search_engine *engine;
	launcher_result results[8];
	launcher_candidate *specs;
	uint64_t generation = 0;
	size_t count = 0;
	size_t i;
	bool found = false;

	if (!launcher_database_list(db, capture_for_engine, &load)) {
		engine_load_free(&load);
		return false;
	}
	specs = calloc(load.count > 0 ? load.count : 1, sizeof(*specs));
	engine = launcher_search_create(8);
	if (specs == NULL || engine == NULL) {
		free(specs);
		launcher_search_destroy(engine);
		engine_load_free(&load);
		return false;
	}
	for (i = 0; i < load.count; i++) {
		specs[i].id = (uint64_t)i + 1;
		specs[i].text = load.texts[i];
		specs[i].title = load.titles[i];
		specs[i].subtitle = "";
		specs[i].type = load.types[i];
	}
	if (!launcher_search_register_collection(engine, specs, load.count) ||
	    !launcher_search_start(engine) ||
	    launcher_search_submit(engine, query) == 0 ||
	    !launcher_search_wait_results(engine, results, 8, &generation,
					  &count, 5000)) {
		free(specs);
		launcher_search_destroy(engine);
		engine_load_free(&load);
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
	engine_load_free(&load);
	return found;
}

struct fixture {
	char *root;
	char *db_dir;
	char *db_path;
	launcher_database *db;
	launcher_watcher *watcher;
};

static bool fixture_init(struct fixture *fx, const char *prefix)
{
	launcher_scan_config config;
	const char *roots[1];
	launcher_array entries = {0};
	launcher_scan_stats scan_stats;

	memset(fx, 0, sizeof(*fx));
	fx->root = make_temp_dir(prefix);
	fx->db_dir = make_temp_dir("launcher-watch-db-");
	if (fx->root == NULL || fx->db_dir == NULL) {
		return false;
	}
	fx->db_path = join2(fx->db_dir, "index.sqlite");
	roots[0] = fx->root;

	config = launcher_scan_config_default();
	config.roots = roots;
	config.root_count = 1;

	if (!launcher_scan(&config, &entries, &scan_stats)) {
		launcher_scan_results_free(&entries);
		return false;
	}
	fx->db = launcher_database_open(fx->db_path);
	if (fx->db == NULL ||
	    !launcher_database_upsert_entries(fx->db, &entries, 1000)) {
		launcher_scan_results_free(&entries);
		launcher_database_close(fx->db);
		fx->db = NULL;
		return false;
	}
	launcher_scan_results_free(&entries);

	fx->watcher = launcher_watcher_create(&config);
	if (fx->watcher == NULL ||
	    !launcher_watcher_attach_database(fx->watcher, fx->db) ||
	    !launcher_watcher_register_tree(fx->watcher, fx->root)) {
		return false;
	}
	return true;
}

static void fixture_destroy(struct fixture *fx)
{
	launcher_watcher_destroy(fx->watcher);
	launcher_database_close(fx->db);
	if (fx->db_path != NULL) {
		char *wal = with_suffix(fx->db_path, "-wal");
		char *shm = with_suffix(fx->db_path, "-shm");

		unlink(wal);
		unlink(shm);
		free(wal);
		free(shm);
		unlink(fx->db_path);
	}
	remove_tree(fx->root);
	remove_tree(fx->db_dir);
	free(fx->db_path);
	free(fx->db_dir);
	free(fx->root);
}

static void test_create_modify_delete(void)
{
	struct fixture fx;
	struct get_capture cap;

	if (!fixture_init(&fx, "launcher-watch-basic-")) {
		CHECK(false);
		return;
	}
	make_dirs(fx.root, "sub");
	make_file(fx.root, ".gitignore", "*.log\n");
	/* rebuild watcher now that .gitignore exists in the tree */
	launcher_watcher_destroy(fx.watcher);
	{
		launcher_scan_config config = launcher_scan_config_default();
		const char *roots[1] = {fx.root};

		config.roots = roots;
		config.root_count = 1;
		fx.watcher = launcher_watcher_create(&config);
		CHECK(fx.watcher != NULL);
		CHECK(launcher_watcher_attach_database(fx.watcher, fx.db));
		CHECK(launcher_watcher_register_tree(fx.watcher, fx.root));
	}

	/* creation is indexed without any restart */
	make_file(fx.root, "sub/new.txt", "hello");
	CHECK(launcher_watcher_poll(fx.watcher, 2000) > 0);
	CHECK(db_has(fx.db, fx.root, "sub/new.txt", &cap));
	CHECK(cap.size_bytes == 5 && cap.kind == LAUNCHER_ENTRY_FILE);
	/* and immediately searchable from the live database */
	CHECK(engine_finds(fx.db, "new.txt", "sub/new.txt"));

	/* ignored creations are not indexed */
	make_file(fx.root, "sub/skip.log", "x");
	CHECK(launcher_watcher_poll(fx.watcher, 2000) > 0);
	CHECK(!db_has(fx.db, fx.root, "sub/skip.log", &cap));

	/* modification updates metadata */
	make_file(fx.root, "sub/new.txt", "hello world!");
	CHECK(launcher_watcher_poll(fx.watcher, 2000) > 0);
	CHECK(db_has(fx.db, fx.root, "sub/new.txt", &cap));
	CHECK(cap.size_bytes == 12);

	/* create+modify+delete within one batch leaves no stale row */
	make_file(fx.root, "sub/transient.txt", "x");
	{
		char *path = join2(fx.root, "sub/transient.txt");

		unlink(path);
		free(path);
	}
	CHECK(launcher_watcher_poll(fx.watcher, 2000) > 0);
	CHECK(!db_has(fx.db, fx.root, "sub/transient.txt", &cap));

	/* deletion removes the row */
	{
		char *path = join2(fx.root, "sub/new.txt");

		CHECK(unlink(path) == 0);
		free(path);
	}
	CHECK(launcher_watcher_poll(fx.watcher, 2000) > 0);
	CHECK(!db_has(fx.db, fx.root, "sub/new.txt", &cap));

	fixture_destroy(&fx);
}

static void test_directory_creation_and_recursion(void)
{
	struct fixture fx;
	struct get_capture cap;

	if (!fixture_init(&fx, "launcher-watch-dirs-")) {
		CHECK(false);
		return;
	}
	make_dirs(fx.root, "fresh/inner");
	make_file(fx.root, "fresh/inner/deep.txt", "deep");
	make_file(fx.root, "fresh/top.txt", "top");
	CHECK(launcher_watcher_poll(fx.watcher, 2000) > 0);
	CHECK(db_has(fx.db, fx.root, "fresh", &cap));
	CHECK(cap.kind == LAUNCHER_ENTRY_DIRECTORY);
	CHECK(db_has(fx.db, fx.root, "fresh/inner/deep.txt", &cap));
	CHECK(db_has(fx.db, fx.root, "fresh/top.txt", &cap));

	/* watches were registered recursively: later nested creates seen */
	make_file(fx.root, "fresh/inner/late.txt", "late");
	CHECK(launcher_watcher_poll(fx.watcher, 2000) > 0);
	CHECK(db_has(fx.db, fx.root, "fresh/inner/late.txt", &cap));

	fixture_destroy(&fx);
}

static void test_moves(void)
{
	struct fixture fx;
	struct get_capture cap;
	char *from;
	char *to;
	char *outside_root;

	if (!fixture_init(&fx, "launcher-watch-move-")) {
		CHECK(false);
		return;
	}
	make_dirs(fx.root, "srcdir/sub");
	make_file(fx.root, "srcdir/one.txt", "one");
	make_file(fx.root, "srcdir/sub/two.txt", "two!");
	/* index the new subtree through the watcher itself */
	CHECK(launcher_watcher_poll(fx.watcher, 2000) > 0);
	CHECK(db_has(fx.db, fx.root, "srcdir/one.txt", &cap));

	/* file rename */
	from = join2(fx.root, "srcdir/one.txt");
	to = join2(fx.root, "srcdir/uno.txt");
	CHECK(rename(from, to) == 0);
	free(from);
	free(to);
	CHECK(launcher_watcher_poll(fx.watcher, 2000) > 0);
	CHECK(!db_has(fx.db, fx.root, "srcdir/one.txt", &cap));
	CHECK(db_has(fx.db, fx.root, "srcdir/uno.txt", &cap));
	CHECK(cap.inode_number != 0);
	{
		launcher_scan_stats stats;
		launcher_watcher_stats wstats;

		CHECK(launcher_watcher_get_stats(fx.watcher, &wstats));
		(void)stats;
		CHECK(wstats.moves >= 1);
	}

	/* directory rename: whole subtree moves, watches follow */
	from = join2(fx.root, "srcdir");
	to = join2(fx.root, "moveddir");
	CHECK(rename(from, to) == 0);
	free(from);
	free(to);
	CHECK(launcher_watcher_poll(fx.watcher, 2000) > 0);
	CHECK(!db_has(fx.db, fx.root, "srcdir/uno.txt", &cap));
	CHECK(!db_has(fx.db, fx.root, "srcdir/sub/two.txt", &cap));
	CHECK(db_has(fx.db, fx.root, "moveddir/uno.txt", &cap));
	CHECK(db_has(fx.db, fx.root, "moveddir/sub/two.txt", &cap));

	/* creates inside the moved directory are still watched */
	make_file(fx.root, "moveddir/sub/three.txt", "3");
	CHECK(launcher_watcher_poll(fx.watcher, 2000) > 0);
	CHECK(db_has(fx.db, fx.root, "moveddir/sub/three.txt", &cap));

	/* move-in from outside and move-out to outside */
	outside_root = make_temp_dir("launcher-watch-outside-");
	CHECK(outside_root != NULL);
	if (outside_root != NULL) {
		char *outside_in = join2(outside_root, "incoming.txt");
		char *inside_in = join2(fx.root, "incoming.txt");
		char *inside_out = join2(fx.root, "moveddir/uno.txt");
		char *outside_out = join2(outside_root, "uno.txt");

		make_file(outside_root, "incoming.txt", "in");
		CHECK(rename(outside_in, inside_in) == 0);
		CHECK(rename(inside_out, outside_out) == 0);
		free(outside_in);
		free(inside_in);
		free(inside_out);
		free(outside_out);
		CHECK(launcher_watcher_poll(fx.watcher, 2000) > 0);
		CHECK(db_has(fx.db, fx.root, "incoming.txt", &cap));
		CHECK(!db_has(fx.db, fx.root, "moveddir/uno.txt", &cap));
		remove_tree(outside_root);
		free(outside_root);
	}

	fixture_destroy(&fx);
}

static void test_directory_delete_subtree(void)
{
	struct fixture fx;
	struct get_capture cap;
	char *dir;

	if (!fixture_init(&fx, "launcher-watch-rmdir-")) {
		CHECK(false);
		return;
	}
	make_dirs(fx.root, "gone/sub");
	make_file(fx.root, "gone/sub/file.txt", "x");
	CHECK(launcher_watcher_poll(fx.watcher, 2000) > 0);
	CHECK(db_has(fx.db, fx.root, "gone/sub/file.txt", &cap));

	dir = join2(fx.root, "gone");
	remove_tree(dir);
	free(dir);
	CHECK(launcher_watcher_poll(fx.watcher, 2000) > 0);
	CHECK(!db_has(fx.db, fx.root, "gone/sub/file.txt", &cap));
	CHECK(!db_has(fx.db, fx.root, "gone/sub", &cap));
	CHECK(!db_has(fx.db, fx.root, "gone", &cap));

	fixture_destroy(&fx);
}

static void test_reconcile_and_overflow(void)
{
	struct fixture fx;
	struct get_capture cap;
	char *path;
	FILE *fp = fopen("/proc/sys/fs/inotify/max_queued_events", "r");
	long limit = 16384;
	int i;

	if (fp != NULL) {
		if (fscanf(fp, "%ld", &limit) != 1) {
			limit = 16384;
		}
		fclose(fp);
	}

	if (!fixture_init(&fx, "launcher-watch-reconcile-")) {
		CHECK(false);
		return;
	}
	make_file(fx.root, "tracked.txt", "tracked");
	CHECK(launcher_watcher_poll(fx.watcher, 2000) > 0);
	CHECK(db_has(fx.db, fx.root, "tracked.txt", &cap));

	/* churn far past the kernel queue limit without polling */
	for (i = 0; i < limit + 2048; i++) {
		char name[64];
		char *churn;

		snprintf(name, sizeof(name), "churn%ld.txt", (long)i);
		churn = join2(fx.root, name);
		{
			FILE *cf = fopen(churn, "w");

			if (cf != NULL) {
				fclose(cf);
			}
		}
		unlink(churn);
		free(churn);
	}
	/* a real change made while events were being lost */
	make_file(fx.root, "missed.txt", "missed");
	path = join2(fx.root, "tracked.txt");
	CHECK(unlink(path) == 0);
	free(path);

	CHECK(launcher_watcher_poll(fx.watcher, 5000) > 0);
	{
		launcher_watcher_stats wstats;

		CHECK(launcher_watcher_get_stats(fx.watcher, &wstats));
		CHECK(wstats.overflows >= 1);
		CHECK(wstats.reconciliations >= 1);
	}
	/* recovery rescan: missed file present, deleted file gone */
	CHECK(db_has(fx.db, fx.root, "missed.txt", &cap));
	CHECK(!db_has(fx.db, fx.root, "tracked.txt", &cap));

	/* watcher still works after recovery */
	make_file(fx.root, "after.txt", "after");
	CHECK(launcher_watcher_poll(fx.watcher, 2000) > 0);
	CHECK(db_has(fx.db, fx.root, "after.txt", &cap));

	fixture_destroy(&fx);
}

static void test_async_watcher(void)
{
	struct fixture fx;
	struct get_capture cap;
	int tries;
	bool found = false;

	if (!fixture_init(&fx, "launcher-watch-async-")) {
		CHECK(false);
		return;
	}
	CHECK(launcher_watcher_start(fx.watcher));
	make_file(fx.root, "async.txt", "async");
	for (tries = 0; tries < 500 && !found; tries++) {
		struct timespec ts = {0, 10 * 1000 * 1000};

		nanosleep(&ts, NULL);
		found = db_has(fx.db, fx.root, "async.txt", &cap);
	}
	CHECK(found);
	launcher_watcher_stop(fx.watcher);
	/* graceful: the watcher can be started again after a stop */
	CHECK(launcher_watcher_start(fx.watcher));
	launcher_watcher_stop(fx.watcher);

	fixture_destroy(&fx);
}

int main(void)
{
	test_create_modify_delete();
	test_directory_creation_and_recursion();
	test_moves();
	test_directory_delete_subtree();
	test_reconcile_and_overflow();
	test_async_watcher();

	if (failures != 0) {
		fprintf(stderr, "test_watcher: %d check(s) failed\n", failures);
		return 1;
	}
	printf("test_watcher: all checks passed\n");
	return 0;
}
