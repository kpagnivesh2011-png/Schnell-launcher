#ifndef LAUNCHER_DATABASE_H
#define LAUNCHER_DATABASE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "launcher/array.h"
#include "launcher/common.h"
#include "launcher/indexer.h"

/*
 * Persistent file-index storage (plan §4.4, §7.1, §7.2).
 *
 * This module is the only place that talks to SQLite for the file
 * index; search logic never sees SQL. It is called from the
 * daemon's indexing worker thread — never the UI thread — and all
 * entry points are internally serialised with a mutex, use prepared
 * statements (bound and stepped, never string-built SQL), and write
 * in batched transactions (one BEGIN IMMEDIATE … COMMIT per batch
 * API call, rollback on any failure). The database is opened in WAL
 * mode with synchronous=NORMAL and a busy timeout.
 *
 * Schema (user_version = 3; v1/v2 databases migrate in place)
 *
 *   files(
 *     id            INTEGER PRIMARY KEY,  -- stable row id, survives updates
 *     path          TEXT NOT NULL UNIQUE, -- full path, the upsert key
 *     basename      TEXT NOT NULL,
 *     parent_path   TEXT NOT NULL,
 *     extension     TEXT,                 -- NULL when none (incl. dotfiles)
 *     kind          INTEGER NOT NULL,     -- launcher_entry_kind value
 *     size_bytes    INTEGER,              -- from lstat; NULL-able metadata
 *     mtime_ns      INTEGER,
 *     device_id     INTEGER,
 *     inode_number  INTEGER,
 *     indexed_at    INTEGER NOT NULL      -- unix ns of the indexing pass
 *   )
 *   indexes: UNIQUE(path) [implicit] only (the v1-era basename/
 *            parent/kind secondary indexes were dropped in v3:
 *            no query uses them and they cost ~35% of bulk
 *            upsert time)
 *   changes(seq INTEGER PRIMARY KEY, path TEXT NOT NULL,
 *           deleted INTEGER NOT NULL)
 *            -- append-only change log (v2): every write transaction
 *            -- (upsert/delete/subtree-delete/move/clear) appends one
 *            -- row per affected path in the SAME transaction, with
 *            -- seq from the meta('rev') counter. deleted: 0 = upsert
 *            -- (row fetchable by path), 1 = delete, 2 = reset marker
 *            -- (path "", from clear()). Consumers track their last
 *            -- consumed seq and page through changes_since() for
 *            -- incremental catalogue deltas instead of full table
 *            -- listings; prune_changes() drops consumed entries.
 *   meta(key TEXT PRIMARY KEY, value INTEGER NOT NULL)
 *            -- key 'rev' is the last issued change seq.
 *
 * kind stores launcher_entry_kind values (0 file, 1 directory,
 * 2 symlink, 3 other). The index is cache data (plan §7.1): it can
 * always be rebuilt by rescanning, and SQLite is the durable source
 * the in-memory catalogue is derived from (§7.3).
 *
 * Initialisation, migration, recovery
 * - A missing/empty database is created at schema version 3.
 * - user_version tracks the schema: opening runs the migration
 *   steps needed to reach the current version (0 -> 3 create,
 *   1 -> 3 add changelog/meta + drop unused indexes,
 *   2 -> 3 drop unused indexes). Future migrations append here.
 * - A database from a NEWER version is refused (NULL) untouched.
 * - Corruption (bad header, failed integrity check, or a schema
 *   that does not match its version) is recovered by renaming the
 *   file to `<path>.corrupt` (or `.corrupt-N`) and starting fresh;
 *   launcher_database_recovered_corruption() then reports true.
 *   The corrupt bytes are preserved for inspection.
 * - The parent directory of path must already exist (XDG cache
 *   dir creation is the daemon's job, plan §7.1).
 */
typedef struct launcher_database launcher_database;

/* One files row. On input (upsert) the strings are borrowed and
 * copied by SQLite; on output (get/list callbacks) they point into
 * SQLite's row and are valid only during the callback. `id` is
 * output-only and ignored on input. */
typedef struct {
	uint64_t id;
	const char *path;
	const char *basename;
	const char *parent_path;
	const char *extension; /* may be NULL */
	launcher_entry_kind kind;
	int64_t size_bytes;
	int64_t mtime_ns;
	uint64_t device_id;
	uint64_t inode_number;
	int64_t indexed_at_ns;
} launcher_file_record;

typedef void (*launcher_database_record_callback)(
	void *context, const launcher_file_record *record);

/* Open (creating/migrating/recovering as needed, see header notes).
 * NULL on invalid path, unsupported future version, or I/O failure. */
launcher_database *launcher_database_open(const char *path);
void launcher_database_close(launcher_database *db);

/* Current schema version (PRAGMA user_version), -1 on bad handle. */
int launcher_database_schema_version(launcher_database *db);

/* True when open() recovered from a corrupt/unrecognised database
 * by backing it up and starting fresh. */
bool launcher_database_recovered_corruption(launcher_database *db);

/* PRAGMA integrity_check: true only when every check reports ok. */
bool launcher_database_integrity_check(launcher_database *db);

/*
 * Insert or update a batch in ONE transaction (prepared statement
 * reused per row). Records are validated before the transaction
 * starts, so an invalid batch changes nothing. count == 0 is a
 * successful no-op.
 */
bool launcher_database_upsert_many(launcher_database *db,
				   const launcher_file_record *records,
				   size_t count);

/*
 * Upsert scanner entries (launcher_array of launcher_index_entry)
 * in one transaction, deriving basename/parent_path/extension from
 * each path and stamping indexed_at_ns on every row.
 */
bool launcher_database_upsert_entries(launcher_database *db,
				      const launcher_array *entries,
				      int64_t indexed_at_ns);

/* Delete a batch of paths in one transaction. Missing paths are
 * not an error. Any NULL path fails the call without changes. */
bool launcher_database_delete_many(launcher_database *db,
				   const char *const *paths, size_t count);

/* Delete every row (index rebuild), in one transaction. */
bool launcher_database_clear(launcher_database *db);

/* Delete the row at path and every descendant row (path + "/…")
 * in one transaction. Used by the watcher for directory deletions
 * and moves out of the tree. */
bool launcher_database_delete_subtree(launcher_database *db, const char *path);

/*
 * Move a path (and, for directories, its whole subtree) in one
 * transaction: descendants' path/parent_path prefixes are rewritten,
 * the moved row's basename/parent/extension are recomputed, and any
 * existing destination subtree is replaced. Row ids are preserved.
 * False (no changes) when the source row does not exist.
 */
bool launcher_database_move_path(launcher_database *db, const char *old_path,
				 const char *new_path);

/* Borrowed filesystem path this handle was opened with. */
const char *launcher_database_path(const launcher_database *db);

/* Fetch one row by path. True (callback invoked once) iff found.
 * The callback must not call back into this database handle. */
bool launcher_database_get(launcher_database *db, const char *path,
			   launcher_database_record_callback callback,
			   void *context);

/* Invoke callback for up to `limit` rows with path > after_path
 * (or from the start when after_path is NULL), ordered by path.
 * Keyset pagination over the path index: successive pages with
 * after_path = last path of the previous page visit each row
 * once. Used for progressive catalogue loading at startup. */
bool launcher_database_list_after(launcher_database *db,
				  const char *after_path, size_t limit,
				  launcher_database_record_callback callback,
				  void *context);

/* Invoke callback for every row, ordered by path (deterministic). */
bool launcher_database_list(launcher_database *db,
			    launcher_database_record_callback callback,
			    void *context);

/* Row count. False (and *out_count untouched) on error. */
bool launcher_database_count(launcher_database *db, size_t *out_count);

/* One changelog entry (see schema notes). `path` borrows into
 * SQLite row storage during the callback. deleted: 0 upsert,
 * 1 delete, 2 reset marker. */
typedef struct {
	uint64_t seq;
	const char *path;
	int deleted;
} launcher_database_change;

typedef void (*launcher_database_change_callback)(
	void *context, const launcher_database_change *change);

/* Last issued change seq (meta rev counter). False on error. */
bool launcher_database_current_revision(launcher_database *db,
					uint64_t *out_revision);

/* Invoke callback for every change with seq > since_seq, in seq
 * order. The callback must not call back into this handle. */
bool launcher_database_changes_since(
	launcher_database *db, uint64_t since_seq,
	launcher_database_change_callback callback, void *context);

/* Drop changelog entries with seq <= upto_seq (consumer ack).
 * No new changelog entries are produced. */
bool launcher_database_prune_changes(launcher_database *db,
				     uint64_t upto_seq);

#endif /* LAUNCHER_DATABASE_H */
