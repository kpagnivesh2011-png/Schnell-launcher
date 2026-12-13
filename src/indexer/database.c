/*
 * SQLite file-index storage. See launcher/database.h for the
 * schema, migration and recovery contract. All SQL is prepared
 * statements; writes run in batched transactions.
 */

#include "launcher/database.h"

#include <pthread.h>
#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "launcher/memory.h"

#define LAUNCHER_SCHEMA_VERSION 3

struct launcher_database {
	sqlite3 *conn;
	char *path; /* owned copy, for backup naming */
	bool recovered;
	int cached_schema_version; /* 0 = unknown; immutable once read */
	pthread_mutex_t mutex;
	bool mutex_ready;
};

/* ---------------- low-level helpers (lock held or pre-publish) ---------------- */

static bool exec_simple(sqlite3 *conn, const char *sql)
{
	sqlite3_stmt *stmt = NULL;
	int rc;

	if (sqlite3_prepare_v2(conn, sql, -1, &stmt, NULL) != SQLITE_OK) {
		return false;
	}
	rc = sqlite3_step(stmt);
	sqlite3_finalize(stmt);
	return rc == SQLITE_DONE || rc == SQLITE_ROW;
}

static bool pragma_int(sqlite3 *conn, const char *sql, long long *out)
{
	sqlite3_stmt *stmt = NULL;
	bool ok = false;

	if (sqlite3_prepare_v2(conn, sql, -1, &stmt, NULL) == SQLITE_OK &&
	    sqlite3_step(stmt) == SQLITE_ROW) {
		*out = sqlite3_column_int64(stmt, 0);
		ok = true;
	}
	sqlite3_finalize(stmt);
	return ok;
}

static bool get_user_version(sqlite3 *conn, int *out)
{
	long long value;

	if (!pragma_int(conn, "PRAGMA user_version", &value)) {
		return false;
	}
	*out = (int)value;
	return true;
}

static bool integrity_ok(sqlite3 *conn)
{
	sqlite3_stmt *stmt = NULL;
	bool any = false;
	bool ok = true;

	if (sqlite3_prepare_v2(conn, "PRAGMA integrity_check", -1, &stmt,
			       NULL) != SQLITE_OK) {
		sqlite3_finalize(stmt);
		return false;
	}
	for (;;) {
		int rc = sqlite3_step(stmt);

		if (rc == SQLITE_DONE) {
			break;
		}
		if (rc != SQLITE_ROW) {
			ok = false;
			break;
		}
		any = true;
		{
			const unsigned char *text = sqlite3_column_text(stmt, 0);

			if (text == NULL || strcmp((const char *)text, "ok") != 0) {
				ok = false;
				break;
			}
		}
	}
	sqlite3_finalize(stmt);
	return ok && any;
}

/* Cheaper startup validation than full integrity_check (measured
 * ~5x faster at 100k rows): catches header/index corruption early;
 * the public launcher_database_integrity_check() remains the full
 * check for explicit callers. */
static bool quick_ok(sqlite3 *conn)
{
	sqlite3_stmt *stmt = NULL;
	bool any = false;
	bool ok = true;

	if (sqlite3_prepare_v2(conn, "PRAGMA quick_check", -1, &stmt,
			       NULL) != SQLITE_OK) {
		sqlite3_finalize(stmt);
		return false;
	}
	for (;;) {
		int rc = sqlite3_step(stmt);

		if (rc == SQLITE_DONE) {
			break;
		}
		if (rc != SQLITE_ROW) {
			ok = false;
			break;
		}
		any = true;
		{
			const unsigned char *text = sqlite3_column_text(stmt, 0);

			if (text == NULL || strcmp((const char *)text, "ok") != 0) {
				ok = false;
				break;
			}
		}
	}
	sqlite3_finalize(stmt);
	return ok && any;
}

static bool schema_matches_v1(sqlite3 *conn)
{
	static const char *const expected[] = {
		"id", "path", "basename", "parent_path", "extension", "kind",
		"size_bytes", "mtime_ns", "device_id", "inode_number",
		"indexed_at",
	};
	sqlite3_stmt *stmt = NULL;
	size_t index = 0;
	bool ok = true;

	if (sqlite3_prepare_v2(conn, "PRAGMA table_info(files)", -1, &stmt,
			       NULL) != SQLITE_OK) {
		sqlite3_finalize(stmt);
		return false;
	}
	for (;;) {
		int rc = sqlite3_step(stmt);
		const unsigned char *name;

		if (rc == SQLITE_DONE) {
			break;
		}
		if (rc != SQLITE_ROW || index >= 11) {
			ok = false;
			break;
		}
		name = sqlite3_column_text(stmt, 1);
		if (name == NULL || strcmp((const char *)name, expected[index]) != 0) {
			ok = false;
			break;
		}
		index++;
	}
	sqlite3_finalize(stmt);
	return ok && index == 11;
}

static bool table_exists(sqlite3 *conn, const char *name)
{
	sqlite3_stmt *stmt = NULL;
	bool exists = false;

	if (sqlite3_prepare_v2(conn,
			       "SELECT 1 FROM sqlite_master WHERE type='table' "
			       "AND name=?1",
			       -1, &stmt, NULL) == SQLITE_OK) {
		sqlite3_bind_text(stmt, 1, name, -1, SQLITE_TRANSIENT);
		exists = sqlite3_step(stmt) == SQLITE_ROW;
	}
	sqlite3_finalize(stmt);
	return exists;
}

static bool schema_matches_v2(sqlite3 *conn)
{
	return schema_matches_v1(conn) &&
	       table_exists(conn, "changes") && table_exists(conn, "meta");
}

static bool create_schema_v3(sqlite3 *conn)
{
	static const char *const statements[] = {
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
		" indexed_at INTEGER NOT NULL)",
		"CREATE TABLE changes ("
		" seq INTEGER PRIMARY KEY,"
		" path TEXT NOT NULL,"
		" deleted INTEGER NOT NULL)",
		"CREATE TABLE meta ("
		" key TEXT PRIMARY KEY,"
		" value INTEGER NOT NULL)",
		"INSERT INTO meta(key,value) VALUES('rev',0)",
		"PRAGMA user_version=3",
	};
	size_t i;

	if (!exec_simple(conn, "BEGIN IMMEDIATE")) {
		return false;
	}
	for (i = 0; i < sizeof(statements) / sizeof(statements[0]); i++) {
		if (!exec_simple(conn, statements[i])) {
			exec_simple(conn, "ROLLBACK");
			return false;
		}
	}
	return exec_simple(conn, "COMMIT");
}

/* v1 -> v2: add the changelog and rev counter in place. Existing
 * rows are untouched; consumers baseline at the current rev after
 * a snapshot, so no backfill entries are needed. */
static bool migrate_v1_to_v2(sqlite3 *conn)
{
	static const char *const statements[] = {
		"CREATE TABLE changes ("
		" seq INTEGER PRIMARY KEY,"
		" path TEXT NOT NULL,"
		" deleted INTEGER NOT NULL)",
		"CREATE TABLE meta ("
		" key TEXT PRIMARY KEY,"
		" value INTEGER NOT NULL)",
		"INSERT INTO meta(key,value) VALUES('rev',0)",
		"PRAGMA user_version=2",
	};
	size_t i;

	if (!exec_simple(conn, "BEGIN IMMEDIATE")) {
		return false;
	}
	for (i = 0; i < sizeof(statements) / sizeof(statements[0]); i++) {
		if (!exec_simple(conn, statements[i])) {
			exec_simple(conn, "ROLLBACK");
			return false;
		}
	}
	return exec_simple(conn, "COMMIT") ||
	       (exec_simple(conn, "ROLLBACK"), false);
}

/* v2 -> v3: drop the basename/parent/kind secondary indexes.
 * No query in this codebase filters or orders by those columns
 * (verified: all reads are by path, path-ordered listings, or
 * full scans), so they were pure per-insert maintenance cost
 * (~35% of bulk upsert time). The UNIQUE(path) index remains. */
static bool migrate_v2_to_v3(sqlite3 *conn)
{
	static const char *const statements[] = {
		"DROP INDEX IF EXISTS files_basename_idx",
		"DROP INDEX IF EXISTS files_parent_idx",
		"DROP INDEX IF EXISTS files_kind_idx",
		"PRAGMA user_version=3",
	};
	size_t i;

	if (!exec_simple(conn, "BEGIN IMMEDIATE")) {
		return false;
	}
	for (i = 0; i < sizeof(statements) / sizeof(statements[0]); i++) {
		if (!exec_simple(conn, statements[i])) {
			exec_simple(conn, "ROLLBACK");
			return false;
		}
	}
	if (!exec_simple(conn, "COMMIT")) {
		exec_simple(conn, "ROLLBACK");
		return false;
	}
	return true;
}

static sqlite3 *open_sqlite(const char *path)
{
	sqlite3 *conn = NULL;

	if (sqlite3_open_v2(path, &conn,
			    SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE |
				    SQLITE_OPEN_FULLMUTEX,
			    NULL) != SQLITE_OK) {
		sqlite3_close(conn);
		return NULL;
	}
	sqlite3_busy_timeout(conn, 5000);
	/* WAL where the filesystem supports it (returns "memory" for
	 * :memory: and "delete" where WAL is unavailable; both work).
	 * synchronous=NORMAL is the standard WAL pairing. */
	exec_simple(conn, "PRAGMA journal_mode=WAL");
	exec_simple(conn, "PRAGMA synchronous=NORMAL");
	return conn;
}

static void remove_sidecars(const char *path)
{
	size_t len = strlen(path);
	char *sidecar = malloc(len + 5);

	if (sidecar == NULL) {
		return;
	}
	memcpy(sidecar, path, len);
	memcpy(sidecar + len, "-wal", 5);
	unlink(sidecar);
	memcpy(sidecar + len, "-shm", 5);
	unlink(sidecar);
	free(sidecar);
}

/* Rename the corrupt file aside ("<path>.corrupt", then -1, -2, …)
 * and open a fresh schema-v1 database in its place. */
static bool recover_corrupt(launcher_database *db)
{
	char *backup = NULL;
	size_t attempt;
	bool renamed = false;

	sqlite3_close(db->conn);
	db->conn = NULL;
	remove_sidecars(db->path);

	for (attempt = 0; attempt < 1000 && !renamed; attempt++) {
		char suffix[32];
		size_t path_len = strlen(db->path);
		size_t suffix_len;
		int written;

		if (attempt == 0) {
			written = snprintf(suffix, sizeof(suffix), ".corrupt");
		} else {
			written = snprintf(suffix, sizeof(suffix), ".corrupt-%zu",
					   attempt);
		}
		if (written < 0 || (size_t)written >= sizeof(suffix)) {
			return false;
		}
		suffix_len = (size_t)written;
		backup = malloc(path_len + suffix_len + 1);
		if (backup == NULL) {
			return false;
		}
		memcpy(backup, db->path, path_len);
		memcpy(backup + path_len, suffix, suffix_len + 1);
		if (access(backup, F_OK) != 0) {
			renamed = rename(db->path, backup) == 0;
		}
		free(backup);
		backup = NULL;
	}
	if (!renamed) {
		return false;
	}
	db->conn = open_sqlite(db->path);
	if (db->conn == NULL) {
		return false;
	}
	if (!create_schema_v3(db->conn)) {
		sqlite3_close(db->conn);
		db->conn = NULL;
		return false;
	}
	db->recovered = true;
	return true;
}

static void database_free(launcher_database *db)
{
	if (db == NULL) {
		return;
	}
	sqlite3_close(db->conn);
	free(db->path);
	if (db->mutex_ready) {
		pthread_mutex_destroy(&db->mutex);
	}
	free(db);
}

/* ---------------- open / migrate / recover ---------------- */

launcher_database *launcher_database_open(const char *path)
{
	launcher_database *db;
	int version = -1;

	if (path == NULL || path[0] == '\0') {
		return NULL;
	}
	db = calloc(1, sizeof(*db));
	if (db == NULL) {
		return NULL;
	}
	db->path = launcher_strdup(path);
	if (db->path == NULL || pthread_mutex_init(&db->mutex, NULL) != 0) {
		database_free(db);
		return NULL;
	}
	db->mutex_ready = true;

	db->conn = open_sqlite(path);
	if (db->conn == NULL) {
		database_free(db);
		return NULL;
	}

	if (!get_user_version(db->conn, &version)) {
		/* unreadable header: treat as corruption */
		if (!recover_corrupt(db)) {
			database_free(db);
			return NULL;
		}
		return db;
	}
	if (version > LAUNCHER_SCHEMA_VERSION) {
		/* from the future: refuse, leave the file untouched */
		database_free(db);
		return NULL;
	}
	if (version == LAUNCHER_SCHEMA_VERSION) {
		if (quick_ok(db->conn) && schema_matches_v2(db->conn)) {
			return db;
		}
		if (!recover_corrupt(db)) {
			database_free(db);
			return NULL;
		}
		return db;
	}
	if (version == 2) {
		/* v2 database: drop unused secondary indexes. */
		if (quick_ok(db->conn) && schema_matches_v2(db->conn) &&
		    migrate_v2_to_v3(db->conn)) {
			return db;
		}
		if (!recover_corrupt(db)) {
			database_free(db);
			return NULL;
		}
		return db;
	}
	if (version == 1) {
		/* v1 database: migrate changelog, then indexes. */
		if (quick_ok(db->conn) && schema_matches_v1(db->conn) &&
		    migrate_v1_to_v2(db->conn) &&
		    migrate_v2_to_v3(db->conn) &&
		    schema_matches_v2(db->conn)) {
			return db;
		}
		if (!recover_corrupt(db)) {
			database_free(db);
			return NULL;
		}
		return db;
	}
	/* version 0: brand-new database, or a foreign/legacy file */
	if (table_exists(db->conn, "files")) {
		if (!recover_corrupt(db)) {
			database_free(db);
			return NULL;
		}
		return db;
	}
	if (!quick_ok(db->conn) || !create_schema_v3(db->conn)) {
		if (!recover_corrupt(db)) {
			database_free(db);
			return NULL;
		}
	}
	return db;
}

void launcher_database_close(launcher_database *db)
{
	database_free(db);
}

int launcher_database_schema_version(launcher_database *db)
{
	int version = -1;

	if (db == NULL || db->conn == NULL) {
		return -1;
	}
	pthread_mutex_lock(&db->mutex);
	if (db->cached_schema_version > 0) {
		version = db->cached_schema_version;
	} else if (!get_user_version(db->conn, &version)) {
		version = -1;
	} else {
		db->cached_schema_version = version;
	}
	pthread_mutex_unlock(&db->mutex);
	return version;
}

bool launcher_database_recovered_corruption(launcher_database *db)
{
	return db != NULL && db->recovered;
}

bool launcher_database_integrity_check(launcher_database *db)
{
	bool ok;

	if (db == NULL || db->conn == NULL) {
		return false;
	}
	pthread_mutex_lock(&db->mutex);
	ok = integrity_ok(db->conn);
	pthread_mutex_unlock(&db->mutex);
	return ok;
}

/* ---------------- changelog helpers (mutex held, in txn) ---------------- */

/* Reserve `count` sequence numbers from the meta rev counter.
 * Returns the base (first issued seq is base+1). Rolling back the
 * surrounding transaction also rolls the counter back. */
static bool change_reserve_locked(launcher_database *db, size_t count,
				  uint64_t *out_base)
{
	sqlite3_stmt *stmt = NULL;
	sqlite3_int64 base = 0;
	bool ok = false;

	if (sqlite3_prepare_v2(db->conn,
			       "SELECT value FROM meta WHERE key='rev'", -1,
			       &stmt, NULL) == SQLITE_OK &&
	    sqlite3_step(stmt) == SQLITE_ROW) {
		base = sqlite3_column_int64(stmt, 0);
		ok = base >= 0 &&
		     (uint64_t)count <= (uint64_t)INT64_MAX - (uint64_t)base;
	}
	sqlite3_finalize(stmt);
	if (!ok) {
		return false;
	}
	if (sqlite3_prepare_v2(db->conn,
			       "UPDATE meta SET value=?1 WHERE key='rev'", -1,
			       &stmt, NULL) == SQLITE_OK) {
		sqlite3_bind_int64(stmt, 1, base + (sqlite3_int64)count);
		ok = sqlite3_step(stmt) == SQLITE_DONE;
	} else {
		ok = false;
	}
	sqlite3_finalize(stmt);
	if (ok) {
		*out_base = (uint64_t)base;
	}
	return ok;
}

static bool change_insert_locked(launcher_database *db, uint64_t seq,
				 const char *path, int deleted)
{
	sqlite3_stmt *stmt = NULL;
	bool ok = false;

	if (sqlite3_prepare_v2(db->conn,
			       "INSERT INTO changes(seq,path,deleted) "
			       "VALUES(?1,?2,?3)",
			       -1, &stmt, NULL) == SQLITE_OK) {
		sqlite3_bind_int64(stmt, 1, (sqlite3_int64)seq);
		sqlite3_bind_text(stmt, 2, path, -1, SQLITE_TRANSIENT);
		sqlite3_bind_int(stmt, 3, deleted);
		ok = sqlite3_step(stmt) == SQLITE_DONE;
	}
	sqlite3_finalize(stmt);
	return ok;
}

/* Collect (strdup'd) paths equal to `path` or under it (LIKE
 * pattern bind), in path order. Caller frees with
 * free_collected_paths(). The array is initialised here. */
static bool collect_matching_paths(sqlite3 *conn, const char *path,
				   const char *pattern,
				   launcher_array *out_paths)
{
	sqlite3_stmt *stmt = NULL;
	bool ok = true;

	memset(out_paths, 0, sizeof(*out_paths));
	if (!launcher_array_init(out_paths, sizeof(char *))) {
		return false;
	}
	if (sqlite3_prepare_v2(conn,
			       "SELECT path FROM files WHERE path=?1 OR "
			       "path LIKE ?2 ESCAPE '\\' ORDER BY path",
			       -1, &stmt, NULL) != SQLITE_OK) {
		ok = false;
	} else {
		sqlite3_bind_text(stmt, 1, path, -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(stmt, 2, pattern, -1, SQLITE_TRANSIENT);
		for (;;) {
			int rc = sqlite3_step(stmt);
			const unsigned char *text;
			char *copy;

			if (rc == SQLITE_DONE) {
				break;
			}
			if (rc != SQLITE_ROW) {
				ok = false;
				break;
			}
			text = sqlite3_column_text(stmt, 0);
			copy = launcher_strdup(text != NULL
						       ? (const char *)text
						       : "");
			if (copy == NULL ||
			    !launcher_array_push(out_paths, &copy)) {
				free(copy);
				ok = false;
				break;
			}
		}
	}
	sqlite3_finalize(stmt);
	if (!ok) {
		size_t i;

		for (i = 0; i < out_paths->len; i++) {
			free(((char **)out_paths->data)[i]);
		}
		launcher_array_deinit(out_paths);
	}
	return ok;
}

static void free_collected_paths(launcher_array *paths)
{
	size_t i;

	if (paths->elem_size == 0) {
		return;
	}
	for (i = 0; i < paths->len; i++) {
		free(((char **)paths->data)[i]);
	}
	launcher_array_deinit(paths);
}

static bool log_collected_paths(launcher_database *db,
				const launcher_array *paths, int deleted)
{
	uint64_t base = 0;
	size_t i;

	if (paths->len == 0) {
		return true;
	}
	if (!change_reserve_locked(db, paths->len, &base)) {
		return false;
	}
	for (i = 0; i < paths->len; i++) {
		const char *path = ((char **)paths->data)[i];

		if (!change_insert_locked(db, base + (uint64_t)i + 1, path,
					  deleted)) {
			return false;
		}
	}
	return true;
}

/* ---------------- writes (batched transactions) ---------------- */

static bool record_valid(const launcher_file_record *record)
{
	return record->path != NULL && record->basename != NULL &&
	       record->parent_path != NULL &&
	       (int)record->kind >= 0 &&
	       (int)record->kind <= (int)LAUNCHER_ENTRY_OTHER;
}

static bool upsert_many_locked(launcher_database *db,
			       const launcher_file_record *records,
			       size_t count)
{
	static const char sql[] =
		"INSERT INTO files(path,basename,parent_path,extension,kind,"
		"size_bytes,mtime_ns,device_id,inode_number,indexed_at) "
		"VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10) "
		"ON CONFLICT(path) DO UPDATE SET "
		"basename=excluded.basename,parent_path=excluded.parent_path,"
		"extension=excluded.extension,kind=excluded.kind,"
		"size_bytes=excluded.size_bytes,mtime_ns=excluded.mtime_ns,"
		"device_id=excluded.device_id,inode_number=excluded.inode_number,"
		"indexed_at=excluded.indexed_at";
	sqlite3_stmt *stmt = NULL;
	sqlite3_stmt *change_stmt = NULL;
	uint64_t change_base = 0;
	size_t i;
	bool ok = true;

	if (count == 0) {
		return true;
	}
	if (!exec_simple(db->conn, "BEGIN IMMEDIATE")) {
		return false;
	}
	if (!change_reserve_locked(db, count, &change_base) ||
	    sqlite3_prepare_v2(db->conn, sql, -1, &stmt, NULL) != SQLITE_OK ||
	    sqlite3_prepare_v2(db->conn,
			       "INSERT INTO changes(seq,path,deleted) "
			       "VALUES(?1,?2,0)",
			       -1, &change_stmt, NULL) != SQLITE_OK) {
		sqlite3_finalize(stmt);
		sqlite3_finalize(change_stmt);
		exec_simple(db->conn, "ROLLBACK");
		return false;
	}
	for (i = 0; i < count && ok; i++) {
		const launcher_file_record *r = &records[i];
		int rc;

		sqlite3_bind_int64(change_stmt, 1,
				   (sqlite3_int64)(change_base + (uint64_t)i + 1));
		sqlite3_bind_text(change_stmt, 2, r->path, -1,
				  SQLITE_TRANSIENT);
		ok = sqlite3_step(change_stmt) == SQLITE_DONE;
		sqlite3_reset(change_stmt);
		sqlite3_clear_bindings(change_stmt);
		if (!ok) {
			break;
		}
		sqlite3_bind_text(stmt, 1, r->path, -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(stmt, 2, r->basename, -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(stmt, 3, r->parent_path, -1, SQLITE_TRANSIENT);
		if (r->extension != NULL) {
			sqlite3_bind_text(stmt, 4, r->extension, -1,
					  SQLITE_TRANSIENT);
		} else {
			sqlite3_bind_null(stmt, 4);
		}
		sqlite3_bind_int(stmt, 5, (int)r->kind);
		sqlite3_bind_int64(stmt, 6, r->size_bytes);
		sqlite3_bind_int64(stmt, 7, r->mtime_ns);
		sqlite3_bind_int64(stmt, 8, (sqlite3_int64)r->device_id);
		sqlite3_bind_int64(stmt, 9, (sqlite3_int64)r->inode_number);
		sqlite3_bind_int64(stmt, 10, r->indexed_at_ns);
		rc = sqlite3_step(stmt);
		ok = rc == SQLITE_DONE;
		sqlite3_reset(stmt);
		sqlite3_clear_bindings(stmt);
	}
	sqlite3_finalize(stmt);
	sqlite3_finalize(change_stmt);
	if (!ok) {
		exec_simple(db->conn, "ROLLBACK");
		return false;
	}
	if (!exec_simple(db->conn, "COMMIT")) {
		exec_simple(db->conn, "ROLLBACK");
		return false;
	}
	return true;
}

bool launcher_database_upsert_many(launcher_database *db,
				   const launcher_file_record *records,
				   size_t count)
{
	size_t i;
	bool ok;

	if (db == NULL || db->conn == NULL || (count > 0 && records == NULL)) {
		return false;
	}
	for (i = 0; i < count; i++) {
		if (!record_valid(&records[i])) {
			return false; /* pre-validated: batch is atomic */
		}
	}
	pthread_mutex_lock(&db->mutex);
	ok = upsert_many_locked(db, records, count);
	pthread_mutex_unlock(&db->mutex);
	return ok;
}

static char *derive_parent(const char *path)
{
	const char *slash = strrchr(path, '/');
	char *parent;
	size_t len;

	if (slash == NULL) {
		return launcher_strdup(".");
	}
	if (slash == path) {
		return launcher_strdup("/");
	}
	len = (size_t)(slash - path);
	parent = malloc(len + 1);
	if (parent == NULL) {
		return NULL;
	}
	memcpy(parent, path, len);
	parent[len] = '\0';
	return parent;
}

bool launcher_database_upsert_entries(launcher_database *db,
				      const launcher_array *entries,
				      int64_t indexed_at_ns)
{
	launcher_file_record *records = NULL;
	char **parents = NULL;
	size_t i;
	bool ok = true;

	if (db == NULL || db->conn == NULL || entries == NULL ||
	    (entries->len > 0 && entries->elem_size != sizeof(launcher_index_entry))) {
		return false;
	}
	if (entries->len == 0) {
		return true;
	}
	records = calloc(entries->len, sizeof(*records));
	parents = calloc(entries->len, sizeof(*parents));
	if (records == NULL || parents == NULL) {
		ok = false;
	} else {
		const launcher_index_entry *items = entries->data;

		for (i = 0; i < entries->len && ok; i++) {
			const launcher_index_entry *entry = &items[i];
			const char *basename = entry->basename;
			const char *dot;

			if (entry->path == NULL) {
				ok = false;
				break;
			}
			if (basename == NULL) {
				const char *slash = strrchr(entry->path, '/');
				basename = slash != NULL ? slash + 1 : entry->path;
			}
			parents[i] = derive_parent(entry->path);
			if (parents[i] == NULL) {
				ok = false;
				break;
			}
			dot = strrchr(basename, '.');
			records[i].path = entry->path;
			records[i].basename = basename;
			records[i].parent_path = parents[i];
			records[i].extension =
				dot != NULL && dot != basename ? dot + 1 : NULL;
			records[i].kind = entry->kind;
			records[i].size_bytes = entry->size_bytes;
			records[i].mtime_ns = entry->mtime_ns;
			records[i].device_id = entry->device_id;
			records[i].inode_number = entry->inode_number;
			records[i].indexed_at_ns = indexed_at_ns;
			if (!record_valid(&records[i])) {
				ok = false;
			}
		}
	}
	if (ok) {
		pthread_mutex_lock(&db->mutex);
		ok = upsert_many_locked(db, records, entries->len);
		pthread_mutex_unlock(&db->mutex);
	}
	if (parents != NULL) {
		for (i = 0; i < entries->len; i++) {
			free(parents[i]);
		}
	}
	free(parents);
	free(records);
	return ok;
}

/* Escape a LIKE prefix: backslash-escape \, % and _. Caller frees. */
static char *escape_like_prefix(const char *prefix)
{
	size_t len = strlen(prefix);
	size_t escapes = 0;
	size_t i;
	char *result;
	char *cursor;

	for (i = 0; i < len; i++) {
		if (prefix[i] == '\\' || prefix[i] == '%' || prefix[i] == '_') {
			escapes++;
		}
	}
	result = malloc(len + escapes + 1);
	if (result == NULL) {
		return NULL;
	}
	cursor = result;
	for (i = 0; i < len; i++) {
		if (prefix[i] == '\\' || prefix[i] == '%' || prefix[i] == '_') {
			*cursor++ = '\\';
		}
		*cursor++ = prefix[i];
	}
	*cursor = '\0';
	return result;
}

/* Caller has begun a transaction (mutex held). Logs a delete
 * changelog entry for every removed row before deleting. */
static bool delete_subtree_in_tx(launcher_database *db, const char *path)
{
	char *escaped = escape_like_prefix(path);
	char *pattern;
	sqlite3_stmt *stmt = NULL;
	launcher_array affected = {0};
	size_t escaped_len;
	bool ok;

	if (escaped == NULL) {
		return false;
	}
	escaped_len = strlen(escaped);
	pattern = malloc(escaped_len + 3);
	if (pattern == NULL) {
		free(escaped);
		return false;
	}
	memcpy(pattern, escaped, escaped_len);
	memcpy(pattern + escaped_len, "/%", 3);
	free(escaped);

	ok = collect_matching_paths(db->conn, path, pattern, &affected) &&
	     log_collected_paths(db, &affected, 1);
	free_collected_paths(&affected);
	if (ok) {
		ok = sqlite3_prepare_v2(
			 db->conn,
			 "DELETE FROM files WHERE path=?1 OR path LIKE ?2 "
			 "ESCAPE '\\'",
			 -1, &stmt, NULL) == SQLITE_OK;
	}
	if (ok) {
		sqlite3_bind_text(stmt, 1, path, -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(stmt, 2, pattern, -1, SQLITE_TRANSIENT);
		ok = sqlite3_step(stmt) == SQLITE_DONE;
	}
	sqlite3_finalize(stmt);
	free(pattern);
	return ok;
}

bool launcher_database_delete_subtree(launcher_database *db, const char *path)
{
	bool ok;

	if (db == NULL || db->conn == NULL || path == NULL) {
		return false;
	}
	pthread_mutex_lock(&db->mutex);
	ok = exec_simple(db->conn, "BEGIN IMMEDIATE") &&
	     delete_subtree_in_tx(db, path) &&
	     exec_simple(db->conn, "COMMIT");
	if (!ok) {
		exec_simple(db->conn, "ROLLBACK");
	}
	pthread_mutex_unlock(&db->mutex);
	return ok;
}

bool launcher_database_move_path(launcher_database *db, const char *old_path,
				 const char *new_path)
{
	static const char update_sql[] =
		"UPDATE files SET "
		"path=CASE WHEN path=?1 THEN ?2 "
		"ELSE ?2 || substr(path, length(?1)+1) END, "
		"basename=CASE WHEN path=?1 THEN ?3 ELSE basename END, "
		"parent_path=CASE WHEN parent_path=?1 THEN ?6 "
		"WHEN parent_path LIKE ?4 ESCAPE '\\' "
		"THEN ?2 || substr(parent_path, length(?1)+1) "
		"ELSE parent_path END, "
		"extension=CASE WHEN path=?1 THEN ?5 ELSE extension END "
		"WHERE path=?1 OR path LIKE ?4 ESCAPE '\\'";
	sqlite3_stmt *stmt = NULL;
	char *escaped = NULL;
	char *pattern = NULL;
	char *new_parent = NULL;
	bool ok = false;

	if (db == NULL || db->conn == NULL || old_path == NULL ||
	    new_path == NULL || strcmp(old_path, new_path) == 0) {
		return false;
	}
	escaped = escape_like_prefix(old_path);
	new_parent = derive_parent(new_path);
	if (escaped == NULL || new_parent == NULL) {
		ok = false;
		goto out;
	}
	{
		size_t escaped_len = strlen(escaped);
		const char *new_base = strrchr(new_path, '/');
		const char *dot;

		pattern = malloc(escaped_len + 3);
		if (pattern == NULL) {
			goto out;
		}
		memcpy(pattern, escaped, escaped_len);
		memcpy(pattern + escaped_len, "/%", 3);
		new_base = new_base != NULL ? new_base + 1 : new_path;
		dot = strrchr(new_base, '.');

		pthread_mutex_lock(&db->mutex);
		if (!exec_simple(db->conn, "BEGIN IMMEDIATE")) {
			pthread_mutex_unlock(&db->mutex);
			goto out;
		}
		/* source must exist; destination subtree is replaced */
		{
			sqlite3_stmt *check = NULL;
			bool exists = false;

			if (sqlite3_prepare_v2(
				    db->conn,
				    "SELECT 1 FROM files WHERE path=?1", -1,
				    &check, NULL) == SQLITE_OK) {
				sqlite3_bind_text(check, 1, old_path, -1,
						  SQLITE_TRANSIENT);
				exists = sqlite3_step(check) == SQLITE_ROW;
			}
			sqlite3_finalize(check);
			if (!exists) {
				exec_simple(db->conn, "ROLLBACK");
				pthread_mutex_unlock(&db->mutex);
				goto out;
			}
		}
		ok = delete_subtree_in_tx(db, new_path) &&
		     sqlite3_prepare_v2(db->conn, update_sql, -1, &stmt,
					NULL) == SQLITE_OK;
		if (ok) {
			sqlite3_bind_text(stmt, 1, old_path, -1, SQLITE_TRANSIENT);
			sqlite3_bind_text(stmt, 2, new_path, -1, SQLITE_TRANSIENT);
			sqlite3_bind_text(stmt, 3, new_base, -1, SQLITE_TRANSIENT);
			sqlite3_bind_text(stmt, 4, pattern, -1, SQLITE_TRANSIENT);
			if (dot != NULL && dot != new_base) {
				sqlite3_bind_text(stmt, 5, dot + 1, -1,
						  SQLITE_TRANSIENT);
			} else {
				sqlite3_bind_null(stmt, 5);
			}
			sqlite3_bind_text(stmt, 6, new_parent, -1, SQLITE_TRANSIENT);
			ok = sqlite3_step(stmt) == SQLITE_DONE;
		}
		sqlite3_finalize(stmt);
		stmt = NULL;
		if (ok) {
			/* Log upserts for every moved row at its new
			 * path (destination deletes were logged by
			 * delete_subtree_in_tx above). */
			char *new_escaped = escape_like_prefix(new_path);
			char *new_pattern = NULL;

			if (new_escaped == NULL) {
				ok = false;
			} else {
				size_t new_len = strlen(new_escaped);

				new_pattern = malloc(new_len + 3);
				if (new_pattern == NULL) {
					ok = false;
				} else {
					launcher_array moved = {0};

					memcpy(new_pattern, new_escaped,
					       new_len);
					memcpy(new_pattern + new_len, "/%",
					       3);
					ok = collect_matching_paths(
						     db->conn, new_path,
						     new_pattern, &moved) &&
					     log_collected_paths(db, &moved,
								 0);
					free_collected_paths(&moved);
				}
				free(new_escaped);
				free(new_pattern);
			}
		}
		if (ok) {
			ok = exec_simple(db->conn, "COMMIT");
		}
		if (!ok) {
			exec_simple(db->conn, "ROLLBACK");
		}
		pthread_mutex_unlock(&db->mutex);
	}
out:
	free(escaped);
	free(pattern);
	free(new_parent);
	return ok;
}

const char *launcher_database_path(const launcher_database *db)
{
	return db != NULL ? db->path : NULL;
}

bool launcher_database_delete_many(launcher_database *db,
				   const char *const *paths, size_t count)
{
	sqlite3_stmt *stmt = NULL;
	size_t i;
	bool ok = true;

	if (db == NULL || db->conn == NULL || (count > 0 && paths == NULL)) {
		return false;
	}
	for (i = 0; i < count; i++) {
		if (paths[i] == NULL) {
			return false;
		}
	}
	if (count == 0) {
		return true;
	}
	pthread_mutex_lock(&db->mutex);
	if (!exec_simple(db->conn, "BEGIN IMMEDIATE")) {
		pthread_mutex_unlock(&db->mutex);
		return false;
	}
	{
		/* One delete entry per requested path (missing paths
		 * log a tombstone the consumer ignores). */
		launcher_array requested = {0};
		bool built = launcher_array_init(&requested,
						 sizeof(char *));
		size_t j;

		for (j = 0; built && j < count; j++) {
			char *copy = launcher_strdup(paths[j]);

			if (copy == NULL ||
			    !launcher_array_push(&requested, &copy)) {
				free(copy);
				built = false;
			}
		}
		ok = built && log_collected_paths(db, &requested, 1);
		free_collected_paths(&requested);
		if (!ok) {
			exec_simple(db->conn, "ROLLBACK");
			pthread_mutex_unlock(&db->mutex);
			return false;
		}
	}
	if (sqlite3_prepare_v2(db->conn, "DELETE FROM files WHERE path=?1", -1,
			       &stmt, NULL) != SQLITE_OK) {
		exec_simple(db->conn, "ROLLBACK");
		pthread_mutex_unlock(&db->mutex);
		return false;
	}
	for (i = 0; i < count && ok; i++) {
		sqlite3_bind_text(stmt, 1, paths[i], -1, SQLITE_TRANSIENT);
		ok = sqlite3_step(stmt) == SQLITE_DONE;
		sqlite3_reset(stmt);
		sqlite3_clear_bindings(stmt);
	}
	sqlite3_finalize(stmt);
	if (ok) {
		ok = exec_simple(db->conn, "COMMIT");
	} else {
		exec_simple(db->conn, "ROLLBACK");
	}
	pthread_mutex_unlock(&db->mutex);
	return ok;
}

bool launcher_database_clear(launcher_database *db)
{
	uint64_t base = 0;
	bool ok;

	if (db == NULL || db->conn == NULL) {
		return false;
	}
	pthread_mutex_lock(&db->mutex);
	ok = exec_simple(db->conn, "BEGIN IMMEDIATE") &&
	     change_reserve_locked(db, 1, &base) &&
	     change_insert_locked(db, base + 1, "", 2) &&
	     exec_simple(db->conn, "DELETE FROM files") &&
	     exec_simple(db->conn, "COMMIT");
	if (!ok) {
		exec_simple(db->conn, "ROLLBACK");
	}
	pthread_mutex_unlock(&db->mutex);
	return ok;
}

/* ---------------- reads ---------------- */

static void row_to_record(sqlite3_stmt *stmt, launcher_file_record *out)
{
	const unsigned char *extension = sqlite3_column_text(stmt, 3);
	long long kind = sqlite3_column_int64(stmt, 4);

	memset(out, 0, sizeof(*out));
	out->id = (uint64_t)sqlite3_column_int64(stmt, 0);
	out->path = (const char *)sqlite3_column_text(stmt, 1);
	out->basename = (const char *)sqlite3_column_text(stmt, 2);
	out->parent_path = (const char *)sqlite3_column_text(stmt, 5);
	out->extension = extension != NULL ? (const char *)extension : NULL;
	out->kind = kind >= 0 && kind <= (long long)LAUNCHER_ENTRY_OTHER
			    ? (launcher_entry_kind)kind
			    : LAUNCHER_ENTRY_OTHER;
	out->size_bytes = sqlite3_column_int64(stmt, 6);
	out->mtime_ns = sqlite3_column_int64(stmt, 7);
	out->device_id = (uint64_t)sqlite3_column_int64(stmt, 8);
	out->inode_number = (uint64_t)sqlite3_column_int64(stmt, 9);
	out->indexed_at_ns = sqlite3_column_int64(stmt, 10);
}

static const char select_columns[] =
	"SELECT id,path,basename,extension,kind,parent_path,size_bytes,"
	"mtime_ns,device_id,inode_number,indexed_at FROM files";

bool launcher_database_get(launcher_database *db, const char *path,
			   launcher_database_record_callback callback,
			   void *context)
{
	sqlite3_stmt *stmt = NULL;
	char sql[sizeof(select_columns) + 32];
	bool found = false;

	if (db == NULL || db->conn == NULL || path == NULL ||
	    callback == NULL) {
		return false;
	}
	snprintf(sql, sizeof(sql), "%s WHERE path=?1", select_columns);
	pthread_mutex_lock(&db->mutex);
	if (sqlite3_prepare_v2(db->conn, sql, -1, &stmt, NULL) == SQLITE_OK) {
		sqlite3_bind_text(stmt, 1, path, -1, SQLITE_TRANSIENT);
		if (sqlite3_step(stmt) == SQLITE_ROW) {
			launcher_file_record record;

			row_to_record(stmt, &record);
			callback(context, &record);
			found = true;
		}
	}
	sqlite3_finalize(stmt);
	pthread_mutex_unlock(&db->mutex);
	return found;
}

bool launcher_database_list(launcher_database *db,
			    launcher_database_record_callback callback,
			    void *context)
{
	sqlite3_stmt *stmt = NULL;
	char sql[sizeof(select_columns) + 32];
	bool ok = true;

	if (db == NULL || db->conn == NULL || callback == NULL) {
		return false;
	}
	snprintf(sql, sizeof(sql), "%s ORDER BY path", select_columns);
	pthread_mutex_lock(&db->mutex);
	if (sqlite3_prepare_v2(db->conn, sql, -1, &stmt, NULL) != SQLITE_OK) {
		pthread_mutex_unlock(&db->mutex);
		return false;
	}
	for (;;) {
		int rc = sqlite3_step(stmt);

		if (rc == SQLITE_DONE) {
			break;
		}
		if (rc != SQLITE_ROW) {
			ok = false;
			break;
		}
		{
			launcher_file_record record;

			row_to_record(stmt, &record);
			callback(context, &record);
		}
	}
	sqlite3_finalize(stmt);
	pthread_mutex_unlock(&db->mutex);
	return ok;
}

bool launcher_database_list_after(launcher_database *db,
				  const char *after_path, size_t limit,
				  launcher_database_record_callback callback,
				  void *context)
{
	sqlite3_stmt *stmt = NULL;
	char sql[sizeof(select_columns) + 64];
	bool ok = true;

	if (db == NULL || db->conn == NULL || callback == NULL ||
	    limit == 0 || limit > 1000000) {
		return false;
	}
	pthread_mutex_lock(&db->mutex);
	if (after_path != NULL) {
		snprintf(sql, sizeof(sql),
			 "%s WHERE path>?1 ORDER BY path LIMIT ?2",
			 select_columns);
	} else {
		snprintf(sql, sizeof(sql), "%s ORDER BY path LIMIT ?1",
			 select_columns);
	}
	if (sqlite3_prepare_v2(db->conn, sql, -1, &stmt, NULL) != SQLITE_OK) {
		ok = false;
	} else {
		if (after_path != NULL) {
			sqlite3_bind_text(stmt, 1, after_path, -1,
					  SQLITE_TRANSIENT);
			sqlite3_bind_int64(stmt, 2, (sqlite3_int64)limit);
		} else {
			sqlite3_bind_int64(stmt, 1, (sqlite3_int64)limit);
		}
		for (;;) {
			int rc = sqlite3_step(stmt);

			if (rc == SQLITE_DONE) {
				break;
			}
			if (rc != SQLITE_ROW) {
				ok = false;
				break;
			}
			{
				launcher_file_record record;

				row_to_record(stmt, &record);
				callback(context, &record);
			}
		}
	}
	sqlite3_finalize(stmt);
	pthread_mutex_unlock(&db->mutex);
	return ok;
}

bool launcher_database_count(launcher_database *db, size_t *out_count)
{
	sqlite3_stmt *stmt = NULL;
	bool ok = false;

	if (db == NULL || db->conn == NULL || out_count == NULL) {
		return false;
	}
	pthread_mutex_lock(&db->mutex);
	if (sqlite3_prepare_v2(db->conn, "SELECT COUNT(*) FROM files", -1,
			       &stmt, NULL) == SQLITE_OK &&
	    sqlite3_step(stmt) == SQLITE_ROW) {
		sqlite3_int64 count = sqlite3_column_int64(stmt, 0);

		if (count >= 0) {
			*out_count = (size_t)count;
			ok = true;
		}
	}
	sqlite3_finalize(stmt);
	pthread_mutex_unlock(&db->mutex);
	return ok;
}

bool launcher_database_current_revision(launcher_database *db,
					uint64_t *out_revision)
{
	sqlite3_stmt *stmt = NULL;
	bool ok = false;

	if (db == NULL || db->conn == NULL || out_revision == NULL) {
		return false;
	}
	pthread_mutex_lock(&db->mutex);
	if (sqlite3_prepare_v2(db->conn,
			       "SELECT value FROM meta WHERE key='rev'", -1,
			       &stmt, NULL) == SQLITE_OK &&
	    sqlite3_step(stmt) == SQLITE_ROW) {
		sqlite3_int64 value = sqlite3_column_int64(stmt, 0);

		if (value >= 0) {
			*out_revision = (uint64_t)value;
			ok = true;
		}
	}
	sqlite3_finalize(stmt);
	pthread_mutex_unlock(&db->mutex);
	return ok;
}

bool launcher_database_changes_since(
	launcher_database *db, uint64_t since_seq,
	launcher_database_change_callback callback, void *context)
{
	sqlite3_stmt *stmt = NULL;
	bool ok = true;

	if (db == NULL || db->conn == NULL || callback == NULL ||
	    since_seq > (uint64_t)INT64_MAX) {
		return false;
	}
	pthread_mutex_lock(&db->mutex);
	if (sqlite3_prepare_v2(db->conn,
			       "SELECT seq,path,deleted FROM changes "
			       "WHERE seq>?1 ORDER BY seq",
			       -1, &stmt, NULL) != SQLITE_OK) {
		ok = false;
	} else {
		sqlite3_bind_int64(stmt, 1, (sqlite3_int64)since_seq);
		for (;;) {
			int rc = sqlite3_step(stmt);
			launcher_database_change change;

			if (rc == SQLITE_DONE) {
				break;
			}
			if (rc != SQLITE_ROW) {
				ok = false;
				break;
			}
			change.seq =
				(uint64_t)sqlite3_column_int64(stmt, 0);
			change.path =
				(const char *)sqlite3_column_text(stmt, 1);
			change.deleted = sqlite3_column_int(stmt, 2);
			callback(context, &change);
		}
	}
	sqlite3_finalize(stmt);
	pthread_mutex_unlock(&db->mutex);
	return ok;
}

bool launcher_database_prune_changes(launcher_database *db,
				     uint64_t upto_seq)
{
	sqlite3_stmt *stmt = NULL;
	bool ok = false;

	if (db == NULL || db->conn == NULL ||
	    upto_seq > (uint64_t)INT64_MAX) {
		return false;
	}
	pthread_mutex_lock(&db->mutex);
	if (exec_simple(db->conn, "BEGIN IMMEDIATE") &&
	    sqlite3_prepare_v2(db->conn,
			       "DELETE FROM changes WHERE seq<=?1", -1,
			       &stmt, NULL) == SQLITE_OK) {
		sqlite3_bind_int64(stmt, 1, (sqlite3_int64)upto_seq);
		ok = sqlite3_step(stmt) == SQLITE_DONE;
	}
	sqlite3_finalize(stmt);
	if (ok) {
		ok = exec_simple(db->conn, "COMMIT");
	}
	if (!ok) {
		exec_simple(db->conn, "ROLLBACK");
	}
	pthread_mutex_unlock(&db->mutex);
	return ok;
}
