/*
 * schnell-cli: interactive/non-interactive test harness for the
 * complete launcher core (index system, applications, search
 * engine, calculator, Google fallback). Deliberately separate
 * from the core modules: it only drives their public APIs.
 *
 * Modes:
 *   (default, tty)  interactive: every keystroke submits a query
 *   --query TEXT    single query (repeatable timing with --repeat)
 *   --stdin         one query per input line, results per line
 *
 * Index/application statistics go to stderr; results and timings
 * to stdout, so the output is scriptable.
 */

#include <errno.h>
#include <poll.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include "launcher/applications.h"
#include "launcher/array.h"
#include "launcher/config.h"
#include "launcher/index_system.h"
#include "launcher/indexer.h"
#include "launcher/memory.h"
#include "launcher/search.h"
#include "launcher/strbuf.h"
#include "launcher/time_util.h"
#include "launcher/web.h"

extern char **environ;

typedef struct {
	char *db_path;
	char **roots;
	size_t root_count;
	char **app_dirs;
	size_t app_dir_count;
	char *current_desktop;
	char *locale;
	const char *query;
	bool use_stdin;
	bool wait_for_scan;
	bool execute;
	size_t max_results;
	int timeout_ms;
	int scan_timeout_ms;
	int repeat;
} options;

typedef struct {
	options opts;
	launcher_index_system *index_system;
	launcher_applications *apps;
	launcher_search_engine *engine;
	launcher_result *results;
	size_t last_count;
	uint64_t loaded_generation;
	bool has_loaded_generation;
	double last_elapsed_ms;
} cli_context;

static void usage(FILE *out)
{
	fprintf(out,
		"Usage: schnell-cli [options]\n"
		"  --db PATH             index database (default: XDG cache)\n"
		"  --root DIR            indexed root (repeatable; default: $HOME)\n"
		"  --app-dir DIR         XDG data dir for applications (repeatable)\n"
		"  --current-desktop NAME  for OnlyShowIn/NotShowIn\n"
		"  --locale LOCALE       preferred desktop-entry locale\n"
		"  --query TEXT          run one query and exit\n"
		"  --stdin               read queries line by line\n"
		"  --repeat N            repeat --query N times (timing summary)\n"
		"  --max-results N       result limit (default 8)\n"
		"  --timeout-ms N        per-query wait timeout (default 5000)\n"
		"  --scan-timeout-ms N   --wait-for-scan timeout (default 60000)\n"
		"  --wait-for-scan       wait for the initial scan to finish\n"
		"  --execute             interactive Enter launches/opens\n"
		"  --help                this text\n");
}

static char *xstrdup(const char *text)
{
	return launcher_strdup(text);
}

static bool push_string(char ***array, size_t *count, const char *text)
{
	char *copy = launcher_strdup(text);
	char **grown;

	if (copy == NULL) {
		return false;
	}
	grown = realloc(*array, (*count + 1) * sizeof(*grown));
	if (grown == NULL) {
		free(copy);
		return false;
	}
	*array = grown;
	(*array)[*count] = copy;
	(*count)++;
	return true;
}

static void free_strings(char **strings, size_t count)
{
	size_t i;

	for (i = 0; i < count; i++) {
		free(strings[i]);
	}
	free(strings);
}

static char *join2(const char *a, const char *b)
{
	size_t total = strlen(a) + strlen(b) + 2;
	char *result = malloc(total);

	if (result != NULL) {
		snprintf(result, total, "%s/%s", a, b);
	}
	return result;
}

static void options_free(options *opts)
{
	free(opts->db_path);
	free_strings(opts->roots, opts->root_count);
	free_strings(opts->app_dirs, opts->app_dir_count);
	free(opts->current_desktop);
	free(opts->locale);
	memset(opts, 0, sizeof(*opts));
}

static bool parse_long_value(const char *text, long *out)
{
	char *end = NULL;
	long value;

	errno = 0;
	value = strtol(text, &end, 10);
	if (errno != 0 || end == text || *end != '\0') {
		return false;
	}
	*out = value;
	return true;
}

static bool parse_options(int argc, char **argv, options *opts)
{
	int i;

	memset(opts, 0, sizeof(*opts));
	opts->max_results = LAUNCHER_DEFAULT_VISIBLE_RESULTS;
	opts->timeout_ms = 5000;
	opts->scan_timeout_ms = 60000;
	opts->repeat = 1;

	for (i = 1; i < argc; i++) {
		const char *arg = argv[i];
		long number;

		if (strcmp(arg, "--help") == 0 || strcmp(arg, "-h") == 0) {
			usage(stdout);
			exit(0);
		} else if (strcmp(arg, "--db") == 0 && i + 1 < argc) {
			free(opts->db_path);
			opts->db_path = xstrdup(argv[++i]);
			if (opts->db_path == NULL) {
				return false;
			}
		} else if (strcmp(arg, "--root") == 0 && i + 1 < argc) {
			if (!push_string(&opts->roots, &opts->root_count, argv[++i])) {
				return false;
			}
		} else if (strcmp(arg, "--app-dir") == 0 && i + 1 < argc) {
			if (!push_string(&opts->app_dirs, &opts->app_dir_count,
					 argv[++i])) {
				return false;
			}
		} else if (strcmp(arg, "--current-desktop") == 0 && i + 1 < argc) {
			free(opts->current_desktop);
			opts->current_desktop = xstrdup(argv[++i]);
			if (opts->current_desktop == NULL) {
				return false;
			}
		} else if (strcmp(arg, "--locale") == 0 && i + 1 < argc) {
			free(opts->locale);
			opts->locale = xstrdup(argv[++i]);
			if (opts->locale == NULL) {
				return false;
			}
		} else if (strcmp(arg, "--query") == 0 && i + 1 < argc) {
			opts->query = argv[++i];
		} else if (strcmp(arg, "--stdin") == 0) {
			opts->use_stdin = true;
		} else if (strcmp(arg, "--wait-for-scan") == 0) {
			opts->wait_for_scan = true;
		} else if (strcmp(arg, "--execute") == 0) {
			opts->execute = true;
		} else if (strcmp(arg, "--repeat") == 0 && i + 1 < argc &&
			   parse_long_value(argv[++i], &number) &&
			   number >= 1 && number <= 1000) {
			opts->repeat = (int)number;
		} else if (strcmp(arg, "--max-results") == 0 && i + 1 < argc &&
			   parse_long_value(argv[++i], &number) &&
			   number >= 1 && number <= 10000) {
			opts->max_results = (size_t)number;
		} else if (strcmp(arg, "--timeout-ms") == 0 && i + 1 < argc &&
			   parse_long_value(argv[++i], &number) &&
			   number >= 0 && number <= 600000) {
			opts->timeout_ms = (int)number;
		} else if (strcmp(arg, "--scan-timeout-ms") == 0 && i + 1 < argc &&
			   parse_long_value(argv[++i], &number) &&
			   number >= 0 && number <= 3600000) {
			opts->scan_timeout_ms = (int)number;
		} else {
			fprintf(stderr, "schnell-cli: unknown or incomplete "
					"argument: %s\n", arg);
			usage(stderr);
			return false;
		}
	}
	if (opts->query != NULL && opts->use_stdin) {
		fprintf(stderr, "schnell-cli: --query and --stdin are exclusive\n");
		return false;
	}
	if (opts->root_count == 0) {
		const char *home = getenv("HOME");

		if (!push_string(&opts->roots, &opts->root_count,
				 home != NULL ? home : ".")) {
			return false;
		}
	}
	if (opts->db_path == NULL) {
		const char *cache = getenv("XDG_CACHE_HOME");
		const char *home = getenv("HOME");
		char *base = NULL;

		if (cache != NULL && cache[0] != '\0') {
			base = xstrdup(cache);
		} else if (home != NULL) {
			base = join2(home, ".cache");
		}
		if (base != NULL) {
			opts->db_path = join2(base, "launcher/index.sqlite");
			free(base);
		}
		if (opts->db_path == NULL) {
			fprintf(stderr, "schnell-cli: cannot determine db path\n");
			return false;
		}
	}
	return true;
}

static const char *state_name(launcher_index_system_state state)
{
	switch (state) {
	case LAUNCHER_INDEX_SYSTEM_STOPPED:
		return "stopped";
	case LAUNCHER_INDEX_SYSTEM_READY:
		return "ready";
	case LAUNCHER_INDEX_SYSTEM_SCANNING:
		return "scanning";
	case LAUNCHER_INDEX_SYSTEM_WATCHING:
		return "watching";
	case LAUNCHER_INDEX_SYSTEM_ERROR:
		return "error";
	}
	return "?";
}

static void print_index_stats(cli_context *ctx)
{
	launcher_index_system_status status;

	if (!launcher_index_system_get_status(ctx->index_system, &status)) {
		return;
	}
	fprintf(stderr,
		"# index state=%s entries=%zu snapshot_gen=%llu watches=%zu "
		"db_bytes=%llu rss_bytes=%llu cpu_s=%.3f schema=%d recovered=%d "
		"scan_ms=%.3f scan_entries=%zu scan_errors=%zu\n",
		state_name(status.state), status.indexed_entries,
		(unsigned long long)status.snapshot_generation,
		status.watches_active,
		(unsigned long long)status.database_bytes,
		(unsigned long long)status.process_rss_bytes,
		status.process_cpu_seconds, status.schema_version,
		(int)status.recovered_corruption,
		(double)status.scan_duration_ns / 1000000.0,
		status.last_scan.entries_indexed, status.last_scan.errors);
}

static bool reload_candidates(cli_context *ctx)
{
	launcher_array entries = {0};
	launcher_candidate *specs = NULL;
	launcher_index_system_status status;
	size_t i;

	if (!launcher_index_system_get_status(ctx->index_system, &status)) {
		return false;
	}
	if (ctx->has_loaded_generation &&
	    status.snapshot_generation == ctx->loaded_generation) {
		return true;
	}
	if (!launcher_index_system_snapshot(ctx->index_system, &entries)) {
		return false;
	}
	if (!launcher_search_clear_candidates(ctx->engine)) {
		launcher_scan_results_free(&entries);
		return false;
	}
	if (entries.len > 0) {
		launcher_index_entry *items = entries.data;
		bool registered;

		specs = calloc(entries.len, sizeof(*specs));
		if (specs == NULL) {
			launcher_scan_results_free(&entries);
			return false;
		}
		for (i = 0; i < entries.len; i++) {
			specs[i].id = (uint64_t)i + 1;
			specs[i].text = items[i].path;
			specs[i].title = items[i].basename;
			specs[i].subtitle = items[i].path;
			specs[i].type =
				items[i].kind == LAUNCHER_ENTRY_DIRECTORY
					? LAUNCHER_RESULT_DIRECTORY
					: LAUNCHER_RESULT_FILE;
		}
		registered = launcher_search_register_collection(
			ctx->engine, specs, entries.len);
		free(specs);
		specs = NULL;
		if (!registered) {
			launcher_scan_results_free(&entries);
			return false;
		}
	}
	/* applications are append-only; re-registering after a clear */
	launcher_applications_register_into_engine(ctx->apps, ctx->engine);

	launcher_scan_results_free(&entries);
	ctx->loaded_generation = status.snapshot_generation;
	ctx->has_loaded_generation = true;
	return true;
}

static bool maybe_reload_candidates(cli_context *ctx)
{
	launcher_index_system_status status;

	if (!launcher_index_system_get_status(ctx->index_system, &status)) {
		return false;
	}
	if (ctx->has_loaded_generation &&
	    status.snapshot_generation == ctx->loaded_generation) {
		return true;
	}
	return reload_candidates(ctx);
}

static const char *type_name(launcher_result_type type)
{
	switch (type) {
	case LAUNCHER_RESULT_APPLICATION:
		return "application";
	case LAUNCHER_RESULT_FILE:
		return "file";
	case LAUNCHER_RESULT_DIRECTORY:
		return "directory";
	case LAUNCHER_RESULT_CALCULATOR:
		return "calculator";
	case LAUNCHER_RESULT_WEB:
		return "web";
	case LAUNCHER_RESULT_DICTIONARY:
		return "dictionary";
	default:
		return "?";
	}
}

static bool run_query(cli_context *ctx, const char *query)
{
	launcher_time_point start;
	launcher_time_point end;
	uint64_t generation = 0;
	size_t count = 0;
	size_t i;

	start = launcher_time_now();
	if (launcher_search_submit(ctx->engine, query) == 0) {
		fprintf(stderr, "schnell-cli: submit failed\n");
		return false;
	}
	if (!launcher_search_wait_results(ctx->engine, ctx->results,
					 ctx->opts.max_results, &generation,
					 &count, ctx->opts.timeout_ms)) {
		fprintf(stderr, "schnell-cli: timed out waiting for results\n");
		return false;
	}
	end = launcher_time_now();
	ctx->last_count = count;
	ctx->last_elapsed_ms =
		(double)launcher_time_elapsed_ns(start, end) / 1000000.0;

	printf("generation=%llu query=\"%s\" elapsed_ms=%.3f count=%zu\n",
	       (unsigned long long)generation, query, ctx->last_elapsed_ms,
	       count);
	for (i = 0; i < count; i++) {
		launcher_result *result = &ctx->results[i];

		printf("%zu. [%s] %s", i + 1, type_name(result->type),
		       result->title);
		if (result->subtitle != NULL && result->subtitle[0] != '\0') {
			printf(" - %s", result->subtitle);
		}
		printf(" (score=%.3f relevance=%.3f tier=%d)\n", result->score,
		       result->relevance_score, result->rank_tier);
	}
	fflush(stdout);
	return true;
}

static bool wait_for_scan(cli_context *ctx)
{
	int waited_ms = 0;

	while (waited_ms <= ctx->opts.scan_timeout_ms) {
		launcher_index_system_status status;
		struct timespec ts = {0, 10 * 1000 * 1000};

		if (!launcher_index_system_get_status(ctx->index_system,
						      &status)) {
			return false;
		}
		if (status.state == LAUNCHER_INDEX_SYSTEM_WATCHING &&
		    status.scan_completed) {
			return true;
		}
		nanosleep(&ts, NULL);
		waited_ms += 10;
	}
	fprintf(stderr, "schnell-cli: timed out waiting for initial scan\n");
	return false;
}

/* ---------------- interactive mode ---------------- */

static void remove_last_codepoint(launcher_strbuf *query)
{
	size_t cut;

	if (query->len == 0) {
		return;
	}
	cut = query->len - 1;
	while (cut > 0 &&
	       ((unsigned char)query->data[cut] & 0xC0) == 0x80) {
		cut--;
	}
	query->len = cut;
	if (query->data != NULL) {
		query->data[query->len] = '\0';
	}
}

static uint64_t hash_desktop_id(const char *desktop_id)
{
	uint64_t hash = UINT64_C(1469598103934665603);
	const unsigned char *p = (const unsigned char *)desktop_id;

	while (*p != '\0') {
		hash ^= (uint64_t)*p++;
		hash *= UINT64_C(1099511628211);
	}
	return hash != 0 ? hash : 1;
}

static bool spawn_xdg_open(const char *path)
{
	pid_t pid;
	char *const argv[] = {(char *)"xdg-open", (char *)path, NULL};

	return posix_spawnp(&pid, "xdg-open", NULL, NULL, argv, environ) == 0;
}

static void accept_first_result(cli_context *ctx)
{
	launcher_result *result;

	if (ctx->last_count == 0) {
		printf("ACTION none\n");
		return;
	}
	result = &ctx->results[0];
	switch (result->type) {
	case LAUNCHER_RESULT_CALCULATOR:
		printf("ACTION copy %s\n", result->title);
		break;
	case LAUNCHER_RESULT_DICTIONARY:
		/* Subtitle is the definition (or a status line when
		 * sdcv/the entry is unavailable); copying is the
		 * terminal harness's ACTION, as for the calculator. */
		printf("ACTION copy %s\n",
		       result->subtitle != NULL ? result->subtitle : "");
		break;
	case LAUNCHER_RESULT_WEB: {
		char url[4096];

		if (launcher_web_build_google_url(result->text, url,
						  sizeof(url))) {
			printf("ACTION open-url %s\n", url);
			if (ctx->opts.execute) {
				launcher_web_open_url(url);
			}
		}
		break;
	}
	case LAUNCHER_RESULT_APPLICATION: {
		size_t i;

		printf("ACTION launch %s\n", result->title);
		if (ctx->opts.execute) {
			for (i = 0; i < launcher_applications_count(ctx->apps);
			     i++) {
				const launcher_application *app =
					launcher_applications_get(ctx->apps, i);

				if (app != NULL &&
				    hash_desktop_id(app->desktop_id) ==
					    result->candidate_id) {
					launcher_application_launch(app, NULL, NULL);
					break;
				}
			}
		}
		break;
	}
	default:
		printf("ACTION open %s\n", result->text);
		if (ctx->opts.execute) {
			spawn_xdg_open(result->text);
		}
		break;
	}
	fflush(stdout);
}

static void render_interactive(cli_context *ctx, const char *query_text)
{
	launcher_index_system_status status;
	size_t i;

	printf("\x1b[H\x1b[2J");
	printf("> %s\n", query_text);
	if (launcher_index_system_get_status(ctx->index_system, &status)) {
		printf("[index state=%s entries=%zu watches=%zu "
		       "scan_ms=%.1f last_query_ms=%.3f]\n",
		       state_name(status.state), status.indexed_entries,
		       status.watches_active,
		       (double)status.scan_duration_ns / 1000000.0,
		       ctx->last_elapsed_ms);
	}
	for (i = 0; i < ctx->last_count; i++) {
		launcher_result *result = &ctx->results[i];

		printf("%s%zu. [%s] %s", i == 0 ? "> " : "  ", i + 1,
		       type_name(result->type), result->title);
		if (result->subtitle != NULL && result->subtitle[0] != '\0') {
			printf(" - %s", result->subtitle);
		}
		printf("\n");
	}
	fflush(stdout);
}

static int run_interactive(cli_context *ctx)
{
	struct termios original;
	struct termios raw;
	launcher_strbuf query = {0};
	bool accepted = false;
	bool done = false;
	bool in_escape = false;

	if (tcgetattr(STDIN_FILENO, &original) != 0) {
		fprintf(stderr, "schnell-cli: stdin is not a terminal\n");
		return 2;
	}
	raw = original;
	raw.c_lflag &= (tcflag_t) ~(ICANON | ECHO);
	raw.c_cc[VMIN] = 1;
	raw.c_cc[VTIME] = 0;
	if (tcsetattr(STDIN_FILENO, TCSANOW, &raw) != 0) {
		return 2;
	}
	launcher_strbuf_init(&query);
	render_interactive(ctx, "");

	while (!done) {
		struct pollfd pfd;
		char chunk[64];
		ssize_t got;
		bool changed = false;
		size_t i;
		int rc;

		pfd.fd = STDIN_FILENO;
		pfd.events = POLLIN;
		pfd.revents = 0;
		rc = poll(&pfd, 1, 50);
		if (rc < 0 && errno != EINTR) {
			break;
		}
		if (rc > 0 && (pfd.revents & POLLIN) != 0) {
			got = read(STDIN_FILENO, chunk, sizeof(chunk));
			if (got <= 0) {
				break;
			}
			for (i = 0; i < (size_t)got && !done; i++) {
				unsigned char byte = (unsigned char)chunk[i];

				if (in_escape) {
					if (byte >= 0x40 && byte <= 0x7e) {
						in_escape = false;
					}
					continue;
				}
				if (byte == 27) {
					in_escape = true;
				} else if (byte == 3 || byte == 4) {
					done = true;
				} else if (byte == '\r' || byte == '\n') {
					accepted = true;
					done = true;
				} else if (byte == 127 || byte == 8) {
					remove_last_codepoint(&query);
					changed = true;
				} else if (byte >= 32) {
					if (launcher_strbuf_append_char(&query,
									(char)byte)) {
						changed = true;
					}
				}
			}
			if (changed && !done) {
				launcher_time_point start = launcher_time_now();
				uint64_t generation = 0;
				size_t count = 0;

				if (launcher_search_submit(
					    ctx->engine,
					    launcher_strbuf_cstr(&query)) != 0 &&
				    launcher_search_wait_results(
					    ctx->engine, ctx->results,
					    ctx->opts.max_results, &generation,
					    &count, ctx->opts.timeout_ms)) {
					launcher_time_point end =
						launcher_time_now();

					ctx->last_count = count;
					ctx->last_elapsed_ms =
						(double)launcher_time_elapsed_ns(
							start, end) /
						1000000.0;
				}
				render_interactive(ctx,
						   launcher_strbuf_cstr(&query));
			}
		} else {
			/* idle: pick up background index updates */
			launcher_index_system_status status;

			if (launcher_index_system_get_status(ctx->index_system,
							     &status) &&
			    ctx->has_loaded_generation &&
			    status.snapshot_generation >
				    ctx->loaded_generation) {
				if (reload_candidates(ctx)) {
					launcher_time_point start =
						launcher_time_now();
					uint64_t generation = 0;
					size_t count = 0;

					if (launcher_search_submit(
						    ctx->engine,
						    launcher_strbuf_cstr(
							    &query)) != 0 &&
					    launcher_search_wait_results(
						    ctx->engine, ctx->results,
						    ctx->opts.max_results,
						    &generation, &count,
						    ctx->opts.timeout_ms)) {
						launcher_time_point end =
							launcher_time_now();

						ctx->last_count = count;
						ctx->last_elapsed_ms =
							(double)launcher_time_elapsed_ns(
								start, end) /
							1000000.0;
					}
					render_interactive(
						ctx, launcher_strbuf_cstr(&query));
				}
			}
		}
	}

	tcsetattr(STDIN_FILENO, TCSANOW, &original);
	launcher_strbuf_deinit(&query);
	if (accepted) {
		accept_first_result(ctx);
	}
	return 0;
}

/* ---------------- main ---------------- */

static int compare_i64(const void *a, const void *b)
{
	int64_t left = *(const int64_t *)a;
	int64_t right = *(const int64_t *)b;

	return (left > right) - (left < right);
}

int main(int argc, char **argv)
{
	cli_context ctx;
	launcher_index_system_config index_config;
	launcher_applications_config app_config;
	int exit_code = 1;
	int repeat_i;

	memset(&ctx, 0, sizeof(ctx));
	if (!parse_options(argc, argv, &ctx.opts)) {
		options_free(&ctx.opts);
		return 2;
	}

	/* index system (existing snapshot available right after init) */
	memset(&index_config, 0, sizeof(index_config));
	index_config.db_path = ctx.opts.db_path;
	index_config.scan = launcher_scan_config_default();
	index_config.scan.roots = (const char **)ctx.opts.roots;
	index_config.scan.root_count = ctx.opts.root_count;
	index_config.refresh_on_start = true;

	ctx.index_system = launcher_index_system_create(&index_config);
	if (ctx.index_system == NULL ||
	    !launcher_index_system_init(ctx.index_system)) {
		fprintf(stderr, "schnell-cli: index init failed\n");
		goto cleanup;
	}

	/* applications */
	memset(&app_config, 0, sizeof(app_config));
	if (ctx.opts.app_dir_count > 0) {
		app_config.application_dirs =
			(const char *const *)ctx.opts.app_dirs;
		app_config.application_dir_count = ctx.opts.app_dir_count;
	}
	app_config.current_desktop = ctx.opts.current_desktop;
	app_config.locale = ctx.opts.locale;
	ctx.apps = launcher_applications_create(&app_config);
	if (ctx.apps == NULL ||
	    !launcher_applications_discover(ctx.apps, NULL)) {
		fprintf(stderr, "schnell-cli: application discovery failed\n");
		goto cleanup;
	}

	/* search engine with every source enabled */
	ctx.engine = launcher_search_create(ctx.opts.max_results);
	ctx.results = calloc(ctx.opts.max_results, sizeof(launcher_result));
	if (ctx.engine == NULL || ctx.results == NULL ||
	    !launcher_search_set_calculator_enabled(ctx.engine, true) ||
	    !launcher_search_set_web_fallback_enabled(ctx.engine, true) ||
	    !launcher_search_set_dictionary_enabled(ctx.engine, true) ||
	    !launcher_search_start(ctx.engine)) {
		fprintf(stderr, "schnell-cli: engine start failed\n");
		goto cleanup;
	}
	/* register the restored snapshot + applications before scanning */
	if (!reload_candidates(&ctx)) {
		fprintf(stderr, "schnell-cli: candidate registration failed\n");
		goto cleanup;
	}

	if (!launcher_index_system_start(ctx.index_system)) {
		fprintf(stderr, "schnell-cli: index start failed\n");
		goto cleanup;
	}
	if (ctx.opts.wait_for_scan && !wait_for_scan(&ctx)) {
		goto cleanup;
	}
	/* pick up anything the background scan changed */
	maybe_reload_candidates(&ctx);
	print_index_stats(&ctx);

	if (ctx.opts.query != NULL) {
		int64_t *elapsed = calloc((size_t)ctx.opts.repeat,
					  sizeof(*elapsed));
		size_t elapsed_count = 0;

		if (elapsed == NULL) {
			goto cleanup;
		}
		for (repeat_i = 0; repeat_i < ctx.opts.repeat; repeat_i++) {
			launcher_time_point start = launcher_time_now();
			launcher_time_point end;

			if (!run_query(&ctx, ctx.opts.query)) {
				free(elapsed);
				goto cleanup;
			}
			end = launcher_time_now();
			elapsed[elapsed_count++] =
				launcher_time_elapsed_ns(start, end);
		}
		if (elapsed_count > 1) {
			size_t p95_index =
				(size_t)((95 * (int)elapsed_count + 99) / 100) - 1;

			qsort(elapsed, elapsed_count, sizeof(*elapsed),
			      compare_i64);
			fprintf(stderr,
				"# bench repeats=%zu median_ms=%.3f p95_ms=%.3f "
				"max_ms=%.3f\n",
				elapsed_count,
				(double)elapsed[elapsed_count / 2] / 1000000.0,
				(double)elapsed[p95_index] / 1000000.0,
				(double)elapsed[elapsed_count - 1] / 1000000.0);
		}
		free(elapsed);
		exit_code = 0;
	} else if (ctx.opts.use_stdin) {
		char *line = NULL;
		size_t line_cap = 0;
		bool ok = true;

		while (getline(&line, &line_cap, stdin) >= 0) {
			size_t len = strlen(line);

			while (len > 0 &&
			       (line[len - 1] == '\n' || line[len - 1] == '\r')) {
				line[--len] = '\0';
			}
			maybe_reload_candidates(&ctx);
			if (!run_query(&ctx, line)) {
				ok = false;
				break;
			}
		}
		free(line);
		exit_code = ok ? 0 : 1;
	} else if (isatty(STDIN_FILENO)) {
		exit_code = run_interactive(&ctx);
	} else {
		/* piped stdin without --stdin acts like stdin mode */
		ctx.opts.use_stdin = true;
		{
			char *line = NULL;
			size_t line_cap = 0;
			bool ok = true;

			while (getline(&line, &line_cap, stdin) >= 0) {
				size_t len = strlen(line);

				while (len > 0 && (line[len - 1] == '\n' ||
						   line[len - 1] == '\r')) {
					line[--len] = '\0';
				}
				maybe_reload_candidates(&ctx);
				if (!run_query(&ctx, line)) {
					ok = false;
					break;
				}
			}
			free(line);
			exit_code = ok ? 0 : 1;
		}
	}

	print_index_stats(&ctx);

cleanup:
	launcher_index_system_stop(ctx.index_system);
	launcher_search_destroy(ctx.engine);
	launcher_applications_destroy(ctx.apps);
	launcher_index_system_destroy(ctx.index_system);
	free(ctx.results);
	options_free(&ctx.opts);
	return exit_code;
}
