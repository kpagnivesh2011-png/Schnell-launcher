/*
 * IPC server loop: accept one client, serve it (poll on the
 * client socket interleaved with engine/index polling so query
 * results and index refreshes flow without blocking), then
 * accept the next. See launcher/ipc.h for the wire format.
 */

#include "ipc_server.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include "launcher/config.h"
#include "launcher/logging.h"
#include "launcher/memory.h"

#define SERVER_POLL_MS 20
#define SERVER_RECV_CHUNK 8192

static bool set_nonblocking(int fd)
{
	int flags = fcntl(fd, F_GETFL, 0);

	if (flags < 0) {
		return false;
	}
	return fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

static bool send_frame(int fd, uint8_t type, uint64_t generation,
		       const unsigned char *body, size_t body_len)
{
	launcher_ipc_writer writer;
	bool ok;

	launcher_ipc_writer_init(&writer);
	ok = launcher_ipc_build_frame(&writer, type, generation, body,
				      body_len) &&
	     launcher_ipc_send_all(fd, writer.data, writer.len);
	launcher_ipc_writer_reset(&writer);
	return ok;
}

static bool send_error(int fd, uint64_t generation, uint32_t code,
		       const char *message)
{
	launcher_ipc_writer body;

	launcher_ipc_writer_init(&body);
	if (!launcher_ipc_writer_put_u32be(&body, code) ||
	    !launcher_ipc_writer_put_string(&body, message,
					    strlen(message))) {
		launcher_ipc_writer_reset(&body);
		return false;
	}
	{
		bool ok = send_frame(fd, (uint8_t)LAUNCHER_IPC_ERROR, generation,
				     body.data, body.len);

		launcher_ipc_writer_reset(&body);
		return ok;
	}
}

static bool send_status(int fd, launcher_daemon_service *service,
			uint64_t generation)
{
	launcher_ipc_writer body;
	launcher_ipc_status status;
	bool ok;

	launcher_daemon_service_status(service, &status);
	launcher_ipc_writer_init(&body);
	ok = launcher_ipc_writer_put_u64be(&body, status.indexed_entries) &&
	     launcher_ipc_writer_put_u64be(&body,
					   status.snapshot_generation) &&
	     launcher_ipc_writer_put_u32be(&body, status.candidate_count) &&
	     launcher_ipc_writer_put_u32be(&body, status.index_state) &&
	     launcher_ipc_writer_put_u32be(&body, status.watch_count);
	if (ok) {
		ok = send_frame(fd, (uint8_t)LAUNCHER_IPC_STATUS, generation,
				body.data, body.len);
	}
	launcher_ipc_writer_reset(&body);
	return ok;
}

/* Handle one decoded frame. Returns false when the connection
 * must be dropped (fatal send failure or protocol violation;
 * an ERROR reply is sent first where possible). */
static bool handle_frame(launcher_daemon_service *service, int fd,
			 uint8_t type, uint64_t generation,
			 const unsigned char *body, size_t body_len)
{
	launcher_ipc_reader reader;

	launcher_ipc_reader_init(&reader, body, body_len);
	switch ((launcher_ipc_message_type)type) {
	case LAUNCHER_IPC_HELLO: {
		uint32_t desired = 0;
		launcher_ipc_writer reply;

		if (body_len > 0 &&
		    !launcher_ipc_reader_get_u32be(&reader, &desired)) {
			send_error(fd, generation, LAUNCHER_IPC_ERR_PROTOCOL,
				   "malformed HELLO");
			return false;
		}
		(void)desired; /* daemon max_results is fixed at 8 */
		launcher_ipc_writer_init(&reply);
		if (!launcher_ipc_writer_put_u32be(
			    &reply, LAUNCHER_IPC_DEFAULT_MAX_RESULTS) ||
		    !send_frame(fd, (uint8_t)LAUNCHER_IPC_HELLO_ACK, generation,
				reply.data, reply.len)) {
			launcher_ipc_writer_reset(&reply);
			return false;
		}
		launcher_ipc_writer_reset(&reply);
		return true;
	}
	case LAUNCHER_IPC_QUERY: {
		const unsigned char *bytes = NULL;
		size_t len = 0;
		char *text;

		if (!launcher_ipc_reader_get_bytes(&reader, &bytes, &len) ||
		    len > LAUNCHER_IPC_MAX_QUERY) {
			send_error(fd, generation, LAUNCHER_IPC_ERR_PROTOCOL,
				   "malformed QUERY");
			return false;
		}
		text = malloc(len + 1);
		if (text == NULL) {
			send_error(fd, generation, LAUNCHER_IPC_ERR_INTERNAL,
				   "out of memory");
			return true;
		}
		memcpy(text, bytes, len);
		text[len] = '\0';
		if (!launcher_daemon_service_query(service, generation, text)) {
			/* Oversized is protocol; other submission failures
			 * are reported but the connection stays usable. */
			send_error(fd, generation,
				   len > LAUNCHER_IPC_MAX_QUERY
					   ? LAUNCHER_IPC_ERR_PROTOCOL
					   : LAUNCHER_IPC_ERR_INTERNAL,
				   "query submission failed");
		}
		free(text);
		return true;
	}
	case LAUNCHER_IPC_ACTIVATE: {
		uint8_t raw_type = 0;
		uint32_t index = 0;
		uint64_t candidate_id = 0;
		const unsigned char *bytes = NULL;
		size_t len = 0;
		char *payload = NULL;
		launcher_result_type result_type;
		launcher_result_type out_type = LAUNCHER_RESULT_APPLICATION;
		char *out_payload = NULL;
		char *out_message = NULL;
		uint32_t out_error = LAUNCHER_IPC_ERR_NONE;
		int rc;

		if (!launcher_ipc_reader_get_u8(&reader, &raw_type) ||
		    raw_type >= (uint8_t)LAUNCHER_RESULT_TYPE_COUNT) {
			send_error(fd, generation, LAUNCHER_IPC_ERR_PROTOCOL,
				   "malformed ACTIVATE");
			return false;
		}
		/* 3 padding bytes, then index + candidate_id + payload. */
		{
			uint8_t pad = 0;

			if (!launcher_ipc_reader_get_u8(&reader, &pad) ||
			    !launcher_ipc_reader_get_u8(&reader, &pad) ||
			    !launcher_ipc_reader_get_u8(&reader, &pad)) {
				send_error(fd, generation,
					   LAUNCHER_IPC_ERR_PROTOCOL,
					   "malformed ACTIVATE");
				return false;
			}
		}
		if (!launcher_ipc_reader_get_u32be(&reader, &index) ||
		    !launcher_ipc_reader_get_u64be(&reader, &candidate_id) ||
		    !launcher_ipc_reader_get_bytes(&reader, &bytes, &len)) {
			send_error(fd, generation, LAUNCHER_IPC_ERR_PROTOCOL,
				   "malformed ACTIVATE");
			return false;
		}
		payload = malloc(len + 1);
		if (payload == NULL) {
			send_error(fd, generation, LAUNCHER_IPC_ERR_INTERNAL,
				   "out of memory");
			return true;
		}
		memcpy(payload, bytes, len);
		payload[len] = '\0';
		result_type = (launcher_result_type)raw_type;
		rc = launcher_daemon_service_activate(
			service, generation, result_type, index, candidate_id,
			payload, &out_type, &out_payload, &out_error,
			&out_message);
		free(payload);
		if (rc < 0) {
			free(out_payload);
			free(out_message);
			send_error(fd, generation, LAUNCHER_IPC_ERR_INTERNAL,
				   "activation failed");
			return true;
		}
		if (rc == 0) {
			const char *message =
				out_message != NULL ? out_message : "activation failed";

			send_error(fd, generation, out_error, message);
			free(out_message);
			return true;
		}
		{
			launcher_ipc_writer reply;
			bool ok;

			launcher_ipc_writer_init(&reply);
			ok = launcher_ipc_writer_put_u8(
				     &reply, (uint8_t)out_type) &&
			     launcher_ipc_writer_put_u8(&reply, 0) &&
			     launcher_ipc_writer_put_u8(&reply, 0) &&
			     launcher_ipc_writer_put_u8(&reply, 0) &&
			     launcher_ipc_writer_put_string(
				     &reply,
				     out_payload != NULL ? out_payload : "",
				     out_payload != NULL
					     ? strlen(out_payload)
					     : 0);
			if (ok) {
				ok = send_frame(fd, (uint8_t)LAUNCHER_IPC_ACK,
						generation, reply.data,
						reply.len);
			}
			launcher_ipc_writer_reset(&reply);
			free(out_payload);
			free(out_message);
			return ok;
		}
	}
	case LAUNCHER_IPC_PING:
		return send_status(fd, service, generation);
	default:
		send_error(fd, generation, LAUNCHER_IPC_ERR_PROTOCOL,
			   "unknown message type");
		return false;
	}
}

/* Serve one connected client until EOF, error, or stop. */
static void serve_client(launcher_daemon_service *service, int fd,
			 _Atomic bool *stop_requested)
{
	launcher_ipc_receiver *receiver;
	unsigned char chunk[SERVER_RECV_CHUNK];

	receiver = launcher_ipc_receiver_create();
	if (receiver == NULL) {
		return;
	}
	LAUNCHER_LOG_INFO("daemon: client connected");
	while (!atomic_load(stop_requested)) {
		struct pollfd pfd;
		int rc;

		/* Push any ready RESULTS (also refreshes the index
		 * catalogue when its generation changed). */
		{
			launcher_ipc_writer body;
			uint64_t client_generation = 0;
			int poll_rc;

			launcher_ipc_writer_init(&body);
			poll_rc = launcher_daemon_service_poll_results(
				service, &body, &client_generation);
			if (poll_rc > 0) {
				if (!send_frame(fd, (uint8_t)LAUNCHER_IPC_RESULTS,
						client_generation, body.data,
						body.len)) {
					launcher_ipc_writer_reset(&body);
					break;
				}
			}
			launcher_ipc_writer_reset(&body);
			if (poll_rc < 0) {
				/* Encoding failure: keep serving queries;
				 * results will be retried next cycle only
				 * if the engine republishes, so log it. */
				LAUNCHER_LOG_ERROR("daemon: result encoding "
						   "failed");
			}
		}

		pfd.fd = fd;
		pfd.events = POLLIN;
		pfd.revents = 0;
		rc = poll(&pfd, 1, SERVER_POLL_MS);
		if (rc < 0) {
			if (errno == EINTR) {
				continue;
			}
			break;
		}
		if (rc == 0) {
			continue;
		}
		if ((pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0 &&
		    (pfd.revents & POLLIN) == 0) {
			break;
		}
		if ((pfd.revents & POLLIN) == 0) {
			continue;
		}
		{
			ssize_t got = recv(fd, chunk, sizeof(chunk), 0);

			if (got < 0) {
				if (errno == EINTR || errno == EAGAIN ||
				    errno == EWOULDBLOCK) {
					continue;
				}
				break;
			}
			if (got == 0) {
				break; /* peer closed */
			}
			if (!launcher_ipc_receiver_feed(receiver, chunk,
							(size_t)got)) {
				send_error(fd, 0, LAUNCHER_IPC_ERR_PROTOCOL,
					   "frame too large");
				break;
			}
		}
		for (;;) {
			uint8_t type = 0;
			uint64_t generation = 0;
			const unsigned char *body = NULL;
			size_t body_len = 0;
			int next = launcher_ipc_receiver_next(
				receiver, &type, &generation, &body, &body_len);

			if (next == 0) {
				break;
			}
			if (next < 0) {
				send_error(fd, generation,
					   LAUNCHER_IPC_ERR_PROTOCOL,
					   "malformed frame");
				launcher_ipc_receiver_destroy(receiver);
				return;
			}
			/* Copy the body: _next hands out receiver-owned
			 * storage that the next call invalidates. */
			{
				unsigned char *copy = NULL;
				bool keep = true;

				if (body_len > 0) {
					copy = malloc(body_len);
					if (copy == NULL) {
						send_error(
							fd, generation,
							LAUNCHER_IPC_ERR_INTERNAL,
							"out of memory");
						continue;
					}
					memcpy(copy, body, body_len);
				}
				keep = handle_frame(service, fd, type,
						    generation, copy, body_len);
				free(copy);
				if (!keep) {
					launcher_ipc_receiver_destroy(receiver);
					return;
				}
				if (atomic_load(stop_requested)) {
					break;
				}
			}
		}
	}
	launcher_ipc_receiver_destroy(receiver);
	LAUNCHER_LOG_INFO("daemon: client disconnected");
}

bool launcher_ipc_server_serve(launcher_daemon_service *service,
			       const char *socket_path,
			       _Atomic bool *stop_requested)
{
	struct sockaddr_un address;
	int listener;
	mode_t saved_umask;

	if (service == NULL || socket_path == NULL ||
	    stop_requested == NULL) {
		return false;
	}
	if (strlen(socket_path) >= sizeof(address.sun_path)) {
		LAUNCHER_LOG_ERROR("daemon: socket path too long: %s",
				   socket_path);
		return false;
	}
	memset(&address, 0, sizeof(address));
	address.sun_family = AF_UNIX;
	memcpy(address.sun_path, socket_path, strlen(socket_path) + 1);

	/* Clear a stale socket left by a dead daemon; a live daemon's
	 * socket refuses bind below instead of being stolen. */
	unlink(socket_path);

	listener = socket(AF_UNIX, SOCK_STREAM, 0);
	if (listener < 0) {
		LAUNCHER_LOG_ERROR("daemon: socket() failed: %s",
				   strerror(errno));
		return false;
	}
	saved_umask = umask(0077);
	if (bind(listener, (struct sockaddr *)&address,
		 sizeof(address)) != 0) {
		umask(saved_umask);
		LAUNCHER_LOG_ERROR("daemon: cannot bind %s: %s", socket_path,
				   strerror(errno));
		close(listener);
		return false;
	}
	umask(saved_umask);
	/* Belt and braces: user-only socket regardless of prior umask. */
	chmod(socket_path, 0700);
	if (listen(listener, 4) != 0) {
		LAUNCHER_LOG_ERROR("daemon: listen() failed: %s",
				   strerror(errno));
		close(listener);
		unlink(socket_path);
		return false;
	}
	if (!set_nonblocking(listener)) {
		LAUNCHER_LOG_ERROR("daemon: cannot set listen socket "
				   "non-blocking");
		close(listener);
		unlink(socket_path);
		return false;
	}
	LAUNCHER_LOG_INFO("daemon: listening on %s", socket_path);

	while (!atomic_load(stop_requested)) {
		struct pollfd pfd;
		int rc;

		pfd.fd = listener;
		pfd.events = POLLIN;
		pfd.revents = 0;
		rc = poll(&pfd, 1, 200);
		if (rc < 0) {
			if (errno == EINTR) {
				continue;
			}
			LAUNCHER_LOG_ERROR("daemon: accept poll failed: %s",
					   strerror(errno));
			break;
		}
		if (rc == 0 || (pfd.revents & POLLIN) == 0) {
			continue;
		}
		{
			int client = accept(listener, NULL, NULL);

			if (client < 0) {
				if (errno == EINTR || errno == EAGAIN ||
				    errno == EWOULDBLOCK) {
					continue;
				}
				LAUNCHER_LOG_ERROR("daemon: accept failed: %s",
						   strerror(errno));
				continue;
			}
			if (!set_nonblocking(client)) {
				close(client);
				continue;
			}
			serve_client(service, client, stop_requested);
			close(client);
		}
	}
	close(listener);
	unlink(socket_path);
	return true;
}
