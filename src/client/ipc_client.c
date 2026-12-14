/*
 * UI-side IPC client endpoint (see launcher/ipc.h): non-blocking
 * frame IO integrated into the caller's poll loop, plus bounded
 * daemon auto-start for on-demand use. No threads, no search or
 * filesystem logic beyond connecting to the socket and spawning
 * the sibling daemon binary.
 */

#include "launcher/ipc.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "launcher/memory.h"

extern char **environ;

struct launcher_ipc_client {
	char *socket_path;
	int fd;
	bool disconnected;
	bool spawned;
	bool hello_sent;

	launcher_ipc_receiver *receiver;

	/* Outgoing byte queue (frames are appended, flushed on
	 * process()/socket-writable; query frames are tiny). */
	unsigned char *out;
	size_t out_len;
	size_t out_cap;
	size_t out_sent;

	/* Pending inbound slots (latest wins, freed on replace). */
	bool has_results;
	uint64_t results_generation;
	launcher_ipc_result *results;
	size_t result_count;
	/* Completeness extension from the latest RESULTS frame. */
	bool results_completeness_known;
	uint32_t results_catalogue_state;
	uint64_t results_catalogue_revision;
	uint32_t results_candidate_count;

	bool has_ack;
	uint64_t ack_generation;
	launcher_result_type ack_type;
	char *ack_payload;

	bool has_error;
	uint64_t error_generation;
	uint32_t error_code;
	char *error_message;

	bool has_status;
	launcher_ipc_status status;

	uint32_t server_max_results;
};

static bool set_nonblocking(int fd)
{
	int flags = fcntl(fd, F_GETFL, 0);

	if (flags < 0) {
		return false;
	}
	return fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

static void clear_results(launcher_ipc_client *client)
{
	launcher_ipc_results_free(client->results, client->result_count);
	client->results = NULL;
	client->result_count = 0;
	client->has_results = false;
}

/* Drop every pending inbound slot from a previous session. */
static void clear_pending_slots(launcher_ipc_client *client)
{
	client->results_completeness_known = false;
	client->results_catalogue_state = LAUNCHER_CATALOGUE_NOT_INITIALIZED;
	client->results_catalogue_revision = 0;
	client->results_candidate_count = 0;
	clear_results(client);
	free(client->ack_payload);
	client->ack_payload = NULL;
	client->has_ack = false;
	free(client->error_message);
	client->error_message = NULL;
	client->has_error = false;
	client->has_status = false;
}

bool launcher_ipc_client_results_completeness(
	const launcher_ipc_client *client, uint32_t *out_catalogue_state,
	uint64_t *out_catalogue_revision, uint32_t *out_candidate_count)
{
	if (client == NULL || !client->results_completeness_known) {
		return false;
	}
	if (out_catalogue_state != NULL) {
		*out_catalogue_state = client->results_catalogue_state;
	}
	if (out_catalogue_revision != NULL) {
		*out_catalogue_revision =
			client->results_catalogue_revision;
	}
	if (out_candidate_count != NULL) {
		*out_candidate_count = client->results_candidate_count;
	}
	return true;
}

void launcher_ipc_results_free(launcher_ipc_result *results, size_t count)
{
	size_t i;

	if (results == NULL) {
		return;
	}
	for (i = 0; i < count; i++) {
		free(results[i].title);
		free(results[i].subtitle);
		free(results[i].text);
	}
	free(results);
}

launcher_ipc_client *launcher_ipc_client_create(const char *socket_path)
{
	launcher_ipc_client *client;
	char fallback[512];

	client = calloc(1, sizeof(*client));
	if (client == NULL) {
		return NULL;
	}
	client->fd = -1;
	if (socket_path != NULL) {
		client->socket_path = launcher_strdup(socket_path);
	} else if (launcher_ipc_socket_path(fallback, sizeof(fallback))) {
		client->socket_path = launcher_strdup(fallback);
	}
	if (client->socket_path == NULL) {
		free(client);
		return NULL;
	}
	client->receiver = launcher_ipc_receiver_create();
	if (client->receiver == NULL) {
		free(client->socket_path);
		free(client);
		return NULL;
	}
	return client;
}

void launcher_ipc_client_destroy(launcher_ipc_client *client)
{
	if (client == NULL) {
		return;
	}
	if (client->fd >= 0) {
		close(client->fd);
	}
	clear_results(client);
	free(client->ack_payload);
	free(client->error_message);
	free(client->out);
	launcher_ipc_receiver_destroy(client->receiver);
	free(client->socket_path);
	free(client);
}

int launcher_ipc_client_fd(const launcher_ipc_client *client)
{
	return client != NULL ? client->fd : -1;
}

bool launcher_ipc_client_connected(const launcher_ipc_client *client)
{
	return client != NULL && client->fd >= 0 && !client->disconnected;
}

bool launcher_ipc_client_disconnected(const launcher_ipc_client *client)
{
	return client != NULL && client->disconnected;
}

bool launcher_ipc_client_hello_done(const launcher_ipc_client *client)
{
	return client != NULL && client->server_max_results > 0;
}

uint32_t launcher_ipc_client_server_max_results(
	const launcher_ipc_client *client)
{
	return client != NULL ? client->server_max_results : 0;
}

/* Queue raw bytes for sending; flushed opportunistically. */
static bool queue_bytes(launcher_ipc_client *client, const unsigned char *data,
			size_t len)
{
	unsigned char *grown;
	size_t needed;

	if (client == NULL || client->fd < 0 ||
	    (data == NULL && len > 0)) {
		return false;
	}
	needed = client->out_len + len;
	if (needed > client->out_cap) {
		size_t capacity = client->out_cap != 0 ? client->out_cap : 512;

		while (capacity < needed) {
			capacity *= 2;
		}
		grown = launcher_reallocarray(client->out, capacity, 1);
		if (grown == NULL) {
			return false;
		}
		client->out = grown;
		client->out_cap = capacity;
	}
	if (len > 0) {
		memcpy(client->out + client->out_len, data, len);
	}
	client->out_len = needed;
	return true;
}

static void flush_out(launcher_ipc_client *client)
{
	if (client == NULL || client->fd < 0) {
		return;
	}
	while (client->out_sent < client->out_len) {
		ssize_t sent = send(client->fd, client->out + client->out_sent,
				    client->out_len - client->out_sent,
				    MSG_NOSIGNAL);

		if (sent < 0) {
			if (errno == EINTR) {
				continue;
			}
			if (errno == EAGAIN || errno == EWOULDBLOCK) {
				return;
			}
			client->disconnected = true;
			return;
		}
		if (sent == 0) {
			return;
		}
		client->out_sent += (size_t)sent;
	}
	/* All flushed: reset the queue. */
	client->out_len = 0;
	client->out_sent = 0;
}

static bool queue_frame(launcher_ipc_client *client, uint8_t type,
			uint64_t generation, const unsigned char *body,
			size_t body_len)
{
	launcher_ipc_writer writer;
	bool ok;

	if (client == NULL || client->fd < 0 || client->disconnected) {
		return false;
	}
	launcher_ipc_writer_init(&writer);
	ok = launcher_ipc_build_frame(&writer, type, generation, body,
				      body_len) &&
	     queue_bytes(client, writer.data, writer.len);
	launcher_ipc_writer_reset(&writer);
	if (ok) {
		flush_out(client);
	}
	return ok;
}

/* Spawn the sibling schnelld detached (best effort). */
static bool spawn_daemon(launcher_ipc_client *client)
{
	char exe_path[PATH_MAX];
	char daemon_path[PATH_MAX];
	const char *override_path;
	ssize_t got;
	char *slash;
	pid_t pid;
	char *argv[] = {(char *)"schnelld", NULL};
	bool ok = false;

	(void)client;
	override_path = getenv("LAUNCHER_DAEMON_BIN");
	if (override_path != NULL && override_path[0] != '\0') {
		if (strlen(override_path) >= sizeof(daemon_path)) {
			return false;
		}
		memcpy(daemon_path, override_path, strlen(override_path) + 1);
	} else {
		got = readlink("/proc/self/exe", exe_path, sizeof(exe_path) - 1);
		if (got <= 0) {
			return false;
		}
		exe_path[got] = '\0';
		slash = strrchr(exe_path, '/');
		if (slash == NULL) {
			return false;
		}
		*slash = '\0';
		if (snprintf(daemon_path, sizeof(daemon_path), "%s/schnelld",
			     exe_path) >= (int)sizeof(daemon_path)) {
			return false;
		}
		argv[0] = daemon_path;
	}
	/* Detached in effect: the child is not waited for and is
	 * reparented when this short-lived client exits. File
	 * actions are avoided so this builds under strict POSIX
	 * feature-test macros; the daemon never reads stdin. */
	if (posix_spawnp(&pid, daemon_path, NULL, NULL, argv,
			 environ) == 0) {
		ok = true;
	}
	return ok;
}

bool launcher_ipc_client_try_connect(launcher_ipc_client *client,
				     bool auto_spawn)
{
	struct sockaddr_un address;
	int fd;

	if (client == NULL) {
		return false;
	}
	if (client->fd >= 0 && client->disconnected) {
		/* Allow reconnect (and a fresh auto-start attempt)
		 * after the daemon went away mid-session. Reset ALL
		 * session state: pending slots and any partially
		 * buffered frame bytes from the dead connection must
		 * never leak into the new session (stale RESULTS
		 * arriving before the new HELLO_ACK are dropped by
		 * the hello gate in handle_frame as well). */
		close(client->fd);
		client->fd = -1;
		client->disconnected = false;
		client->spawned = false;
		client->server_max_results = 0;
		client->hello_sent = false;
		client->out_len = 0;
		client->out_sent = 0;
		clear_pending_slots(client);
		launcher_ipc_receiver_reset(client->receiver);
	}
	if (client->fd >= 0) {
		return true;
	}
	if (strlen(client->socket_path) >= sizeof(address.sun_path)) {
		return false;
	}
	fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0) {
		return false;
	}
	memset(&address, 0, sizeof(address));
	address.sun_family = AF_UNIX;
	memcpy(address.sun_path, client->socket_path,
	       strlen(client->socket_path) + 1);
	if (connect(fd, (struct sockaddr *)&address, sizeof(address)) != 0) {
		int saved = errno;

		close(fd);
		if ((saved == ENOENT || saved == ECONNREFUSED) && auto_spawn &&
		    !client->spawned) {
			client->spawned = true;
			(void)spawn_daemon(client);
		}
		return false;
	}
	if (!set_nonblocking(fd)) {
		close(fd);
		return false;
	}
	client->fd = fd;
	client->disconnected = false;
	client->hello_sent = false;
	{
		launcher_ipc_writer body;
		bool ok;

		launcher_ipc_writer_init(&body);
		ok = launcher_ipc_writer_put_u32be(
			     &body, LAUNCHER_IPC_DEFAULT_MAX_RESULTS) &&
		     queue_frame(client, (uint8_t)LAUNCHER_IPC_HELLO, 0,
				 body.data, body.len);
		launcher_ipc_writer_reset(&body);
		client->hello_sent = ok;
	}
	return true;
}

/* ---- inbound frame dispatch ---- */

static char *dup_bytes_string(const unsigned char *bytes, size_t len)
{
	char *copy = malloc(len + 1);

	if (copy == NULL) {
		return NULL;
	}
	memcpy(copy, bytes, len);
	copy[len] = '\0';
	return copy;
}

static void handle_results(launcher_ipc_client *client, uint64_t generation,
			   const unsigned char *body, size_t body_len)
{
	launcher_ipc_reader reader;

	/* Session gate: RESULTS are only valid after this
	 * connection's HELLO_ACK. Anything arriving before it
	 * belongs to a previous session and is dropped. */
	if (client->server_max_results == 0) {
		return;
	}
	client->results_completeness_known = false;
	uint32_t count = 0;
	launcher_ipc_result *results = NULL;
	uint32_t i;

	launcher_ipc_reader_init(&reader, body, body_len);
	if (!launcher_ipc_reader_get_u32be(&reader, &count) ||
	    count > LAUNCHER_IPC_MAX_RESULTS) {
		return;
	}
	if (count > 0) {
		results = calloc(count, sizeof(*results));
		if (results == NULL) {
			return;
		}
	}
	for (i = 0; i < count; i++) {
		uint8_t raw_type = 0;
		uint8_t pad = 0;
		uint64_t candidate_id = 0;
		const unsigned char *title = NULL;
		const unsigned char *subtitle = NULL;
		const unsigned char *text = NULL;
		size_t title_len = 0;
		size_t subtitle_len = 0;
		size_t text_len = 0;
		bool ok = launcher_ipc_reader_get_u8(&reader, &raw_type) &&
			  raw_type <
				  (uint8_t)LAUNCHER_RESULT_TYPE_COUNT &&
			  launcher_ipc_reader_get_u8(&reader, &pad) &&
			  launcher_ipc_reader_get_u8(&reader, &pad) &&
			  launcher_ipc_reader_get_u8(&reader, &pad) &&
			  launcher_ipc_reader_get_u64be(&reader,
							&candidate_id) &&
			  launcher_ipc_reader_get_bytes(&reader, &title,
							&title_len) &&
			  launcher_ipc_reader_get_bytes(&reader, &subtitle,
							&subtitle_len) &&
			  launcher_ipc_reader_get_bytes(&reader, &text,
							&text_len);

		(void)pad;
		if (!ok) {
			launcher_ipc_results_free(results, i);
			return;
		}
		results[i].type = (launcher_result_type)raw_type;
		results[i].candidate_id = candidate_id;
		results[i].title = dup_bytes_string(title, title_len);
		results[i].subtitle =
			dup_bytes_string(subtitle, subtitle_len);
		results[i].text = dup_bytes_string(text, text_len);
		if (results[i].title == NULL || results[i].subtitle == NULL ||
		    results[i].text == NULL) {
			launcher_ipc_results_free(results, i + 1);
			return;
		}
	}
	{
		/* Optional v1 extension: catalogue completeness. An
		 * older daemon's body ends after the last entry; the
		 * reads simply fail and completeness stays unknown
		 * (never falsely ready). */
		uint32_t state = LAUNCHER_CATALOGUE_NOT_INITIALIZED;
		uint64_t revision = 0;
		uint32_t candidates = 0;

		client->results_completeness_known =
			launcher_ipc_reader_get_u32be(&reader, &state) &&
			launcher_ipc_reader_get_u64be(&reader, &revision) &&
			launcher_ipc_reader_get_u32be(&reader, &candidates) &&
			state <= (uint32_t)LAUNCHER_CATALOGUE_FAILED;
		if (client->results_completeness_known) {
			client->results_catalogue_state = state;
			client->results_catalogue_revision = revision;
			client->results_candidate_count = candidates;
		}
	}
	clear_results(client);
	client->results = results;
	client->result_count = count;
	client->results_generation = generation;
	client->has_results = true;
}

static void handle_frame(launcher_ipc_client *client, uint8_t type,
			 uint64_t generation, const unsigned char *body,
			 size_t body_len)
{
	launcher_ipc_reader reader;

	launcher_ipc_reader_init(&reader, body, body_len);
	switch ((launcher_ipc_message_type)type) {
	case LAUNCHER_IPC_HELLO_ACK: {
		uint32_t max_results = 0;

		if (launcher_ipc_reader_get_u32be(&reader, &max_results)) {
			client->server_max_results = max_results;
			clear_results(client);
		}
		break;
	}
	case LAUNCHER_IPC_RESULTS:
		handle_results(client, generation, body, body_len);
		break;
	case LAUNCHER_IPC_ACK: {
		uint8_t raw_type = 0;
		uint8_t pad = 0;
		const unsigned char *bytes = NULL;
		size_t len = 0;

		if (launcher_ipc_reader_get_u8(&reader, &raw_type) &&
		    raw_type < (uint8_t)LAUNCHER_RESULT_TYPE_COUNT &&
		    launcher_ipc_reader_get_u8(&reader, &pad) &&
		    launcher_ipc_reader_get_u8(&reader, &pad) &&
		    launcher_ipc_reader_get_u8(&reader, &pad) &&
		    launcher_ipc_reader_get_bytes(&reader, &bytes, &len)) {
			(void)pad;
			free(client->ack_payload);
			client->ack_payload = dup_bytes_string(bytes, len);
			client->ack_generation = generation;
			client->ack_type = (launcher_result_type)raw_type;
			client->has_ack = client->ack_payload != NULL;
		}
		break;
	}
	case LAUNCHER_IPC_ERROR: {
		uint32_t code = 0;
		const unsigned char *bytes = NULL;
		size_t len = 0;

		if (launcher_ipc_reader_get_u32be(&reader, &code) &&
		    launcher_ipc_reader_get_bytes(&reader, &bytes, &len)) {
			free(client->error_message);
			client->error_message = dup_bytes_string(bytes, len);
			client->error_generation = generation;
			client->error_code = code;
			client->has_error = client->error_message != NULL;
		}
		break;
	}
	case LAUNCHER_IPC_STATUS: {
		launcher_ipc_status status;

		memset(&status, 0, sizeof(status));
		if (launcher_ipc_reader_get_u64be(&reader,
						  &status.indexed_entries) &&
		    launcher_ipc_reader_get_u64be(
			    &reader, &status.snapshot_generation) &&
		    launcher_ipc_reader_get_u32be(&reader,
						  &status.candidate_count) &&
		    launcher_ipc_reader_get_u32be(&reader,
						  &status.index_state) &&
		    launcher_ipc_reader_get_u32be(&reader,
						  &status.watch_count)) {
			/* Optional v1 extension; absent on older
			 * daemons, leaving the safe
			 * NOT_INITIALIZED defaults. */
			uint32_t state = LAUNCHER_CATALOGUE_NOT_INITIALIZED;
			uint64_t revision = 0;
			uint32_t pending = 0;

			if (launcher_ipc_reader_get_u32be(&reader, &state) &&
			    launcher_ipc_reader_get_u64be(&reader,
							  &revision) &&
			    launcher_ipc_reader_get_u32be(&reader,
							  &pending) &&
			    state <= (uint32_t)LAUNCHER_CATALOGUE_FAILED) {
				status.catalogue_state = state;
				status.catalogue_revision = revision;
				status.pending_count = pending;
			}
			client->status = status;
			client->has_status = true;
		}
		break;
	}
	default:
		break; /* client->server types and unknowns are ignored */
	}
}

void launcher_ipc_client_process(launcher_ipc_client *client)
{
	unsigned char chunk[8192];

	if (client == NULL || client->fd < 0 || client->disconnected) {
		return;
	}
	flush_out(client);
	for (;;) {
		ssize_t got = recv(client->fd, chunk, sizeof(chunk), 0);

		if (got < 0) {
			if (errno == EINTR) {
				continue;
			}
			if (errno == EAGAIN || errno == EWOULDBLOCK) {
				break;
			}
			client->disconnected = true;
			break;
		}
		if (got == 0) {
			client->disconnected = true;
			break;
		}
		if (!launcher_ipc_receiver_feed(client->receiver, chunk,
						(size_t)got)) {
			client->disconnected = true;
			break;
		}
		for (;;) {
			uint8_t type = 0;
			uint64_t generation = 0;
			const unsigned char *body = NULL;
			size_t body_len = 0;
			int next = launcher_ipc_receiver_next(
				client->receiver, &type, &generation, &body,
				&body_len);

			if (next == 0) {
				break;
			}
			if (next < 0) {
				client->disconnected = true;
				break;
			}
			handle_frame(client, type, generation, body, body_len);
		}
		if (client->disconnected) {
			break;
		}
	}
}

/* ---- sends ---- */

bool launcher_ipc_client_send_query(launcher_ipc_client *client,
				    uint64_t generation, const char *text)
{
	launcher_ipc_writer body;
	bool ok;

	if (client == NULL || text == NULL ||
	    strlen(text) > LAUNCHER_IPC_MAX_QUERY) {
		return false;
	}
	launcher_ipc_writer_init(&body);
	ok = launcher_ipc_writer_put_string(&body, text, strlen(text)) &&
	     queue_frame(client, (uint8_t)LAUNCHER_IPC_QUERY, generation,
			 body.data, body.len);
	launcher_ipc_writer_reset(&body);
	return ok;
}

static bool send_activate_internal(launcher_ipc_client *client,
				   uint64_t generation,
				   const launcher_ipc_result *result,
				   uint32_t index, const char *payload,
				   launcher_activation_action action,
				   bool with_action)
{
	launcher_ipc_writer body;
	bool ok;
	const char *text = payload != NULL ? payload : "";

	if (client == NULL || result == NULL ||
	    result->type >= LAUNCHER_RESULT_TYPE_COUNT ||
	    strlen(text) > LAUNCHER_IPC_MAX_STRING) {
		return false;
	}
	launcher_ipc_writer_init(&body);
	ok = launcher_ipc_writer_put_u8(&body, (uint8_t)result->type) &&
	     launcher_ipc_writer_put_u8(&body, 0) &&
	     launcher_ipc_writer_put_u8(&body, 0) &&
	     launcher_ipc_writer_put_u8(&body, 0) &&
	     launcher_ipc_writer_put_u32be(&body, index) &&
	     launcher_ipc_writer_put_u64be(&body, result->candidate_id) &&
	     launcher_ipc_writer_put_string(&body, text, strlen(text)) &&
	     /* v1 extension: action byte after the payload (only
	      * the with-action entry point sends it; a daemon
	      * without the extension ignores trailing bytes). */
	     (!with_action ||
	      launcher_ipc_writer_put_u8(&body, (uint8_t)action)) &&
	     queue_frame(client, (uint8_t)LAUNCHER_IPC_ACTIVATE, generation,
			 body.data, body.len);
	launcher_ipc_writer_reset(&body);
	return ok;
}

bool launcher_ipc_client_send_activate(launcher_ipc_client *client,
				       uint64_t generation,
				       const launcher_ipc_result *result,
				       uint32_t index, const char *payload)
{
	return send_activate_internal(client, generation, result, index,
				      payload, LAUNCHER_ACTIVATION_NORMAL,
				      false);
}

bool launcher_ipc_client_send_activate_with_action(
	launcher_ipc_client *client, uint64_t generation,
	const launcher_ipc_result *result, uint32_t index,
	const char *payload, launcher_activation_action action)
{
	if (action >= LAUNCHER_ACTIVATION_COUNT) {
		return false;
	}
	return send_activate_internal(client, generation, result, index,
				      payload, action, true);
}

bool launcher_ipc_client_send_ping(launcher_ipc_client *client)
{
	return queue_frame(client, (uint8_t)LAUNCHER_IPC_PING, 0, NULL, 0);
}

/* ---- takes ---- */

bool launcher_ipc_client_take_results(launcher_ipc_client *client,
				      uint64_t *out_generation,
				      launcher_ipc_result **out,
				      size_t *out_count)
{
	if (client == NULL || out_generation == NULL || out == NULL ||
	    out_count == NULL || !client->has_results) {
		return false;
	}
	*out_generation = client->results_generation;
	*out = client->results;
	*out_count = client->result_count;
	client->results = NULL;
	client->result_count = 0;
	client->has_results = false;
	return true;
}

bool launcher_ipc_client_take_ack(launcher_ipc_client *client,
				  uint64_t *out_generation,
				  launcher_result_type *out_type,
				  char **out_payload)
{
	if (client == NULL || out_generation == NULL || out_type == NULL ||
	    out_payload == NULL || !client->has_ack) {
		return false;
	}
	*out_generation = client->ack_generation;
	*out_type = client->ack_type;
	*out_payload = client->ack_payload;
	client->ack_payload = NULL;
	client->has_ack = false;
	return true;
}

bool launcher_ipc_client_take_error(launcher_ipc_client *client,
				    uint64_t *out_generation, uint32_t *out_code,
				    char **out_message)
{
	if (client == NULL || out_generation == NULL || out_code == NULL ||
	    out_message == NULL || !client->has_error) {
		return false;
	}
	*out_generation = client->error_generation;
	*out_code = client->error_code;
	*out_message = client->error_message;
	client->error_message = NULL;
	client->has_error = false;
	return true;
}

bool launcher_ipc_client_status(const launcher_ipc_client *client,
				launcher_ipc_status *out_status)
{
	if (client == NULL || out_status == NULL || !client->has_status) {
		return false;
	}
	*out_status = client->status;
	return true;
}

bool launcher_ipc_client_connect_blocking(launcher_ipc_client *client,
					  bool auto_spawn, int timeout_ms)
{
	struct timespec start;
	struct timespec now;
	int waited_ms = 0;

	if (client == NULL) {
		return false;
	}
	clock_gettime(CLOCK_MONOTONIC, &start);
	for (;;) {
		struct timespec slice = {0, 10 * 1000 * 1000};

		if (!launcher_ipc_client_connected(client)) {
			(void)launcher_ipc_client_try_connect(client,
							      auto_spawn);
		} else {
			launcher_ipc_client_process(client);
			if (launcher_ipc_client_hello_done(client)) {
				return true;
			}
			if (client->disconnected) {
				return false;
			}
		}
		clock_gettime(CLOCK_MONOTONIC, &now);
		waited_ms = (int)(((now.tv_sec - start.tv_sec) * 1000) +
				  (now.tv_nsec - start.tv_nsec) / 1000000);
		if (timeout_ms >= 0 && waited_ms >= timeout_ms) {
			return launcher_ipc_client_hello_done(client);
		}
		nanosleep(&slice, NULL);
	}
}
