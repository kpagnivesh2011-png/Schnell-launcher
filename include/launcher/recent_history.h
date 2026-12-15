#ifndef LAUNCHER_RECENT_HISTORY_H
#define LAUNCHER_RECENT_HISTORY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "launcher/common.h"

/*
 * Recent-activity store: the most recently *successfully
 * activated* applications and files/directories, persisted in
 * its own small SQLite file (separate from the rebuildable
 * file index, so history survives index corruption/rebuilds
 * and needs no file-index schema migration).
 *
 *   recent_items(
 *     kind         INTEGER NOT NULL,  -- launcher_recent_kind
 *     key          TEXT NOT NULL,     -- desktop id, or absolute path
 *     last_used_ns INTEGER NOT NULL,  -- wall clock (persisted order)
 *     PRIMARY KEY (kind, key))
 *
 * Recording is an upsert: re-recording the same kind+key
 * updates its timestamp (moving it to the front) instead of
 * duplicating. Each record also prunes to the caller's
 * max_stored. Listing is newest-first with a deterministic
 * (kind, key) tie-break. Like the file index this is cache
 * data: a corrupt file is renamed to <path>.corrupt and a
 * fresh empty store is opened, never a fatal error; a file
 * from a newer schema version is refused untouched.
 *
 * Threading: the handle is internally serialised with a
 * mutex (prepared statements, WAL, batched writes like
 * launcher_database), so the daemon serving thread may record
 * while other threads list. The list callback runs under the
 * lock with the key borrowed from the current row: it must
 * copy what it keeps and must not call back into the handle.
 *
 * Kind values deliberately match launcher_result_type for the
 * three recordable types (APPLICATION=0, FILE=1, DIRECTORY=2)
 * so the daemon can map between them directly.
 */
typedef enum {
	LAUNCHER_RECENT_APPLICATION = 0,
	LAUNCHER_RECENT_FILE = 1,
	LAUNCHER_RECENT_DIRECTORY = 2,
	LAUNCHER_RECENT_KIND_COUNT /* sentinel, not a real kind */
} launcher_recent_kind;

typedef struct {
	launcher_recent_kind kind;
	const char *key; /* borrowed during the list callback */
	int64_t last_used_ns;
} launcher_recent_entry;

typedef void (*launcher_recent_history_callback)(
	void *context, const launcher_recent_entry *entry);

typedef struct launcher_recent_history launcher_recent_history;

/* Open (creating/migrating/recovering as needed). The parent
 * directory must already exist (the daemon ensures it for its
 * database path). NULL on invalid path, unsupported future
 * schema version, or I/O failure. */
launcher_recent_history *launcher_recent_history_open(const char *path);
void launcher_recent_history_close(launcher_recent_history *history);

/* Record one successful activation at wall-clock now_ns and
 * prune to max_stored entries (oldest first). False on bad
 * arguments or SQL failure (store unchanged). */
bool launcher_recent_history_record(launcher_recent_history *history,
				    launcher_recent_kind kind, const char *key,
				    int64_t now_ns, size_t max_stored);

/* Invoke the callback for up to `limit` entries, newest first
 * (limit 0 = no entries). False on bad arguments/SQL failure. */
bool launcher_recent_history_list(launcher_recent_history *history,
				  size_t limit,
				  launcher_recent_history_callback callback,
				  void *context);

/* Stored entry count. False (and *out_count untouched) on error. */
bool launcher_recent_history_count(launcher_recent_history *history,
				   size_t *out_count);

#endif /* LAUNCHER_RECENT_HISTORY_H */
