/*
 * Reproducible matcher benchmark (plan §14): scores a deterministic
 * synthetic catalogue with launcher_matcher_score() — the allocation-
 * free hot path — over repeated timed scans.
 *
 * Reproducibility: the catalogue is generated from a fixed-seed PRNG
 * (same candidates, same order, every run; smaller datasets are a
 * prefix of larger ones), the query set and repeat count are fixed,
 * and each query is warmed up before timing. Absolute times vary by
 * machine/load; match counts and ordering are exact.
 *
 * Output is CSV with #-comment preamble. Run via `make bench`.
 */

#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "launcher/array.h"
#include "launcher/matcher.h"
#include "launcher/memory.h"
#include "launcher/search.h"
#include "launcher/time_util.h"

#define BENCH_SEED UINT64_C(0x9E3779B97F4A7C15)
#define BENCH_WARMUP 3
#define BENCH_REPEATS 21

static const char *const forced_entries[] = {
	"firefox", "firefox-esr", "documents/notes.txt",
	"projects/launcher/src/main.c", "src/main.c", ".config/notes.txt",
	"photos/fire-fox.png",
};

static const char *const dirs[] = {
	"projects", "documents", "downloads", "pictures",
	"notes",	"src",	     "music",	   "home/user/projects",
};

static const char *const bases[] = {
	"firefox", "notes",    "project-main", "main",	"readme",
	"report-final", "todo-list", "budget", "essay-draft", "photo-2024",
	"track-one", "lecture-slides", "file-browser",
};

static const char *const exts[] = {".txt", ".md", ".pdf", ".png",
				   ".c", ".log", ""};

static const char *const queries[] = {
	"f",	   "fi",    "fire",	 "firefox", "notes",
	"proj",	   "src/main", "fb", "zxqw-absent",
};

static uint64_t rng_state;

static uint64_t rng_next(void)
{
	/* xorshift64* — fixed seed, platform-independent sequence. */
	rng_state ^= rng_state >> 12;
	rng_state ^= rng_state << 25;
	rng_state ^= rng_state >> 27;
	return rng_state * UINT64_C(0x2545F4914F6CDD1D);
}

static size_t rng_below(size_t bound)
{
	return (size_t)(rng_next() % bound);
}

static bool push_dup(launcher_array *catalogue, const char *text)
{
	char *copy = launcher_strdup(text);

	if (copy == NULL) {
		return false;
	}
	if (!launcher_array_push(catalogue, &copy)) {
		free(copy);
		return false;
	}
	return true;
}

static bool catalogue_build(launcher_array *catalogue, size_t size)
{
	size_t i;
	char buf[512];

	if (!launcher_array_init(catalogue, sizeof(char *))) {
		return false;
	}
	rng_state = BENCH_SEED;
	for (i = 0; i < size; i++) {
		if (i < sizeof(forced_entries) / sizeof(forced_entries[0])) {
			if (!push_dup(catalogue, forced_entries[i])) {
				return false;
			}
			continue;
		}
		const char *dir = dirs[rng_below(sizeof(dirs) / sizeof(dirs[0]))];
		const char *base = bases[rng_below(sizeof(bases) / sizeof(bases[0]))];
		const char *ext = exts[rng_below(sizeof(exts) / sizeof(exts[0]))];
		unsigned num = (unsigned)rng_below(1000);
		int written;

		if (rng_below(5) == 0) {
			written = snprintf(buf, sizeof(buf), "%s", base);
		} else if (rng_below(17) == 0) {
			written = snprintf(buf, sizeof(buf), ".%s/%s-%u%s", dir,
					   base, num, ext);
		} else {
			written = snprintf(buf, sizeof(buf), "%s/%s-%u%s", dir, base,
					   num, ext);
		}
		if (written < 0 || (size_t)written >= sizeof(buf) ||
		    !push_dup(catalogue, buf)) {
			return false;
		}
	}
	return true;
}

static void catalogue_free(launcher_array *catalogue)
{
	char **items = catalogue->data;
	size_t i;

	for (i = 0; i < catalogue->len; i++) {
		free(items[i]);
	}
	launcher_array_deinit(catalogue);
}

static int compare_elapsed(const void *a, const void *b)
{
	int64_t left = *(const int64_t *)a;
	int64_t right = *(const int64_t *)b;

	return (left > right) - (left < right);
}

static bool scan_once(char **items, size_t size, const char *query,
		      size_t *out_matches)
{
	size_t i;
	size_t matches = 0;
	double score;

	for (i = 0; i < size; i++) {
		if (launcher_matcher_score(query, items[i], &score)) {
			matches++;
		}
	}
	*out_matches = matches;
	return true;
}

#define ENGINE_BENCH_REPEATS 15

/* Async engine latency at 100k candidates: time from submit() to
 * wait_results() returning that query's published results, with the
 * single worker scanning the registered catalogue. */
static bool engine_bench(void)
{
	static const char *const engine_queries[] = {
		"f", "fire", "firefox", "notes", "src/main", "zxqw-absent",
	};
	const size_t size = 100000;
	launcher_array catalogue;
	launcher_candidate *specs;
	launcher_search_engine *engine;
	launcher_result results[8];
	size_t q;
	size_t i;

	if (!catalogue_build(&catalogue, size)) {
		launcher_array_deinit(&catalogue);
		return false;
	}
	specs = calloc(size, sizeof(*specs));
	engine = launcher_search_create(8);
	if (specs == NULL || engine == NULL) {
		fprintf(stderr, "bench_search: engine setup failed\n");
		free(specs);
		launcher_search_destroy(engine);
		catalogue_free(&catalogue);
		return false;
	}
	for (i = 0; i < size; i++) {
		char *text = ((char **)catalogue.data)[i];

		specs[i].id = (uint64_t)i + 1;
		specs[i].text = text;
		specs[i].title = text;
		specs[i].subtitle = "";
		specs[i].type = LAUNCHER_RESULT_FILE;
	}
	if (!launcher_search_register_collection(engine, specs, size) ||
	    !launcher_search_start(engine)) {
		fprintf(stderr, "bench_search: engine setup failed\n");
		free(specs);
		launcher_search_destroy(engine);
		catalogue_free(&catalogue);
		return false;
	}
	free(specs); /* engine copied the strings */

	printf("# engine: submit->results latency, 100000 candidates, "
	       "max_results=8\n");
	printf("engine_dataset,query,matches,median_ms,p95_ms,max_ms\n");
	for (q = 0; q < sizeof(engine_queries) / sizeof(engine_queries[0]); q++) {
		int64_t elapsed_ns[ENGINE_BENCH_REPEATS];
		size_t matches = 8;
		int iter;
		size_t p95_index;

		for (iter = 0; iter < BENCH_WARMUP + ENGINE_BENCH_REPEATS; iter++) {
			launcher_time_point start = launcher_time_now();
			launcher_time_point end;
			uint64_t generation = 0;
			size_t count = 0;

			if (launcher_search_submit(engine, engine_queries[q]) == 0 ||
			    !launcher_search_wait_results(engine, results, 8,
							  &generation, &count, 5000)) {
				fprintf(stderr, "bench_search: engine query failed\n");
				launcher_search_destroy(engine);
				catalogue_free(&catalogue);
				return false;
			}
			end = launcher_time_now();
			matches = count;
			if (iter >= BENCH_WARMUP) {
				elapsed_ns[iter - BENCH_WARMUP] =
					launcher_time_elapsed_ns(start, end);
			}
		}
		qsort(elapsed_ns, ENGINE_BENCH_REPEATS, sizeof(elapsed_ns[0]),
		      compare_elapsed);
		p95_index = (size_t)((95 * ENGINE_BENCH_REPEATS + 99) / 100) - 1;
		printf("%zu,%s,%zu,%.3f,%.3f,%.3f\n", size, engine_queries[q],
		       matches, (double)elapsed_ns[ENGINE_BENCH_REPEATS / 2] / 1e6,
		       (double)elapsed_ns[p95_index] / 1e6,
		       (double)elapsed_ns[ENGINE_BENCH_REPEATS - 1] / 1e6);
	}
	launcher_search_destroy(engine);
	catalogue_free(&catalogue);
	return true;
}

int main(void)
{
	static const size_t sizes[] = {1000, 10000, 50000, 100000};
	size_t s;
	size_t q;

	printf("# bench_search: launcher_matcher_score over synthetic catalogue\n");
	printf("# compiler: %s\n", __VERSION__);
#ifdef __OPTIMIZE__
	printf("# build: optimized\n");
#else
	printf("# build: unoptimized\n");
#endif
	printf("# seed: %" PRIu64 " warmup: %d repeats: %d\n",
	       (uint64_t)BENCH_SEED, BENCH_WARMUP, BENCH_REPEATS);
	printf("dataset,query,matches,median_ms,p95_ms,max_ms\n");

	for (s = 0; s < sizeof(sizes) / sizeof(sizes[0]); s++) {
		launcher_array catalogue;
		char **items;

		if (!catalogue_build(&catalogue, sizes[s])) {
			fprintf(stderr, "bench_search: catalogue build failed\n");
			launcher_array_deinit(&catalogue);
			return 1;
		}
		items = catalogue.data;

		for (q = 0; q < sizeof(queries) / sizeof(queries[0]); q++) {
			int64_t elapsed_ns[BENCH_REPEATS];
			size_t matches = 0;
			int iter;
			size_t p95_index;
			double median_ms;
			double p95_ms;
			double max_ms;

			for (iter = 0; iter < BENCH_WARMUP + BENCH_REPEATS; iter++) {
				launcher_time_point start = launcher_time_now();
				launcher_time_point end;

				scan_once(items, sizes[s], queries[q], &matches);
				end = launcher_time_now();
				if (iter >= BENCH_WARMUP) {
					elapsed_ns[iter - BENCH_WARMUP] =
						launcher_time_elapsed_ns(start, end);
				}
			}
			qsort(elapsed_ns, BENCH_REPEATS, sizeof(elapsed_ns[0]),
			      compare_elapsed);
			p95_index = (size_t)((95 * BENCH_REPEATS + 99) / 100) - 1;
			median_ms = (double)elapsed_ns[BENCH_REPEATS / 2] / 1e6;
			p95_ms = (double)elapsed_ns[p95_index] / 1e6;
			max_ms = (double)elapsed_ns[BENCH_REPEATS - 1] / 1e6;
			printf("%zu,%s,%zu,%.3f,%.3f,%.3f\n", sizes[s], queries[q],
			       matches, median_ms, p95_ms, max_ms);
		}
		catalogue_free(&catalogue);
	}
	if (!engine_bench()) {
		return 1;
	}
	return 0;
}
