/*
 * Filesystem scanner: metadata-only traversal with .gitignore/
 * .ignore support, symlink safety, bounded parallel directory
 * workers, progress reporting, and an async job wrapper.
 * See launcher/indexer.h for the contract.
 */

#include "launcher/indexer.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "ignore.h"
#include "launcher/memory.h"

#define MAX_PARALLEL_WORKERS 64
#define DEFAULT_PROGRESS_INTERVAL 1024

typedef struct {
	uint64_t device_id;
	uint64_t inode_number;
} ancestor_id;

typedef struct {
	char *path;			 /* owned */
	char *root;			 /* owned, normalised (no trailing /) */
	launcher_array ignore_files;	 /* of launcher_ignore_file * */
	launcher_array ancestors;	 /* of ancestor_id, incl. this dir */
} scan_task;

typedef struct {
	const launcher_scan_config *config;
	launcher_array *out_entries;

	pthread_mutex_t mutex; /* queue, entries array, registry, callback */
	pthread_cond_t queue_cond;
	launcher_array queue; /* of scan_task, used as a stack */
	size_t active_tasks;  /* queued + being scanned */
	bool fatal;		  /* guarded by mutex */

	launcher_ignore_file *ignore_registry; /* guarded by mutex */

	_Atomic size_t scanned;
	_Atomic size_t indexed;
	_Atomic size_t directories;
	_Atomic size_t errors;
	_Atomic size_t ignored;
	_Atomic size_t symlinks;
	_Atomic size_t loops;
	_Atomic size_t roots_failed;
	_Atomic bool cancelled;
	const _Atomic bool *external_cancel; /* cancel flag, may be NULL */
} scan_context;

/* ---------------- small helpers ---------------- */

static bool is_cancelled(const scan_context *ctx)
{
	if (atomic_load(&ctx->cancelled)) {
		return true;
	}
	return ctx->external_cancel != NULL &&
	       atomic_load(ctx->external_cancel);
}

static void request_stop(scan_context *ctx)
{
	atomic_store(&ctx->cancelled, true);
	pthread_mutex_lock(&ctx->mutex);
	pthread_cond_broadcast(&ctx->queue_cond);
	pthread_mutex_unlock(&ctx->mutex);
}

static char *join_path(const char *dir, const char *name)
{
	size_t dir_len = strlen(dir);
	size_t name_len = strlen(name);
	bool need_slash = dir_len > 0 && dir[dir_len - 1] != '/';
	size_t total;
	char *result;

	if (name_len > SIZE_MAX - dir_len - 2) {
		return NULL;
	}
	total = dir_len + (need_slash ? 1 : 0) + name_len + 1;
	result = malloc(total);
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

static char *dup_normalised_root(const char *path)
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

static char *basename_of(char *path)
{
	char *slash = strrchr(path, '/');

	return slash != NULL ? slash + 1 : path;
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

static const char *relative_to_root(const char *root, const char *path)
{
	size_t root_len = strlen(root);

	if (strcmp(root, "/") == 0) {
		return path + 1;
	}
	if (strncmp(path, root, root_len) == 0 && path[root_len] == '/') {
		return path + root_len + 1;
	}
	return basename_of((char *)path);
}

static int64_t time_ns_of(const struct stat *st)
{
	return (int64_t)st->st_mtim.tv_sec * INT64_C(1000000000) +
	       (int64_t)st->st_mtim.tv_nsec;
}

static void report_progress(scan_context *ctx, const char *current_path)
{
	launcher_scan_progress progress;
	launcher_scan_progress_callback callback = ctx->config->progress;

	if (callback == NULL) {
		return;
	}
	progress.entries_scanned = atomic_load(&ctx->scanned);
	progress.entries_indexed = atomic_load(&ctx->indexed);
	progress.directories_scanned = atomic_load(&ctx->directories);
	progress.errors = atomic_load(&ctx->errors);
	pthread_mutex_lock(&ctx->mutex);
	callback(ctx->config->progress_context, &progress, current_path);
	pthread_mutex_unlock(&ctx->mutex);
}

/* ---------------- task queue ---------------- */

static void task_free(scan_task *task)
{
	free(task->path);
	free(task->root);
	launcher_array_deinit(&task->ignore_files);
	launcher_array_deinit(&task->ancestors);
}

static bool push_task(scan_context *ctx, scan_task *task)
{
	bool ok;

	pthread_mutex_lock(&ctx->mutex);
	ok = !ctx->fatal && !is_cancelled(ctx) &&
	     launcher_array_push(&ctx->queue, task);
	if (ok) {
		ctx->active_tasks++;
		pthread_cond_signal(&ctx->queue_cond);
	}
	pthread_mutex_unlock(&ctx->mutex);
	return ok;
}

static bool pop_task(scan_context *ctx, scan_task *out)
{
	pthread_mutex_lock(&ctx->mutex);
	while (ctx->queue.len == 0) {
		if (ctx->active_tasks == 0 || ctx->fatal || is_cancelled(ctx)) {
			pthread_mutex_unlock(&ctx->mutex);
			return false;
		}
		pthread_cond_wait(&ctx->queue_cond, &ctx->mutex);
	}
	if (ctx->fatal || is_cancelled(ctx)) {
		pthread_mutex_unlock(&ctx->mutex);
		return false;
	}
	ctx->queue.len--;
	*out = ((scan_task *)ctx->queue.data)[ctx->queue.len];
	pthread_mutex_unlock(&ctx->mutex);
	return true;
}

static void task_done(scan_context *ctx)
{
	pthread_mutex_lock(&ctx->mutex);
	if (ctx->active_tasks > 0) {
		ctx->active_tasks--;
	}
	if (ctx->active_tasks == 0) {
		pthread_cond_broadcast(&ctx->queue_cond);
	}
	pthread_mutex_unlock(&ctx->mutex);
}

static bool clone_ignore_stack(launcher_array *dst,
			       launcher_ignore_file **src, size_t count)
{
	size_t i;

	if (!launcher_array_init(dst, sizeof(launcher_ignore_file *))) {
		return false;
	}
	for (i = 0; i < count; i++) {
		if (!launcher_array_push(dst, &src[i])) {
			launcher_array_deinit(dst);
			return false;
		}
	}
	return true;
}

static bool clone_ancestors(launcher_array *dst, const launcher_array *src,
			    ancestor_id extra)
{
	size_t i;

	if (!launcher_array_init(dst, sizeof(ancestor_id))) {
		return false;
	}
	for (i = 0; i < src->len; i++) {
		const ancestor_id *id = &((const ancestor_id *)src->data)[i];

		if (!launcher_array_push(dst, id)) {
			launcher_array_deinit(dst);
			return false;
		}
	}
	if (!launcher_array_push(dst, &extra)) {
		launcher_array_deinit(dst);
		return false;
	}
	return true;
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

/* ---------------- entries ---------------- */

static bool append_entry(scan_context *ctx, char *path_owned,
			 launcher_entry_kind kind, bool hidden,
			 const struct stat *st)
{
	launcher_index_entry entry;

	entry.path = path_owned;
	entry.basename = basename_of(path_owned);
	entry.kind = kind;
	entry.hidden = hidden;
	entry.size_bytes = (int64_t)st->st_size;
	entry.mtime_ns = time_ns_of(st);
	entry.device_id = (uint64_t)st->st_dev;
	entry.inode_number = (uint64_t)st->st_ino;
	entry.id = 0;

	pthread_mutex_lock(&ctx->mutex);
	if (!launcher_array_push(ctx->out_entries, &entry)) {
		pthread_mutex_unlock(&ctx->mutex);
		free(path_owned);
		return false;
	}
	pthread_mutex_unlock(&ctx->mutex);
	return true;
}

/* ---------------- one directory ---------------- */

static void scan_directory(scan_context *ctx, scan_task *task)
{
	DIR *dir;
	int dir_fd;
	launcher_array effective; /* of launcher_ignore_file * */
	size_t interval;
	struct dirent *dir_entry;

	dir = opendir(task->path);
	if (dir == NULL) {
		atomic_fetch_add(&ctx->errors, 1);
		return;
	}
	dir_fd = dirfd(dir);
	atomic_fetch_add(&ctx->directories, 1);

	if (!clone_ignore_stack(&effective,
				(launcher_ignore_file **)task->ignore_files.data,
				task->ignore_files.len)) {
		atomic_fetch_add(&ctx->errors, 1);
		request_stop(ctx);
		closedir(dir);
		return;
	}
	if (ctx->config->respect_ignore_files) {
		static const char *const names[] = {".gitignore", ".ignore"};
		size_t n;

		for (n = 0; n < 2; n++) {
			char *full = join_path(task->path, names[n]);
			launcher_ignore_file *file =
				full != NULL
					? launcher_ignore_parse_file(task->path, full)
					: NULL;

			free(full);
			if (file != NULL) {
				pthread_mutex_lock(&ctx->mutex);
				file->next_registry = ctx->ignore_registry;
				ctx->ignore_registry = file;
				pthread_mutex_unlock(&ctx->mutex);
				if (!launcher_array_push(&effective, &file)) {
					atomic_fetch_add(&ctx->errors, 1);
					request_stop(ctx);
					break;
				}
			}
		}
	}

	interval = ctx->config->progress_interval != 0
			   ? ctx->config->progress_interval
			   : DEFAULT_PROGRESS_INTERVAL;

	while (!is_cancelled(ctx) && (dir_entry = readdir(dir)) != NULL) {
		const char *name = dir_entry->d_name;
		char *path;
		struct stat st;
		struct stat target_st;
		bool effective_is_dir = false;
		bool has_target = false;
		launcher_entry_kind kind;
		bool hidden;
		bool ignored = false;
		bool decided = false;
		size_t scanned_now;
		size_t p;

		if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
			continue;
		}
		scanned_now = atomic_fetch_add(&ctx->scanned, 1) + 1;
		if (scanned_now % interval == 0) {
			report_progress(ctx, task->path);
		}

		path = join_path(task->path, name);
		if (path == NULL) {
			atomic_fetch_add(&ctx->errors, 1);
			request_stop(ctx);
			break;
		}
		if (fstatat(dir_fd, name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
			atomic_fetch_add(&ctx->errors, 1); /* disappeared */
			free(path);
			continue;
		}
		hidden = name[0] == '.';
		if (S_ISDIR(st.st_mode)) {
			kind = LAUNCHER_ENTRY_DIRECTORY;
			effective_is_dir = true;
			target_st = st;
			has_target = true;
		} else if (S_ISLNK(st.st_mode)) {
			kind = LAUNCHER_ENTRY_SYMLINK;
			atomic_fetch_add(&ctx->symlinks, 1);
			if (ctx->config->follow_symlinked_dirs &&
			    fstatat(dir_fd, name, &target_st, 0) == 0 &&
			    S_ISDIR(target_st.st_mode)) {
				effective_is_dir = true;
				has_target = true;
			}
		} else if (S_ISREG(st.st_mode)) {
			kind = LAUNCHER_ENTRY_FILE;
		} else {
			kind = LAUNCHER_ENTRY_OTHER;
		}
		if (kind == LAUNCHER_ENTRY_OTHER) {
			free(path);
			continue;
		}

		if (!ctx->config->include_hidden && hidden) {
			ignored = true;
		} else {
			const char *relative =
				relative_to_root(task->root, path);

			for (p = 0; p < ctx->config->exclude_count && !ignored; p++) {
				ignored = launcher_ignore_configured_matches(
					ctx->config->exclude_patterns[p], relative,
					name, effective_is_dir);
			}
			if (!ignored &&
			    launcher_ignore_stack_decides(
				    (launcher_ignore_file **)effective.data,
				    effective.len, path, name, effective_is_dir,
				    &ignored)) {
				decided = true;
			}
			if (!ignored && !decided && effective_is_dir &&
			    is_noisy_dir_name(name)) {
				ignored = true;
			}
		}
		if (ignored) {
			atomic_fetch_add(&ctx->ignored, 1);
			free(path);
			continue;
		}

		if (!append_entry(ctx, path, kind, hidden, &st)) {
			atomic_fetch_add(&ctx->errors, 1);
			request_stop(ctx);
			break;
		}
		atomic_fetch_add(&ctx->indexed, 1);

		if (effective_is_dir && has_target && !is_cancelled(ctx)) {
			ancestor_id child_id = {(uint64_t)target_st.st_dev,
						(uint64_t)target_st.st_ino};
			scan_task child = {0};

			if (ancestors_contain(&task->ancestors, child_id.device_id,
					      child_id.inode_number)) {
				atomic_fetch_add(&ctx->loops, 1);
				atomic_fetch_add(&ctx->errors, 1);
				continue;
			}
			child.path = join_path(task->path, name);
			child.root = launcher_strdup(task->root);
			if (child.path == NULL || child.root == NULL ||
			    !clone_ignore_stack(
				    &child.ignore_files,
				    (launcher_ignore_file **)effective.data,
				    effective.len) ||
			    !clone_ancestors(&child.ancestors, &task->ancestors,
					     child_id)) {
				free(child.path);
				free(child.root);
				launcher_array_deinit(&child.ignore_files);
				launcher_array_deinit(&child.ancestors);
				atomic_fetch_add(&ctx->errors, 1);
				request_stop(ctx);
				break;
			}
			if (!push_task(ctx, &child)) {
				task_free(&child);
				if (!is_cancelled(ctx)) {
					atomic_fetch_add(&ctx->errors, 1);
					request_stop(ctx);
					break;
				}
			}
		}
	}
	launcher_array_deinit(&effective);
	closedir(dir);
}

static void worker_loop(scan_context *ctx);

static void *worker_thread(void *arg)
{
	worker_loop(arg);
	return NULL;
}

static void worker_loop(scan_context *ctx)
{
	scan_task task;

	while (pop_task(ctx, &task)) {
		if (!is_cancelled(ctx)) {
			scan_directory(ctx, &task);
		}
		task_free(&task);
		task_done(ctx);
	}
}

/* ---------------- scan driver ---------------- */

static int entry_path_compare(const void *a, const void *b)
{
	const launcher_index_entry *ea = a;
	const launcher_index_entry *eb = b;

	return strcmp(ea->path, eb->path);
}

static bool scan_internal(const launcher_scan_config *config,
			  launcher_array *out_entries,
			  launcher_scan_stats *out_stats,
			  _Atomic bool *external_cancel)
{
	scan_context ctx;
	pthread_t helpers[MAX_PARALLEL_WORKERS - 1];
	size_t helper_count = 0;
	size_t workers;
	size_t i;
	bool ok = true;

	if (out_entries->elem_size == 0 &&
	    !launcher_array_init(out_entries, sizeof(launcher_index_entry))) {
		return false;
	}
	if (out_entries->elem_size != sizeof(launcher_index_entry)) {
		return false;
	}

	memset(&ctx, 0, sizeof(ctx));
	ctx.config = config;
	ctx.out_entries = out_entries;
	ctx.external_cancel = external_cancel != NULL
				       ? external_cancel
				       : config->cancel_requested;
	atomic_init(&ctx.scanned, 0);
	atomic_init(&ctx.indexed, 0);
	atomic_init(&ctx.directories, 0);
	atomic_init(&ctx.errors, 0);
	atomic_init(&ctx.ignored, 0);
	atomic_init(&ctx.symlinks, 0);
	atomic_init(&ctx.loops, 0);
	atomic_init(&ctx.roots_failed, 0);
	atomic_init(&ctx.cancelled, false);
	if (pthread_mutex_init(&ctx.mutex, NULL) != 0 ||
	    pthread_cond_init(&ctx.queue_cond, NULL) != 0 ||
	    !launcher_array_init(&ctx.queue, sizeof(scan_task))) {
		return false;
	}

	/* Classify roots on this thread, queueing directories. */
	for (i = 0; i < config->root_count; i++) {
		char *root = dup_normalised_root(config->roots[i]);
		struct stat st;

		if (root == NULL) {
			ok = false;
			request_stop(&ctx);
			break;
		}
		if (stat(root, &st) != 0) {
			atomic_fetch_add(&ctx.roots_failed, 1);
			atomic_fetch_add(&ctx.errors, 1);
			free(root);
			continue;
		}
		if (S_ISDIR(st.st_mode)) {
			scan_task task = {0};
			ancestor_id root_id = {(uint64_t)st.st_dev,
					       (uint64_t)st.st_ino};

			task.path = root;
			task.root = launcher_strdup(root);
			if (task.root == NULL ||
			    !launcher_array_init(
				    &task.ignore_files,
				    sizeof(launcher_ignore_file *)) ||
			    !clone_ancestors(&task.ancestors, &(launcher_array){0},
					     root_id)) {
				free(task.root);
				free(root);
				launcher_array_deinit(&task.ignore_files);
				launcher_array_deinit(&task.ancestors);
				ok = false;
				request_stop(&ctx);
				break;
			}
			if (!push_task(&ctx, &task)) {
				task_free(&task);
				ok = false;
				break;
			}
		} else if (S_ISREG(st.st_mode)) {
			char *base = basename_of(root);
			bool hidden = base[0] == '.';

			if (!append_entry(&ctx, root, LAUNCHER_ENTRY_FILE, hidden,
					  &st)) {
				ok = false;
				request_stop(&ctx);
				break;
			}
			atomic_fetch_add(&ctx.indexed, 1);
		} else {
			atomic_fetch_add(&ctx.roots_failed, 1);
			atomic_fetch_add(&ctx.errors, 1);
			free(root);
		}
	}

	workers = config->parallel_workers;
	if (workers == 0) {
		workers = 1;
	}
	for (i = 1; i < workers; i++) {
		if (pthread_create(&helpers[helper_count], NULL, worker_thread,
				   &ctx) == 0) {
			helper_count++;
		} else {
			break; /* fewer workers is fine */
		}
	}
	worker_loop(&ctx);
	for (i = 0; i < helper_count; i++) {
		pthread_join(helpers[i], NULL);
	}
	/* Final progress report so consumers see exact totals even when
	 * the scan never reached a progress_interval boundary. */
	report_progress(&ctx, "");

	/* Free any tasks still queued (cancellation/fatal paths). */
	while (ctx.queue.len > 0) {
		scan_task task;

		ctx.queue.len--;
		task = ((scan_task *)ctx.queue.data)[ctx.queue.len];
		task_free(&task);
	}

	if (!ok || ctx.fatal || is_cancelled(&ctx)) {
		ok = false;
	} else if (out_entries->len > 1) {
		qsort(out_entries->data, out_entries->len,
		      sizeof(launcher_index_entry), entry_path_compare);
	}

	if (out_stats != NULL) {
		memset(out_stats, 0, sizeof(*out_stats));
		out_stats->roots_total = config->root_count;
		out_stats->roots_failed = atomic_load(&ctx.roots_failed);
		out_stats->directories_scanned = atomic_load(&ctx.directories);
		out_stats->entries_scanned = atomic_load(&ctx.scanned);
		out_stats->entries_indexed = atomic_load(&ctx.indexed);
		out_stats->ignored_skipped = atomic_load(&ctx.ignored);
		out_stats->symlinks_seen = atomic_load(&ctx.symlinks);
		out_stats->loops_skipped = atomic_load(&ctx.loops);
		out_stats->errors = atomic_load(&ctx.errors);
		out_stats->cancelled = is_cancelled(&ctx);
	}

	while (ctx.ignore_registry != NULL) {
		launcher_ignore_file *next = ctx.ignore_registry->next_registry;

		launcher_ignore_file_free(ctx.ignore_registry);
		ctx.ignore_registry = next;
	}
	launcher_array_deinit(&ctx.queue);
	pthread_cond_destroy(&ctx.queue_cond);
	pthread_mutex_destroy(&ctx.mutex);
	return ok;
}

launcher_scan_config launcher_scan_config_default(void)
{
	launcher_scan_config config;

	memset(&config, 0, sizeof(config));
	config.include_hidden = true;
	config.respect_ignore_files = true;
	config.follow_symlinked_dirs = false;
	config.parallel_workers = 1;
	config.progress_interval = DEFAULT_PROGRESS_INTERVAL;
	return config;
}

static bool scan_config_valid(const launcher_scan_config *config,
			      const launcher_array *out_entries)
{
	size_t i;

	if (config == NULL || out_entries == NULL || config->roots == NULL ||
	    config->root_count == 0 ||
	    config->parallel_workers > MAX_PARALLEL_WORKERS) {
		return false;
	}
	for (i = 0; i < config->root_count; i++) {
		if (config->roots[i] == NULL) {
			return false;
		}
	}
	if (config->exclude_count > 0 && config->exclude_patterns == NULL) {
		return false;
	}
	for (i = 0; i < config->exclude_count; i++) {
		if (config->exclude_patterns[i] == NULL) {
			return false;
		}
	}
	return true;
}

bool launcher_scan(const launcher_scan_config *config,
		   launcher_array *out_entries, launcher_scan_stats *out_stats)
{
	if (!scan_config_valid(config, out_entries)) {
		return false;
	}
	return scan_internal(config, out_entries, out_stats, NULL);
}

void launcher_scan_results_free(launcher_array *entries)
{
	size_t i;

	if (entries == NULL) {
		return;
	}
	if (entries->elem_size == sizeof(launcher_index_entry)) {
		launcher_index_entry *items = entries->data;

		for (i = 0; i < entries->len; i++) {
			free(items[i].path);
		}
	}
	launcher_array_deinit(entries);
}

/* ---------------- async job ---------------- */

struct launcher_indexer {
	launcher_scan_config config;
	char **owned_roots;
	char **owned_excludes;
	launcher_scan_progress_callback user_progress;
	void *user_context;

	pthread_t thread;
	bool started;
	bool joined;
	bool scan_ok;

	launcher_array entries;
	launcher_scan_stats stats;

	_Atomic size_t p_scanned;
	_Atomic size_t p_indexed;
	_Atomic size_t p_directories;
	_Atomic size_t p_errors;
	_Atomic bool done;
	_Atomic bool cancel_requested;
};

static void job_progress_trampoline(void *context,
				    const launcher_scan_progress *progress,
				    const char *current_path)
{
	launcher_indexer *job = context;

	atomic_store(&job->p_scanned, progress->entries_scanned);
	atomic_store(&job->p_indexed, progress->entries_indexed);
	atomic_store(&job->p_directories, progress->directories_scanned);
	atomic_store(&job->p_errors, progress->errors);
	if (job->user_progress != NULL) {
		job->user_progress(job->user_context, progress, current_path);
	}
}

static void *job_thread_main(void *arg)
{
	launcher_indexer *job = arg;

	job->scan_ok = scan_internal(&job->config, &job->entries, &job->stats,
				     &job->cancel_requested);
	atomic_store(&job->done, true);
	return NULL;
}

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

launcher_indexer *launcher_indexer_create(const launcher_scan_config *config)
{
	launcher_indexer *job;

	if (config == NULL || config->roots == NULL || config->root_count == 0) {
		return NULL;
	}
	job = calloc(1, sizeof(*job));
	if (job == NULL) {
		return NULL;
	}
	atomic_init(&job->p_scanned, 0);
	atomic_init(&job->p_indexed, 0);
	atomic_init(&job->p_directories, 0);
	atomic_init(&job->p_errors, 0);
	atomic_init(&job->done, false);
	atomic_init(&job->cancel_requested, false);

	job->owned_roots = dup_string_array(config->roots, config->root_count);
	job->owned_excludes =
		dup_string_array(config->exclude_patterns, config->exclude_count);
	if (job->owned_roots == NULL ||
	    (config->exclude_count > 0 && job->owned_excludes == NULL)) {
		launcher_indexer_destroy(job);
		return NULL;
	}
	job->config = *config;
	job->config.roots = (const char **)job->owned_roots;
	job->config.exclude_patterns = (const char **)job->owned_excludes;
	job->user_progress = config->progress;
	job->user_context = config->progress_context;
	job->config.progress = job_progress_trampoline;
	job->config.progress_context = job;
	memset(&job->entries, 0, sizeof(job->entries));
	memset(&job->stats, 0, sizeof(job->stats));
	return job;
}

bool launcher_indexer_start(launcher_indexer *job)
{
	if (job == NULL || job->started) {
		return false;
	}
	job->started = true;
	if (pthread_create(&job->thread, NULL, job_thread_main, job) != 0) {
		job->started = false;
		return false;
	}
	return true;
}

bool launcher_indexer_poll(launcher_indexer *job,
			   launcher_scan_progress *out_progress, bool *out_done)
{
	if (job == NULL) {
		return false;
	}
	if (out_progress != NULL) {
		out_progress->entries_scanned = atomic_load(&job->p_scanned);
		out_progress->entries_indexed = atomic_load(&job->p_indexed);
		out_progress->directories_scanned =
			atomic_load(&job->p_directories);
		out_progress->errors = atomic_load(&job->p_errors);
	}
	if (out_done != NULL) {
		*out_done = atomic_load(&job->done);
	}
	return true;
}

bool launcher_indexer_wait(launcher_indexer *job, launcher_array *out_entries,
			   launcher_scan_stats *out_stats)
{
	if (job == NULL || out_entries == NULL || !job->started || job->joined) {
		return false;
	}
	pthread_join(job->thread, NULL);
	job->joined = true;
	*out_entries = job->entries;
	job->entries = (launcher_array){0};
	if (out_stats != NULL) {
		*out_stats = job->stats;
	}
	return job->scan_ok;
}

void launcher_indexer_destroy(launcher_indexer *job)
{
	if (job == NULL) {
		return;
	}
	if (job->started && !job->joined) {
		atomic_store(&job->cancel_requested, true);
		pthread_join(job->thread, NULL);
		job->joined = true;
	}
	launcher_scan_results_free(&job->entries);
	free_string_array(job->owned_roots, job->config.root_count);
	free_string_array(job->owned_excludes, job->config.exclude_count);
	free(job);
}
