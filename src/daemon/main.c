/*
 * launcherd entry point (plan §5.1, Milestone 6): owns the index,
 * application catalogue and search engine, and serves the UI
 * client over the local Unix socket. Does not connect to the
 * display server and makes no network requests.
 *
 * Usage: launcherd [--version|--help] [--db PATH] [--root DIR ...]
 *                   [--socket PATH] [--app-dir DIR ...]
 * Environment overrides: LAUNCHER_SOCK (socket path),
 * LAUNCHER_DB (database path), LAUNCHER_ROOT (indexed root).
 */

#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "launcher/config.h"
#include "launcher/logging.h"
#include "launcher/memory.h"
#include "ipc_server.h"
#include "service.h"

static _Atomic bool stop_requested = false;

static void on_signal(int signo)
{
	(void)signo;
	/* Lock-free atomic store: async-signal-safe. */
	atomic_store_explicit(&stop_requested, true, memory_order_relaxed);
}

static void usage(FILE *out)
{
	fprintf(out,
		"Usage: launcherd [--version|--help] [options]\n"
		"  --db PATH        index database (default: XDG cache)\n"
		"  --root DIR       indexed root (repeatable; default: $HOME)\n"
		"  --app-dir DIR    XDG data dir for applications (repeatable)\n"
		"  --socket PATH    IPC socket (default: "
		"$XDG_RUNTIME_DIR/launcher.sock)\n"
		"Environment: LAUNCHER_SOCK, LAUNCHER_DB, LAUNCHER_ROOT\n");
}

typedef struct {
	char *db_path;
	char **roots;
	size_t root_count;
	char **app_dirs;
	size_t app_dir_count;
	char *socket_path;
} daemon_options;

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

static void options_free(daemon_options *opts)
{
	free(opts->db_path);
	free_strings(opts->roots, opts->root_count);
	free_strings(opts->app_dirs, opts->app_dir_count);
	free(opts->socket_path);
	memset(opts, 0, sizeof(*opts));
}

static bool parse_options(int argc, char **argv, daemon_options *opts)
{
	int i;
	const char *env;

	memset(opts, 0, sizeof(*opts));
	for (i = 1; i < argc; i++) {
		const char *arg = argv[i];

		if (strcmp(arg, "--version") == 0) {
			printf("launcherd %s\n", LAUNCHER_VERSION_STRING);
			exit(0);
		} else if (strcmp(arg, "--help") == 0 ||
			   strcmp(arg, "-h") == 0) {
			usage(stdout);
			exit(0);
		} else if (strcmp(arg, "--db") == 0 && i + 1 < argc) {
			free(opts->db_path);
			opts->db_path = launcher_strdup(argv[++i]);
			if (opts->db_path == NULL) {
				return false;
			}
		} else if (strcmp(arg, "--root") == 0 && i + 1 < argc) {
			if (!push_string(&opts->roots, &opts->root_count,
					 argv[++i])) {
				return false;
			}
		} else if (strcmp(arg, "--app-dir") == 0 && i + 1 < argc) {
			if (!push_string(&opts->app_dirs, &opts->app_dir_count,
					 argv[++i])) {
				return false;
			}
		} else if (strcmp(arg, "--socket") == 0 && i + 1 < argc) {
			free(opts->socket_path);
			opts->socket_path = launcher_strdup(argv[++i]);
			if (opts->socket_path == NULL) {
				return false;
			}
		} else {
			fprintf(stderr, "launcherd: unknown or incomplete "
					"argument: %s\n", arg);
			usage(stderr);
			return false;
		}
	}
	if (opts->db_path == NULL) {
		env = getenv("LAUNCHER_DB");
		if (env != NULL && env[0] != '\0') {
			opts->db_path = launcher_strdup(env);
			if (opts->db_path == NULL) {
				return false;
			}
		}
	}
	if (opts->root_count == 0) {
		env = getenv("LAUNCHER_ROOT");
		if (env != NULL && env[0] != '\0') {
			if (!push_string(&opts->roots, &opts->root_count, env)) {
				return false;
			}
		}
	}
	return true;
}

int main(int argc, char **argv)
{
	daemon_options opts;
	launcher_daemon_service_config config;
	launcher_daemon_service *service = NULL;
	char default_socket[512];
	int listener = -1;
	const char *socket_path;
	int exit_code = 1;

	if (!parse_options(argc, argv, &opts)) {
		options_free(&opts);
		return 2;
	}

	launcher_log_set_level(LAUNCHER_LOG_INFO);
	signal(SIGTERM, on_signal);
	signal(SIGINT, on_signal);

	/* Bind the IPC socket before service initialisation so a
	 * GUI auto-started alongside us can connect (into the
	 * listen backlog) immediately instead of after the whole
	 * catalogue load; its HELLO is answered once we serve. */
	if (opts.socket_path != NULL) {
		socket_path = opts.socket_path;
	} else if (launcher_ipc_socket_path(default_socket,
					    sizeof(default_socket))) {
		socket_path = default_socket;
	} else {
		fprintf(stderr, "launcherd: cannot determine socket path\n");
		options_free(&opts);
		return 1;
	}
	listener = -1;
	if (!launcher_ipc_server_listen(socket_path, &listener)) {
		fprintf(stderr, "launcherd: cannot bind %s\n", socket_path);
		options_free(&opts);
		return 1;
	}

	memset(&config, 0, sizeof(config));
	config.db_path = opts.db_path;
	if (opts.root_count > 0) {
		config.roots = (const char *const *)opts.roots;
		config.root_count = opts.root_count;
	}
	if (opts.app_dir_count > 0) {
		config.application_dirs =
			(const char *const *)opts.app_dirs;
		config.application_dir_count = opts.app_dir_count;
	}
	service = launcher_daemon_service_create(&config);
	if (service == NULL) {
		fprintf(stderr, "launcherd: startup failed\n");
		launcher_ipc_server_close_listener(listener, socket_path);
		options_free(&opts);
		return 1;
	}

	if (launcher_ipc_server_serve_on_listener(service, listener,
						  socket_path,
						  &stop_requested)) {
		exit_code = 0;
	}

	launcher_daemon_service_destroy(service);
	options_free(&opts);
	return exit_code;
}
