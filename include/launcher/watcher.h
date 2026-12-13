#ifndef LAUNCHER_WATCHER_H
#define LAUNCHER_WATCHER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "launcher/common.h"
#include "launcher/database.h"
#include "launcher/indexer.h"

/*
 * Incremental filesystem updates via inotify (plan §5.2, §7.5,
 * Milestone 3). The watcher maintains watches on indexed directories
 * and applies create/delete/modify/move events to the attached
 * SQLite database in batches:
 *
 * - events are drained and coalesced per batch (last action per
 *   path wins; rename pairs are matched by cookie), so ordinary
 *   changes cost one small prepared-statement transaction each and
 *   the whole index is never rebuilt;
 * - created/moved-in directories are indexed recursively (scanner
 *   on just that subtree) and get watches recursively, closing the
 *   create-then-populate race;
 * - renames update the moved row and its subtree prefix in SQLite
 *   (launcher_database_move_path) and rewrite watch paths;
 * - directory symlinks are only followed under the same explicit
 *   policy as the scanner, with loop detection;
 * - IN_Q_OVERFLOW (or an explicit launcher_watcher_reconcile())
 *   triggers a reconciliation: rescan the configured roots, upsert
 *   what exists, delete what vanished, rebuild all watches.
 *
 * Threading: either drive it synchronously with
 * launcher_watcher_poll() (e.g. from the indexer worker's event
 * loop) or launcher_watcher_start() runs one worker thread doing
 * exactly that. The attached database is borrowed: it must outlive
 * the watcher and be stopped before it is closed. The watcher
 * applies the scan configuration it was created with (hidden
 * policy, ignore files, excludes, configured roots) when deciding
 * whether an event path belongs in the index, and never indexes
 * the database's own files.
 */
typedef struct launcher_watcher launcher_watcher;

typedef struct {
	size_t watches_active;
	size_t events_processed;
	size_t db_updates; /* flush operations applied (upsert/move/delete) */
	size_t moves;
	size_t subtree_scans; /* directory creations / move-ins indexed */
	size_t overflows;
	size_t reconciliations;
	size_t errors;
} launcher_watcher_stats;

/* Create with a scan configuration (deep-copied; NULL = defaults
 * with no roots). No watches or database yet. */
launcher_watcher *launcher_watcher_create(const launcher_scan_config *config);

/* Borrowed database handle. Required before polling/starting. */
bool launcher_watcher_attach_database(launcher_watcher *watcher,
				      launcher_database *db);

/* Watch one directory (idempotent by path). */
bool launcher_watcher_add_directory(launcher_watcher *watcher,
				    const char *path);

/* Recursively watch a tree (physical directories; symlinked dirs
 * only under the configured follow policy, loops skipped, noisy
 * directories skipped). */
bool launcher_watcher_register_tree(launcher_watcher *watcher,
				    const char *root);

size_t launcher_watcher_watch_count(launcher_watcher *watcher);

/*
 * Drain and apply currently available events, waiting up to
 * timeout_ms for the first batch (-1 waits indefinitely, 0 polls).
 * Returns events applied (> 0), 0 on timeout, -1 on error or when
 * the async worker is running. Overflows seen in the batch trigger
 * a reconciliation before returning.
 */
int launcher_watcher_poll(launcher_watcher *watcher, int timeout_ms);

/* Full recovery rescan of the configured roots (see header). */
bool launcher_watcher_reconcile(launcher_watcher *watcher);

/* Spawn the single event-loop thread. False if already running or
 * no database is attached. */
bool launcher_watcher_start(launcher_watcher *watcher);

/* Signal the event loop to stop and join it. Safe to repeat. */
void launcher_watcher_stop(launcher_watcher *watcher);

/* Stop (if running), close the inotify fd, free watches/config. */
void launcher_watcher_destroy(launcher_watcher *watcher);

bool launcher_watcher_get_stats(launcher_watcher *watcher,
				launcher_watcher_stats *out_stats);

#endif /* LAUNCHER_WATCHER_H */
