/*
 * inotify-based incremental updates. See launcher/watcher.h for
 * the contract: batched/coalesced event application, rename
 * pairing by cookie, recursive watch registration for new
 * subtrees, and reconciliation rescans on queue overflow.
 */

#include "launcher/watcher.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/poll.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "ignore.h"
#include "launcher/memory.h"

#define WATCH_MASK (IN_CREATE | IN_DELETE | IN_MODIFY | IN_CLOSE_WRITE | \
		    IN_MOVED_FROM | IN_MOVED_TO | IN_DELETE_SELF | \
		    IN_MOVE_SELF | IN_ATTRIB | IN_ONLYDIR)
#define READ_CHUNK_BYTES (64 * 1024)
#define POLL_TIMEOUT_MS 50

typedef struct {
	int wd;
	char *path; /* owned */
} watch_entry;

typedef struct {
	uint64_t device_id;
	uint64_t inode_number;
} ancestor_id;

typedef enum {
	PENDING_UPSERT,
	PENDING_DELETE,
	PENDING_MOVE
} pending_kind;

typedef struct {
	char *key_path; /* owned current path */
	char *old_path; /* owned source path, PENDING_MOVE only */
	pending_kind kind;
	bool is_dir;
	bool created;  /* created within this batch (no DB row yet) */
	bool refresh;  /* MOVE: refresh metadata at destination too */
} pending_op;

typedef struct {
	uint32_t cookie;
	char *path; /* owned */
	bool is_dir;
} moved_from_entry;

struct launcher_watcher {
	int fd;
	launcher_scan_config config;
	char **owned_roots;
	char **owned_excludes;
	launcher_database *db; /* borrowed */

	launcher_array watches; /* of watch_entry; guarded by mutex */
	pthread_mutex_t mutex;

	pthread_t thread;
	bool worker_started;
	_Atomic bool stop_requested;
	_Atomic bool worker_running;

	unsigned char *read_buffer;

	_Atomic size_t events_processed;
	_Atomic size_t db_updates;
	_Atomic size_t moves;
	_Atomic size_t subtree_scans;
	_Atomic size_t overflows;
	_Atomic size_t reconciliations;
	_Atomic size_t errors;
};

/* ---------------- small helpers ---------------- */

static char **dup_string_array(const char **strings, size_t count)
{
	char **copy;
	size_t i;

	if (count == 0) {
		return NULL;
	}
	copy = calloc(count, sizeof(*copy));
	if (copy == NULL) {
		return NULL;
	}
	for (i = 0; i < count; i++) {
		copy[i] = launcher_strdup(strings[i]);
		if (copy[i] == NULL) {
			while (i > 0) {
				free(copy[--i]);
			}
			free(copy);
			return NULL;
		}
	}
	return copy;
}

static void free_string_array(char **strings, size_t count)
{
	size_t i;

	if (strings == NULL) {
		return;
	}
	for (i = 0; i < count; i++) {
		free(strings[i]);
	}
	free(strings);
}

static char *dup_normalised(const char *path)
{
	char *copy = launcher_strdup(path);
	size_t len;

	if (copy == NULL) {
		return NULL;
	}
	len = strlen(copy);
	while (len > 1 && copy[len - 1] == '/') {
		copy[--len] = '\0';
	}
	return copy;
}

static char *join_path(const char *dir, const char *name)
{
	size_t dir_len = strlen(dir);
	size_t name_len = strlen(name);
	bool need_slash = dir_len > 0 && dir[dir_len - 1] != '/';
	char *result;

	if (name_len > SIZE_MAX - dir_len - 2) {
		return NULL;
	}
	result = malloc(dir_len + (need_slash ? 1 : 0) + name_len + 1);
	if (result == NULL) {
		return NULL;
	}
	memcpy(result, dir, dir_len);
	if (need_slash) {
		result[dir_len++] = '/';
	}
	memcpy(result + dir_len, name, name_len + 1);
	return result;
}

static const char *base_name(const char *path)
{
	const char *slash = strrchr(path, '/');

	return slash != NULL ? slash + 1 : path;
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

static int64_t wall_now_ns(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_REALTIME, &ts) != 0) {
		return 0;
	}
	return (int64_t)ts.tv_sec * INT64_C(1000000000) + (int64_t)ts.tv_nsec;
}

static bool is_noisy_dir_name(const char *name)
{
	static const char *const noisy[] = {
		".git",		".cache",	 "node_modules", "build",
		"target",	"__pycache__", "dist",	      "venv",
		".venv",	".tox",	     ".next",	      ".pytest_cache",
	};
	size_t i;

	for (i = 0; i < sizeof(noisy) / sizeof(noisy[0]); i++) {
		if (strcmp(name, noisy[i]) == 0) {
			return true;
		}
	}
	return false;
}

static bool is_database_file(const launcher_watcher *watcher, const char *path)
{
	const char *db_path = launcher_database_path(watcher->db);
	size_t len;
	const char *suffix;

	if (db_path == NULL) {
		return false;
	}
	if (strcmp(path, db_path) == 0) {
		return true;
	}
	len = strlen(db_path);
	if (strncmp(path, db_path, len) != 0) {
		return false;
	}
	suffix = path + len;
	return strcmp(suffix, "-wal") == 0 || strcmp(suffix, "-shm") == 0 ||
	       strcmp(suffix, "-journal") == 0;
}

/* Longest configured root containing path, or NULL. */
static const char *find_root(const launcher_watcher *watcher, const char *path,
			     const char **relative_out)
{
	const char *best = NULL;
	size_t best_len = 0;
	size_t i;

	for (i = 0; i < watcher->config.root_count; i++) {
		const char *root = watcher->config.roots[i];
		size_t len = strlen(root);

		if (strcmp(root, "/") == 0) {
			if (best == NULL) {
				best = root;
				best_len = len;
			}
			continue;
		}
		if ((strncmp(path, root, len) == 0 &&
		     (path[len] == '\0' || path[len] == '/')) &&
		    len > best_len) {
			best = root;
			best_len = len;
		}
	}
	if (best != NULL && relative_out != NULL) {
		if (strcmp(best, "/") == 0) {
			*relative_out = path + 1;
		} else if (path[best_len] == '\0') {
			*relative_out = base_name(path);
		} else {
			*relative_out = path + best_len + 1;
		}
	}
	return best;
}

/* Evaluate .gitignore/.ignore stacks along the path's ancestors. */
static bool ignore_excludes(launcher_watcher *watcher, const char *path,
			    bool is_dir)
{
	char *parent = derive_parent(path);
	const char *root = find_root(watcher, path, NULL);
	launcher_array prefixes; /* of char * */
	launcher_ignore_file **files = NULL;
	size_t files_count = 0;
	size_t files_cap = 0;
	bool decided = false;
	bool ignored = false;
	size_t i;

	if (parent == NULL ||
	    !launcher_array_init(&prefixes, sizeof(char *))) {
		free(parent);
		return false;
	}
	{
		char *root_copy = launcher_strdup(root != NULL ? root : parent);
		bool pushed = root_copy != NULL &&
			      launcher_array_push(&prefixes, &root_copy);
		size_t parent_len = strlen(parent);
		size_t root_len = root != NULL ? strlen(root) : parent_len;

		if (!pushed) {
			free(root_copy);
		}
		if (root != NULL) {
			for (i = root_len + 1; i <= parent_len; i++) {
				if (i == parent_len || parent[i] == '/') {
					char *prefix = malloc(i + 1);

					if (prefix == NULL) {
						break;
					}
					memcpy(prefix, parent, i);
					prefix[i] = '\0';
					if (!launcher_array_push(&prefixes, &prefix)) {
						free(prefix);
						break;
					}
				}
			}
		}
	}

	for (i = 0; i < prefixes.len; i++) {
		char *prefix = ((char **)prefixes.data)[i];
		static const char *const names[] = {".gitignore", ".ignore"};
		size_t n;

		if (!watcher->config.respect_ignore_files) {
			break;
		}
		for (n = 0; n < 2; n++) {
			char *full = join_path(prefix, names[n]);
			launcher_ignore_file *file =
				full != NULL
					? launcher_ignore_parse_file(prefix, full)
					: NULL;

			free(full);
			if (file != NULL) {
				if (files_count == files_cap) {
					size_t new_cap = files_cap != 0 ? files_cap * 2 : 16;
					launcher_ignore_file **grown = realloc(
						files, new_cap * sizeof(*grown));

					if (grown == NULL) {
						launcher_ignore_file_free(file);
						continue;
					}
					files = grown;
					files_cap = new_cap;
				}
				files[files_count++] = file;
			}
		}
	}

	decided = launcher_ignore_stack_decides(files, files_count, path,
						base_name(path), is_dir, &ignored);

	for (i = 0; i < files_count; i++) {
		launcher_ignore_file_free(files[i]);
	}
	free(files);
	for (i = 0; i < prefixes.len; i++) {
		free(((char **)prefixes.data)[i]);
	}
	launcher_array_deinit(&prefixes);
	free(parent);
	return decided && ignored;
}

static bool event_path_excluded(launcher_watcher *watcher, const char *path,
				bool effective_is_dir)
{
	const char *name = base_name(path);
	const char *relative = name;
	size_t i;

	if (is_database_file(watcher, path)) {
		return true;
	}
	if (!watcher->config.include_hidden && name[0] == '.') {
		return true;
	}
	find_root(watcher, path, &relative);
	for (i = 0; i < watcher->config.exclude_count; i++) {
		if (launcher_ignore_configured_matches(
			    watcher->config.exclude_patterns[i], relative, name,
			    effective_is_dir)) {
			return true;
		}
	}
	if (ignore_excludes(watcher, path, effective_is_dir)) {
		return true;
	}
	return effective_is_dir && is_noisy_dir_name(name);
}

/* ---------------- watches ---------------- */

static bool add_watch_path(launcher_watcher *watcher, const char *path)
{
	watch_entry entry;
	size_t i;
	int wd;
	bool ok;

	pthread_mutex_lock(&watcher->mutex);
	for (i = 0; i < watcher->watches.len; i++) {
		watch_entry *existing = &((watch_entry *)watcher->watches.data)[i];

		if (strcmp(existing->path, path) == 0) {
			pthread_mutex_unlock(&watcher->mutex);
			return true; /* idempotent by path */
		}
	}
	wd = inotify_add_watch(watcher->fd, path, WATCH_MASK);
	if (wd < 0) {
		pthread_mutex_unlock(&watcher->mutex);
		atomic_fetch_add(&watcher->errors, 1);
		return false;
	}
	/* same inode reached via a second path reuses the wd */
	for (i = 0; i < watcher->watches.len; i++) {
		watch_entry *existing = &((watch_entry *)watcher->watches.data)[i];

		if (existing->wd == wd) {
			char *copy = launcher_strdup(path);

			if (copy == NULL) {
				pthread_mutex_unlock(&watcher->mutex);
				return false;
			}
			free(existing->path);
			existing->path = copy;
			pthread_mutex_unlock(&watcher->mutex);
			return true;
		}
	}
	entry.wd = wd;
	entry.path = launcher_strdup(path);
	ok = entry.path != NULL &&
	     launcher_array_push(&watcher->watches, &entry);
	if (!ok) {
		free(entry.path);
		inotify_rm_watch(watcher->fd, wd);
	}
	pthread_mutex_unlock(&watcher->mutex);
	return ok;
}

static char *watch_path_for_wd(launcher_watcher *watcher, int wd)
{
	size_t i;
	char *copy = NULL;

	pthread_mutex_lock(&watcher->mutex);
	for (i = 0; i < watcher->watches.len; i++) {
		watch_entry *entry = &((watch_entry *)watcher->watches.data)[i];

		if (entry->wd == wd) {
			copy = launcher_strdup(entry->path);
			break;
		}
	}
	pthread_mutex_unlock(&watcher->mutex);
	return copy;
}

static void remove_watch_by_wd(launcher_watcher *watcher, int wd,
			       bool remove_from_kernel)
{
	size_t i;

	pthread_mutex_lock(&watcher->mutex);
	for (i = 0; i < watcher->watches.len; i++) {
		watch_entry *entry = &((watch_entry *)watcher->watches.data)[i];

		if (entry->wd == wd) {
			size_t j;

			if (remove_from_kernel) {
				inotify_rm_watch(watcher->fd, wd);
			}
			free(entry->path);
			for (j = i; j + 1 < watcher->watches.len; j++) {
				((watch_entry *)watcher->watches.data)[j] =
					((watch_entry *)watcher->watches.data)[j + 1];
			}
			watcher->watches.len--;
			break;
		}
	}
	pthread_mutex_unlock(&watcher->mutex);
}

static void remove_watches_under(launcher_watcher *watcher,
				 const char *prefix, bool remove_from_kernel)
{
	size_t prefix_len = strlen(prefix);
	size_t i = 0;

	pthread_mutex_lock(&watcher->mutex);
	while (i < watcher->watches.len) {
		watch_entry *entry = &((watch_entry *)watcher->watches.data)[i];
		bool exact = strcmp(entry->path, prefix) == 0;
		bool under = strncmp(entry->path, prefix, prefix_len) == 0 &&
			     entry->path[prefix_len] == '/';

		if (exact || under) {
			size_t j;

			if (remove_from_kernel) {
				inotify_rm_watch(watcher->fd, entry->wd);
			}
			free(entry->path);
			for (j = i; j + 1 < watcher->watches.len; j++) {
				((watch_entry *)watcher->watches.data)[j] =
					((watch_entry *)watcher->watches.data)[j + 1];
			}
			watcher->watches.len--;
		} else {
			i++;
		}
	}
	pthread_mutex_unlock(&watcher->mutex);
}

static void update_watch_prefix(launcher_watcher *watcher,
				const char *old_path, const char *new_path)
{
	size_t old_len = strlen(old_path);
	size_t i;

	pthread_mutex_lock(&watcher->mutex);
	for (i = 0; i < watcher->watches.len; i++) {
		watch_entry *entry = &((watch_entry *)watcher->watches.data)[i];
		bool exact = strcmp(entry->path, old_path) == 0;
		bool under = strncmp(entry->path, old_path, old_len) == 0 &&
			     entry->path[old_len] == '/';
		char *updated;

		if (!exact && !under) {
			continue;
		}
		updated = join_path(new_path, entry->path + old_len +
					      (exact ? 0 : 1));
		if (exact) {
			free(updated);
			updated = launcher_strdup(new_path);
		}
		if (updated != NULL) {
			free(entry->path);
			entry->path = updated;
		}
	}
	pthread_mutex_unlock(&watcher->mutex);
}

static bool ancestors_contain(const launcher_array *ancestors,
			      uint64_t device_id, uint64_t inode_number)
{
	size_t i;

	for (i = 0; i < ancestors->len; i++) {
		const ancestor_id *id = &((const ancestor_id *)ancestors->data)[i];

		if (id->device_id == device_id && id->inode_number == inode_number) {
			return true;
		}
	}
	return false;
}

static bool register_recursive(launcher_watcher *watcher, const char *path,
			       launcher_array *ancestors)
{
	struct stat st;
	ancestor_id id;
	DIR *dir;
	struct dirent *entry;
	bool ok = true;

	if (lstat(path, &st) != 0) {
		return false;
	}
	if (S_ISLNK(st.st_mode)) {
		struct stat target;

		if (!watcher->config.follow_symlinked_dirs ||
		    stat(path, &target) != 0 || !S_ISDIR(target.st_mode)) {
			return true; /* not ours to follow */
		}
		st = target;
	} else if (!S_ISDIR(st.st_mode)) {
		return false;
	}
	id.device_id = (uint64_t)st.st_dev;
	id.inode_number = (uint64_t)st.st_ino;
	if (ancestors_contain(ancestors, id.device_id, id.inode_number)) {
		return true;
	}
	if (!add_watch_path(watcher, path)) {
		ok = false;
	}
	if (!launcher_array_push(ancestors, &id)) {
		return false;
	}
	dir = opendir(path);
	if (dir == NULL) {
		ancestors->len--;
		return ok;
	}
	while ((entry = readdir(dir)) != NULL) {
		char *child;

		if (strcmp(entry->d_name, ".") == 0 ||
		    strcmp(entry->d_name, "..") == 0 ||
		    is_noisy_dir_name(entry->d_name)) {
			continue;
		}
		child = join_path(path, entry->d_name);
		if (child != NULL) {
			register_recursive(watcher, child, ancestors);
			free(child);
		}
	}
	closedir(dir);
	ancestors->len--;
	return ok;
}

/* ---------------- pending batch ---------------- */

static pending_op *find_op(launcher_array *ops, const char *key)
{
	size_t i;

	for (i = 0; i < ops->len; i++) {
		pending_op *op = &((pending_op *)ops->data)[i];

		if (strcmp(op->key_path, key) == 0) {
			return op;
		}
	}
	return NULL;
}

static bool append_op(launcher_array *ops, pending_kind kind,
		      const char *key, const char *old_path, bool is_dir,
		      bool created)
{
	pending_op op;

	memset(&op, 0, sizeof(op));
	op.key_path = launcher_strdup(key);
	op.old_path = old_path != NULL ? launcher_strdup(old_path) : NULL;
	op.kind = kind;
	op.is_dir = is_dir;
	op.created = created;
	if (op.key_path == NULL || (old_path != NULL && op.old_path == NULL) ||
	    !launcher_array_push(ops, &op)) {
		free(op.key_path);
		free(op.old_path);
		return false;
	}
	return true;
}

static bool pending_upsert(launcher_array *ops, const char *path, bool is_dir,
			   bool created)
{
	pending_op *op = find_op(ops, path);

	if (op == NULL) {
		return append_op(ops, PENDING_UPSERT, path, NULL, is_dir, created);
	}
	op->is_dir = is_dir;
	if (op->kind == PENDING_DELETE) {
		op->kind = PENDING_UPSERT;
		op->created = created;
	} else if (op->kind == PENDING_MOVE) {
		op->refresh = true;
	} else {
		op->created = op->created || created;
	}
	return true;
}

static bool pending_delete(launcher_array *ops, const char *path, bool is_dir)
{
	pending_op *op = find_op(ops, path);

	if (op == NULL) {
		return append_op(ops, PENDING_DELETE, path, NULL, is_dir, false);
	}
	op->is_dir = is_dir;
	if (op->kind == PENDING_MOVE) {
		/* moved then deleted: net delete of the source */
		free(op->key_path);
		op->key_path = op->old_path;
		op->old_path = NULL;
		op->kind = PENDING_DELETE;
	} else {
		op->kind = PENDING_DELETE;
	}
	op->created = false;
	op->refresh = false;
	return true;
}

static bool replace_key_prefix(pending_op *op, const char *old_path,
			       const char *new_path)
{
	size_t new_len = strlen(new_path);
	size_t rest_len = strlen(op->key_path + strlen(old_path));
	char *updated = malloc(new_len + rest_len + 1);

	if (updated == NULL) {
		return false;
	}
	memcpy(updated, new_path, new_len);
	memcpy(updated + new_len, op->key_path + strlen(old_path),
	       rest_len + 1);
	free(op->key_path);
	op->key_path = updated;
	return true;
}

static bool pending_move(launcher_array *ops, const char *old_path,
			 const char *new_path, bool is_dir)
{
	size_t old_len = strlen(old_path);
	size_t i;
	bool handled = false;

	for (i = 0; i < ops->len; i++) {
		pending_op *op = &((pending_op *)ops->data)[i];
		bool exact = strcmp(op->key_path, old_path) == 0;
		bool under = is_dir &&
			     strncmp(op->key_path, old_path, old_len) == 0 &&
			     op->key_path[old_len] == '/';

		if (exact) {
			if (op->kind == PENDING_UPSERT && op->created &&
			    op->old_path == NULL) {
				/* created this batch: just rename the upsert */
				free(op->key_path);
				op->key_path = launcher_strdup(new_path);
				if (op->key_path == NULL) {
					return false;
				}
			} else if (op->kind == PENDING_MOVE) {
				/* chained move: retarget the destination */
				free(op->key_path);
				op->key_path = launcher_strdup(new_path);
				if (op->key_path == NULL) {
					return false;
				}
			} else {
				op->kind = PENDING_MOVE;
				op->old_path = launcher_strdup(old_path);
				op->refresh = true;
				free(op->key_path);
				op->key_path = launcher_strdup(new_path);
				if (op->old_path == NULL || op->key_path == NULL) {
					return false;
				}
			}
			op->is_dir = is_dir;
			handled = true;
		} else if (under) {
			if (!replace_key_prefix(op, old_path, new_path)) {
				return false;
			}
		}
	}
	if (!handled) {
		return append_op(ops, PENDING_MOVE, new_path, old_path, is_dir,
				 false);
	}
	return true;
}

static void pending_free(launcher_array *ops)
{
	size_t i;

	if (ops->elem_size != 0) {
		pending_op *items = ops->data;

		for (i = 0; i < ops->len; i++) {
			free(items[i].key_path);
			free(items[i].old_path);
		}
	}
	launcher_array_deinit(ops);
}

/* ---------------- flushing to the database ---------------- */

static int64_t time_ns_of(const struct stat *st)
{
	return (int64_t)st->st_mtim.tv_sec * INT64_C(1000000000) +
	       (int64_t)st->st_mtim.tv_nsec;
}

static bool upsert_single(launcher_watcher *watcher, const char *path,
			  const struct stat *st, launcher_entry_kind kind)
{
	launcher_array one = {0};
	launcher_index_entry entry;
	bool ok;

	entry.path = (char *)path;
	entry.basename = (char *)base_name(path);
	entry.kind = kind;
	entry.hidden = entry.basename[0] == '.';
	entry.size_bytes = (int64_t)st->st_size;
	entry.mtime_ns = time_ns_of(st);
	entry.device_id = (uint64_t)st->st_dev;
	entry.inode_number = (uint64_t)st->st_ino;
	entry.id = 0;

	ok = launcher_array_init(&one, sizeof(launcher_index_entry)) &&
	     launcher_array_push(&one, &entry) &&
	     launcher_database_upsert_entries(watcher->db, &one, wall_now_ns());
	launcher_array_deinit(&one); /* path is borrowed, not owned */
	return ok;
}

static bool refresh_path(launcher_watcher *watcher, const char *path)
{
	struct stat st;
	struct stat target_st;
	bool effective_is_dir = false;
	launcher_entry_kind kind = LAUNCHER_ENTRY_OTHER;

	if (lstat(path, &st) != 0) {
		return false; /* vanished again */
	}
	if (S_ISDIR(st.st_mode)) {
		kind = LAUNCHER_ENTRY_DIRECTORY;
		effective_is_dir = true;
	} else if (S_ISLNK(st.st_mode)) {
		kind = LAUNCHER_ENTRY_SYMLINK;
		if (watcher->config.follow_symlinked_dirs &&
		    stat(path, &target_st) == 0 && S_ISDIR(target_st.st_mode)) {
			effective_is_dir = true;
		}
	} else if (S_ISREG(st.st_mode)) {
		kind = LAUNCHER_ENTRY_FILE;
	} else {
		return false;
	}
	if (event_path_excluded(watcher, path, effective_is_dir)) {
		return false;
	}
	if (!effective_is_dir) {
		return upsert_single(watcher, path, &st, kind);
	}

	/* Directory: watch it, index it, then index the subtree that
	 * may have been populated before the watch existed. */
	add_watch_path(watcher, path);
	if (!upsert_single(watcher, path, &st, kind)) {
		return false;
	}
	{
		launcher_scan_config config = watcher->config;
		const char *roots[1] = {path};
		launcher_array entries = {0};
		size_t i;

		config.roots = roots;
		config.root_count = 1;
		if (!launcher_scan(&config, &entries, NULL)) {
			launcher_scan_results_free(&entries);
			return false;
		}
		atomic_fetch_add(&watcher->subtree_scans, 1);
		if (!launcher_database_upsert_entries(watcher->db, &entries,
						       wall_now_ns())) {
			launcher_scan_results_free(&entries);
			return false;
		}
		for (i = 0; i < entries.len; i++) {
			launcher_index_entry *entry =
				&((launcher_index_entry *)entries.data)[i];

			if (entry->kind == LAUNCHER_ENTRY_DIRECTORY) {
				add_watch_path(watcher, entry->path);
			}
		}
		launcher_scan_results_free(&entries);
	}
	return true;
}

static bool flush_pending(launcher_watcher *watcher, launcher_array *ops)
{
	size_t i;
	bool ok = true;

	for (i = 0; i < ops->len && ok; i++) {
		pending_op *op = &((pending_op *)ops->data)[i];

		if (is_database_file(watcher, op->key_path) &&
		    op->kind != PENDING_DELETE) {
			continue;
		}
		if (op->kind == PENDING_DELETE) {
			bool deleted;

			if (op->is_dir) {
				deleted = launcher_database_delete_subtree(
					watcher->db, op->key_path);
			} else {
				const char *paths[1] = {op->key_path};

				deleted = launcher_database_delete_many(
					watcher->db, paths, 1);
			}
			ok = deleted;
			if (ok) {
				atomic_fetch_add(&watcher->db_updates, 1);
			}
		} else if (op->kind == PENDING_MOVE) {
			if (event_path_excluded(watcher, op->key_path, op->is_dir)) {
				ok = op->is_dir
				     ? launcher_database_delete_subtree(
					       watcher->db, op->old_path)
				     : launcher_database_delete_many(
					       watcher->db,
					       (const char *const *)&op->old_path, 1);
				if (ok && op->is_dir) {
					remove_watches_under(watcher, op->old_path,
							     true);
				}
			} else if (launcher_database_move_path(watcher->db,
							       op->old_path,
							       op->key_path)) {
				atomic_fetch_add(&watcher->moves, 1);
				atomic_fetch_add(&watcher->db_updates, 1);
				if (op->refresh) {
					refresh_path(watcher, op->key_path);
				}
				continue;
			} else {
				/* source row unknown: index destination afresh */
				refresh_path(watcher, op->key_path);
			}
			if (ok) {
				atomic_fetch_add(&watcher->db_updates, 1);
			}
		} else { /* PENDING_UPSERT */
			if (refresh_path(watcher, op->key_path)) {
				atomic_fetch_add(&watcher->db_updates, 1);
			}
		}
	}
	return ok;
}

/* ---------------- reconciliation ---------------- */

struct path_list_capture {
	launcher_array paths; /* of char * */
	bool failed;
};

static void capture_path(void *ctx, const launcher_file_record *record)
{
	struct path_list_capture *capture = ctx;
	char *copy = launcher_strdup(record->path != NULL ? record->path : "");

	if (copy == NULL || !launcher_array_push(&capture->paths, &copy)) {
		free(copy);
		capture->failed = true;
	}
}

static bool watcher_reconcile_internal(launcher_watcher *watcher)
{
	struct path_list_capture db_paths;
	launcher_array scanned = {0};
	char **stale = NULL;
	size_t stale_count = 0;
	size_t stale_cap = 0;
	size_t db_index = 0;
	size_t scan_index = 0;
	bool ok = true;

	atomic_fetch_add(&watcher->reconciliations, 1);
	memset(&db_paths, 0, sizeof(db_paths));
	if (!launcher_array_init(&db_paths.paths, sizeof(char *)) ||
	    !launcher_database_list(watcher->db, capture_path, &db_paths) ||
	    db_paths.failed) {
		ok = false;
		goto out;
	}
	if (!launcher_scan(&watcher->config, &scanned, NULL)) {
		ok = false;
		goto out;
	}
	if (!launcher_database_upsert_entries(watcher->db, &scanned, wall_now_ns())) {
		ok = false;
		goto out;
	}
	/* both lists are path-sorted: collect stale rows by merging */
	while (db_index < db_paths.paths.len) {
		char *db_path = ((char **)db_paths.paths.data)[db_index];
		const char *scan_path = NULL;
		int cmp;

		if (scan_index < scanned.len) {
			const launcher_index_entry *entry =
				&((const launcher_index_entry *)scanned.data)[scan_index];

			scan_path = entry->path;
		}
		cmp = scan_path != NULL ? strcmp(db_path, scan_path) : 1;
		if (cmp == 0) {
			db_index++;
			scan_index++;
		} else if (scan_path == NULL || cmp < 0) {
			if (stale_count == stale_cap) {
				size_t new_cap = stale_cap != 0 ? stale_cap * 2 : 64;
				char **grown = realloc(stale,
						      new_cap * sizeof(*grown));

				if (grown == NULL) {
					ok = false;
					break;
				}
				stale = grown;
				stale_cap = new_cap;
			}
			stale[stale_count++] = db_path;
			db_index++;
		} else {
			scan_index++;
		}
	}
	if (ok && stale_count > 0) {
		ok = launcher_database_delete_many(
			watcher->db, (const char *const *)stale, stale_count);
	}
	if (ok) {
		/* rebuild watches from the rescanned tree */
		size_t i;

		pthread_mutex_lock(&watcher->mutex);
		for (i = 0; i < watcher->watches.len; i++) {
			watch_entry *entry =
				&((watch_entry *)watcher->watches.data)[i];

			inotify_rm_watch(watcher->fd, entry->wd);
			free(entry->path);
		}
		watcher->watches.len = 0;
		pthread_mutex_unlock(&watcher->mutex);
		for (i = 0; i < watcher->config.root_count; i++) {
			launcher_watcher_register_tree(watcher,
						       watcher->config.roots[i]);
		}
	}
out:
	free(stale);
	if (db_paths.paths.elem_size != 0) {
		size_t i;

		for (i = 0; i < db_paths.paths.len; i++) {
			free(((char **)db_paths.paths.data)[i]);
		}
		launcher_array_deinit(&db_paths.paths);
	}
	launcher_scan_results_free(&scanned);
	return ok;
}

/* ---------------- event draining ---------------- */

static int process_events(launcher_watcher *watcher, char *buffer,
			  size_t length)
{
	launcher_array ops = {0};
	launcher_array moved_froms = {0};
	size_t offset = 0;
	int applied = 0;
	bool overflow = false;
	bool fatal = false;

	if (!launcher_array_init(&ops, sizeof(pending_op)) ||
	    !launcher_array_init(&moved_froms, sizeof(moved_from_entry))) {
		pending_free(&ops);
		pending_free(&moved_froms);
		return -1;
	}

	while (offset + sizeof(struct inotify_event) <= length && !fatal) {
		struct inotify_event *event =
			(struct inotify_event *)(buffer + offset);
		size_t advance = sizeof(*event) +
				 (event->len > 0 ? event->len : 0);

		if (event->wd == -1 &&
		    (event->mask & IN_Q_OVERFLOW) != 0) {
			overflow = true;
			atomic_fetch_add(&watcher->overflows, 1);
			offset += advance;
			continue;
		}
		atomic_fetch_add(&watcher->events_processed, 1);
		if ((event->mask & IN_IGNORED) != 0) {
			remove_watch_by_wd(watcher, event->wd, false);
			offset += advance;
			continue;
		}
		{
			char *parent = watch_path_for_wd(watcher, event->wd);
			char *full = NULL;

			if (parent == NULL) {
				offset += advance;
				continue;
			}
			if (event->name[0] != '\0') {
				full = join_path(parent, event->name);
			} else {
				full = launcher_strdup(parent);
			}
			free(parent);
			if (full == NULL) {
				fatal = true;
				break;
			}

			if ((event->mask & IN_DELETE_SELF) != 0) {
				fatal = !pending_delete(&ops, full, true);
			} else if ((event->mask & IN_MOVE_SELF) != 0) {
				/* parent MOVED_FROM/TO pair carries the paths */
			} else if ((event->mask & IN_MOVED_FROM) != 0) {
				moved_from_entry entry;

				entry.cookie = event->cookie;
				entry.path = full;
				entry.is_dir =
					(event->mask & IN_ISDIR) != 0;
				full = NULL;
				if (event->cookie == 0 ||
				    !launcher_array_push(&moved_froms, &entry)) {
					free(entry.path);
					if (event->cookie != 0) {
						fatal = true;
					} else {
						fatal = !pending_delete(
							&ops, entry.path,
							entry.is_dir);
					}
				}
			} else if ((event->mask & IN_MOVED_TO) != 0) {
				bool is_dir = (event->mask & IN_ISDIR) != 0;
				size_t i;
				bool matched = false;

				for (i = 0; i < moved_froms.len; i++) {
					moved_from_entry *from =
						&((moved_from_entry *)moved_froms.data)[i];

					if (from->cookie == event->cookie &&
					    event->cookie != 0) {
						char *source = from->path;
						size_t j;

						fatal = !pending_move(
							&ops, source, full,
							is_dir || from->is_dir);
						if (is_dir || from->is_dir) {
							update_watch_prefix(watcher,
									    source, full);
						}
						free(source);
						for (j = i; j + 1 < moved_froms.len; j++) {
							((moved_from_entry *)moved_froms.data)[j] =
								((moved_from_entry *)moved_froms.data)[j + 1];
						}
						moved_froms.len--;
						matched = true;
						break;
					}
				}
				if (!matched) {
					fatal = !pending_upsert(&ops, full, is_dir,
								true);
				}
			} else if ((event->mask & IN_DELETE) != 0) {
				fatal = !pending_delete(&ops, full,
							(event->mask & IN_ISDIR) != 0);
			} else if ((event->mask & (IN_CREATE | IN_MODIFY |
						   IN_CLOSE_WRITE | IN_ATTRIB)) != 0) {
				bool created =
					(event->mask & IN_CREATE) != 0;
				fatal = !pending_upsert(
					&ops, full,
					(event->mask & IN_ISDIR) != 0, created);
			}
			free(full);
		}
		offset += advance;
		applied++;
	}

	/* unmatched MOVED_FROM entries moved out of the tree (or away) */
	if (!fatal) {
		size_t i;

		for (i = 0; i < moved_froms.len; i++) {
			moved_from_entry *from =
				&((moved_from_entry *)moved_froms.data)[i];

			if (!pending_delete(&ops, from->path, from->is_dir)) {
				fatal = true;
				break;
			}
			if (from->is_dir) {
				remove_watches_under(watcher, from->path, true);
			}
		}
	}
	{
		size_t i;

		for (i = 0; i < moved_froms.len; i++) {
			free(((moved_from_entry *)moved_froms.data)[i].path);
		}
	}
	launcher_array_deinit(&moved_froms);

	if (!fatal && !flush_pending(watcher, &ops)) {
		fatal = true;
	}
	pending_free(&ops);

	if (overflow && !fatal) {
		/* recovery: rescan configured roots and rebuild watches */
		watcher_reconcile_internal(watcher);
	}
	return fatal ? -1 : applied;
}

static int drain_and_process(launcher_watcher *watcher)
{
	char *buffer = NULL;
	size_t length = 0;
	size_t capacity = 0;
	int result;

	for (;;) {
		ssize_t got;

		if (length + READ_CHUNK_BYTES > capacity) {
			size_t new_capacity = capacity != 0 ? capacity * 2
							    : READ_CHUNK_BYTES * 4;
			char *grown;

			while (new_capacity < length + READ_CHUNK_BYTES) {
				new_capacity *= 2;
			}
			grown = realloc(buffer, new_capacity);
			if (grown == NULL) {
				free(buffer);
				return -1;
			}
			buffer = grown;
			capacity = new_capacity;
		}
		got = read(watcher->fd, buffer + length,
			   READ_CHUNK_BYTES <= capacity - length
				   ? READ_CHUNK_BYTES
				   : capacity - length);
		if (got > 0) {
			length += (size_t)got;
			continue;
		}
		if (got < 0 && errno == EINTR) {
			continue;
		}
		if (got < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
			break;
		}
		free(buffer);
		return -1;
	}
	if (length == 0) {
		free(buffer);
		return 0;
	}
	result = process_events(watcher, buffer, length);
	free(buffer);
	return result;
}

static int poll_internal(launcher_watcher *watcher, int timeout_ms)
{
	struct pollfd pfd;
	int rc;

	if (watcher == NULL || watcher->fd < 0 || watcher->db == NULL) {
		return -1;
	}
	pfd.fd = watcher->fd;
	pfd.events = POLLIN;
	pfd.revents = 0;
	rc = poll(&pfd, 1, timeout_ms);
	if (rc == 0) {
		return 0;
	}
	if (rc < 0) {
		return errno == EINTR ? 0 : -1;
	}
	if ((pfd.revents & POLLERR) != 0 || (pfd.revents & POLLNVAL) != 0) {
		return -1;
	}
	if ((pfd.revents & POLLIN) == 0) {
		return 0;
	}
	return drain_and_process(watcher);
}

/* ---------------- lifecycle ---------------- */

launcher_watcher *launcher_watcher_create(const launcher_scan_config *config)
{
	launcher_watcher *watcher;
	launcher_scan_config defaults;
	size_t i;

	if (config == NULL) {
		memset(&defaults, 0, sizeof(defaults));
		defaults.include_hidden = true;
		defaults.respect_ignore_files = true;
		defaults.parallel_workers = 1;
		defaults.progress_interval = 1024;
		config = &defaults;
	}
	for (i = 0; i < config->root_count; i++) {
		if (config->roots[i] == NULL) {
			return NULL;
		}
	}
	for (i = 0; i < config->exclude_count; i++) {
		if (config->exclude_patterns[i] == NULL) {
			return NULL;
		}
	}
	watcher = calloc(1, sizeof(*watcher));
	if (watcher == NULL) {
		return NULL;
	}
	watcher->fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
	if (watcher->fd < 0) {
		free(watcher);
		return NULL;
	}
	atomic_init(&watcher->stop_requested, false);
	atomic_init(&watcher->worker_running, false);
	atomic_init(&watcher->events_processed, 0);
	atomic_init(&watcher->db_updates, 0);
	atomic_init(&watcher->moves, 0);
	atomic_init(&watcher->subtree_scans, 0);
	atomic_init(&watcher->overflows, 0);
	atomic_init(&watcher->reconciliations, 0);
	atomic_init(&watcher->errors, 0);
	if (pthread_mutex_init(&watcher->mutex, NULL) != 0 ||
	    !launcher_array_init(&watcher->watches, sizeof(watch_entry))) {
		launcher_watcher_destroy(watcher);
		return NULL;
	}
	watcher->owned_roots =
		dup_string_array(config->roots, config->root_count);
	for (i = 0; i < config->root_count; i++) {
		char *normalised =
			watcher->owned_roots != NULL
				? dup_normalised(watcher->owned_roots[i])
				: NULL;

		if (normalised == NULL) {
			launcher_watcher_destroy(watcher);
			return NULL;
		}
		free(watcher->owned_roots[i]);
		watcher->owned_roots[i] = normalised;
	}
	watcher->owned_excludes =
		dup_string_array(config->exclude_patterns, config->exclude_count);
	if ((config->root_count > 0 && watcher->owned_roots == NULL) ||
	    (config->exclude_count > 0 && watcher->owned_excludes == NULL)) {
		launcher_watcher_destroy(watcher);
		return NULL;
	}
	watcher->config = *config;
	watcher->config.roots = (const char **)watcher->owned_roots;
	watcher->config.exclude_patterns =
		(const char **)watcher->owned_excludes;
	watcher->read_buffer = malloc(READ_CHUNK_BYTES);
	if (watcher->read_buffer == NULL) {
		launcher_watcher_destroy(watcher);
		return NULL;
	}
	return watcher;
}

bool launcher_watcher_attach_database(launcher_watcher *watcher,
				      launcher_database *db)
{
	bool ok;

	if (watcher == NULL || db == NULL) {
		return false;
	}
	pthread_mutex_lock(&watcher->mutex);
	ok = watcher->db == NULL || watcher->db == db;
	if (ok) {
		watcher->db = db;
	}
	pthread_mutex_unlock(&watcher->mutex);
	return ok;
}

bool launcher_watcher_add_directory(launcher_watcher *watcher,
				    const char *path)
{
	if (watcher == NULL || path == NULL) {
		return false;
	}
	return add_watch_path(watcher, path);
}

bool launcher_watcher_register_tree(launcher_watcher *watcher, const char *root)
{
	launcher_array ancestors = {0};
	bool ok;

	if (watcher == NULL || root == NULL) {
		return false;
	}
	if (!launcher_array_init(&ancestors, sizeof(ancestor_id))) {
		return false;
	}
	ok = register_recursive(watcher, root, &ancestors);
	launcher_array_deinit(&ancestors);
	return ok;
}

size_t launcher_watcher_watch_count(launcher_watcher *watcher)
{
	size_t count;

	if (watcher == NULL) {
		return 0;
	}
	pthread_mutex_lock(&watcher->mutex);
	count = watcher->watches.len;
	pthread_mutex_unlock(&watcher->mutex);
	return count;
}

int launcher_watcher_poll(launcher_watcher *watcher, int timeout_ms)
{
	if (watcher == NULL) {
		return -1;
	}
	if (atomic_load(&watcher->worker_running)) {
		return -1; /* the worker owns the fd while running */
	}
	return poll_internal(watcher, timeout_ms);
}

bool launcher_watcher_reconcile(launcher_watcher *watcher)
{
	if (watcher == NULL || watcher->db == NULL) {
		return false;
	}
	return watcher_reconcile_internal(watcher);
}

static void *watcher_thread_main(void *arg)
{
	launcher_watcher *watcher = arg;

	while (!atomic_load(&watcher->stop_requested)) {
		int rc = poll_internal(watcher, POLL_TIMEOUT_MS);

		if (rc < 0) {
			atomic_fetch_add(&watcher->errors, 1);
		}
	}
	atomic_store(&watcher->worker_running, false);
	return NULL;
}

bool launcher_watcher_start(launcher_watcher *watcher)
{
	if (watcher == NULL || watcher->db == NULL || watcher->worker_started) {
		return false;
	}
	atomic_store(&watcher->stop_requested, false);
	atomic_store(&watcher->worker_running, true);
	watcher->worker_started = true;
	if (pthread_create(&watcher->thread, NULL, watcher_thread_main,
			   watcher) != 0) {
		watcher->worker_started = false;
		atomic_store(&watcher->worker_running, false);
		return false;
	}
	return true;
}

void launcher_watcher_stop(launcher_watcher *watcher)
{
	if (watcher == NULL || !watcher->worker_started) {
		return;
	}
	atomic_store(&watcher->stop_requested, true);
	pthread_join(watcher->thread, NULL);
	watcher->worker_started = false;
}

void launcher_watcher_destroy(launcher_watcher *watcher)
{
	size_t i;

	if (watcher == NULL) {
		return;
	}
	launcher_watcher_stop(watcher);
	if (watcher->fd >= 0) {
		close(watcher->fd);
		watcher->fd = -1;
	}
	if (watcher->watches.elem_size != 0) {
		watch_entry *entries = watcher->watches.data;

		for (i = 0; i < watcher->watches.len; i++) {
			free(entries[i].path);
		}
		launcher_array_deinit(&watcher->watches);
	}
	free_string_array(watcher->owned_roots, watcher->config.root_count);
	free_string_array(watcher->owned_excludes,
			  watcher->config.exclude_count);
	free(watcher->read_buffer);
	pthread_mutex_destroy(&watcher->mutex);
	free(watcher);
}

bool launcher_watcher_get_stats(launcher_watcher *watcher,
				launcher_watcher_stats *out_stats)
{
	if (watcher == NULL || out_stats == NULL) {
		return false;
	}
	memset(out_stats, 0, sizeof(*out_stats));
	out_stats->watches_active = launcher_watcher_watch_count(watcher);
	out_stats->events_processed =
		atomic_load(&watcher->events_processed);
	out_stats->db_updates = atomic_load(&watcher->db_updates);
	out_stats->moves = atomic_load(&watcher->moves);
	out_stats->subtree_scans = atomic_load(&watcher->subtree_scans);
	out_stats->overflows = atomic_load(&watcher->overflows);
	out_stats->reconciliations =
		atomic_load(&watcher->reconciliations);
	out_stats->errors = atomic_load(&watcher->errors);
	return true;
}
