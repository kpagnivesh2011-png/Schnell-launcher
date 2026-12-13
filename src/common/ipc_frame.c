/*
 * IPC framing/serialization helpers shared by the daemon server
 * and the UI client (see launcher/ipc.h for the wire format).
 */

#include "launcher/ipc.h"

#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "launcher/memory.h"

/* Default socket path resolution. */

bool launcher_ipc_socket_path(char *buffer, size_t buffer_size)
{
	const char *override_path;
	const char *runtime;
	int written;

	if (buffer == NULL || buffer_size == 0) {
		return false;
	}
	override_path = getenv("LAUNCHER_SOCK");
	if (override_path != NULL && override_path[0] != '\0') {
		size_t len = strlen(override_path);

		if (len + 1 > buffer_size) {
			return false;
		}
		memcpy(buffer, override_path, len + 1);
		return true;
	}
	runtime = getenv("XDG_RUNTIME_DIR");
	if (runtime != NULL && runtime[0] != '\0') {
		written = snprintf(buffer, buffer_size, "%s/launcher.sock",
				   runtime);
		return written >= 0 && (size_t)written < buffer_size;
	}
	written = snprintf(buffer, buffer_size, "/tmp/launcher-%ld.sock",
			   (long)getuid());
	return written >= 0 && (size_t)written < buffer_size;
}

/* Writer. */

void launcher_ipc_writer_init(launcher_ipc_writer *writer)
{
	if (writer != NULL) {
		memset(writer, 0, sizeof(*writer));
	}
}

void launcher_ipc_writer_reset(launcher_ipc_writer *writer)
{
	if (writer != NULL) {
		free(writer->data);
		memset(writer, 0, sizeof(*writer));
	}
}

bool launcher_ipc_writer_put_bytes(launcher_ipc_writer *writer,
				   const void *bytes, size_t count)
{
	unsigned char *grown;
	size_t needed;

	if (writer == NULL || (bytes == NULL && count > 0)) {
		return false;
	}
	if (count > SIZE_MAX - writer->len) {
		return false;
	}
	needed = writer->len + count;
	if (needed > writer->cap) {
		size_t capacity = writer->cap != 0 ? writer->cap : 64;

		while (capacity < needed) {
			if (capacity > SIZE_MAX / 2) {
				capacity = needed;
				break;
			}
			capacity *= 2;
		}
		grown = launcher_reallocarray(writer->data, capacity, 1);
		if (grown == NULL) {
			return false;
		}
		writer->data = grown;
		writer->cap = capacity;
	}
	if (count > 0) {
		memcpy(writer->data + writer->len, bytes, count);
	}
	writer->len = needed;
	return true;
}

bool launcher_ipc_writer_put_u8(launcher_ipc_writer *writer, uint8_t value)
{
	return launcher_ipc_writer_put_bytes(writer, &value, 1);
}

bool launcher_ipc_writer_put_u32be(launcher_ipc_writer *writer,
				   uint32_t value)
{
	unsigned char bytes[4];

	bytes[0] = (unsigned char)(value >> 24);
	bytes[1] = (unsigned char)(value >> 16);
	bytes[2] = (unsigned char)(value >> 8);
	bytes[3] = (unsigned char)value;
	return launcher_ipc_writer_put_bytes(writer, bytes, sizeof(bytes));
}

bool launcher_ipc_writer_put_u64be(launcher_ipc_writer *writer,
				   uint64_t value)
{
	unsigned char bytes[8];
	size_t i;

	for (i = 0; i < sizeof(bytes); i++) {
		bytes[i] = (unsigned char)(value >> (56 - 8 * i));
	}
	return launcher_ipc_writer_put_bytes(writer, bytes, sizeof(bytes));
}

bool launcher_ipc_writer_put_string(launcher_ipc_writer *writer,
				    const char *text, size_t len)
{
	if (writer == NULL || (text == NULL && len > 0) ||
	    len > LAUNCHER_IPC_MAX_STRING) {
		return false;
	}
	return launcher_ipc_writer_put_u32be(writer, (uint32_t)len) &&
	       launcher_ipc_writer_put_bytes(writer, text, len);
}

/* Reader. */

void launcher_ipc_reader_init(launcher_ipc_reader *reader,
			      const unsigned char *data, size_t len)
{
	if (reader == NULL) {
		return;
	}
	reader->data = data;
	reader->len = len;
	reader->pos = 0;
}

bool launcher_ipc_reader_get_bytes(launcher_ipc_reader *reader,
				   const unsigned char **out, size_t *out_len)
{
	uint32_t count;

	if (reader == NULL || out == NULL || out_len == NULL ||
	    !launcher_ipc_reader_get_u32be(reader, &count)) {
		return false;
	}
	if ((size_t)count > LAUNCHER_IPC_MAX_STRING ||
	    reader->pos + (size_t)count > reader->len) {
		return false;
	}
	*out = reader->data + reader->pos;
	*out_len = (size_t)count;
	reader->pos += (size_t)count;
	return true;
}

bool launcher_ipc_reader_get_u8(launcher_ipc_reader *reader, uint8_t *out)
{
	if (reader == NULL || out == NULL || reader->pos + 1 > reader->len) {
		return false;
	}
	*out = reader->data[reader->pos++];
	return true;
}

bool launcher_ipc_reader_get_u32be(launcher_ipc_reader *reader, uint32_t *out)
{
	const unsigned char *p;

	if (reader == NULL || out == NULL || reader->pos + 4 > reader->len) {
		return false;
	}
	p = reader->data + reader->pos;
	*out = ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8) | (uint32_t)p[3];
	reader->pos += 4;
	return true;
}

bool launcher_ipc_reader_get_u64be(launcher_ipc_reader *reader, uint64_t *out)
{
	const unsigned char *p;
	size_t i;

	if (reader == NULL || out == NULL || reader->pos + 8 > reader->len) {
		return false;
	}
	p = reader->data + reader->pos;
	*out = 0;
	for (i = 0; i < 8; i++) {
		*out = (*out << 8) | (uint64_t)p[i];
	}
	reader->pos += 8;
	return true;
}

bool launcher_ipc_reader_at_end(const launcher_ipc_reader *reader)
{
	return reader == NULL || reader->pos == reader->len;
}

/* Frames. */

bool launcher_ipc_build_frame(launcher_ipc_writer *writer, uint8_t type,
			      uint64_t generation, const unsigned char *body,
			      size_t body_len)
{
	size_t payload_len;

	if (writer == NULL || (body == NULL && body_len > 0) ||
	    body_len > LAUNCHER_IPC_MAX_FRAME - LAUNCHER_IPC_FIXED_HEADER) {
		return false;
	}
	payload_len = LAUNCHER_IPC_FIXED_HEADER + body_len;
	launcher_ipc_writer_reset(writer);
	if (!launcher_ipc_writer_put_u32be(writer, (uint32_t)payload_len) ||
	    !launcher_ipc_writer_put_u8(writer, type) ||
	    !launcher_ipc_writer_put_u8(writer,
					(uint8_t)LAUNCHER_IPC_PROTOCOL_VERSION) ||
	    !launcher_ipc_writer_put_u8(writer, 0) ||
	    !launcher_ipc_writer_put_u8(writer, 0) ||
	    !launcher_ipc_writer_put_u64be(writer, generation) ||
	    !launcher_ipc_writer_put_bytes(writer, body, body_len)) {
		launcher_ipc_writer_reset(writer);
		return false;
	}
	return true;
}

bool launcher_ipc_send_all(int fd, const unsigned char *data, size_t len)
{
	size_t sent = 0;

	if (fd < 0 || (data == NULL && len > 0)) {
		return false;
	}
	while (sent < len) {
		ssize_t got = send(fd, data + sent, len - sent, MSG_NOSIGNAL);

		if (got < 0) {
			struct pollfd pfd;
			int rc;

			if (errno == EINTR) {
				continue;
			}
			if (errno != EAGAIN && errno != EWOULDBLOCK) {
				return false;
			}
			/* Non-blocking peer (daemon side): wait briefly
			 * for writability instead of failing the frame. */
			pfd.fd = fd;
			pfd.events = POLLOUT;
			pfd.revents = 0;
			rc = poll(&pfd, 1, 100);
			if (rc < 0 && errno != EINTR) {
				return false;
			}
			continue;
		}
		if (got == 0) {
			return false;
		}
		sent += (size_t)got;
	}
	return true;
}

/* Buffered receiver. */

struct launcher_ipc_receiver {
	unsigned char *data; /* owned buffer of unconsumed bytes */
	size_t len;
	size_t cap;
	unsigned char *frame; /* owned copy of the last popped payload body */
	size_t frame_len;
};

launcher_ipc_receiver *launcher_ipc_receiver_create(void)
{
	return calloc(1, sizeof(struct launcher_ipc_receiver));
}

void launcher_ipc_receiver_reset(launcher_ipc_receiver *receiver)
{
	if (receiver == NULL) {
		return;
	}
	receiver->len = 0;
	receiver->frame_len = 0;
}

void launcher_ipc_receiver_destroy(launcher_ipc_receiver *receiver)
{
	if (receiver == NULL) {
		return;
	}
	free(receiver->data);
	free(receiver->frame);
	free(receiver);
}

bool launcher_ipc_receiver_feed(launcher_ipc_receiver *receiver,
				const unsigned char *data, size_t len)
{
	unsigned char *grown;
	size_t needed;

	if (receiver == NULL || (data == NULL && len > 0)) {
		return false;
	}
	if (len > LAUNCHER_IPC_MAX_FRAME + 4 ||
	    receiver->len > LAUNCHER_IPC_MAX_FRAME + 4) {
		return false;
	}
	needed = receiver->len + len;
	if (needed > receiver->cap) {
		size_t capacity = receiver->cap != 0 ? receiver->cap : 256;

		while (capacity < needed) {
			capacity *= 2;
		}
		grown = launcher_reallocarray(receiver->data, capacity, 1);
		if (grown == NULL) {
			return false;
		}
		receiver->data = grown;
		receiver->cap = capacity;
	}
	if (len > 0) {
		memcpy(receiver->data + receiver->len, data, len);
	}
	receiver->len = needed;
	/* Early protocol check: a length prefix already buffered that
	 * exceeds the bound is a violation even before the full frame
	 * arrives; _next reports it, but refuse unbounded growth here
	 * by leaving the decision to _next. */
	return true;
}

int launcher_ipc_receiver_next(launcher_ipc_receiver *receiver,
			       uint8_t *out_type, uint64_t *out_generation,
			       const unsigned char **out_body,
			       size_t *out_len)
{
	uint32_t payload_len;
	uint8_t type;
	uint8_t version;
	uint8_t reserved[2];
	uint64_t generation;
	size_t i;

	if (receiver == NULL || out_type == NULL || out_generation == NULL ||
	    out_body == NULL || out_len == NULL) {
		return -1;
	}
	if (receiver->len < 4) {
		return 0;
	}
	payload_len = ((uint32_t)receiver->data[0] << 24) |
		      ((uint32_t)receiver->data[1] << 16) |
		      ((uint32_t)receiver->data[2] << 8) |
		      (uint32_t)receiver->data[3];
	if (payload_len < LAUNCHER_IPC_FIXED_HEADER ||
	    payload_len > LAUNCHER_IPC_MAX_FRAME) {
		return -1;
	}
	if (receiver->len < 4 + (size_t)payload_len) {
		return 0;
	}
	type = receiver->data[4];
	version = receiver->data[5];
	reserved[0] = receiver->data[6];
	reserved[1] = receiver->data[7];
	(void)reserved;
	if (version != (uint8_t)LAUNCHER_IPC_PROTOCOL_VERSION) {
		return -1;
	}
	generation = 0;
	for (i = 0; i < 8; i++) {
		generation = (generation << 8) |
			     (uint64_t)receiver->data[8 + i];
	}
	free(receiver->frame);
	receiver->frame = NULL;
	receiver->frame_len = (size_t)payload_len - LAUNCHER_IPC_FIXED_HEADER;
	if (receiver->frame_len > 0) {
		receiver->frame = malloc(receiver->frame_len);
		if (receiver->frame == NULL) {
			return -1;
		}
		memcpy(receiver->frame,
		       receiver->data + 4 + LAUNCHER_IPC_FIXED_HEADER,
		       receiver->frame_len);
	}
	/* Consume the frame. */
	memmove(receiver->data, receiver->data + 4 + payload_len,
		receiver->len - 4 - (size_t)payload_len);
	receiver->len -= 4 + (size_t)payload_len;
	*out_type = type;
	*out_generation = generation;
	*out_body = receiver->frame;
	*out_len = receiver->frame_len;
	return 1;
}
