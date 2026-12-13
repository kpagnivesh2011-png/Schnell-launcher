/* Tests for launcher/database.h SQLite file-index storage. */

#include <sqlite3.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "launcher/database.h"
#include "launcher/indexer.h"
#include "launcher/memory.h"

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

static char *make_temp_dir(void)
{
	char *root = launcher_strdup("/tmp/opencode/launcher-db-test-XXXXXX");

	if (root == NULL || mkdtemp(root) == NULL) {
		free(root);
		return NULL;
	}
	return root;
}

static void remove_db_files(const char *db_path)
{
	char *wal = with_suffix(db_path, "-wal");
	char *shm = with_suffix(db_path, "-shm");

	unlink(wal);
	unlink(shm);
	free(wal);
	free(shm);
	unlink(db_path);
}

struct captured {
	char *path;
	char *basename;
	char *parent_path;
	char *extension;
	launcher_entry_kind kind;
	int64_t size_bytes;
	int64_t mtime_ns;
	uint64_t device_id;
	uint64_t inode_number;
	int64_t indexed_at_ns;
	uint64_t id;
	bool extension_was_null;
};

static void capture_free(struct captured *cap)
{
	free(cap->path);
	free(cap->basename);
	free(cap->parent_path);
	free(cap->extension);
	memset(cap, 0, sizeof(*cap));
}

static void capture_record(void *ctx, const launcher_file_record *record)
{
	struct captured *cap = ctx;

	cap->path = launcher_strdup(record->path != NULL ? record->path : "");
	cap->basename =
		launcher_strdup(record->basename != NULL ? record->basename : "");
	cap->parent_path = launcher_strdup(
		record->parent_path != NULL ? record->parent_path : "");
	cap->extension_was_null = record->extension == NULL;
	cap->extension =
		record->extension != NULL ? launcher_strdup(record->extension) : NULL;
	cap->kind = record->kind;
	cap->size_bytes = record->size_bytes;
	cap->mtime_ns = record->mtime_ns;
	cap->device_id = record->device_id;
	cap->inode_number = record->inode_number;
	cap->indexed_at_ns = record->indexed_at_ns;
	cap->id = record->id;
}

static bool get_one(launcher_database *db, const char *path,
		    struct captured *cap)
{
	memset(cap, 0, sizeof(*cap));
	return launcher_database_get(db, path, capture_record, cap);
}

struct list_capture {
	struct captured items[8];
	size_t count;
};

static void capture_list(void *ctx, const launcher_file_record *record)
{
	struct list_capture *list = ctx;

	if (list->count < sizeof(list->items) / sizeof(list->items[0])) {
		capture_record(&list->items[list->count], record);
	}
	list->count++;
}

static void list_free(struct list_capture *list)
{
	size_t i;

	for (i = 0; i < list->count && i < 8; i++) {
		capture_free(&list->items[i]);
	}
	memset(list, 0, sizeof(*list));
}

static bool raw_set_user_version(const char *path, int version)
{
	sqlite3 *raw = NULL;
	char sql[64];
	bool ok;

	if (sqlite3_open(path, &raw) != SQLITE_OK) {
		sqlite3_close(raw);
		return false;
	}
	snprintf(sql, sizeof(sql), "PRAGMA user_version=%d", version);
	ok = sqlite3_exec(raw, sql, NULL, NULL, NULL) == SQLITE_OK;
	sqlite3_close(raw);
	return ok;
}

static bool raw_schema_has(const char *path, const char *name)
{
	sqlite3 *raw = NULL;
	sqlite3_stmt *stmt = NULL;
	bool found = false;

	if (sqlite3_open(path, &raw) != SQLITE_OK) {
		sqlite3_close(raw);
		return false;
	}
	if (sqlite3_prepare_v2(
		    raw,
		    "SELECT name FROM sqlite_master WHERE name=?1", -1, &stmt,
		    NULL) == SQLITE_OK) {
		sqlite3_bind_text(stmt, 1, name, -1, SQLITE_TRANSIENT);
		found = sqlite3_step(stmt) == SQLITE_ROW;
	}
	sqlite3_finalize(stmt);
	sqlite3_close(raw);
	return found;
}

static const launcher_file_record base_records[] = {
	{.path = "/home/u/notes.txt", .basename = "notes.txt",
	 .parent_path = "/home/u", .extension = "txt",
	 .kind = LAUNCHER_ENTRY_FILE, .size_bytes = 42,
	 .mtime_ns = 1000, .device_id = 7, .inode_number = 99,
	 .indexed_at_ns = 555},
	{.path = "/home/u/projects", .basename = "projects",
	 .parent_path = "/home/u", .extension = NULL,
	 .kind = LAUNCHER_ENTRY_DIRECTORY, .size_bytes = 4096,
	 .mtime_ns = 2000, .device_id = 7, .inode_number = 100,
	 .indexed_at_ns = 555},
	{.path = "/home/u/link", .basename = "link", .parent_path = "/home/u",
	 .extension = NULL, .kind = LAUNCHER_ENTRY_SYMLINK, .size_bytes = 4,
	 .mtime_ns = 3000, .device_id = 7, .inode_number = 101,
	 .indexed_at_ns = 555},
};

static void test_crud_and_restart(const char *root, const char *db_path)
{
	launcher_database *db = launcher_database_open(db_path);
	struct captured cap;
	struct list_capture list = {0};
	size_t count = 99;
	launcher_file_record updated = base_records[0];

	CHECK(db != NULL);
	if (db == NULL) {
		return;
	}
	CHECK(launcher_database_schema_version(db) == 3);
	CHECK(!launcher_database_recovered_corruption(db));
	CHECK(launcher_database_integrity_check(db));
	CHECK(launcher_database_count(db, &count) && count == 0);
	CHECK(raw_schema_has(db_path, "files"));
	CHECK(!raw_schema_has(db_path, "files_basename_idx")); /* dropped in v3 */
	CHECK(!raw_schema_has(db_path, "files_parent_idx")); /* dropped in v3 */
	CHECK(!raw_schema_has(db_path, "files_kind_idx")); /* dropped in v3 */

	/* batch insert */
	CHECK(launcher_database_upsert_many(db, base_records, 3));
	CHECK(launcher_database_count(db, &count) && count == 3);

	/* get round-trips every field */
	CHECK(get_one(db, "/home/u/notes.txt", &cap));
	CHECK(cap.path != NULL && strcmp(cap.path, "/home/u/notes.txt") == 0);
	CHECK(cap.basename != NULL && strcmp(cap.basename, "notes.txt") == 0);
	CHECK(cap.parent_path != NULL &&
	      strcmp(cap.parent_path, "/home/u") == 0);
	CHECK(cap.extension != NULL && strcmp(cap.extension, "txt") == 0);
	CHECK(cap.kind == LAUNCHER_ENTRY_FILE);
	CHECK(cap.size_bytes == 42 && cap.mtime_ns == 1000);
	CHECK(cap.device_id == 7 && cap.inode_number == 99);
	CHECK(cap.indexed_at_ns == 555 && cap.id != 0);
	capture_free(&cap);

	/* NULL extension stays NULL */
	CHECK(get_one(db, "/home/u/projects", &cap));
	CHECK(cap.extension_was_null && cap.extension == NULL);
	CHECK(cap.kind == LAUNCHER_ENTRY_DIRECTORY);
	capture_free(&cap);

	/* missing path */
	CHECK(!get_one(db, "/home/u/absent", &cap));
	capture_free(&cap);

	/* list is path-ordered and complete */
	CHECK(launcher_database_list(db, capture_list, &list));
	CHECK(list.count == 3);
	if (list.count == 3) {
		CHECK(strcmp(list.items[0].path, "/home/u/link") == 0);
		CHECK(strcmp(list.items[1].path, "/home/u/notes.txt") == 0);
		CHECK(strcmp(list.items[2].path, "/home/u/projects") == 0);
	}
	list_free(&list);

	/* upsert updates in place (no duplicate row) */
	updated.size_bytes = 43;
	updated.mtime_ns = 4000;
	updated.indexed_at_ns = 777;
	CHECK(launcher_database_upsert_many(db, &updated, 1));
	CHECK(launcher_database_count(db, &count) && count == 3);
	CHECK(get_one(db, "/home/u/notes.txt", &cap));
	CHECK(cap.size_bytes == 43 && cap.mtime_ns == 4000 &&
	      cap.indexed_at_ns == 777);
	capture_free(&cap);

	/* batch delete */
	{
		const char *paths[] = {"/home/u/link", "/home/u/absent",
				       "/home/u/projects"};

		CHECK(launcher_database_delete_many(db, paths, 3));
	}
	CHECK(launcher_database_count(db, &count) && count == 1);
	CHECK(!get_one(db, "/home/u/link", &cap));
	capture_free(&cap);

	/* invalid batch is atomic: nothing from it is stored */
	{
		launcher_file_record bad[] = {
			{.path = "/home/u/new1", .basename = "new1",
			 .parent_path = "/home/u", .kind = LAUNCHER_ENTRY_FILE,
			 .indexed_at_ns = 1},
			{.path = NULL, .basename = "bad",
			 .parent_path = "/home/u", .kind = LAUNCHER_ENTRY_FILE,
			 .indexed_at_ns = 1},
			{.path = "/home/u/new2", .basename = "new2",
			 .parent_path = "/home/u", .kind = LAUNCHER_ENTRY_FILE,
			 .indexed_at_ns = 1},
		};

		CHECK(!launcher_database_upsert_many(db, bad, 3));
	}
	CHECK(launcher_database_count(db, &count) && count == 1);
	CHECK(!get_one(db, "/home/u/new1", &cap));
	capture_free(&cap);

	launcher_database_close(db);

	/* reopening restores the index (restart persistence) */
	db = launcher_database_open(db_path);
	CHECK(db != NULL);
	if (db != NULL) {
		CHECK(launcher_database_count(db, &count) && count == 1);
		CHECK(get_one(db, "/home/u/notes.txt", &cap));
		CHECK(cap.size_bytes == 43);
		capture_free(&cap);
		CHECK(launcher_database_clear(db));
		CHECK(launcher_database_count(db, &count) && count == 0);
		launcher_database_close(db);
	}
	(void)root;
}

static void test_upsert_entries(const char *db_path)
{
	launcher_database *db = launcher_database_open(db_path);
	launcher_array entries = {0};
	struct captured cap;
	size_t count = 0;
	size_t i;
	static const char *const paths[] = {
		"/tmp/tree/sub/deep/file.tar.gz",
		"/tmp/tree/.hidden",
		"/tmp/tree/plain",
	};

	CHECK(db != NULL);
	if (db == NULL) {
		return;
	}
	CHECK(launcher_array_init(&entries, sizeof(launcher_index_entry)));
	for (i = 0; i < 3; i++) {
		launcher_index_entry entry;

		entry.path = launcher_strdup(paths[i]);
		entry.basename = strrchr(entry.path, '/') + 1;
		entry.kind = i == 2 ? LAUNCHER_ENTRY_DIRECTORY : LAUNCHER_ENTRY_FILE;
		entry.hidden = i == 1;
		entry.size_bytes = (int64_t)(i + 1);
		entry.mtime_ns = 9000 + (int64_t)i;
		entry.device_id = 3;
		entry.inode_number = 100 + (uint64_t)i;
		CHECK(entry.path != NULL);
		CHECK(launcher_array_push(&entries, &entry));
	}
	CHECK(launcher_database_upsert_entries(db, &entries, 4242));
	CHECK(launcher_database_count(db, &count) && count == 3);

	/* derived parent/extension/basename are stored */
	CHECK(get_one(db, "/tmp/tree/sub/deep/file.tar.gz", &cap));
	CHECK(cap.basename != NULL && strcmp(cap.basename, "file.tar.gz") == 0);
	CHECK(cap.parent_path != NULL &&
	      strcmp(cap.parent_path, "/tmp/tree/sub/deep") == 0);
	CHECK(cap.extension != NULL && strcmp(cap.extension, "gz") == 0);
	CHECK(cap.indexed_at_ns == 4242 && cap.mtime_ns == 9000);
	capture_free(&cap);

	CHECK(get_one(db, "/tmp/tree/.hidden", &cap));
	CHECK(cap.extension_was_null); /* dotfile: no extension */
	capture_free(&cap);

	launcher_scan_results_free(&entries);
	launcher_database_close(db);
}

static void test_corruption_recovery(const char *db_path)
{
	launcher_database *db;
	FILE *fp;
	char *backup;
	size_t count = 99;

	db = launcher_database_open(db_path);
	CHECK(db != NULL);
	CHECK(launcher_database_upsert_many(db, base_records, 1));
	launcher_database_close(db);

	/* destroy the database file contents */
	fp = fopen(db_path, "wb");
	CHECK(fp != NULL);
	if (fp != NULL) {
		static const char garbage[] = "this is not a sqlite database";
		CHECK(fwrite(garbage, 1, sizeof(garbage) - 1, fp) ==
		      sizeof(garbage) - 1);
		fclose(fp);
	}

	db = launcher_database_open(db_path);
	CHECK(db != NULL);
	if (db == NULL) {
		return;
	}
	CHECK(launcher_database_recovered_corruption(db));
	CHECK(launcher_database_schema_version(db) == 3);
	CHECK(launcher_database_integrity_check(db));
	CHECK(launcher_database_count(db, &count) && count == 0);
	launcher_database_close(db);

	/* the corrupt bytes were preserved in a backup file */
	backup = with_suffix(db_path, ".corrupt");
	CHECK(access(backup, F_OK) == 0);
	free(backup);
}

/* ---------------- changelog (schema v2) ---------------- */

struct change_capture {
	struct {
		uint64_t seq;
		char *path;
		int deleted;
	} items[32];
	size_t count;
};

static void capture_change(void *ctx, const launcher_database_change *change)
{
	struct change_capture *capture = ctx;

	if (capture->count < 32) {
		capture->items[capture->count].seq = change->seq;
		capture->items[capture->count].path =
			launcher_strdup(change->path != NULL ? change->path : "");
		capture->items[capture->count].deleted = change->deleted;
	}
	capture->count++;
}

static void change_capture_free(struct change_capture *capture)
{
	size_t i;

	for (i = 0; i < capture->count && i < 32; i++) {
		free(capture->items[i].path);
	}
	memset(capture, 0, sizeof(*capture));
}

static bool raw_create_v1(const char *path)
{
	sqlite3 *raw = NULL;
	bool ok;

	if (sqlite3_open(path, &raw) != SQLITE_OK) {
		sqlite3_close(raw);
		return false;
	}
	ok = sqlite3_exec(
		     raw,
		     "CREATE TABLE files ("
		     " id INTEGER PRIMARY KEY,"
		     " path TEXT NOT NULL UNIQUE,"
		     " basename TEXT NOT NULL,"
		     " parent_path TEXT NOT NULL,"
		     " extension TEXT,"
		     " kind INTEGER NOT NULL,"
		     " size_bytes INTEGER,"
		     " mtime_ns INTEGER,"
		     " device_id INTEGER,"
		     " inode_number INTEGER,"
		     " indexed_at INTEGER NOT NULL);"
		     "INSERT INTO files(path,basename,parent_path,extension,"
		     "kind,size_bytes,mtime_ns,device_id,inode_number,"
		     "indexed_at) VALUES('/old/a.txt','a.txt','/old','txt',0,"
		     "3,10,1,11,100);"
		     "PRAGMA user_version=1;",
		     NULL, NULL, NULL) == SQLITE_OK;
	sqlite3_close(raw);
	return ok;
}

static void test_changelog_and_migration(const char *root)
{
	char *db_path = join2(root, "changes.sqlite");
	char *v1_path = join2(root, "v1.sqlite");
	launcher_database *db;
	uint64_t rev = 99;
	struct change_capture changes;
	const char *delete_path[] = {"/home/u/notes.txt"};
	size_t count = 0;

	CHECK(db_path != NULL && v1_path != NULL);
	db = launcher_database_open(db_path);
	CHECK(db != NULL);
	if (db == NULL) {
		free(db_path);
		free(v1_path);
		return;
	}
	CHECK(launcher_database_current_revision(db, &rev) && rev == 0);

	/* upserts log one entry per row, in order */
	CHECK(launcher_database_upsert_many(db, base_records, 3));
	CHECK(launcher_database_current_revision(db, &rev) && rev == 3);
	memset(&changes, 0, sizeof(changes));
	CHECK(launcher_database_changes_since(db, 0, capture_change,
					      &changes));
	CHECK(changes.count == 3);
	if (changes.count == 3) {
		CHECK(changes.items[0].seq == 1 && changes.items[0].deleted == 0);
		CHECK(strcmp(changes.items[0].path, "/home/u/notes.txt") == 0);
		CHECK(changes.items[2].seq == 3);
	}
	change_capture_free(&changes);

	/* delete logs a tombstone */
	CHECK(launcher_database_delete_many(db, delete_path, 1));
	memset(&changes, 0, sizeof(changes));
	CHECK(launcher_database_changes_since(db, 3, capture_change,
					      &changes));
	CHECK(changes.count == 1 && changes.items[0].deleted == 1 &&
	      strcmp(changes.items[0].path, "/home/u/notes.txt") == 0);
	change_capture_free(&changes);

	/* subtree delete logs every descendant */
	CHECK(launcher_database_upsert_many(db, base_records, 1));
	{
		static const launcher_file_record nested[] = {
			{.path = "/home/u/projects/a.txt",
			 .basename = "a.txt", .parent_path = "/home/u/projects",
			 .extension = "txt", .kind = LAUNCHER_ENTRY_FILE,
			 .size_bytes = 1, .mtime_ns = 1, .device_id = 7,
			 .inode_number = 201, .indexed_at_ns = 7},
			{.path = "/home/u/projects/b.txt",
			 .basename = "b.txt", .parent_path = "/home/u/projects",
			 .extension = "txt", .kind = LAUNCHER_ENTRY_FILE,
			 .size_bytes = 1, .mtime_ns = 1, .device_id = 7,
			 .inode_number = 202, .indexed_at_ns = 7},
		};

		CHECK(launcher_database_upsert_many(db, nested, 2));
		CHECK(launcher_database_current_revision(db, &rev));
		CHECK(launcher_database_delete_subtree(db, "/home/u/projects"));
		memset(&changes, 0, sizeof(changes));
		CHECK(launcher_database_changes_since(db, rev, capture_change,
						      &changes));
		CHECK(changes.count == 3); /* projects + a + b */
		change_capture_free(&changes);
	}

	/* prune drops consumed entries; revision itself is kept */
	CHECK(launcher_database_current_revision(db, &rev));
	CHECK(launcher_database_prune_changes(db, rev));
	memset(&changes, 0, sizeof(changes));
	CHECK(launcher_database_changes_since(db, 0, capture_change,
					      &changes));
	CHECK(changes.count == 0);
	change_capture_free(&changes);

	/* clear logs exactly one reset marker */
	CHECK(launcher_database_clear(db));
	memset(&changes, 0, sizeof(changes));
	CHECK(launcher_database_changes_since(db, rev, capture_change,
					      &changes));
	CHECK(changes.count == 1 && changes.items[0].deleted == 2);
	change_capture_free(&changes);

	launcher_database_close(db);

	/* v1 databases migrate in place with rows intact */
	CHECK(raw_create_v1(v1_path));
	db = launcher_database_open(v1_path);
	CHECK(db != NULL);
	if (db != NULL) {
		struct captured cap;

		CHECK(launcher_database_schema_version(db) == 3);
		CHECK(!launcher_database_recovered_corruption(db));
		CHECK(launcher_database_count(db, &count) && count == 1);
		CHECK(get_one(db, "/old/a.txt", &cap));
		CHECK(cap.path != NULL &&
		      strcmp(cap.path, "/old/a.txt") == 0);
		capture_free(&cap);
		CHECK(raw_schema_has(v1_path, "changes"));
		CHECK(raw_schema_has(v1_path, "meta"));
		CHECK(launcher_database_current_revision(db, &rev) && rev == 0);
		launcher_database_close(db);
	}

	remove_db_files(db_path);
	remove_db_files(v1_path);
	free(db_path);
	free(v1_path);
}

static void test_future_version_refused(const char *db_path)
{
	launcher_database *db;

	db = launcher_database_open(db_path);
	CHECK(db != NULL);
	if (db == NULL) {
		return;
	}
	CHECK(launcher_database_upsert_many(db, base_records, 1));
	launcher_database_close(db);

	CHECK(raw_set_user_version(db_path, 999));
	db = launcher_database_open(db_path);
	CHECK(db == NULL); /* refused, not silently destroyed */
	CHECK(access(db_path, F_OK) == 0);
}

int main(void)
{
	char *root = make_temp_dir();
	char *db_main;
	char *db_entries;
	char *db_corrupt;
	char *db_future;

	CHECK(root != NULL);
	if (root == NULL) {
		return 1;
	}
	db_main = join2(root, "index.sqlite");
	db_entries = join2(root, "entries.sqlite");
	db_corrupt = join2(root, "corrupt.sqlite");
	db_future = join2(root, "future.sqlite");
	CHECK(db_main != NULL && db_entries != NULL && db_corrupt != NULL &&
	      db_future != NULL);

	test_crud_and_restart(root, db_main);
	test_upsert_entries(db_entries);
	test_corruption_recovery(db_corrupt);
	test_future_version_refused(db_future);
	test_changelog_and_migration(root);

	remove_db_files(db_main);
	remove_db_files(db_entries);
	remove_db_files(db_corrupt);
	remove_db_files(db_future);
	{
		char *backup = with_suffix(db_corrupt, ".corrupt");

		unlink(backup);
		free(backup);
	}
	rmdir(root);
	free(db_main);
	free(db_entries);
	free(db_corrupt);
	free(db_future);
	free(root);

	if (failures != 0) {
		fprintf(stderr, "test_database: %d check(s) failed\n", failures);
		return 1;
	}
	printf("test_database: all checks passed\n");
	return 0;
}
