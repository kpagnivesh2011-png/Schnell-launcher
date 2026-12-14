/*
 * Tests for launcher/ipc.h: frame codec bounds, and a full
 * daemon-service + IPC client integration run over a real Unix
 * socket in-process (server thread + client endpoint). Covers
 * queries per character (generation switching), application /
 * file / calculator / web activation (default-browser Google
 * activation via xdg-open, success and empty-PATH failure),
 * stale-generation rejection,
 * PING/STATUS, socket permissions and malformed frames.
 * Activation targets are fake capture scripts, never real
 * applications or browsers.
 */

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include <dirent.h>

#include "launcher/ipc.h"
#include "launcher/memory.h"
#include "../src/daemon/ipc_server.h"

static int failures;

#define CHECK(condition)                                                   \
	do {                                                               \
		if (!(condition)) {                                      \
			fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__,    \
				__LINE__, #condition);                   \
			failures++;                                      \
		}                                                        \
	} while (0)

static int64_t now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + (int64_t)(ts.tv_nsec / 1000000);
}

/* ---------------- frame codec unit tests ---------------- */

static void test_frame_codec(void)
{
	launcher_ipc_writer writer;
	launcher_ipc_receiver *receiver;
	uint8_t type = 0;
	uint64_t generation = 0;
	const unsigned char *body = NULL;
	size_t body_len = 0;
	size_t i;
	launcher_ipc_writer body_writer;
	unsigned char header[4];
	int fd;

	launcher_ipc_writer_init(&body_writer);
	CHECK(launcher_ipc_writer_put_string(&body_writer, "hello", 5));
	CHECK(!launcher_ipc_writer_put_string(
		&body_writer, "x", LAUNCHER_IPC_MAX_STRING + 1));

	launcher_ipc_writer_init(&writer);
	CHECK(launcher_ipc_build_frame(&writer, LAUNCHER_IPC_QUERY, 42,
				       body_writer.data, body_writer.len));
	launcher_ipc_writer_reset(&body_writer);

	receiver = launcher_ipc_receiver_create();
	CHECK(receiver != NULL);
	/* Byte-at-a-time feeding: nothing until the frame completes. */
	for (i = 0; i < writer.len; i++) {
		CHECK(launcher_ipc_receiver_feed(receiver, writer.data + i, 1));
		if (i + 1 < writer.len) {
			CHECK(launcher_ipc_receiver_next(receiver, &type,
							 &generation, &body,
							 &body_len) == 0);
		}
	}
	CHECK(launcher_ipc_receiver_next(receiver, &type, &generation, &body,
					 &body_len) == 1);
	CHECK(type == LAUNCHER_IPC_QUERY);
	CHECK(generation == 42);
	{
		launcher_ipc_reader reader;
		const unsigned char *bytes = NULL;
		size_t len = 0;

		launcher_ipc_reader_init(&reader, body, body_len);
		CHECK(launcher_ipc_reader_get_bytes(&reader, &bytes, &len));
		CHECK(len == 5 && memcmp(bytes, "hello", 5) == 0);
		CHECK(launcher_ipc_reader_at_end(&reader));
	}
	launcher_ipc_receiver_destroy(receiver);
	launcher_ipc_writer_reset(&writer);

	/* Oversized payload length is a protocol violation. */
	receiver = launcher_ipc_receiver_create();
	header[0] = (unsigned char)(300000u >> 24);
	header[1] = (unsigned char)(300000u >> 16);
	header[2] = (unsigned char)(300000u >> 8);
	header[3] = (unsigned char)300000u;
	CHECK(launcher_ipc_receiver_feed(receiver, header, sizeof(header)));
	CHECK(launcher_ipc_receiver_next(receiver, &type, &generation, &body,
					 &body_len) == -1);
	launcher_ipc_receiver_destroy(receiver);

	/* Wrong protocol version is a protocol violation. */
	receiver = launcher_ipc_receiver_create();
	CHECK(receiver != NULL);
	{
		unsigned char frame[16] = {0};
		uint32_t payload = LAUNCHER_IPC_FIXED_HEADER;

		frame[0] = (unsigned char)(payload >> 24);
		frame[3] = (unsigned char)payload;
		frame[4] = (unsigned char)LAUNCHER_IPC_HELLO;
		frame[5] = 99; /* bogus version */
		CHECK(launcher_ipc_receiver_feed(receiver, frame,
						 sizeof(frame)));
		CHECK(launcher_ipc_receiver_next(receiver, &type, &generation,
						 &body, &body_len) == -1);
	}
	launcher_ipc_receiver_destroy(receiver);

	/* build_frame refuses oversized bodies. */
	launcher_ipc_writer_init(&writer);
	CHECK(!launcher_ipc_build_frame(&writer, LAUNCHER_IPC_QUERY, 1,
					(const unsigned char *)"x",
					LAUNCHER_IPC_MAX_FRAME));
	launcher_ipc_writer_reset(&writer);

	/* Default socket path honours LAUNCHER_SOCK. */
	fd = 0;
	(void)fd;
	setenv("LAUNCHER_SOCK", "/tmp/launcher-ipc-test.sock", 1);
	{
		char path[512];

		CHECK(launcher_ipc_socket_path(path, sizeof(path)));
		CHECK(strcmp(path, "/tmp/launcher-ipc-test.sock") == 0);
		CHECK(!launcher_ipc_socket_path(path, 4));
	}
	unsetenv("LAUNCHER_SOCK");
}

/* ---------------- filesystem fixtures ---------------- */

static bool write_file(const char *path, const char *content)
{
	FILE *fp = fopen(path, "w");

	if (fp == NULL) {
		return false;
	}
	if (fputs(content, fp) == EOF) {
		fclose(fp);
		return false;
	}
	return fclose(fp) == 0;
}

static char *path_join(const char *a, const char *b)
{
	size_t len = strlen(a) + strlen(b) + 2;
	char *result = malloc(len);

	if (result != NULL) {
		snprintf(result, len, "%s/%s", a, b);
	}
	return result;
}

static bool make_script(const char *path, const char *capture_path)
{
	char content[1024];

	snprintf(content, sizeof(content), "#!/bin/sh\nprintf '%%s\\n' \"$@\" > "
					   "\"%s\"\n",
		 capture_path);
	if (!write_file(path, content)) {
		return false;
	}
	return chmod(path, 0755) == 0;
}

static bool file_contains(const char *path, const char *needle)
{
	char buffer[8192];
	FILE *fp = fopen(path, "r");
	size_t got;

	if (fp == NULL) {
		return false;
	}
	got = fread(buffer, 1, sizeof(buffer) - 1, fp);
	fclose(fp);
	buffer[got] = '\0';
	return strstr(buffer, needle) != NULL;
}

static bool wait_file_contains(const char *path, const char *needle,
			       int timeout_ms)
{
	int64_t deadline = now_ms() + timeout_ms;

	while (now_ms() < deadline) {
		if (file_contains(path, needle)) {
			return true;
		}
		{
			struct timespec ts = {0, 20 * 1000 * 1000};

			nanosleep(&ts, NULL);
		}
	}
	return file_contains(path, needle);
}

/* True when `first` occurs in the file before `second`. */
static bool file_before(const char *path, const char *first,
			const char *second)
{
	char buffer[8192];
	FILE *fp = fopen(path, "r");
	size_t got;
	char *first_hit;
	char *second_hit;

	if (fp == NULL) {
		return false;
	}
	got = fread(buffer, 1, sizeof(buffer) - 1, fp);
	fclose(fp);
	buffer[got] = '\0';
	first_hit = strstr(buffer, first);
	second_hit = strstr(buffer, second);
	return first_hit != NULL && second_hit != NULL &&
	       first_hit < second_hit;
}

static void remove_tree(const char *path)
{
	DIR *dir = opendir(path);
	struct dirent *entry;

	if (dir == NULL) {
		unlink(path);
		return;
	}
	while ((entry = readdir(dir)) != NULL) {
		char *child;

		if (strcmp(entry->d_name, ".") == 0 ||
		    strcmp(entry->d_name, "..") == 0) {
			continue;
		}
		child = path_join(path, entry->d_name);
		if (child != NULL) {
			struct stat st;

			if (stat(child, &st) == 0 && S_ISDIR(st.st_mode)) {
				remove_tree(child);
			} else {
				unlink(child);
			}
			free(child);
		}
	}
	closedir(dir);
	rmdir(path);
}

/* ---------------- server harness ---------------- */

typedef struct {
	launcher_daemon_service *service;
	const char *socket_path;
	_Atomic bool stop;
	bool served_ok;
} server_context;

static void *server_thread(void *arg)
{
	server_context *ctx = arg;

	ctx->served_ok = launcher_ipc_server_serve(ctx->service,
						   ctx->socket_path, &ctx->stop);
	return NULL;
}

typedef struct {
	char *root;
	char *tree;
	char *apps_dir; /* <root>/apps-phaseN with applications/ inside */
	char *bin_dir;
	char *socket_path;
	char *db_path;
	char *app_capture;
	char *helium_capture;
	char *xdg_capture;
	char *helium_bin_capture;
} fixture;

static bool make_dirs(const char *path)
{
	return mkdir(path, 0755) == 0;
}

/* One phase: fresh daemon service + server thread + client. */
typedef struct {
	fixture fx;
	server_context server;
	pthread_t thread;
	launcher_daemon_service *service;
	launcher_ipc_client *client;
	uint64_t generation;
	char *saved_path_env;
} phase;

static void phase_stop(phase *ph)
{
	if (ph->client != NULL) {
		launcher_ipc_client_destroy(ph->client);
		ph->client = NULL;
	}
	atomic_store(&ph->server.stop, true);
	if (ph->service != NULL) {
		pthread_join(ph->thread, NULL);
		launcher_daemon_service_destroy(ph->service);
		ph->service = NULL;
	}
	if (ph->saved_path_env != NULL) {
		setenv("PATH", ph->saved_path_env, 1);
		free(ph->saved_path_env);
		ph->saved_path_env = NULL;
	}
}

static bool pump_until_results(launcher_ipc_client *client, uint64_t want_gen,
			       launcher_ipc_result **out_results,
			       size_t *out_count, int timeout_ms)
{
	int64_t deadline = now_ms() + timeout_ms;

	while (now_ms() < deadline) {
		struct pollfd pfd;
		int rc;

		launcher_ipc_client_process(client);
		for (;;) {
			uint64_t gen = 0;
			launcher_ipc_result *results = NULL;
			size_t count = 0;

			if (!launcher_ipc_client_take_results(client, &gen,
							      &results, &count)) {
				break;
			}
			if (gen == want_gen) {
				*out_results = results;
				*out_count = count;
				return true;
			}
			launcher_ipc_results_free(results, count);
		}
		if (launcher_ipc_client_disconnected(client)) {
			return false;
		}
		pfd.fd = launcher_ipc_client_fd(client);
		pfd.events = POLLIN;
		pfd.revents = 0;
		rc = poll(&pfd, 1, 20);
		(void)rc;
	}
	return false;
}

/* Submit (fresh generation) and wait; caller owns results. */
static bool query_wait(phase *ph, const char *text,
		       launcher_ipc_result **out_results, size_t *out_count,
		       uint64_t *out_gen, int timeout_ms)
{
	ph->generation++;
	if (!launcher_ipc_client_send_query(ph->client, ph->generation, text)) {
		return false;
	}
	*out_gen = ph->generation;
	return pump_until_results(ph->client, ph->generation, out_results,
				  out_count, timeout_ms);
}

static int find_result(const launcher_ipc_result *results, size_t count,
		       launcher_result_type type, const char *title_needle)
{
	size_t i;

	for (i = 0; i < count; i++) {
		if (results[i].type == type &&
		    (title_needle == NULL ||
		     strstr(results[i].title, title_needle) != NULL)) {
			return (int)i;
		}
	}
	return -1;
}

/* Retry a query until a result of the wanted shape appears (the
 * daemon's initial scan lands asynchronously). Returns the index
 * into the freshest results (owned by caller) or -1. */
static int query_until(phase *ph, const char *text,
		       launcher_result_type type, const char *title_needle,
		       launcher_ipc_result **out_results, size_t *out_count,
		       uint64_t *out_gen, int timeout_ms)
{
	int64_t deadline = now_ms() + timeout_ms;

	while (now_ms() < deadline) {
		int index;

		if (!query_wait(ph, text, out_results, out_count, out_gen,
				1500)) {
			continue;
		}
		index = find_result(*out_results, *out_count, type,
				    title_needle);
		if (index >= 0) {
			return index;
		}
		launcher_ipc_results_free(*out_results, *out_count);
		*out_results = NULL;
		*out_count = 0;
	}
	return -1;
}

/* Pump RESULTS for `gen` until a result of `type` with `needle`
 * in its title is present (want_present) or absent, bounded by
 * timeout_ms. The first frame for a generation can predate a
 * catalogue delta (the daemon re-runs the current query after
 * applying one and emits again), so visibility checks must wait
 * for the condition, not for the first frame. */
static bool pump_until_present(phase *ph, uint64_t gen,
			       launcher_result_type type,
			       const char *needle, bool want_present,
			       int timeout_ms)
{
	int64_t deadline = now_ms() + timeout_ms;

	while (now_ms() < deadline) {
		launcher_ipc_result *results = NULL;
		size_t count = 0;
		bool present;

		if (!pump_until_results(ph->client, gen, &results, &count,
					1000)) {
			continue;
		}
		present = find_result(results, count, type, needle) >= 0;
		launcher_ipc_results_free(results, count);
		if (present == want_present) {
			return true;
		}
	}
	return false;
}

/* Send ACTIVATE (optionally with an action byte) and wait for
 * ACK (1) or ERROR (0). */
static int activate_wait_impl(phase *ph, uint64_t generation,
			      const launcher_ipc_result *result,
			      uint32_t index,
			      launcher_activation_action action,
			      bool with_action, char **out_payload,
			      uint32_t *out_error_code, int timeout_ms)
{
	int64_t deadline = now_ms() + timeout_ms;
	bool sent;

	*out_payload = NULL;
	*out_error_code = 0;
	sent = with_action
		   ? launcher_ipc_client_send_activate_with_action(
			     ph->client, generation, result, index, NULL,
			     action)
		   : launcher_ipc_client_send_activate(ph->client,
						       generation, result,
						       index, NULL);
	if (!sent) {
		return -1;
	}
	while (now_ms() < deadline) {
		struct pollfd pfd;
		int rc;

		launcher_ipc_client_process(ph->client);
		{
			uint64_t gen = 0;
			launcher_result_type ack_type =
				LAUNCHER_RESULT_APPLICATION;
			char *payload = NULL;

			if (launcher_ipc_client_take_ack(ph->client, &gen,
							 &ack_type, &payload)) {
				(void)gen;
				(void)ack_type;
				*out_payload = payload;
				return 1;
			}
		}
		{
			uint64_t gen = 0;
			uint32_t code = 0;
			char *message = NULL;

			if (launcher_ipc_client_take_error(ph->client, &gen,
							   &code, &message)) {
				(void)gen;
				free(message);
				*out_error_code = code;
				return 0;
			}
		}
		pfd.fd = launcher_ipc_client_fd(ph->client);
		pfd.events = POLLIN;
		pfd.revents = 0;
		rc = poll(&pfd, 1, 20);
		(void)rc;
	}
	return -1;
}

/* Send a normal ACTIVATE (no action byte: the legacy wire shape)
 * and wait for ACK (1) or ERROR (0). */
static int activate_wait(phase *ph, uint64_t generation,
			 const launcher_ipc_result *result, uint32_t index,
			 char **out_payload, uint32_t *out_error_code,
			 int timeout_ms)
{
	return activate_wait_impl(ph, generation, result, index,
				  LAUNCHER_ACTIVATION_NORMAL, false,
				  out_payload, out_error_code, timeout_ms);
}

/* Send a SECONDARY (Alt+Space) ACTIVATE and wait for the reply. */
static int activate_wait_secondary(phase *ph, uint64_t generation,
				   const launcher_ipc_result *result,
				   uint32_t index, char **out_payload,
				   uint32_t *out_error_code, int timeout_ms)
{
	return activate_wait_impl(ph, generation, result, index,
				  LAUNCHER_ACTIVATION_SECONDARY, true,
				  out_payload, out_error_code, timeout_ms);
}

static bool phase_start(phase *ph, const char *tmp_root, int phase_no,
			const char *helium_exec_suffix, bool with_helium_entry,
			const char *path_prefix)
{
	char phase_dir[512];
	char applications_dir[2048];
	char script_path[512];
	char content[1024];
	const char *roots[1];
	const char *app_dirs[1];
	launcher_daemon_service_config config;

	memset(ph, 0, sizeof(*ph));
	snprintf(phase_dir, sizeof(phase_dir), "%s/phase%d", tmp_root, phase_no);
	snprintf(applications_dir, sizeof(applications_dir), "%s/apps",
		 phase_dir);
	ph->fx.root = launcher_strdup(tmp_root);
	ph->fx.tree = path_join(tmp_root, "tree");
	ph->fx.apps_dir = launcher_strdup(applications_dir);
	ph->fx.bin_dir = path_join(ph->fx.root, "bin");
	ph->fx.socket_path = path_join(phase_dir, "test.sock");
	ph->fx.db_path = path_join(phase_dir, "index.sqlite");
	ph->fx.app_capture = path_join(phase_dir, "app.capture");
	ph->fx.helium_capture = path_join(phase_dir, "helium.capture");
	ph->fx.xdg_capture = path_join(phase_dir, "xdg.capture");
	ph->fx.helium_bin_capture = path_join(phase_dir, "helium-bin.capture");
	if (ph->fx.root == NULL || ph->fx.tree == NULL ||
	    ph->fx.apps_dir == NULL || ph->fx.bin_dir == NULL ||
	    ph->fx.socket_path == NULL || ph->fx.db_path == NULL ||
	    ph->fx.app_capture == NULL || ph->fx.helium_capture == NULL ||
	    ph->fx.xdg_capture == NULL || ph->fx.helium_bin_capture == NULL) {
		return false;
	}
	if (make_dirs(phase_dir) != true ||
	    make_dirs(applications_dir) != true) {
		return false;
	}
	{
		char nested[4096];

		snprintf(nested, sizeof(nested), "%s/applications",
			 applications_dir);
		if (!make_dirs(nested)) {
			return false;
		}
	}
	/* Capture scripts. */
	snprintf(script_path, sizeof(script_path), "%s/fakeapp.sh", ph->fx.bin_dir);
	if (!make_script(script_path, ph->fx.app_capture)) {
		return false;
	}
	snprintf(content, sizeof(content),
		 "[Desktop Entry]\nType=Application\nName=FakeAppUnique\n"
		 "GenericName=Fake Application\nExec=%s --launched\n",
		 script_path);
	{
		char nested[4096];
		char *desktop;

		snprintf(nested, sizeof(nested), "%s/applications",
			 applications_dir);
		desktop = path_join(nested, "fakeapp.desktop");

		if (desktop == NULL || !write_file(desktop, content)) {
			free(desktop);
			return false;
		}
		free(desktop);
	}
	if (with_helium_entry) {
		char helium_script[512];
		char *desktop;

		snprintf(helium_script, sizeof(helium_script), "%s/helium.sh",
			 ph->fx.bin_dir);
		if (!make_script(helium_script, ph->fx.helium_capture)) {
			return false;
		}
		snprintf(content, sizeof(content),
			 "[Desktop Entry]\nType=Application\nName=Helium "
			 "Browser\nExec=%s %s\n",
			 helium_script,
			 helium_exec_suffix != NULL ? helium_exec_suffix : "");
		{
			char nested[4096];

			snprintf(nested, sizeof(nested), "%s/applications",
				 applications_dir);
			desktop = path_join(nested, "helium.desktop");
		}
		if (desktop == NULL || !write_file(desktop, content)) {
			free(desktop);
			return false;
		}
		free(desktop);
	}
	{
		char script[512];

		snprintf(script, sizeof(script), "%s/xdg-open", ph->fx.bin_dir);
		if (!make_script(script, ph->fx.xdg_capture)) {
			return false;
		}
		snprintf(script, sizeof(script), "%s/helium-browser",
			 ph->fx.bin_dir);
		if (!make_script(script, ph->fx.helium_bin_capture)) {
			return false;
		}
		/* Fake sdcv: records argv, answers every lookup with
		 * one JSON definition. */
		{
			char sdcv_content[1024];

			snprintf(script, sizeof(script), "%s/sdcv",
				 ph->fx.bin_dir);
			snprintf(sdcv_content, sizeof(sdcv_content),
				 "#!/bin/sh\n"
				 "printf '%%s\\n' \"$@\" >> "
				 "\"%s/sdcv.argv\"\n"
				 "printf '%%s' '[{\"dict\":\"FakeDict\","
				 "\"word\":\"serene\",\"definition\":"
				 "\"\\ncalm, peaceful, and "
				 "untroubled.\"}]'\n",
				 ph->fx.bin_dir);
			if (!write_file(script, sdcv_content) ||
			    chmod(script, 0755) != 0) {
				return false;
			}
		}
	}

	/* PATH for spawnp fallbacks (xdg-open, helium-browser). */
	ph->saved_path_env = launcher_strdup(getenv("PATH") != NULL
						     ? getenv("PATH")
						     : "");
	{
		char new_path[1024];

		if (path_prefix != NULL) {
			snprintf(new_path, sizeof(new_path), "%s", path_prefix);
		} else {
			snprintf(new_path, sizeof(new_path), "%s:%s",
				 ph->fx.bin_dir,
				 ph->saved_path_env != NULL
					 ? ph->saved_path_env
					 : "/usr/bin:/bin");
		}
		setenv("PATH", new_path, 1);
	}

	memset(&config, 0, sizeof(config));
	config.db_path = ph->fx.db_path;
	roots[0] = ph->fx.tree;
	config.roots = roots;
	config.root_count = 1;
	app_dirs[0] = ph->fx.apps_dir;
	config.application_dirs = app_dirs;
	config.application_dir_count = 1;
	ph->service = launcher_daemon_service_create(&config);
	if (ph->service == NULL) {
		return false;
	}
	ph->server.service = ph->service;
	ph->server.socket_path = ph->fx.socket_path;
	atomic_store(&ph->server.stop, false);
	ph->server.served_ok = false;
	if (pthread_create(&ph->thread, NULL, server_thread, &ph->server) != 0) {
		return false;
	}
	ph->client = launcher_ipc_client_create(ph->fx.socket_path);
	if (ph->client == NULL) {
		return false;
	}
	if (!launcher_ipc_client_connect_blocking(ph->client, false, 10000)) {
		return false;
	}
	return true;
}

static void fixture_free(phase *ph)
{
	free(ph->fx.root);
	free(ph->fx.tree);
	free(ph->fx.apps_dir);
	free(ph->fx.bin_dir);
	free(ph->fx.socket_path);
	free(ph->fx.db_path);
	free(ph->fx.app_capture);
	free(ph->fx.helium_capture);
	free(ph->fx.xdg_capture);
	free(ph->fx.helium_bin_capture);
	memset(&ph->fx, 0, sizeof(ph->fx));
}

/* Raw-socket reconnect regression: a fresh connection's first
 * frame must be HELLO_ACK (never the previous session's RESULTS),
 * and a subsequent QUERY on generation 1 must answer normally. */
static bool body_contains(const unsigned char *body, size_t len,
			  const char *needle)
{
	size_t needle_len = strlen(needle);
	size_t i;

	if (needle_len == 0 || len < needle_len) {
		return false;
	}
	for (i = 0; i + needle_len <= len; i++) {
		if (memcmp(body + i, needle, needle_len) == 0) {
			return true;
		}
	}
	return false;
}

static bool raw_read_frame(int fd, launcher_ipc_receiver *receiver,
			   uint8_t *out_type, uint64_t *out_generation,
			   unsigned char **out_body, size_t *out_len,
			   int timeout_ms)
{
	int64_t deadline = now_ms() + timeout_ms;
	unsigned char chunk[8192];

	for (;;) {
		uint8_t type = 0;
		uint64_t generation = 0;
		const unsigned char *body = NULL;
		size_t body_len = 0;
		int next = launcher_ipc_receiver_next(receiver, &type,
						      &generation, &body,
						      &body_len);
		struct pollfd pfd;
		ssize_t got;
		int rc;

		if (next < 0) {
			return false;
		}
		if (next == 1) {
			*out_type = type;
			*out_generation = generation;
			*out_len = body_len;
			*out_body = NULL;
			if (body_len > 0) {
				*out_body = malloc(body_len);
				if (*out_body == NULL) {
					return false;
				}
				memcpy(*out_body, body, body_len);
			}
			return true;
		}
		if (now_ms() >= deadline) {
			return false;
		}
		pfd.fd = fd;
		pfd.events = POLLIN;
		pfd.revents = 0;
		rc = poll(&pfd, 1, 100);
		if (rc <= 0) {
			continue;
		}
		got = recv(fd, chunk, sizeof(chunk), 0);
		if (got <= 0) {
			return false;
		}
		if (!launcher_ipc_receiver_feed(receiver, chunk, (size_t)got)) {
			return false;
		}
	}
}

static void test_raw_reconnect(const char *socket_path)
{
	struct sockaddr_un address;
	int fd;
	launcher_ipc_writer writer;
	launcher_ipc_writer body;
	launcher_ipc_receiver *receiver;
	unsigned char *frame_body = NULL;
	size_t frame_len = 0;
	uint8_t type = 0;
	uint64_t generation = 0;

	fd = socket(AF_UNIX, SOCK_STREAM, 0);
	CHECK(fd >= 0);
	if (fd < 0) {
		return;
	}
	memset(&address, 0, sizeof(address));
	address.sun_family = AF_UNIX;
	snprintf(address.sun_path, sizeof(address.sun_path), "%s", socket_path);
	CHECK(connect(fd, (struct sockaddr *)&address, sizeof(address)) == 0);

	receiver = launcher_ipc_receiver_create();
	CHECK(receiver != NULL);

	/* HELLO -> first frame back must be HELLO_ACK. */
	launcher_ipc_writer_init(&body);
	CHECK(launcher_ipc_writer_put_u32be(&body,
					    LAUNCHER_IPC_DEFAULT_MAX_RESULTS));
	launcher_ipc_writer_init(&writer);
	CHECK(launcher_ipc_build_frame(&writer, (uint8_t)LAUNCHER_IPC_HELLO,
				       0, body.data, body.len));
	launcher_ipc_writer_reset(&body);
	CHECK(launcher_ipc_send_all(fd, writer.data, writer.len));
	launcher_ipc_writer_reset(&writer);
	CHECK(raw_read_frame(fd, receiver, &type, &generation, &frame_body,
			     &frame_len, 5000));
	CHECK(type == (uint8_t)LAUNCHER_IPC_HELLO_ACK);
	free(frame_body);
	frame_body = NULL;

	/* QUERY on generation 1 -> RESULTS for generation 1. */
	launcher_ipc_writer_init(&body);
	CHECK(launcher_ipc_writer_put_string(&body, "notes-hello",
					     strlen("notes-hello")));
	launcher_ipc_writer_init(&writer);
	CHECK(launcher_ipc_build_frame(&writer, (uint8_t)LAUNCHER_IPC_QUERY,
				       1, body.data, body.len));
	launcher_ipc_writer_reset(&body);
	CHECK(launcher_ipc_send_all(fd, writer.data, writer.len));
	launcher_ipc_writer_reset(&writer);
	/* Catalogue-state STATUS pushes may arrive first; skip
	 * them (real clients dispatch by type) until RESULTS. */
	do {
		CHECK(raw_read_frame(fd, receiver, &type, &generation,
				     &frame_body, &frame_len, 8000));
		if (type == (uint8_t)LAUNCHER_IPC_RESULTS) {
			break;
		}
		CHECK(type == (uint8_t)LAUNCHER_IPC_STATUS);
		free(frame_body);
		frame_body = NULL;
	} while (true);
	CHECK(type == (uint8_t)LAUNCHER_IPC_RESULTS);
	CHECK(generation == 1);
	CHECK(body_contains(frame_body, frame_len, "notes-hello"));
	free(frame_body);
	launcher_ipc_receiver_destroy(receiver);
	close(fd);
}

/* Raw-socket malformed frame: bad version must get ERROR+EOF. */
static void test_raw_bad_version(const char *socket_path)
{
	struct sockaddr_un address;
	int fd;
	unsigned char frame[16] = {0};
	unsigned char reply[256];
	struct pollfd pfd;
	ssize_t got = -1;
	uint32_t payload = LAUNCHER_IPC_FIXED_HEADER;
	int rc;

	fd = socket(AF_UNIX, SOCK_STREAM, 0);
	CHECK(fd >= 0);
	if (fd < 0) {
		return;
	}
	memset(&address, 0, sizeof(address));
	address.sun_family = AF_UNIX;
	snprintf(address.sun_path, sizeof(address.sun_path), "%s", socket_path);
	CHECK(connect(fd, (struct sockaddr *)&address, sizeof(address)) == 0);
	frame[0] = (unsigned char)(payload >> 24);
	frame[3] = (unsigned char)payload;
	frame[4] = (unsigned char)LAUNCHER_IPC_HELLO;
	frame[5] = 99;
	CHECK(send(fd, frame, sizeof(frame), 0) == (ssize_t)sizeof(frame));
	pfd.fd = fd;
	pfd.events = POLLIN;
	pfd.revents = 0;
	rc = poll(&pfd, 1, 3000);
	if (rc > 0) {
		got = recv(fd, reply, sizeof(reply), 0);
	}
	CHECK(got > 12);
	if (got > 12) {
		/* payload type byte at offset 4 must be ERROR */
		CHECK(reply[4] == (unsigned char)LAUNCHER_IPC_ERROR);
	}
	close(fd);
}

/* Progressive warm startup: a second service on a populated DB
 * must answer queries while its catalogue is still paging in,
 * session resets must gate delivery mid-load, and destroy must
 * be prompt during initialization. */
static bool writer_contains(const launcher_ipc_writer *writer,
			    const char *needle)
{
	size_t needle_len = strlen(needle);
	size_t i;

	if (writer->data == NULL || writer->len < needle_len) {
		return false;
	}
	for (i = 0; i + needle_len <= writer->len; i++) {
		if (memcmp(writer->data + i, needle, needle_len) == 0) {
			return true;
		}
	}
	return false;
}

static bool poll_until_found(launcher_daemon_service *service,
			     const char *needle, int timeout_ms)
{
	int64_t deadline = now_ms() + timeout_ms;

	while (now_ms() < deadline) {
		launcher_ipc_writer body;
		uint64_t generation = 0;
		int rc;
		bool found;

		launcher_ipc_writer_init(&body);
		rc = launcher_daemon_service_poll_results(service, &body,
							  &generation);
		found = rc == 1 && writer_contains(&body, needle);
		launcher_ipc_writer_reset(&body);
		if (found) {
			return true;
		}
		{
			struct timespec ts = {0, 5 * 1000 * 1000};

			nanosleep(&ts, NULL);
		}
	}
	return false;
}

static bool wait_candidate_count(launcher_daemon_service *service,
				 size_t want, int timeout_ms)
{
	int64_t deadline = now_ms() + timeout_ms;

	while (now_ms() < deadline) {
		launcher_ipc_writer body;
		uint64_t generation = 0;

		/* Polling results is what applies prepared catalogue
		 * deltas on this thread (no serve loop in the test). */
		launcher_ipc_writer_init(&body);
		(void)launcher_daemon_service_poll_results(service, &body,
							   &generation);
		launcher_ipc_writer_reset(&body);
		if (launcher_daemon_service_candidate_count(service) >=
		    want) {
			return true;
		}
		{
			struct timespec ts = {0, 5 * 1000 * 1000};

			nanosleep(&ts, NULL);
		}
	}
	return false;
}

static void test_progressive_startup(void)
{
	char root_template[] = "/tmp/opencode/launcher-prog-XXXXXX";
	char *root = mkdtemp(root_template);
	char *tree;
	char *apps;
	char *db_path;
	const char *roots[1];
	const char *app_dirs[1];
	launcher_daemon_service_config config;
	launcher_daemon_service *service;
	int dir_i;
	int file_i;

	CHECK(root != NULL);
	if (root == NULL) {
		return;
	}
	root = launcher_strdup(root_template);
	CHECK(root != NULL);
	tree = path_join(root, "tree");
	apps = path_join(root, "apps");
	db_path = path_join(root, "index.sqlite");
	CHECK(tree != NULL && apps != NULL && db_path != NULL);
	CHECK(make_dirs(tree));
	CHECK(make_dirs(apps));
	{
		char *applications = path_join(apps, "applications");

		CHECK(applications != NULL && make_dirs(applications));
		free(applications);
	}
	for (dir_i = 0; dir_i < 30; dir_i++) {
		char dir_name[32];
		char *dir_path;

		snprintf(dir_name, sizeof(dir_name), "dir%02d", dir_i);
		dir_path = path_join(tree, dir_name);
		CHECK(dir_path != NULL && make_dirs(dir_path));
		for (file_i = 0; file_i < 200; file_i++) {
			char file_name[32];
			char *file_path;

			snprintf(file_name, sizeof(file_name),
				 "file-%04d.txt", dir_i * 200 + file_i);
			file_path = path_join(dir_path, file_name);
			CHECK(file_path != NULL &&
			      write_file(file_path, "x\n"));
			free(file_path);
		}
		free(dir_path);
	}
	memset(&config, 0, sizeof(config));
	config.db_path = db_path;
	roots[0] = tree;
	config.roots = roots;
	config.root_count = 1;
	app_dirs[0] = apps;
	config.application_dirs = app_dirs;
	config.application_dir_count = 1;

	/* First (fresh) service: catalogue fills via scan+delta. */
	service = launcher_daemon_service_create(&config);
	CHECK(service != NULL);
	if (service == NULL) {
		remove_tree(root);
		free(tree);
		free(apps);
		free(db_path);
		free(root);
		return;
	}
	CHECK(wait_candidate_count(service, 6000, 30000));
	launcher_daemon_service_begin_session(service);
	CHECK(launcher_daemon_service_query(service, 1, "file-5999"));
	CHECK(poll_until_found(service, "file-5999", 10000));
	launcher_daemon_service_destroy(service);
	service = NULL;

	/* Warm service: queryable while paging is still in flight,
	 * session reset gates delivery, then full count arrives. */
	service = launcher_daemon_service_create(&config);
	CHECK(service != NULL);
	if (service != NULL) {
		launcher_ipc_writer body;
		uint64_t generation = 0;

		launcher_daemon_service_begin_session(service);
		CHECK(launcher_daemon_service_query(service, 1,
						    "file-5999"));
		launcher_daemon_service_end_session(service);
		launcher_ipc_writer_init(&body);
		CHECK(launcher_daemon_service_poll_results(service, &body,
							   &generation) == 0);
		launcher_ipc_writer_reset(&body);
		CHECK(!launcher_daemon_service_query(service, 2,
						     "file-0001"));
		launcher_daemon_service_begin_session(service);
		CHECK(launcher_daemon_service_query(service, 2,
						    "file-5999"));
		CHECK(poll_until_found(service, "file-5999", 20000));
		CHECK(wait_candidate_count(service, 6000, 20000));
		{
			/* Completeness derivation: valid states while
			 * paging, READY once paging + pending deltas
			 * have drained. */
			launcher_ipc_status st;
			int64_t deadline = now_ms() + 20000;
			bool ready = false;

			while (now_ms() < deadline && !ready) {
				launcher_ipc_writer pbody;

				launcher_daemon_service_status(service, &st);
				CHECK(st.catalogue_state <=
				      (uint32_t)LAUNCHER_CATALOGUE_FAILED);
				CHECK(st.catalogue_state !=
				      (uint32_t)LAUNCHER_CATALOGUE_FAILED);
				if (st.catalogue_state ==
				    (uint32_t)LAUNCHER_CATALOGUE_READY) {
					ready = true;
					break;
				}
				launcher_ipc_writer_init(&pbody);
				(void)launcher_daemon_service_poll_results(
					service, &pbody, &generation);
				launcher_ipc_writer_reset(&pbody);
				{
					struct timespec ts = {0, 10 * 1000 * 1000};

					nanosleep(&ts, NULL);
				}
			}
			CHECK(ready);
		}
		launcher_daemon_service_destroy(service);
		service = NULL;
	}

	/* Destroy during initialization is prompt. */
	{
		int64_t started = now_ms();
		launcher_daemon_service *late =
			launcher_daemon_service_create(&config);

		CHECK(late != NULL);
		if (late != NULL) {
			launcher_daemon_service_destroy(late);
			CHECK(now_ms() - started < 15000);
		}
	}

	remove_tree(root);
	free(tree);
	free(apps);
	free(db_path);
	free(root);
}

int main(void)
{
	char tmp_template[] = "/tmp/opencode/launcher-ipc-XXXXXX";
	char *tmp_root;
	char *tree_file;
	char *tree_sub;
	phase ph;
	launcher_ipc_result *results = NULL;
	size_t count = 0;
	uint64_t gen = 0;
	int index;
	char *payload = NULL;
	uint32_t error_code = 0;
	int arc;
	struct stat st;

	tmp_root = mkdtemp(tmp_template);
	CHECK(tmp_root != NULL);
	if (tmp_root == NULL) {
		return 1;
	}
	tree_file = path_join(tmp_root, "tree");
	tree_sub = path_join(tmp_root, "tree/sub");
	CHECK(tree_file != NULL && tree_sub != NULL);
	CHECK(make_dirs(tree_file));
	CHECK(make_dirs(tree_sub));
	{
		char *file = path_join(tree_sub, "notes-hello.txt");
		char *binn = path_join(tmp_root, "bin");

		CHECK(file != NULL && binn != NULL);
		CHECK(write_file(file, "hello ipc\n"));
		free(file);
		CHECK(make_dirs(binn));
		free(binn);
	}
	/* bin dir is created once here because phase_start expects it
	 * to exist for scripts; scripts themselves are per-phase. */

	test_frame_codec();

	/* ---- Phase 1: full integration ---- */
	CHECK(phase_start(&ph, tmp_root, 1, "%U", true, NULL));
	if (ph.service == NULL || ph.client == NULL) {
		fprintf(stderr, "phase1 startup failed\n");
		phase_stop(&ph);
		fixture_free(&ph);
		remove_tree(tmp_root);
		free(tree_file);
		free(tree_sub);
		return failures > 0 ? 1 : 1;
	}
	/* Socket permissions: user-only. */
	CHECK(stat(ph.fx.socket_path, &st) == 0);
	CHECK((st.st_mode & 0777) == 0700);

	/* Application search + activation (fake capture script). */
	index = query_until(&ph, "FakeApp", LAUNCHER_RESULT_APPLICATION,
			    "FakeAppUnique", &results, &count, &gen, 15000);
	CHECK(index >= 0);
	if (index >= 0) {
		arc = activate_wait(&ph, gen, &results[index], (uint32_t)index,
				    &payload, &error_code, 5000);
		CHECK(arc == 1);
		free(payload);
		payload = NULL;
		CHECK(wait_file_contains(ph.fx.app_capture, "--launched", 3000));
	}
	launcher_ipc_results_free(results, count);
	results = NULL;
	count = 0;

	/* File search + activation via fake xdg-open on PATH. */
	index = query_until(&ph, "notes-hello", LAUNCHER_RESULT_FILE,
			    "notes-hello.txt", &results, &count, &gen, 15000);
	CHECK(index >= 0);
	if (index >= 0) {
		CHECK(strstr(results[index].text, "notes-hello.txt") != NULL);
		CHECK(strstr(results[index].subtitle, "tree/sub") != NULL);
		arc = activate_wait(&ph, gen, &results[index], (uint32_t)index,
				    &payload, &error_code, 5000);
		CHECK(arc == 1);
		free(payload);
		payload = NULL;
		CHECK(wait_file_contains(ph.fx.xdg_capture, "notes-hello.txt",
					 3000));
	}
	launcher_ipc_results_free(results, count);
	results = NULL;
	count = 0;

	/* Incremental visibility: create/rename/delete become
	 * searchable on the SAME submitted generation (the daemon
	 * re-runs the current query after applying a catalogue
	 * delta), with no new QUERY from the client. */
	{
		char *created = path_join(ph.fx.tree, "sub/brandnew-xyz.txt");
		char *renamed = path_join(ph.fx.tree, "sub/renamed-xyz.txt");
		uint64_t inc_gen = 0;

		CHECK(created != NULL && renamed != NULL);
		CHECK(query_wait(&ph, "brandnew-xyz", &results, &count,
				 &inc_gen, 5000));
		CHECK(find_result(results, count, LAUNCHER_RESULT_FILE,
				  "brandnew-xyz") < 0);
		launcher_ipc_results_free(results, count);
		results = NULL;
		count = 0;

		CHECK(write_file(created, "brand new\n"));
		CHECK(pump_until_present(&ph, inc_gen, LAUNCHER_RESULT_FILE,
					 "brandnew-xyz", true, 8000));

		CHECK(rename(created, renamed) == 0);
		/* The old query no longer matches the moved file... */
		CHECK(pump_until_present(&ph, inc_gen, LAUNCHER_RESULT_FILE,
					 "brandnew-xyz", false, 8000));
		/* ...but the new name is searchable. */
		index = query_until(&ph, "renamed-xyz", LAUNCHER_RESULT_FILE,
				    "renamed-xyz", &results, &count,
				    &inc_gen, 8000);
		CHECK(index >= 0);
		launcher_ipc_results_free(results, count);
		results = NULL;
		count = 0;

		CHECK(unlink(renamed) == 0);
		CHECK(pump_until_present(&ph, inc_gen, LAUNCHER_RESULT_FILE,
					 "renamed-xyz", false, 8000));
		free(created);
		free(renamed);
	}

	/* Calculator: ACK payload is the exact formatted value. */
	index = query_until(&ph, "2+2", LAUNCHER_RESULT_CALCULATOR, "4",
			    &results, &count, &gen, 5000);
	CHECK(index >= 0);
	if (index >= 0) {
		CHECK(strcmp(results[index].title, "4") == 0);
		arc = activate_wait(&ph, gen, &results[index], (uint32_t)index,
				    &payload, &error_code, 5000);
		CHECK(arc == 1);
		CHECK(payload != NULL && strcmp(payload, "4") == 0);
		free(payload);
		payload = NULL;
	}
	launcher_ipc_results_free(results, count);
	results = NULL;
	count = 0;

	/* Alternate (Alt+Space) activation. Fake niri and the fake
	 * app both append to one order log so sequencing is
	 * observable. The daemon's app flow is spawn-then-move:
	 * snapshot windows, spawn, poll windows for the new
	 * window, focus-window it, move it to the workspace
	 * below, then explicitly focus the window's workspace by
	 * index (verified/corrected for a few polls). The fake
	 * niri answers `msg -j windows` with the fake app's pid
	 * (written by the app script to a pidfile) once the app
	 * has run, [] before; state files flip the window's
	 * workspace_id 1 -> 8 on the move (focus stays on
	 * workspace 1 — move does not switch it in this fake)
	 * and focus 1 -> 2 on the explicit focus-workspace. */
	{
		char *order_log = path_join(ph.fx.bin_dir, "order.log");
		char *niri_script = path_join(ph.fx.bin_dir, "niri");
		char *app_script = path_join(ph.fx.bin_dir, "fakeapp.sh");
		char *pidfile = path_join(ph.fx.bin_dir, "fakeapp.pid");
		char *movedfile = path_join(ph.fx.bin_dir, "fakeapp.moved");
		char *focfile = path_join(ph.fx.bin_dir, "fakeapp.foc2");
		char content[3072];
		struct timespec settle = {0, 250 * 1000 * 1000};

		CHECK(order_log != NULL && niri_script != NULL &&
		      app_script != NULL && pidfile != NULL &&
		      movedfile != NULL && focfile != NULL);
		(void)unlink(order_log);
		(void)unlink(pidfile);
		(void)unlink(movedfile);
		(void)unlink(focfile);
		snprintf(content, sizeof(content),
			 "#!/bin/sh\n"
			 "printf 'niri %%s\\n' \"$*\" >> \"%s\"\n"
			 "case \"$*\" in\n"
			 "*\"move-window-to-workspace-down\"*)\n"
			 "  touch \"%s\" ;;\n"
			 "*\"focus-workspace 2\"*)\n"
			 "  touch \"%s\" ;;\n"
			 "*\"msg -j windows\"*)\n"
			 "  wsid=1; [ -f \"%s\" ] && wsid=8\n"
			 "  if [ -f \"%s\" ]; then\n"
			 "    printf '[{\"id\":7,\"title\":"
			 "\"FakeAppUnique\",\"app_id\":\"fakeapp\","
			 "\"pid\":%%s,\"workspace_id\":%%s,"
			 "\"is_focused\":true}]' \"$(cat \"%s\")\" \"$wsid\"\n"
			 "  else\n"
			 "    printf '[]'\n"
			 "  fi ;;\n"
			 "*\"msg -j workspaces\"*)\n"
			 "  foc=1; [ -f \"%s\" ] && foc=2\n"
			 "  printf '[{\"id\":1,\"idx\":1,\"name\":null,"
			 "\"output\":\"Fake\",\"is_focused\":%%s},"
			 "{\"id\":8,\"idx\":2,\"name\":null,"
			 "\"output\":\"Fake\",\"is_focused\":%%s}]' "
			 "\"$([ \"$foc\" = 1 ] && echo true || echo false)\" "
			 "\"$([ \"$foc\" = 2 ] && echo true || echo false)\" ;;\n"
			 "esac\n",
			 order_log, movedfile, focfile, movedfile, pidfile,
			 pidfile, focfile);
		CHECK(write_file(niri_script, content) &&
		      chmod(niri_script, 0755) == 0);
		snprintf(content, sizeof(content),
			 "#!/bin/sh\nprintf '%%s' \"$$\" > \"%s\"\n"
			 "printf 'app %%s\\n' \"$*\" >> \"%s\"\n"
			 "printf '%%s\\n' \"$@\" > \"%s\"\n",
			 pidfile, order_log, ph.fx.app_capture);
		CHECK(write_file(app_script, content) &&
		      chmod(app_script, 0755) == 0);

		/* App: spawned, then its window is moved to the
		 * workspace below and that workspace focused. */
		index = query_until(&ph, "FakeApp",
				    LAUNCHER_RESULT_APPLICATION,
				    "FakeAppUnique", &results, &count, &gen,
				    15000);
		CHECK(index >= 0);
		if (index >= 0) {
			int64_t secondary_started = now_ms();

			arc = activate_wait_secondary(
				&ph, gen, &results[index],
				(uint32_t)index, &payload, &error_code,
				5000);
			CHECK(arc == 1);
			/* No stability wait on the fast path: the
			 * fake app maps instantly, so placement
			 * (spawn, move, verify) should finish well
			 * under the old 1.5 s stability window.
			 * Generous bound; only guards against the
			 * wait creeping back. */
			CHECK(now_ms() - secondary_started < 1500);
			CHECK(payload != NULL &&
			      strcmp(payload, "fakeapp.desktop") == 0);
			free(payload);
			payload = NULL;
			/* The daemon ends by explicitly focusing
			 * the window's workspace by index (2 in
			 * the fake), never a blind focus-down:
			 * move-window-to-workspace-down already
			 * switches the focused workspace in niri,
			 * so a trailing focus-down overshoots. */
			CHECK(wait_file_contains(order_log,
						 "focus-workspace 2", 3000));
			/* The app script appends asynchronously
			 * after spawn; wait for its line before
			 * comparing order (and before the unlink
			 * in the failure case below). */
			CHECK(wait_file_contains(order_log, "app ",
						 3000));
			CHECK(file_before(order_log, "niri", "app"));
			/* Placement happens only after the window
			 * exists: app spawn, then focus-window,
			 * then the move below. */
			CHECK(wait_file_contains(
				order_log, "move-window-to-workspace-down",
				3000));
			CHECK(file_before(order_log, "app ",
					  "move-window-to-workspace-down"));
			CHECK(file_before(order_log, "focus-window --id 7",
					  "move-window-to-workspace-down"));
			CHECK(file_before(order_log,
					  "move-window-to-workspace-down",
					  "focus-workspace 2"));
		}
		launcher_ipc_results_free(results, count);
		results = NULL;
		count = 0;

		/* App with a failing niri: ERR_LAUNCH, and the app
		 * is never spawned (the window snapshot is taken
		 * before spawning). */
		(void)unlink(order_log);
		(void)unlink(pidfile);
		(void)unlink(movedfile);
		(void)unlink(focfile);
		snprintf(content, sizeof(content),
			 "#!/bin/sh\nprintf 'niri %%s\\n' \"$*\" >> "
			 "\"%s\"\necho 'Error: fake niri failure' >&2\n"
			 "exit 1\n",
			 order_log);
		CHECK(write_file(niri_script, content) &&
		      chmod(niri_script, 0755) == 0);
		index = query_until(&ph, "FakeApp",
				    LAUNCHER_RESULT_APPLICATION,
				    "FakeAppUnique", &results, &count, &gen,
				    15000);
		CHECK(index >= 0);
		if (index >= 0) {
			arc = activate_wait_secondary(
				&ph, gen, &results[index],
				(uint32_t)index, &payload, &error_code,
				5000);
			CHECK(arc == 0);
			CHECK(error_code == LAUNCHER_IPC_ERR_LAUNCH);
			free(payload);
			payload = NULL;
			nanosleep(&settle, NULL);
			CHECK(!file_contains(order_log, "app "));
		}
		launcher_ipc_results_free(results, count);
		results = NULL;
		count = 0;
		free(order_log);
		free(niri_script);
		free(app_script);
		free(pidfile);
		free(movedfile);
		free(focfile);
		/* Leave the shared fakeapp fixture as phase_start
		 * made it for any later use in this phase. */
		{
			char script_path[512];

			snprintf(script_path, sizeof(script_path),
				 "%s/fakeapp.sh", ph.fx.bin_dir);
			CHECK(make_script(script_path, ph.fx.app_capture));
		}
	}

	/* Alternate activation on a file opens its containing
	 * folder (fake xdg-open receives the parent, and the ACK
	 * payload is the parent). */
	index = query_until(&ph, "notes-hello", LAUNCHER_RESULT_FILE,
			    "notes-hello.txt", &results, &count, &gen,
			    15000);
	CHECK(index >= 0);
	if (index >= 0) {
		char *expected_parent =
			launcher_strdup(results[index].text);
		char *slash = expected_parent != NULL
				      ? strrchr(expected_parent, '/')
				      : NULL;

		CHECK(expected_parent != NULL && slash != NULL);
		if (slash != NULL) {
			*slash = '\0';
		}
		arc = activate_wait_secondary(&ph, gen, &results[index],
					      (uint32_t)index, &payload,
					      &error_code, 5000);
		CHECK(arc == 1);
		CHECK(payload != NULL && expected_parent != NULL &&
		      strcmp(payload, expected_parent) == 0);
		free(payload);
		payload = NULL;
		/* Wait for "parent\n" specifically: the previous
		 * capture (the full file path from the normal-
		 * activation check) already contains the parent
		 * as a substring, so a bare parent needle would
		 * pass on stale content before the fake xdg-open
		 * overwrites it. */
		{
			char parent_line[2048];

			snprintf(parent_line, sizeof(parent_line), "%s\n",
				 expected_parent != NULL ? expected_parent
							 : "");
			CHECK(wait_file_contains(ph.fx.xdg_capture,
						 parent_line, 3000));
		}
		CHECK(!file_contains(ph.fx.xdg_capture, "notes-hello.txt"));
		free(expected_parent);
	}
	launcher_ipc_results_free(results, count);
	results = NULL;
	count = 0;

	/* Alternate activation on a directory opens the folder
	 * containing it. */
	index = query_until(&ph, "sub", LAUNCHER_RESULT_DIRECTORY, "sub",
			    &results, &count, &gen, 15000);
	CHECK(index >= 0);
	if (index >= 0) {
		CHECK(strstr(results[index].text, "tree/sub") != NULL);
		arc = activate_wait_secondary(&ph, gen, &results[index],
					      (uint32_t)index, &payload,
					      &error_code, 5000);
		CHECK(arc == 1);
		CHECK(payload != NULL &&
		      strcmp(payload, ph.fx.tree) == 0);
		free(payload);
		payload = NULL;
		/* "tree\n" (not bare "tree"): the previous capture
		 * holds "tree/sub", which contains "tree" already. */
		{
			char tree_line[2048];

			snprintf(tree_line, sizeof(tree_line), "%s\n",
				 ph.fx.tree);
			CHECK(wait_file_contains(ph.fx.xdg_capture, tree_line,
						 3000));
		}
	}
	launcher_ipc_results_free(results, count);
	results = NULL;
	count = 0;

	/* Alternate activation on a calculator result is rejected
	 * (protocol error) and the same result still activates
	 * normally afterwards on the same session. */
	index = query_until(&ph, "2+2", LAUNCHER_RESULT_CALCULATOR, "4",
			    &results, &count, &gen, 5000);
	CHECK(index >= 0);
	if (index >= 0) {
		arc = activate_wait_secondary(&ph, gen, &results[index],
					      (uint32_t)index, &payload,
					      &error_code, 5000);
		CHECK(arc == 0);
		CHECK(error_code == LAUNCHER_IPC_ERR_PROTOCOL);
		free(payload);
		payload = NULL;
		arc = activate_wait(&ph, gen, &results[index],
				    (uint32_t)index, &payload, &error_code,
				    5000);
		CHECK(arc == 1);
		CHECK(payload != NULL && strcmp(payload, "4") == 0);
		free(payload);
		payload = NULL;
	}
	launcher_ipc_results_free(results, count);
	results = NULL;
	count = 0;

	/* Rapid generation switching: stale activation rejected. */
	{
		uint64_t stale_gen = 0;
		launcher_ipc_result *stale_results = NULL;
		size_t stale_count = 0;
		int stale_index = query_until(&ph, "FakeApp",
					      LAUNCHER_RESULT_APPLICATION,
					      "FakeAppUnique", &stale_results,
					      &stale_count, &stale_gen, 5000);

		CHECK(stale_index >= 0);
		index = query_until(&ph, "2+2", LAUNCHER_RESULT_CALCULATOR, "4",
				    &results, &count, &gen, 5000);
		CHECK(index >= 0);
		if (stale_index >= 0) {
			arc = activate_wait(&ph, stale_gen,
					    &stale_results[stale_index],
					    (uint32_t)stale_index, &payload,
					    &error_code, 5000);
			CHECK(arc == 0);
			CHECK(error_code == LAUNCHER_IPC_ERR_STALE);
			free(payload);
			payload = NULL;
		}
		launcher_ipc_results_free(stale_results, stale_count);
		launcher_ipc_results_free(results, count);
		results = NULL;
		count = 0;
	}

	/* PING/STATUS. */
	{
		launcher_ipc_status status;
		int64_t deadline = now_ms() + 5000;
		bool got_status = false;

		CHECK(launcher_ipc_client_send_ping(ph.client));
		while (now_ms() < deadline && !got_status) {
			launcher_ipc_client_process(ph.client);
			got_status = launcher_ipc_client_status(ph.client,
								&status);
			if (!got_status) {
				struct pollfd pfd;
				int rc;

				pfd.fd = launcher_ipc_client_fd(ph.client);
				pfd.events = POLLIN;
				pfd.revents = 0;
				rc = poll(&pfd, 1, 20);
				(void)rc;
			}
		}
		CHECK(got_status);
		if (got_status) {
			CHECK(status.candidate_count > 0);
			CHECK(status.catalogue_state <=
			      (uint32_t)LAUNCHER_CATALOGUE_FAILED);
			fprintf(stderr,
				"test_ipc: status entries=%llu candidates=%u "
				"state=%u catalogue=%u\n",
				(unsigned long long)status.indexed_entries,
				status.candidate_count, status.index_state,
				status.catalogue_state);
		}
	}

	/* Catalogue completeness: eventually READY via STATUS, and
	 * a subsequent RESULTS carries READY completeness. */
	{
		launcher_ipc_status status;
		int64_t deadline = now_ms() + 15000;
		bool ready = false;

		while (now_ms() < deadline && !ready) {
			struct pollfd pfd;
			int rc;

			(void)launcher_ipc_client_send_ping(ph.client);
			launcher_ipc_client_process(ph.client);
			if (launcher_ipc_client_status(ph.client, &status) &&
			    status.catalogue_state ==
				    (uint32_t)LAUNCHER_CATALOGUE_READY) {
				ready = true;
				break;
			}
			pfd.fd = launcher_ipc_client_fd(ph.client);
			pfd.events = POLLIN;
			pfd.revents = 0;
			rc = poll(&pfd, 1, 50);
			(void)rc;
		}
		CHECK(ready);
		CHECK(query_wait(&ph, "notes-hello", &results, &count, &gen,
				 5000));
		if (results != NULL) {
			uint32_t state = 0;
			uint64_t revision = 0;
			uint32_t candidates = 0;

			CHECK(launcher_ipc_client_results_completeness(
				ph.client, &state, &revision, &candidates));
			CHECK(state ==
			      (uint32_t)LAUNCHER_CATALOGUE_READY);
			CHECK(candidates > 0);
			launcher_ipc_results_free(results, count);
			results = NULL;
			count = 0;
		}
	}

	/* Google via the default browser (fake xdg-open on PATH). */
	index = query_until(&ph, "?hello world", LAUNCHER_RESULT_WEB,
			    "Search Google for", &results, &count, &gen, 5000);
	CHECK(index >= 0);
	if (index >= 0) {
		arc = activate_wait(&ph, gen, &results[index], (uint32_t)index,
				    &payload, &error_code, 5000);
		CHECK(arc == 1);
		CHECK(payload != NULL &&
		      strcmp(payload,
			     "https://www.google.com/search?q=hello%20world") ==
			      0);
		free(payload);
		payload = NULL;
		CHECK(wait_file_contains(
			ph.fx.xdg_capture,
			"https://www.google.com/search?q=hello%20world", 3000));
	}
	launcher_ipc_results_free(results, count);
	results = NULL;
	count = 0;

	/* Inline dictionary via fake sdcv on PATH: the row is
	 * forced first and activation ACKs the definition. */
	index = query_until(&ph, "dict serene", LAUNCHER_RESULT_DICTIONARY,
			    "serene", &results, &count, &gen, 5000);
	CHECK(index == 0);
	if (index >= 0) {
		CHECK(strstr(results[index].subtitle,
			     "calm, peaceful") != NULL);
		arc = activate_wait(&ph, gen, &results[index],
				    (uint32_t)index, &payload, &error_code,
				    5000);
		CHECK(arc == 1);
		CHECK(payload != NULL &&
		      strcmp(payload, "calm, peaceful, and untroubled.") ==
			      0);
		free(payload);
		payload = NULL;
	}
	launcher_ipc_results_free(results, count);
	results = NULL;
	count = 0;

	/* Malformed frame on the wire is rejected, daemon survives. */
	launcher_ipc_client_destroy(ph.client);
	ph.client = NULL;
	test_raw_reconnect(ph.fx.socket_path);
	test_raw_bad_version(ph.fx.socket_path);
	/* Daemon accepts a fresh client afterwards. */
	ph.client = launcher_ipc_client_create(ph.fx.socket_path);
	CHECK(ph.client != NULL &&
	      launcher_ipc_client_connect_blocking(ph.client, false, 5000));

	phase_stop(&ph);
	fixture_free(&ph);

	/* ---- Phase 2: web activation (desktop entry present but unused) ---- */
	CHECK(phase_start(&ph, tmp_root, 2, "", true, NULL));
	if (ph.service != NULL && ph.client != NULL) {
		index = query_until(&ph, "?appended url", LAUNCHER_RESULT_WEB,
				    "Search Google for", &results, &count,
				    &gen, 8000);
		CHECK(index >= 0);
		if (index >= 0) {
			arc = activate_wait(&ph, gen, &results[index],
					    (uint32_t)index, &payload,
					    &error_code, 5000);
			CHECK(arc == 1);
			free(payload);
			payload = NULL;
			CHECK(wait_file_contains(
				ph.fx.xdg_capture,
				"https://www.google.com/search?q=appended%20url",
				3000));
		}
		launcher_ipc_results_free(results, count);
		results = NULL;
		count = 0;
	}
	phase_stop(&ph);
	fixture_free(&ph);

	/* ---- Phase 3: no desktop entry, xdg-open on PATH ---- */
	CHECK(phase_start(&ph, tmp_root, 3, NULL, false, NULL));
	if (ph.service != NULL && ph.client != NULL) {
		index = query_until(&ph, "?fallbackcheck",
				    LAUNCHER_RESULT_WEB, "Search Google for",
				    &results, &count, &gen, 8000);
		CHECK(index >= 0);
		if (index >= 0) {
			arc = activate_wait(&ph, gen, &results[index],
					    (uint32_t)index, &payload,
					    &error_code, 5000);
			CHECK(arc == 1);
			free(payload);
			payload = NULL;
			CHECK(wait_file_contains(
				ph.fx.xdg_capture,
				"https://www.google.com/search?q=fallbackcheck",
				3000));
		}
		launcher_ipc_results_free(results, count);
		results = NULL;
		count = 0;
	}
	phase_stop(&ph);
	fixture_free(&ph);

	/* ---- Phase 4: xdg-open nowhere (empty PATH) -> ERROR ---- */
	{
		char *empty_bin = path_join(tmp_root, "emptybin");

		CHECK(empty_bin != NULL && make_dirs(empty_bin));
		/* phase_start with a fixed PATH consisting only of the
		 * empty dir: spawnp finds no xdg-open. */
		CHECK(phase_start(&ph, tmp_root, 4, NULL, false, empty_bin));
		free(empty_bin);
	}
	if (ph.service != NULL && ph.client != NULL) {
		index = query_until(&ph, "?nowhere", LAUNCHER_RESULT_WEB,
				    "Search Google for", &results, &count,
				    &gen, 8000);
		CHECK(index >= 0);
		if (index >= 0) {
			arc = activate_wait(&ph, gen, &results[index],
					    (uint32_t)index, &payload,
					    &error_code, 5000);
			CHECK(arc == 0);
			CHECK(error_code == LAUNCHER_IPC_ERR_LAUNCH);
			free(payload);
			payload = NULL;
		}
		launcher_ipc_results_free(results, count);
		results = NULL;
		count = 0;

		/* Empty PATH also means no sdcv: the dict row shows
		 * its unavailable status and activation errors
		 * (NOT_FOUND) instead of copying anything. */
		index = query_until(&ph, "dict nowhere",
				    LAUNCHER_RESULT_DICTIONARY, "nowhere",
				    &results, &count, &gen, 8000);
		CHECK(index == 0);
		if (index >= 0) {
			CHECK(strstr(results[index].subtitle,
				     "unavailable") != NULL);
			arc = activate_wait(&ph, gen, &results[index],
					    (uint32_t)index, &payload,
					    &error_code, 5000);
			CHECK(arc == 0);
			CHECK(error_code == LAUNCHER_IPC_ERR_NOT_FOUND);
			free(payload);
			payload = NULL;
		}
		launcher_ipc_results_free(results, count);
		results = NULL;
		count = 0;
	}
	phase_stop(&ph);
	fixture_free(&ph);

	/* ---- Phase 5: no niri on PATH -> secondary app activation
	 * errors (ERR_LAUNCH); normal launch still works. The fake
	 * app's Exec is an absolute path, so it spawns fine with an
	 * otherwise empty PATH while spawnp("niri") cannot. ---- */
	{
		char *empty_bin5 = path_join(tmp_root, "emptybin5");

		CHECK(empty_bin5 != NULL && make_dirs(empty_bin5));
		CHECK(phase_start(&ph, tmp_root, 5, NULL, false, empty_bin5));
		free(empty_bin5);
	}
	if (ph.service != NULL && ph.client != NULL) {
		index = query_until(&ph, "FakeApp",
				    LAUNCHER_RESULT_APPLICATION,
				    "FakeAppUnique", &results, &count, &gen,
				    8000);
		CHECK(index >= 0);
		if (index >= 0) {
			arc = activate_wait_secondary(
				&ph, gen, &results[index],
				(uint32_t)index, &payload, &error_code,
				5000);
			CHECK(arc == 0);
			CHECK(error_code == LAUNCHER_IPC_ERR_LAUNCH);
			free(payload);
			payload = NULL;

			arc = activate_wait(&ph, gen, &results[index],
					    (uint32_t)index, &payload,
					    &error_code, 5000);
			CHECK(arc == 1);
			free(payload);
			payload = NULL;
			CHECK(wait_file_contains(ph.fx.app_capture,
						 "--launched", 3000));
		}
		launcher_ipc_results_free(results, count);
		results = NULL;
		count = 0;
	}
	phase_stop(&ph);
	fixture_free(&ph);

	test_progressive_startup();

	remove_tree(tmp_root);
	free(tree_file);
	free(tree_sub);

	if (failures != 0) {
		fprintf(stderr, "test_ipc: %d check(s) failed\n", failures);
		return 1;
	}
	printf("test_ipc: all checks passed\n");
	return 0;
}
