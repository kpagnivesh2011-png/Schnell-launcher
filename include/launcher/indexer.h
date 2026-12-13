#ifndef LAUNCHER_INDEXER_H
#define LAUNCHER_INDEXER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <stdatomic.h>

#include "launcher/array.h"
#include "launcher/common.h"

/*
 * Initial filesystem indexing scanner (plan §3.3, §4.5, §7.4, §15.2).
 *
 * Traversal uses openat/fstatat/readdir-style metadata only: indexed
 * file contents are never read. (`.gitignore`/`.ignore` files are
 * read, as control files, when respect_ignore_files is set.)
 * Directory symlinks are indexed as symlink entries and are NOT
 * followed unless follow_symlinked_dirs is explicitly set; even
 * then, ancestor loops are detected and not descended. Permission
 * errors and disappearing entries are counted in stats, never fatal
 * to the scan.
 *
 * Hidden entries (dotfiles) are included by default;
 * include_hidden=false excludes them entirely. Noisy directories
 * (.git, .cache, node_modules, build, ...) are always excluded by
 * default, below .gitignore/.ignore precedence but above nothing
 * else; configured exclude_patterns win over ignore-file negations.
 * Directory results are sorted by path for determinism.
 *
 * launcher_scan() is synchronous — run it on a background thread, or
 * use launcher_indexer (one worker thread, progress polling, and
 * cancellation on destroy) so the UI thread never blocks.
 * parallel_workers > 1 scans directories with that many workers
 * pulling from a shared task queue; output is identical (sorted).
 */

/* Kind of a filesystem entry. Other types (fifo, socket, device)
 * are scanned past but not indexed. */
typedef enum {
	LAUNCHER_ENTRY_FILE = 0,
	LAUNCHER_ENTRY_DIRECTORY,
	LAUNCHER_ENTRY_SYMLINK,
	LAUNCHER_ENTRY_OTHER
} launcher_entry_kind;

/*
 * One indexed entry. `path` is owned by the results array (free with
 * launcher_scan_results_free); `basename` points into `path` after
 * the last '/' and is not separately owned.
 */
typedef struct {
	char *path;
	char *basename;
	launcher_entry_kind kind;
	bool hidden;
	int64_t size_bytes;
	int64_t mtime_ns;
	uint64_t device_id;
	uint64_t inode_number;
	uint64_t id; /* database row id when loaded from a snapshot;
		      0 for freshly scanned entries */
} launcher_index_entry;

typedef struct {
	size_t entries_scanned;
	size_t entries_indexed;
	size_t directories_scanned;
	size_t errors;
} launcher_scan_progress;

typedef void (*launcher_scan_progress_callback)(
	void *context, const launcher_scan_progress *progress,
	const char *current_path);

typedef struct {
	size_t roots_total;
	size_t roots_failed;
	size_t directories_scanned;
	size_t entries_scanned;
	size_t entries_indexed;
	size_t ignored_skipped;
	size_t symlinks_seen;
	size_t loops_skipped;
	size_t errors; /* permission, disappearing, root, loop errors */
	bool cancelled;
} launcher_scan_stats;

typedef struct {
	const char **roots; /* borrowed for the call */
	size_t root_count;
	const char **exclude_patterns; /* borrowed; basename or root-relative */
	size_t exclude_count;
	bool include_hidden;	    /* dotfiles/dirs discoverable (plan §3.3) */
	bool respect_ignore_files;  /* .gitignore and .ignore */
	bool follow_symlinked_dirs; /* explicit opt-in; default false */
	size_t parallel_workers;    /* 1..64; 0 is treated as 1 by scan */
	/* Borrowed sink, invoked (serialized) from scanning threads:
	 * roughly every progress_interval scanned entries (0 = 1024),
	 * more often at most. current_path is valid only during the call. */
	launcher_scan_progress_callback progress;
	void *progress_context;
	size_t progress_interval;
	/* Optional cooperative cancellation: when non-NULL and
	 * *cancel_requested becomes true, the scan stops at the next
	 * entry boundary and launcher_scan() returns false with
	 * stats.cancelled set. NULL (the default) never cancels. */
	const _Atomic bool *cancel_requested;
} launcher_scan_config;

/* Defaults: hidden included, ignore files respected, symlinked dirs
 * not followed, 1 worker, progress every 1024 entries, no roots. */
launcher_scan_config launcher_scan_config_default(void);

/*
 * Scan synchronously (call from a non-UI thread). out_entries must
 * be a zero-initialised launcher_array; on success it owns the
 * results (release with launcher_scan_results_free). Returns false
 * on invalid config or fatal allocation/cancellation; per-entry
 * errors are reported in stats instead. out_stats may be NULL.
 */
bool launcher_scan(const launcher_scan_config *config,
		   launcher_array *out_entries, launcher_scan_stats *out_stats);

/* Free every entry path and reset the array to its zero state. */
void launcher_scan_results_free(launcher_array *entries);

/* ---------------- asynchronous scanner job ---------------- */

typedef struct launcher_indexer launcher_indexer;

/* Create a job, deep-copying roots/exclude patterns from config so
 * the caller may free its strings immediately. The progress
 * callback/ctx in config are kept (borrowed ctx). */
launcher_indexer *launcher_indexer_create(const launcher_scan_config *config);

/* Spawn the single scanner thread (scan still parallelises
 * internally). False if already started. */
bool launcher_indexer_start(launcher_indexer *job);

/* Snapshot counters without blocking. out_progress/out_done may be
 * NULL to skip. False only on NULL job. */
bool launcher_indexer_poll(launcher_indexer *job,
			   launcher_scan_progress *out_progress, bool *out_done);

/* Join the scanner thread and take ownership of the results array
 * (caller frees via launcher_scan_results_free). Callable once. */
bool launcher_indexer_wait(launcher_indexer *job, launcher_array *out_entries,
			   launcher_scan_stats *out_stats);

/* Cancel (if running), join, and free everything remaining. */
void launcher_indexer_destroy(launcher_indexer *job);

#endif /* LAUNCHER_INDEXER_H */
