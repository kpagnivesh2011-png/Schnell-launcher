/*
 * Recent-activity SQLite store. See launcher/recent_history.h
 * for the schema and contracts. Mirrors the database.c open /
 * WAL / prepared-statement patterns, deliberately standalone:
 * the file-index schema (database.h) is untouched.
 */

#include "launcher/recent_history.h"

#include <pthread.h>
#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "launcher/logging.h"
#include "launcher/memory.h"

#define LAUNCHER_RECENT_SCHEMA_VERSION 1

struct launcher_recent_history {
	sqlite3 *conn;
	char *path; /* owned copy, for backup naming */
	pthread_mutex_t mutex;
	bool mutex_ready;
};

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

static bool has_recent_table(sqlite3 *conn)
{
	sqlite3_stmt *stmt = NULL;
	bool found = false;

	if (sqlite3_prepare_v2(conn,
			       "SELECT 1 FROM sqlite_master WHERE "
			       "type='table' AND name='recent_items'",
			       -1, &stmt, NULL) == SQLITE_OK &&
	    sqlite3_step(stmt) == SQLITE_ROW) {
		found = true;
	}
	sqlite3_finalize(stmt);
	return found;
}

static bool create_schema(sqlite3 *conn)
{
	bool ok = exec_simple(conn,
			      "CREATE TABLE IF NOT EXISTS recent_items ("
			      "kind INTEGER NOT NULL, "
			      "key TEXT NOT NULL, "
			      "last_used_ns INTEGER NOT NULL, "
			      "PRIMARY KEY (kind, key))") &&
		  exec_simple(conn,
			      "CREATE INDEX IF NOT EXISTS "
			      "recent_last_used ON recent_items "
			      "(last_used_ns DESC)") &&
		  exec_simple(conn, "PRAGMA user_version=1");

	return ok && has_recent_table(conn);
}

/* Rename the bad file to <path>.corrupt (or .corrupt-N),
 * preserving its bytes like launcher_database does. */
static void backup_corrupt(const char *path)
{
	char candidate[1200];
	int suffix;

	for (suffix = 0; suffix < 100; suffix++) {
		int written;

		if (suffix == 0) {
			written = snprintf(candidate, sizeof(candidate),
					   "%s.corrupt", path);
		} else {
			written = snprintf(candidate, sizeof(candidate),
					   "%s.corrupt-%d", path, suffix);
		}
		if (written < 0 || (size_t)written >= sizeof(candidate)) {
			return;
		}
		if (access(candidate, F_OK) != 0) {
			if (rename(path, candidate) == 0) {
				LAUNCHER_LOG_ERROR(
					"recent: corrupt store backed up to %s",
					candidate);
			}
			return;
		}
	}
}

static sqlite3 *open_connection(const char *path, bool *out_refused)
{
	sqlite3 *conn = NULL;
	long long version = 0;
	bool ok = false;

	*out_refused = false;
	if (sqlite3_open(path, &conn) != SQLITE_OK) {
		sqlite3_close(conn);
		return NULL;
	}
	(void)exec_simple(conn, "PRAGMA busy_timeout=5000");
	(void)exec_simple(conn, "PRAGMA journal_mode=WAL");
	(void)exec_simple(conn, "PRAGMA synchronous=NORMAL");
	if (!pragma_int(conn, "PRAGMA user_version", &version)) {
		/* Garbage file: reads fail before any schema work. */
		sqlite3_close(conn);
		return NULL;
	}
	if (version > LAUNCHER_RECENT_SCHEMA_VERSION) {
		*out_refused = true;
		sqlite3_close(conn);
		return NULL;
	}
	if (version == LAUNCHER_RECENT_SCHEMA_VERSION) {
		ok = has_recent_table(conn);
	} else {
		ok = create_schema(conn);
	}
	if (!ok) {
		sqlite3_close(conn);
		return NULL;
	}
	return conn;
}

launcher_recent_history *launcher_recent_history_open(const char *path)
{
	launcher_recent_history *history;
	sqlite3 *conn;
	bool refused = false;
	int attempt;

	if (path == NULL || path[0] == '\0') {
		return NULL;
	}
	conn = NULL;
	/* A corrupt store is renamed aside and recreated once;
	 * a future-version store is refused untouched. */
	for (attempt = 0; attempt < 2 && conn == NULL && !refused;
	     attempt++) {
		conn = open_connection(path, &refused);
		if (conn == NULL && !refused && attempt == 0 &&
		    access(path, F_OK) == 0) {
			backup_corrupt(path);
		}
	}
	if (conn == NULL) {
		return NULL;
	}
	history = calloc(1, sizeof(*history));
	if (history == NULL) {
		sqlite3_close(conn);
		return NULL;
	}
	history->path = launcher_strdup(path);
	if (history->path == NULL ||
	    pthread_mutex_init(&history->mutex, NULL) != 0) {
		free(history->path);
		sqlite3_close(conn);
		free(history);
		return NULL;
	}
	history->mutex_ready = true;
	history->conn = conn;
	return history;
}

void launcher_recent_history_close(launcher_recent_history *history)
{
	if (history == NULL) {
		return;
	}
	if (history->conn != NULL) {
		sqlite3_close(history->conn);
	}
	if (history->mutex_ready) {
		pthread_mutex_destroy(&history->mutex);
	}
	free(history->path);
	free(history);
}

bool launcher_recent_history_record(launcher_recent_history *history,
				    launcher_recent_kind kind, const char *key,
				    int64_t now_ns, size_t max_stored)
{
	sqlite3_stmt *stmt = NULL;
	bool ok = false;
	int rc;

	if (history == NULL || history->conn == NULL || key == NULL ||
	    key[0] == '\0' || kind < 0 || kind >= LAUNCHER_RECENT_KIND_COUNT ||
	    max_stored == 0) {
		return false;
	}
	pthread_mutex_lock(&history->mutex);
	if (!exec_simple(history->conn, "BEGIN IMMEDIATE")) {
		goto out;
	}
	if (sqlite3_prepare_v2(
		    history->conn,
		    "INSERT INTO recent_items (kind, key, last_used_ns) "
		    "VALUES (?, ?, ?) ON CONFLICT(kind, key) DO UPDATE "
		    "SET last_used_ns = excluded.last_used_ns",
		    -1, &stmt, NULL) != SQLITE_OK) {
		goto rollback;
	}
	sqlite3_bind_int64(stmt, 1, (sqlite3_int64)kind);
	sqlite3_bind_text(stmt, 2, key, -1, SQLITE_TRANSIENT);
	sqlite3_bind_int64(stmt, 3, (sqlite3_int64)now_ns);
	rc = sqlite3_step(stmt);
	sqlite3_finalize(stmt);
	stmt = NULL;
	if (rc != SQLITE_DONE) {
		goto rollback;
	}
	if (sqlite3_prepare_v2(
		    history->conn,
		    "DELETE FROM recent_items WHERE rowid NOT IN "
		    "(SELECT rowid FROM recent_items ORDER BY "
		    "last_used_ns DESC, kind ASC, key ASC LIMIT ?)",
		    -1, &stmt, NULL) != SQLITE_OK) {
		goto rollback;
	}
	sqlite3_bind_int64(stmt, 1, (sqlite3_int64)max_stored);
	rc = sqlite3_step(stmt);
	sqlite3_finalize(stmt);
	stmt = NULL;
	if (rc != SQLITE_DONE) {
		goto rollback;
	}
	ok = exec_simple(history->conn, "COMMIT");
	if (!ok) {
		goto rollback;
	}
	goto out;

rollback:
	if (stmt != NULL) {
		sqlite3_finalize(stmt);
	}
	(void)exec_simple(history->conn, "ROLLBACK");
out:
	pthread_mutex_unlock(&history->mutex);
	return ok;
}

bool launcher_recent_history_list(launcher_recent_history *history,
				  size_t limit,
				  launcher_recent_history_callback callback,
				  void *context)
{
	sqlite3_stmt *stmt = NULL;
	bool ok = false;

	if (history == NULL || history->conn == NULL || callback == NULL) {
		return false;
	}
	pthread_mutex_lock(&history->mutex);
	if (sqlite3_prepare_v2(history->conn,
			       "SELECT kind, key, last_used_ns FROM "
			       "recent_items ORDER BY last_used_ns DESC, "
			       "kind ASC, key ASC LIMIT ?",
			       -1, &stmt, NULL) != SQLITE_OK) {
		goto out;
	}
	sqlite3_bind_int64(stmt, 1, (sqlite3_int64)limit);
	for (;;) {
		launcher_recent_entry entry;
		const unsigned char *key;
		int64_t kind;
		int rc = sqlite3_step(stmt);

		if (rc == SQLITE_DONE) {
			ok = true;
			break;
		}
		if (rc != SQLITE_ROW) {
			break;
		}
		kind = sqlite3_column_int64(stmt, 0);
		key = sqlite3_column_text(stmt, 1);
		if (kind < 0 || kind >= LAUNCHER_RECENT_KIND_COUNT ||
		    key == NULL) {
			ok = false;
			break;
		}
		entry.kind = (launcher_recent_kind)kind;
		entry.key = (const char *)key;
		entry.last_used_ns = sqlite3_column_int64(stmt, 2);
		callback(context, &entry);
	}
	sqlite3_finalize(stmt);
	stmt = NULL;
out:
	pthread_mutex_unlock(&history->mutex);
	return ok;
}

bool launcher_recent_history_count(launcher_recent_history *history,
				   size_t *out_count)
{
	long long count = 0;
	bool ok = false;

	if (history == NULL || history->conn == NULL || out_count == NULL) {
		return false;
	}
	pthread_mutex_lock(&history->mutex);
	ok = pragma_int(history->conn, "SELECT COUNT(*) FROM recent_items",
			&count);
	pthread_mutex_unlock(&history->mutex);
	if (!ok || count < 0) {
		return false;
	}
	*out_count = (size_t)count;
	return true;
}
