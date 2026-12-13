/*
 * Scanner benchmark: metadata-only scan of a deterministic synthetic
 * tree (100 directories x 100 files, plus ignored .log files),
 * sequential vs parallel workers. Run via `make bench`.
 */

#include <dirent.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "launcher/indexer.h"
#include "launcher/memory.h"
#include "launcher/time_util.h"

#define BENCH_DIRS 100
#define BENCH_FILES_PER_DIR 100
#define BENCH_REPEATS 5

static char *join2(const char *a, const char *b)
{
	size_t total = strlen(a) + strlen(b) + 2;
	char *result = malloc(total);

	if (result != NULL) {
		snprintf(result, total, "%s/%s", a, b);
	}
	return result;
}

static bool make_file(const char *dir, const char *name, const char *content)
{
	char *path = join2(dir, name);
	FILE *fp;
	bool ok;

	if (path == NULL) {
		return false;
	}
	fp = fopen(path, "w");
	ok = fp != NULL;
	if (ok) {
		fputs(content, fp);
		ok = fclose(fp) == 0;
	}
	free(path);
	return ok;
}

static void remove_tree(const char *path)
{
	struct stat st;

	if (lstat(path, &st) != 0) {
		return;
	}
	if (S_ISDIR(st.st_mode)) {
		DIR *dir = opendir(path);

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

static char *build_tree(void)
{
	char *root = launcher_strdup("/tmp/opencode/launcher-bench-XXXXXX");
	int d;
	int f;

	if (root == NULL || mkdtemp(root) == NULL ||
	    !make_file(root, ".gitignore", "*.log\n")) {
		free(root);
		return NULL;
	}
	for (d = 0; d < BENCH_DIRS; d++) {
		char dir_name[32];
		char *dir_path;
		int written = snprintf(dir_name, sizeof(dir_name), "dir%03d", d);

		if (written < 0 || (size_t)written >= sizeof(dir_name)) {
			remove_tree(root);
			free(root);
			return NULL;
		}
		dir_path = join2(root, dir_name);
		if (dir_path == NULL || mkdir(dir_path, 0755) != 0) {
			free(dir_path);
			remove_tree(root);
			free(root);
			return NULL;
		}
		for (f = 0; f < BENCH_FILES_PER_DIR; f++) {
			char file_name[64];

			written = snprintf(file_name, sizeof(file_name),
					   "file%03d.txt", f);
			if (written < 0 || (size_t)written >= sizeof(file_name) ||
			    !make_file(dir_path, file_name, "")) {
				free(dir_path);
				remove_tree(root);
				free(root);
				return NULL;
			}
		}
		/* ignored by the root .gitignore */
		if (!make_file(dir_path, "ignored.log", "")) {
			free(dir_path);
			remove_tree(root);
			free(root);
			return NULL;
		}
		free(dir_path);
	}
	return root;
}

static int compare_elapsed(const void *a, const void *b)
{
	int64_t left = *(const int64_t *)a;
	int64_t right = *(const int64_t *)b;

	return (left > right) - (left < right);
}

static bool run_mode(const char *root, size_t workers, const char *label)
{
	launcher_scan_config config = launcher_scan_config_default();
	const char *roots[1] = {root};
	int64_t elapsed_ns[BENCH_REPEATS];
	size_t indexed = 0;
	int iter;

	config.roots = roots;
	config.root_count = 1;
	config.parallel_workers = workers;

	for (iter = 0; iter < BENCH_REPEATS; iter++) {
		launcher_array entries = {0};
		launcher_scan_stats stats;
		launcher_time_point start = launcher_time_now();
		launcher_time_point end;
		bool ok = launcher_scan(&config, &entries, &stats);

		end = launcher_time_now();
		if (!ok || stats.errors != 0) {
			fprintf(stderr, "bench_index: %s scan failed\n", label);
			launcher_scan_results_free(&entries);
			return false;
		}
		indexed = stats.entries_indexed;
		elapsed_ns[iter] = launcher_time_elapsed_ns(start, end);
		launcher_scan_results_free(&entries);
	}
	qsort(elapsed_ns, BENCH_REPEATS, sizeof(elapsed_ns[0]), compare_elapsed);
	{
		double median_ms = (double)elapsed_ns[BENCH_REPEATS / 2] / 1e6;
		double max_ms = (double)elapsed_ns[BENCH_REPEATS - 1] / 1e6;
		double per_second = median_ms > 0.0
					    ? (double)indexed * 1000.0 / median_ms
					    : 0.0;

		printf("%s,%zu,%.3f,%.3f,%.0f\n", label, indexed, median_ms, max_ms,
		       per_second);
	}
	return true;
}

int main(void)
{
	char *root = build_tree();
	bool ok;

	if (root == NULL) {
		fprintf(stderr, "bench_index: tree build failed\n");
		return 1;
	}
	printf("# bench_index: synthetic tree %dx%d files + ignored .log\n",
	       BENCH_DIRS, BENCH_FILES_PER_DIR);
	printf("# compiler: %s\n", __VERSION__);
	printf("mode,entries,median_ms,max_ms,entries_per_sec\n");
	ok = run_mode(root, 1, "sequential") && run_mode(root, 4, "parallel4");
	remove_tree(root);
	free(root);
	return ok ? 0 : 1;
}
