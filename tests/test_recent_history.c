/*
 * Tests for launcher/recent_history.h: the on-disk MRU store
 * behind "Recent Activity". Ordering, deduplication (same
 * kind+key moves to the front), pruning, persistence across
 * reopen, and corrupt-file recovery. Expected orderings are
 * hand-derived from the timestamps recorded.
 */

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "launcher/recent_history.h"

static int failures;

#define CHECK(condition)                                                   \
	do {                                                               \
		if (!(condition)) {                                      \
			fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__,    \
				__LINE__, #condition);                   \
			failures++;                                      \
		}                                                        \
	} while (0)

typedef struct {
	launcher_recent_kind kinds[64];
	const char *keys[64];
	int64_t stamps[64];
	size_t count;
} collect;

static void collect_cb(void *ctx, const launcher_recent_entry *entry)
{
	collect *c = ctx;

	if (c->count < 64) {
		c->kinds[c->count] = entry->kind;
		/* Keys borrow the current row: copy before the
		 * next step invalidates them. */
		c->keys[c->count] = strdup(entry->key);
		c->stamps[c->count] = entry->last_used_ns;
	}
	c->count++;
}

static size_t list_all(launcher_recent_history *hist, size_t limit,
		       collect *out)
{
	size_t i;

	for (i = 0; i < out->count && i < 64; i++) {
		free((void *)out->keys[i]);
	}
	memset(out, 0, sizeof(*out));
	launcher_recent_history_list(hist, limit, collect_cb, out);
	return out->count;
}

static bool write_text(const char *path, const char *text)
{
	FILE *fp = fopen(path, "w");

	if (fp == NULL) {
		return false;
	}
	if (fputs(text, fp) == EOF) {
		fclose(fp);
		return false;
	}
	return fclose(fp) == 0;
}

int main(void)
{
	char tmpl[] = "/tmp/opencode/launcher-recent-XXXXXX";
	char *dir = mkdtemp(tmpl);
	char *db_path;
	char *corrupt_path;
	launcher_recent_history *hist;
	collect c = {0};
	size_t stored = 0;

	CHECK(dir != NULL);
	if (dir == NULL) {
		return 1;
	}
	db_path = malloc(strlen(dir) + 32);
	CHECK(db_path != NULL);
	snprintf(db_path, strlen(dir) + 32, "%s/recent.sqlite", dir);
	corrupt_path = malloc(strlen(dir) + 48);
	CHECK(corrupt_path != NULL);
	snprintf(corrupt_path, strlen(dir) + 48, "%s/recent.sqlite.corrupt",
		 dir);

	/* Bad arguments. */
	CHECK(launcher_recent_history_open(NULL) == NULL);
	CHECK(!launcher_recent_history_record(NULL,
					      LAUNCHER_RECENT_APPLICATION,
					      "x.desktop", 1, 50));

	hist = launcher_recent_history_open(db_path);
	CHECK(hist != NULL);
	if (hist == NULL) {
		free(db_path);
		free(corrupt_path);
		rmdir(dir);
		return 1;
	}
	/* Fresh store is empty. */
	CHECK(list_all(hist, 10, &c) == 0);
	CHECK(launcher_recent_history_count(hist, &stored));
	CHECK(stored == 0);

	/* Invalid records change nothing. */
	CHECK(!launcher_recent_history_record(hist,
					      LAUNCHER_RECENT_APPLICATION,
					      NULL, 1, 50));
	CHECK(!launcher_recent_history_record(hist,
					      LAUNCHER_RECENT_APPLICATION,
					      "", 1, 50));
	CHECK(!launcher_recent_history_record(hist,
					      (launcher_recent_kind)99,
					      "x", 1, 50));
	CHECK(list_all(hist, 10, &c) == 0);

	/* Record app (t=100), then file (t=200): newest first. */
	CHECK(launcher_recent_history_record(hist,
					     LAUNCHER_RECENT_APPLICATION,
					     "org.example.App.desktop",
					     100, 50));
	CHECK(launcher_recent_history_record(hist, LAUNCHER_RECENT_FILE,
					     "/home/u/notes.txt", 200,
					     50));
	CHECK(list_all(hist, 10, &c) == 2);
	CHECK(c.kinds[0] == LAUNCHER_RECENT_FILE &&
	      strcmp(c.keys[0], "/home/u/notes.txt") == 0 &&
	      c.stamps[0] == 200);
	CHECK(c.kinds[1] == LAUNCHER_RECENT_APPLICATION &&
	      strcmp(c.keys[1], "org.example.App.desktop") == 0 &&
	      c.stamps[1] == 100);

	/* Re-record the app at t=300: dedup moves it to the front
	 * with the new stamp; count stays 2. */
	CHECK(launcher_recent_history_record(hist,
					     LAUNCHER_RECENT_APPLICATION,
					     "org.example.App.desktop",
					     300, 50));
	CHECK(list_all(hist, 10, &c) == 2);
	CHECK(c.kinds[0] == LAUNCHER_RECENT_APPLICATION &&
	      c.stamps[0] == 300);
	CHECK(c.kinds[1] == LAUNCHER_RECENT_FILE && c.stamps[1] == 200);
	CHECK(launcher_recent_history_count(hist, &stored));
	CHECK(stored == 2);

	/* Same key under a different kind is a different entry. */
	CHECK(launcher_recent_history_record(hist, LAUNCHER_RECENT_FILE,
					     "same", 400, 50));
	CHECK(launcher_recent_history_record(hist,
					     LAUNCHER_RECENT_APPLICATION,
					     "same", 500, 50));
	CHECK(list_all(hist, 10, &c) == 4);
	CHECK(c.kinds[0] == LAUNCHER_RECENT_APPLICATION &&
	      strcmp(c.keys[0], "same") == 0 && c.stamps[0] == 500);
	CHECK(c.kinds[1] == LAUNCHER_RECENT_FILE &&
	      strcmp(c.keys[1], "same") == 0 && c.stamps[1] == 400);

	/* Limit honoured. */
	CHECK(list_all(hist, 1, &c) == 1);
	CHECK(c.stamps[0] == 500);

	/* Pruning: max_stored=3 keeps only the three newest. */
	CHECK(launcher_recent_history_record(hist, LAUNCHER_RECENT_FILE,
					     "/a", 600, 3));
	CHECK(launcher_recent_history_record(hist, LAUNCHER_RECENT_FILE,
					     "/b", 700, 3));
	CHECK(list_all(hist, 10, &c) == 3);
	CHECK(strcmp(c.keys[0], "/b") == 0 && c.stamps[0] == 700);
	CHECK(strcmp(c.keys[1], "/a") == 0 && c.stamps[1] == 600);
	CHECK(c.stamps[2] == 500);

	/* Directory kind round-trips distinctly. */
	CHECK(launcher_recent_history_record(hist,
					     LAUNCHER_RECENT_DIRECTORY,
					     "/home/u/docs", 800, 50));
	CHECK(list_all(hist, 1, &c) == 1);
	CHECK(c.kinds[0] == LAUNCHER_RECENT_DIRECTORY);

	launcher_recent_history_close(hist);
	hist = NULL;

	/* Persistence across reopen. */
	hist = launcher_recent_history_open(db_path);
	CHECK(hist != NULL);
	if (hist != NULL) {
		CHECK(list_all(hist, 10, &c) == 4);
		CHECK(c.kinds[0] == LAUNCHER_RECENT_DIRECTORY &&
		      strcmp(c.keys[0], "/home/u/docs") == 0);
		launcher_recent_history_close(hist);
		hist = NULL;
	}

	/* Corrupt file: backed up to <path>.corrupt, fresh empty
	 * store opens (history is a cache, never fatal). */
	CHECK(write_text(db_path, "this is not sqlite at all........"));
	hist = launcher_recent_history_open(db_path);
	CHECK(hist != NULL);
	if (hist != NULL) {
		CHECK(list_all(hist, 10, &c) == 0);
		CHECK(access(corrupt_path, F_OK) == 0);
		CHECK(launcher_recent_history_record(
			hist, LAUNCHER_RECENT_APPLICATION, "a.desktop", 1,
			50));
		CHECK(list_all(hist, 10, &c) == 1);
		launcher_recent_history_close(hist);
		hist = NULL;
	}

	unlink(db_path);
	unlink(corrupt_path);
	/* WAL sidecars, if any were left behind. */
	{
		char side[1024];

		snprintf(side, sizeof(side), "%s-wal", db_path);
		unlink(side);
		snprintf(side, sizeof(side), "%s-shm", db_path);
		unlink(side);
	}
	free(db_path);
	free(corrupt_path);
	{
		size_t i;

		for (i = 0; i < c.count && i < 64; i++) {
			free((void *)c.keys[i]);
		}
	}
	rmdir(dir);

	if (failures != 0) {
		fprintf(stderr, "%d check(s) failed\n", failures);
		return 1;
	}
	printf("test_recent_history: ok\n");
	return 0;
}
