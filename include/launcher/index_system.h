#ifndef LAUNCHER_INDEX_SYSTEM_H
#define LAUNCHER_INDEX_SYSTEM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "launcher/common.h"
#include "launcher/database.h"
#include "launcher/indexer.h"

/*
 * Persistent indexing subsystem (plan §5.2, §7.4): coordinates the
 * scanner, SQLite database and inotify watcher behind one lifecycle.
 *
 *   create -> init -> start -> stop -> destroy
 *
 * init() opens the database (creating/migrating/recovering it per
 * launcher/database.h) and records the existing row count, so a
 * restored index is immediately available via
 * launcher_index_system_snapshot() — before any scan. (Snapshots
 * load the database on demand; the coordinator only bumps a
 * generation counter per applied batch, never a full reload.)
 *
 * start() spawns one coordinator thread that (1) registers inotify
 * watches, (2) in the background rescans the configured roots,
 * upserts missing/changed entries, deletes stale rows, bumps the
 * snapshot generation, and drains events queued during the scan,
 * then (3) loops on watcher polling, bumping the generation after
 * every applied batch. The launcher never waits for the complete
 * scan to become usable: the restored database serves until the
 * refresh lands. stop() signals and joins the coordinator (an
 * in-flight scan finishes first — the scanner has no cancel knob
 * yet); destroy implies stop.
 *
 * Only the coordinator thread touches the database and watcher
 * after init; snapshot/status are safe to call from other threads.
 */
typedef struct launcher_index_system launcher_index_system;

typedef enum {
	LAUNCHER_INDEX_SYSTEM_STOPPED = 0,
	LAUNCHER_INDEX_SYSTEM_READY, /* init done, not started */
	LAUNCHER_INDEX_SYSTEM_SCANNING,
	LAUNCHER_INDEX_SYSTEM_WATCHING,
	LAUNCHER_INDEX_SYSTEM_ERROR
} launcher_index_system_state;

/* Invoked on the coordinator thread after each generation bump.
 * Must be quick and non-blocking (e.g. signal a condition). */
typedef void (*launcher_index_system_change_callback)(
	void *context, uint64_t snapshot_generation);

typedef struct {
	const char *db_path;	 /* required; parent dir must exist */
	launcher_scan_config scan; /* roots, excludes, hidden/ignore policy */
	bool refresh_on_start;	 /* background rescan on start (default on) */
	launcher_index_system_change_callback change_callback; /* may be NULL */
	void *change_context;
} launcher_index_system_config;

typedef struct {
	launcher_index_system_state state;
	bool initialized;
	bool restored_existing_index; /* init found rows in the DB */
	bool scan_completed;	    /* a background scan has finished */
	bool scan_in_progress;
	size_t indexed_entries; /* database rows at last publish/init */
	size_t snapshot_entries;
	uint64_t snapshot_generation; /* increments per published snapshot */
	size_t watches_active;
	int schema_version;
	bool recovered_corruption;
	launcher_scan_stats last_scan;
	int64_t scan_duration_ns;	   /* last background scan, if any */
	double scan_entries_per_second; /* derived; 0 when unknown */
	/* Resource consumption (measured live by get_status): */
	uint64_t process_rss_bytes;
	double process_cpu_seconds;
	uint64_t database_bytes; /* db + WAL + SHM file sizes */
	size_t errors;
} launcher_index_system_status;

/* Deep-copies db_path and the scan roots/excludes. */
launcher_index_system *launcher_index_system_create(
	const launcher_index_system_config *config);

/*
 * Open the database and publish the restored index snapshot.
 * Returns false on DB failure. Safe to call once.
 */
bool launcher_index_system_init(launcher_index_system *system);

/* Spawn the coordinator thread (watches + background scan + watch
 * loop). False if not initialised or already running. */
bool launcher_index_system_start(launcher_index_system *system);

/* Signal + join the coordinator. Idempotent. */
void launcher_index_system_stop(launcher_index_system *system);

/* Stop, then free watcher, database, snapshot and config copies. */
void launcher_index_system_destroy(launcher_index_system *system);

/*
 * Load a snapshot of the current database contents (owned by
 * caller; release with launcher_scan_results_free). Available
 * immediately after init; reflects every scan/batch applied so
 * far. Costs one full table listing — call on catalogue-refresh
 * boundaries, not per query.
 */
bool launcher_index_system_snapshot(launcher_index_system *system,
				    launcher_array *out_entries);

/*
 * Cheap generation/entry-count reads: mutex-only, no database or
 * filesystem work. Safe on the daemon's result-serving hot path
 * (unlike get_status, which measures RSS/CPU/DB size live).
 */
uint64_t launcher_index_system_snapshot_generation(
	launcher_index_system *system);

/* Cheap atomic state read (no lock, no I/O): safe on hot paths
 * that only need scanning/watching/error discrimination. */
launcher_index_system_state launcher_index_system_get_state(
	launcher_index_system *system);
size_t launcher_index_system_indexed_entries(launcher_index_system *system);

/*
 * Changelog access (schema v2) for incremental consumers: the
 * current revision is the last issued change seq; changes_since()
 * replays entries after a consumed seq (path/deleted semantics
 * as in launcher/database.h); prune_changes() acks consumption.
 */
bool launcher_index_system_current_revision(launcher_index_system *system,
					    uint64_t *out_revision);
bool launcher_index_system_changes_since(
	launcher_index_system *system, uint64_t since_seq,
	launcher_database_change_callback callback, void *context);
bool launcher_index_system_prune_changes(launcher_index_system *system,
					 uint64_t upto_seq);

/* Owned point lookup by path (for resolving changelog upserts).
 * Release with launcher_index_system_entry_info_clear(). */
typedef struct {
	uint64_t id;
	char *path;     /* owned */
	char *basename; /* owned */
	launcher_entry_kind kind;
} launcher_index_system_entry_info;

bool launcher_index_system_lookup(launcher_index_system *system,
				  const char *path,
				  launcher_index_system_entry_info *out_info);
void launcher_index_system_entry_info_clear(
	launcher_index_system_entry_info *info);

/* Keyset-paged row listing for progressive startup loading
 * (see launcher_database_list_after). */
bool launcher_index_system_list_after(
	launcher_index_system *system, const char *after_path, size_t limit,
	launcher_database_record_callback callback, void *context);

/* Point-in-time status incl. live resource measurements. */
bool launcher_index_system_get_status(launcher_index_system *system,
				      launcher_index_system_status *out_status);

#endif /* LAUNCHER_INDEX_SYSTEM_H */
