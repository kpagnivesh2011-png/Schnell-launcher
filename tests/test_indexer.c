/* Tests for launcher/indexer.h filesystem scanner (temp trees). */

#include <dirent.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "launcher/indexer.h"
#include "launcher/memory.h"
#include "launcher/strbuf.h"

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
	launcher_strbuf sb = {0};
	char *result;

	launcher_strbuf_append(&sb, a);
	if (sb.len == 0 || sb.data[sb.len - 1] != '/') {
		launcher_strbuf_append_char(&sb, '/');
	}
	launcher_strbuf_append(&sb, b);
	result = launcher_strdup(launcher_strbuf_cstr(&sb));
	launcher_strbuf_deinit(&sb);
	return result;
}

static void make_file(const char *root, const char *rel, const char *content)
{
	char *path = join2(root, rel);
	FILE *fp = fopen(path, "w");

	CHECK(fp != NULL);
	if (fp != NULL) {
		fputs(content, fp);
		fclose(fp);
	}
	free(path);
}

static void make_dirs(const char *root, const char *rel)
{
	char *path = join2(root, rel);
	char *slash;

	/* mkdir -p for the relative components */
	for (slash = path + strlen(root) + 1; *slash != '\0'; slash++) {
		if (*slash == '/') {
			*slash = '\0';
			CHECK(mkdir(path, 0755) == 0 || errno == EEXIST);
			*slash = '/';
		}
	}
	CHECK(mkdir(path, 0755) == 0 || errno == EEXIST);
	free(path);
}

static void remove_tree(const char *path)
{
	struct stat st;

	if (lstat(path, &st) != 0) {
		return;
	}
	if (S_ISDIR(st.st_mode)) {
		DIR *dir = opendir(path);

		chmod(path, 0755);
		if (dir != NULL) {
			struct dirent *entry;

			while ((entry = readdir(dir)) != NULL) {
				char *child;

				if (strcmp(entry->d_name, ".") == 0 ||
				    strcmp(entry->d_name, "..") == 0) {
					continue;
				}
				child = join2(path, entry->d_name);
				remove_tree(child);
				free(child);
			}
			closedir(dir);
		}
		rmdir(path);
	} else {
		unlink(path);
	}
}

static char *make_temp_root(void)
{
	char *pattern = launcher_strdup("/tmp/opencode/launcher-test-XXXXXX");

	if (pattern == NULL || mkdtemp(pattern) == NULL) {
		free(pattern);
		return NULL;
	}
	return pattern;
}

static const launcher_index_entry *find_rel(const launcher_array *entries,
					    const char *root, const char *rel)
{
	char *suffix = join2(root, rel);
	size_t suffix_len = strlen(suffix);
	size_t i;

	for (i = 0; i < entries->len; i++) {
		const launcher_index_entry *entry = &((const launcher_index_entry *)entries->data)[i];

		if (strlen(entry->path) >= suffix_len &&
		    strcmp(entry->path + strlen(entry->path) - suffix_len,
			   suffix) == 0) {
			free(suffix);
			return entry;
		}
	}
	free(suffix);
	return NULL;
}

static bool path_exists_rel(const launcher_array *entries, const char *root,
			    const char *rel)
{
	return find_rel(entries, root, rel) != NULL;
}

struct progress_counter {
	size_t calls;
	size_t last_scanned;
};

static void on_progress(void *ctx, const launcher_scan_progress *progress,
			const char *current_path)
{
	struct progress_counter *counter = ctx;

	(void)current_path;
	counter->calls++;
	counter->last_scanned = progress->entries_scanned;
}

static launcher_scan_config default_config(const char *root)
{
	launcher_scan_config config = launcher_scan_config_default();
	const char **roots = malloc(sizeof(*roots));

	CHECK(roots != NULL);
	roots[0] = root;
	config.roots = roots;
	config.root_count = 1;
	return config;
}

static void free_config_roots(launcher_scan_config *config)
{
	free((void *)config->roots);
	free((void *)config->exclude_patterns);
}

static void test_traversal_and_hidden(void)
{
	char *root = make_temp_root();
	launcher_scan_config config;
	launcher_array entries = {0};
	launcher_scan_stats stats;
	const launcher_index_entry *entry;

	CHECK(root != NULL);
	if (root == NULL) {
		return;
	}
	make_dirs(root, "sub/deep");
	make_dirs(root, ".hiddendir");
	make_dirs(root, ".cache");
	make_dirs(root, "node_modules/pkg");
	make_dirs(root, "build");
	make_dirs(root, "sub/build");
	make_file(root, "a.txt", "hello");
	make_file(root, "sub/b.log", "");
	make_file(root, "sub/deep/c.c", "int main(void){}\n");
	make_file(root, ".hiddenfile", "x");
	make_file(root, ".hiddendir/inside.txt", "x");
	make_file(root, ".cache/junk.txt", "x");
	make_file(root, "node_modules/pkg/index.js", "x");
	make_file(root, "build/output.o", "x");
	make_file(root, "sub/build/nested.txt", "x");

	config = default_config(root);
	CHECK(launcher_scan(&config, &entries, &stats));
	CHECK(stats.errors == 0);
	CHECK(path_exists_rel(&entries, root, "a.txt"));
	CHECK(path_exists_rel(&entries, root, "sub/b.log"));
	CHECK(path_exists_rel(&entries, root, "sub/deep/c.c"));
	CHECK(path_exists_rel(&entries, root, ".hiddenfile"));
	CHECK(path_exists_rel(&entries, root, ".hiddendir/inside.txt"));
	CHECK(!path_exists_rel(&entries, root, ".cache/junk.txt"));
	CHECK(!path_exists_rel(&entries, root, "node_modules/pkg/index.js"));
	CHECK(!path_exists_rel(&entries, root, "build/output.o"));
	CHECK(!path_exists_rel(&entries, root, "sub/build/nested.txt"));

	entry = find_rel(&entries, root, "a.txt");
	CHECK(entry != NULL);
	if (entry != NULL) {
		CHECK(entry->kind == LAUNCHER_ENTRY_FILE);
		CHECK(entry->size_bytes == 5);
		CHECK(strcmp(entry->basename, "a.txt") == 0);
		CHECK(!entry->hidden);
	}
	entry = find_rel(&entries, root, ".hiddenfile");
	CHECK(entry != NULL && entry->hidden);
	entry = find_rel(&entries, root, "sub");
	CHECK(entry != NULL && entry->kind == LAUNCHER_ENTRY_DIRECTORY);
	launcher_scan_results_free(&entries);

	/* hidden files excluded when configured off */
	config.include_hidden = false;
	CHECK(launcher_scan(&config, &entries, &stats));
	CHECK(!path_exists_rel(&entries, root, ".hiddenfile"));
	CHECK(!path_exists_rel(&entries, root, ".hiddendir/inside.txt"));
	CHECK(path_exists_rel(&entries, root, "a.txt"));
	launcher_scan_results_free(&entries);
	free_config_roots(&config);
	remove_tree(root);
	free(root);
}

static void test_ignore_rules(void)
{
	char *root = make_temp_root();
	launcher_scan_config config;
	launcher_array entries = {0};
	launcher_scan_stats stats;

	CHECK(root != NULL);
	if (root == NULL) {
		return;
	}
	make_dirs(root, "src");
	make_dirs(root, "docs");
	make_dirs(root, "other/docs");
	make_dirs(root, "data");
	make_dirs(root, "gen/out");
	make_dirs(root, "sub");
	make_file(root, ".gitignore",
		  "*.log\n"
		  "!keep.log\n"
		  "build/\n"
		  "data/\n"
		  "*.tmp\n"
		  "!important.tmp\n"
		  "/rootonly.txt\n"
		  "docs/*.md\n"
		  "**/gen/**\n"
		  "# comment\n"
		  "\n");
	make_file(root, "sub/.ignore", "!special.log\n");
	make_file(root, "src/main.c", "x");
	make_file(root, "src/debug.log", "x");
	make_file(root, "src/keep.log", "x");
	make_file(root, "scratch.tmp", "x");
	make_file(root, "important.tmp", "x");
	make_file(root, "rootonly.txt", "x");
	make_file(root, "sub/rootonly.txt", "x");
	make_file(root, "docs/guide.md", "x");
	make_file(root, "other/docs/guide.md", "x");
	make_file(root, "data/file.txt", "x");
	make_file(root, "gen/out/code.c", "x");
	make_file(root, "sub/special.log", "x");
	make_file(root, "sub/normal.log", "x");

	config = default_config(root);
	CHECK(launcher_scan(&config, &entries, &stats));
	CHECK(path_exists_rel(&entries, root, "src/main.c"));
	CHECK(!path_exists_rel(&entries, root, "src/debug.log"));
	CHECK(path_exists_rel(&entries, root, "src/keep.log"));
	CHECK(!path_exists_rel(&entries, root, "scratch.tmp"));
	CHECK(path_exists_rel(&entries, root, "important.tmp"));
	CHECK(!path_exists_rel(&entries, root, "rootonly.txt"));
	CHECK(path_exists_rel(&entries, root, "sub/rootonly.txt"));
	CHECK(!path_exists_rel(&entries, root, "docs/guide.md"));
	CHECK(path_exists_rel(&entries, root, "other/docs/guide.md"));
	CHECK(!path_exists_rel(&entries, root, "data/file.txt"));
	CHECK(!path_exists_rel(&entries, root, "gen/out/code.c"));
	CHECK(path_exists_rel(&entries, root, "sub/special.log"));
	CHECK(!path_exists_rel(&entries, root, "sub/normal.log"));
	launcher_scan_results_free(&entries);

	/* ignoring disabled: only hidden/builtin rules remain */
	config.respect_ignore_files = false;
	CHECK(launcher_scan(&config, &entries, &stats));
	CHECK(path_exists_rel(&entries, root, "src/debug.log"));
	CHECK(path_exists_rel(&entries, root, "docs/guide.md"));
	launcher_scan_results_free(&entries);
	free_config_roots(&config);
	remove_tree(root);
	free(root);
}

static void test_symlink_policy(void)
{
	char *root = make_temp_root();
	launcher_scan_config config;
	launcher_array entries = {0};
	launcher_scan_stats stats;
	const launcher_index_entry *entry;
	char *target;
	char *linkdir;
	char *loop;

	CHECK(root != NULL);
	if (root == NULL) {
		return;
	}
	make_dirs(root, "real");
	make_file(root, "real/target.txt", "x");
	target = join2(root, "real");
	linkdir = join2(root, "linkdir");
	loop = join2(root, "real/loop");
	CHECK(symlink(target, linkdir) == 0);
	CHECK(symlink(root, loop) == 0);
	free(target);
	free(linkdir);
	free(loop);

	/* default: never follow directory symlinks */
	config = default_config(root);
	CHECK(launcher_scan(&config, &entries, &stats));
	entry = find_rel(&entries, root, "linkdir");
	CHECK(entry != NULL && entry->kind == LAUNCHER_ENTRY_SYMLINK);
	CHECK(path_exists_rel(&entries, root, "real/target.txt"));
	CHECK(!path_exists_rel(&entries, root, "linkdir/target.txt"));
	launcher_scan_results_free(&entries);

	/* follow: descend through the link, but the loop is not followed */
	config.follow_symlinked_dirs = true;
	CHECK(launcher_scan(&config, &entries, &stats));
	CHECK(path_exists_rel(&entries, root, "linkdir/target.txt"));
	CHECK(stats.loops_skipped >= 1);
	launcher_scan_results_free(&entries);
	free_config_roots(&config);
	remove_tree(root);
	free(root);
}

static void test_errors_and_roots(void)
{
	char *root = make_temp_root();
	launcher_scan_config config;
	const char **roots;
	launcher_array entries = {0};
	launcher_scan_stats stats;
	char *secret;
	char *missing;

	CHECK(root != NULL);
	if (root == NULL) {
		return;
	}
	make_dirs(root, "secret");
	make_file(root, "secret/file.txt", "x");
	make_file(root, "visible.txt", "x");
	secret = join2(root, "secret");
	CHECK(chmod(secret, 0000) == 0);

	roots = malloc(2 * sizeof(*roots));
	missing = join2(root, "does-not-exist");
	CHECK(roots != NULL && missing != NULL);
	roots[0] = missing;
	roots[1] = root;
	config = launcher_scan_config_default();
	config.roots = roots;
	config.root_count = 2;

	/* inaccessible dir + missing root: graceful, other root scanned */
	CHECK(launcher_scan(&config, &entries, &stats));
	CHECK(stats.errors >= 2);
	CHECK(path_exists_rel(&entries, root, "visible.txt"));
	CHECK(!path_exists_rel(&entries, root, "secret/file.txt"));
	launcher_scan_results_free(&entries);
	CHECK(chmod(secret, 0755) == 0);

	/* a file as root indexes just that file */
	{
		char *file_root = join2(root, "visible.txt");
		const char *one_root = file_root;

		config.roots = &one_root;
		config.root_count = 1;
		CHECK(launcher_scan(&config, &entries, &stats));
		CHECK(entries.len == 1);
		if (entries.len == 1) {
			const launcher_index_entry *only = entries.data;

			CHECK(strcmp(only->basename, "visible.txt") == 0);
		}
		launcher_scan_results_free(&entries);
		free(file_root);
	}

	free(roots);
	free(missing);
	free(secret);
	remove_tree(root);
	free(root);
}

static void test_excludes_progress_and_parallel(void)
{
	char *root = make_temp_root();
	launcher_scan_config config;
	struct progress_counter counter = {0};
	launcher_array entries = {0};
	launcher_array parallel_entries = {0};
	launcher_scan_stats stats;
	const char **patterns;
	size_t i;

	CHECK(root != NULL);
	if (root == NULL) {
		return;
	}
	make_dirs(root, "sub/customskip");
	make_dirs(root, "sub/private");
	make_file(root, "sub/customskip/x.txt", "x");
	make_file(root, "sub/private/y.txt", "x");
	make_file(root, "sub/keep.txt", "x");
	make_file(root, "top.txt", "x");

	patterns = malloc(2 * sizeof(*patterns));
	CHECK(patterns != NULL);
	patterns[0] = "customskip";
	patterns[1] = "sub/private";

	config = default_config(root);
	config.exclude_patterns = patterns;
	config.exclude_count = 2;
	config.progress = on_progress;
	config.progress_context = &counter;
	config.progress_interval = 1;
	CHECK(launcher_scan(&config, &entries, &stats));
	CHECK(counter.calls > 0);
	CHECK(counter.last_scanned >= stats.entries_scanned);
	CHECK(!path_exists_rel(&entries, root, "sub/customskip/x.txt"));
	CHECK(!path_exists_rel(&entries, root, "sub/private/y.txt"));
	CHECK(path_exists_rel(&entries, root, "sub/keep.txt"));

	/* parallel scan agrees with the sequential one (sorted output) */
	config.parallel_workers = 4;
	config.progress = NULL;
	config.progress_context = NULL;
	CHECK(launcher_scan(&config, &parallel_entries, &stats));
	CHECK(parallel_entries.len == entries.len);
	for (i = 0; i < entries.len && i < parallel_entries.len; i++) {
		const launcher_index_entry *a = &((launcher_index_entry *)entries.data)[i];
		const launcher_index_entry *b = &((launcher_index_entry *)parallel_entries.data)[i];

		CHECK(strcmp(a->path, b->path) == 0);
		CHECK(a->kind == b->kind);
	}
	launcher_scan_results_free(&entries);
	launcher_scan_results_free(&parallel_entries);
	free_config_roots(&config); /* also frees exclude_patterns */
	remove_tree(root);
	free(root);
}

static void test_async_job(void)
{
	char *root = make_temp_root();
	launcher_scan_config config;
	launcher_indexer *job;
	launcher_array entries = {0};
	launcher_scan_stats stats;
	launcher_scan_progress progress;
	bool done = false;
	int tries;

	CHECK(root != NULL);
	if (root == NULL) {
		return;
	}
	make_dirs(root, "sub");
	make_file(root, "a.txt", "x");
	make_file(root, "sub/b.txt", "x");

	config = default_config(root);
	/* job copies roots: freeing the caller's array right away is safe */
	job = launcher_indexer_create(&config);
	free_config_roots(&config);
	CHECK(job != NULL);
	if (job == NULL) {
		remove_tree(root);
		free(root);
		return;
	}
	CHECK(launcher_indexer_start(job));
	for (tries = 0; tries < 5000 && !done; tries++) {
		struct timespec ts = {0, 1000 * 1000};

		CHECK(launcher_indexer_poll(job, &progress, &done));
		if (!done) {
			nanosleep(&ts, NULL);
		}
	}
	CHECK(done);
	CHECK(progress.entries_indexed >= 2);
	CHECK(launcher_indexer_wait(job, &entries, &stats));
	CHECK(path_exists_rel(&entries, root, "a.txt"));
	CHECK(path_exists_rel(&entries, root, "sub/b.txt"));
	launcher_scan_results_free(&entries);
	launcher_indexer_destroy(job);
	remove_tree(root);
	free(root);
}

int main(void)
{
	test_traversal_and_hidden();
	test_ignore_rules();
	test_symlink_policy();
	test_errors_and_roots();
	test_excludes_progress_and_parallel();
	test_async_job();

	if (failures != 0) {
		fprintf(stderr, "test_indexer: %d check(s) failed\n", failures);
		return 1;
	}
	printf("test_indexer: all checks passed\n");
	return 0;
}
