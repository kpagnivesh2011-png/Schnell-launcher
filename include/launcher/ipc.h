#ifndef LAUNCHER_IPC_H
#define LAUNCHER_IPC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/socket.h>

#include "launcher/common.h"
#include "launcher/result.h"

/*
 * Daemon <-> UI-client IPC (plan §5.1, Milestone 6).
 *
 * Transport: one local Unix-domain stream socket per client
 * (default path $XDG_RUNTIME_DIR/launcher.sock, socket file mode
 * 0700, never TCP). The daemon serves one client at a time:
 * accept -> serve until disconnect -> accept the next.
 *
 * Wire format: every frame is
 *
 *   u32be payload_length                 (bytes after this field)
 *   u8    message_type
 *   u8    protocol_version               (LAUNCHER_IPC_PROTOCOL_VERSION)
 *   u16be reserved (0)
 *   u64be generation                     (client query generation;
 *                                         echoed back in RESULTS /
 *                                         ACK / ERROR for that query)
 *   body...                              (per message type, below)
 *
 * All integers are big-endian. Strings in bodies are u32be length +
 * raw bytes (no NUL terminator on the wire). Bounds are hard:
 * payload_length <= LAUNCHER_IPC_MAX_FRAME, queries <=
 * LAUNCHER_IPC_MAX_QUERY bytes, strings <= LAUNCHER_IPC_MAX_STRING
 * bytes, RESULTS count <= LAUNCHER_IPC_MAX_RESULTS. Oversized or
 * malformed frames are rejected (ERROR reply, then disconnect);
 * they never crash either side.
 *
 * Message bodies:
 *   HELLO      client->daemon  u32be desired_max_results (0 = default 8)
 *   HELLO_ACK  daemon->client  u32be server_max_results
 *   QUERY      client->daemon  string query text (<= MAX_QUERY)
 *   RESULTS    daemon->client  u32be count, then per entry:
 *                                u8 result_type, u8[3] zero padding,
 *                                u64be candidate_id,
 *                                string title, string subtitle,
 *                                string text (action payload: full
 *                                path for files, expression for the
 *                                calculator, search term for web,
 *                                looked-up term for dictionary)
 *                                [v1 extension, appended fields:
 *                                u32be catalogue_state, u64be
 *                                catalogue_revision, u32be
 *                                candidate_count — receivers must
 *                                tolerate them being absent (older
 *                                daemon) and present]
 *   ACTIVATE   client->daemon  u8 result_type, u8[3] zero padding,
 *                                u32be result_index (index into the
 *                                RESULTS list for `generation`),
 *                                u64be candidate_id,
 *                                string payload (calculator: the
 *                                formatted value to copy; web: the
 *                                search term; files/apps: may be "")
 *                                [v1 extension, appended fields:
 *                                u8 activation_action
 *                                (launcher_activation_action;
 *                                absent = NORMAL — receivers must
 *                                tolerate it being absent)]
 *   ACK        daemon->client  u8 result_type, u8[3] zero padding,
 *                                string payload (calculator: exact
 *                                formatted value for the clipboard;
 *                                dictionary: the definition, likewise
 *                                for the clipboard; otherwise the
 *                                launched target or "")
 *   ERROR      daemon->client  u32be error_code (launcher_ipc_error),
 *                                string human-readable message
 *   PING       client->daemon  (empty body)
 *   STATUS     daemon->client  u64be indexed_entries,
 *                                u64be snapshot_generation,
 *                                u32be candidate_count,
 *                                u32be index_state,
 *                                u32be watch_count
 *                                [v1 extension, appended fields:
 *                                u32be catalogue_state, u64be
 *                                catalogue_revision, u32be
 *                                pending_count — receivers must
 *                                tolerate them being absent]
 *
 * Generation mapping: the client assigns monotonically increasing
 * generations to QUERYs. The daemon submits to the search engine
 * under its own engine generations and maps the latest client
 * generation to the latest engine generation per connection; the
 * client's generation is echoed in RESULTS/ACK/ERROR. Superseded
 * client queries never produce RESULTS (the engine's depth-one
 * pending slot and generation cancellation drop them), and the UI
 * additionally ignores RESULTS whose generation is not its latest
 * submitted generation.
 */

#define LAUNCHER_IPC_PROTOCOL_VERSION 1u
#define LAUNCHER_IPC_MAX_FRAME 262144u /* 256 KiB payload, incl. fixed header */
#define LAUNCHER_IPC_MAX_QUERY 4096u
#define LAUNCHER_IPC_MAX_STRING 16384u
#define LAUNCHER_IPC_MAX_RESULTS 32u
#define LAUNCHER_IPC_DEFAULT_MAX_RESULTS 8u
#define LAUNCHER_IPC_FIXED_HEADER 12u /* type+version+reserved+generation */

typedef enum {
	LAUNCHER_IPC_HELLO = 1,
	LAUNCHER_IPC_HELLO_ACK = 2,
	LAUNCHER_IPC_QUERY = 3,
	LAUNCHER_IPC_RESULTS = 4,
	LAUNCHER_IPC_ACTIVATE = 5,
	LAUNCHER_IPC_ACK = 6,
	LAUNCHER_IPC_ERROR = 7,
	LAUNCHER_IPC_PING = 8,
	LAUNCHER_IPC_STATUS = 9
} launcher_ipc_message_type;

/* Catalogue completeness reported in RESULTS/STATUS extensions.
 * NOT_INITIALIZED is also the safe default when an older daemon
 * sends no extension: completeness is never claimed falsely. */
typedef enum {
	LAUNCHER_CATALOGUE_NOT_INITIALIZED = 0,
	LAUNCHER_CATALOGUE_INITIALIZING = 1,
	LAUNCHER_CATALOGUE_PARTIAL = 2,
	LAUNCHER_CATALOGUE_READY = 3,
	LAUNCHER_CATALOGUE_FAILED = 4
} launcher_catalogue_state;

typedef enum {
	LAUNCHER_IPC_ERR_NONE = 0,
	LAUNCHER_IPC_ERR_PROTOCOL = 1,	/* malformed/oversized/version */
	LAUNCHER_IPC_ERR_STALE = 2,	/* generation/index superseded */
	LAUNCHER_IPC_ERR_NOT_FOUND = 3,	/* unknown candidate */
	LAUNCHER_IPC_ERR_LAUNCH = 4,	/* activation spawn failed */
	LAUNCHER_IPC_ERR_INTERNAL = 5
} launcher_ipc_error;

/* Activation flavour carried by the ACTIVATE v1 extension byte.
 * NORMAL is plain (Enter) activation. SECONDARY is the alternate
 * activation (Alt+Space in the UI); the daemon dispatches it by
 * result type: applications open on the workspace below via
 * niri, files/directories open their containing folder, and the
 * synthesized types (calculator/web/dictionary) reject it. An
 * absent byte means NORMAL (older clients). */
typedef enum {
	LAUNCHER_ACTIVATION_NORMAL = 0,
	LAUNCHER_ACTIVATION_SECONDARY,
	LAUNCHER_ACTIVATION_COUNT /* sentinel, not a real action */
} launcher_activation_action;

/*
 * One result entry as sent in RESULTS (and received by the client):
 * strings are owned by the containing client object / message and
 * freed with the message; title/subtitle are display-ready (the
 * daemon shapes them: file subtitle is the parent path, calculator
 * subtitle is the expression, web title is the Google prompt).
 */
typedef struct {
	launcher_result_type type;
	uint64_t candidate_id;
	char *title;	/* owned */
	char *subtitle; /* owned, "" when none */
	char *text;	/* owned action payload */
} launcher_ipc_result;

/* Default socket path: $LAUNCHER_SOCK, else
 * $XDG_RUNTIME_DIR/launcher.sock, else /tmp/launcher-<uid>.sock.
 * False (buffer untouched content unspecified) when it does not fit. */
bool launcher_ipc_socket_path(char *buffer, size_t buffer_size);

/* ---- serialization helpers (shared by daemon and client) ---- */

typedef struct {
	unsigned char *data; /* owned */
	size_t len;
	size_t cap;
} launcher_ipc_writer;

void launcher_ipc_writer_init(launcher_ipc_writer *writer);
void launcher_ipc_writer_reset(launcher_ipc_writer *writer);
bool launcher_ipc_writer_put_u8(launcher_ipc_writer *writer, uint8_t value);
bool launcher_ipc_writer_put_u32be(launcher_ipc_writer *writer, uint32_t value);
bool launcher_ipc_writer_put_u64be(launcher_ipc_writer *writer, uint64_t value);
bool launcher_ipc_writer_put_bytes(launcher_ipc_writer *writer,
				   const void *bytes, size_t count);
/* u32be length + bytes; fails when len > LAUNCHER_IPC_MAX_STRING. */
bool launcher_ipc_writer_put_string(launcher_ipc_writer *writer,
				    const char *text, size_t len);

typedef struct {
	const unsigned char *data; /* borrowed */
	size_t len;
	size_t pos;
} launcher_ipc_reader;

void launcher_ipc_reader_init(launcher_ipc_reader *reader,
			      const unsigned char *data, size_t len);
bool launcher_ipc_reader_get_u8(launcher_ipc_reader *reader, uint8_t *out);
bool launcher_ipc_reader_get_u32be(launcher_ipc_reader *reader, uint32_t *out);
bool launcher_ipc_reader_get_u64be(launcher_ipc_reader *reader, uint64_t *out);
/* Borrowed view into the message (not NUL-terminated): length is
 * reported via *out_len; the caller copies if it needs a string. */
bool launcher_ipc_reader_get_bytes(launcher_ipc_reader *reader,
				   const unsigned char **out,
				   size_t *out_len);
bool launcher_ipc_reader_at_end(const launcher_ipc_reader *reader);

/*
 * Build one complete frame (length prefix included) in `writer`
 * (reset first; the caller owns writer.data afterwards). Body bytes
 * are type-specific and built with the helpers above.
 */
bool launcher_ipc_build_frame(launcher_ipc_writer *writer, uint8_t type,
			      uint64_t generation, const unsigned char *body,
			      size_t body_len);

/* Send all bytes (blocking fd). False on error/EOF. */
bool launcher_ipc_send_all(int fd, const unsigned char *data, size_t len);

/*
 * Buffered frame receiver for blocking/polling fds: feed bytes read
 * from the socket (launcher_ipc_receiver_feed) and call
 * launcher_ipc_receiver_next to pop complete frames. Payload bytes
 * handed out by _next are borrowed from the receiver and valid until
 * the next _feed/_next call.
 */
typedef struct launcher_ipc_receiver launcher_ipc_receiver;

launcher_ipc_receiver *launcher_ipc_receiver_create(void);
void launcher_ipc_receiver_destroy(launcher_ipc_receiver *receiver);
/* Drop all buffered bytes (session reset on reconnect: partial
 * frames and borrowed bodies from a dead connection must never
 * be delivered into the new session). Buffers are kept. */
void launcher_ipc_receiver_reset(launcher_ipc_receiver *receiver);
/* False on allocation failure or when the buffered payload already
 * exceeds LAUNCHER_IPC_MAX_FRAME (protocol violation). */
bool launcher_ipc_receiver_feed(launcher_ipc_receiver *receiver,
				const unsigned char *data, size_t len);
/* 1 = frame popped (out params set, body borrows receiver
 * storage), 0 = need more bytes,
 * -1 = protocol violation (oversized, bad version). */
int launcher_ipc_receiver_next(launcher_ipc_receiver *receiver,
			       uint8_t *out_type, uint64_t *out_generation,
			       const unsigned char **out_body,
			       size_t *out_len);

/* ---- client endpoint (src/client/ipc_client.c) ---- */

typedef struct launcher_ipc_client launcher_ipc_client;

typedef struct {
	uint64_t indexed_entries;
	uint64_t snapshot_generation;
	uint32_t candidate_count;
	uint32_t index_state;
	uint32_t watch_count;
	/* v1 extension fields (0 when the daemon sent none). */
	uint32_t catalogue_state; /* launcher_catalogue_state */
	uint64_t catalogue_revision;
	uint32_t pending_count;
} launcher_ipc_status;

/*
 * Create a client for `socket_path` (NULL = default path). No
 * connection is made yet; the UI drives connection attempts so it
 * can show itself while the daemon is still starting.
 */
launcher_ipc_client *launcher_ipc_client_create(const char *socket_path);
void launcher_ipc_client_destroy(launcher_ipc_client *client);

/* Socket fd for poll() (-1 when not connected). */
int launcher_ipc_client_fd(const launcher_ipc_client *client);
bool launcher_ipc_client_connected(const launcher_ipc_client *client);
bool launcher_ipc_client_hello_done(const launcher_ipc_client *client);
uint32_t launcher_ipc_client_server_max_results(
	const launcher_ipc_client *client);

/*
 * One non-blocking connection attempt (unix-domain connect is
 * effectively immediate). On ENOENT/ECONNREFUSED with auto_spawn,
 * the sibling `schnelld` next to this executable (or
 * $LAUNCHER_DAEMON_BIN) is spawned detached at most once per client
 * and the caller should retry. On success HELLO is queued.
 * True when connected (HELLO may still be in flight).
 */
bool launcher_ipc_client_try_connect(launcher_ipc_client *client,
				     bool auto_spawn);

/*
 * Drain available socket input without blocking and dispatch all
 * complete frames (RESULTS/ACK/ERROR/STATUS replace the pending
 * slots below). Safe to call when POLLIN is reported; also flushes
 * queued output. Sets the disconnected flag on EOF/error.
 */
void launcher_ipc_client_process(launcher_ipc_client *client);
bool launcher_ipc_client_disconnected(const launcher_ipc_client *client);

/* Queue a QUERY (generation is the client's). False when not
 * connected or text exceeds LAUNCHER_IPC_MAX_QUERY. */
bool launcher_ipc_client_send_query(launcher_ipc_client *client,
				    uint64_t generation, const char *text);

/* Queue an ACTIVATE for result `index` of generation `generation`
 * (legacy wire shape: no action extension byte, i.e. NORMAL). */
bool launcher_ipc_client_send_activate(launcher_ipc_client *client,
				       uint64_t generation,
				       const launcher_ipc_result *result,
				       uint32_t index, const char *payload);

/* Queue an ACTIVATE carrying an explicit launcher_activation_action
 * extension byte after the payload. False for an out-of-range
 * action, exactly as send_activate is for its other bad inputs. */
bool launcher_ipc_client_send_activate_with_action(
	launcher_ipc_client *client, uint64_t generation,
	const launcher_ipc_result *result, uint32_t index,
	const char *payload, launcher_activation_action action);

/* Queue a PING (STATUS reply lands in the status slot). */
bool launcher_ipc_client_send_ping(launcher_ipc_client *client);

/*
 * Take the newest RESULTS received since the last take. On true the
 * caller owns `out` (count entries with owned strings) and must
 * release them with launcher_ipc_results_free(). Generation is the
 * echoed client generation.
 */
bool launcher_ipc_client_take_results(launcher_ipc_client *client,
				      uint64_t *out_generation,
				      launcher_ipc_result **out,
				      size_t *out_count);

/* Completeness carried by the most recently received RESULTS
 * (valid from its arrival until the next RESULTS; pair with
 * take_results). False when that RESULTS had no extension fields
 * (older daemon): callers must not treat the default state as
 * ready. Outputs may be NULL individually. */
bool launcher_ipc_client_results_completeness(
	const launcher_ipc_client *client, uint32_t *out_catalogue_state,
	uint64_t *out_catalogue_revision, uint32_t *out_candidate_count);
void launcher_ipc_results_free(launcher_ipc_result *results, size_t count);

/* Take a pending ACK (payload owned by caller, free() it). */
bool launcher_ipc_client_take_ack(launcher_ipc_client *client,
				  uint64_t *out_generation,
				  launcher_result_type *out_type,
				  char **out_payload);

/* Take a pending ERROR (message owned by caller, free() it). */
bool launcher_ipc_client_take_error(launcher_ipc_client *client,
				    uint64_t *out_generation,
				    uint32_t *out_code, char **out_message);

/* Copy of the newest STATUS received (valid until next STATUS). */
bool launcher_ipc_client_status(const launcher_ipc_client *client,
				launcher_ipc_status *out_status);

/*
 * Blocking convenience used by tests/tools (never by the UI event
 * loop): connect (with auto-spawn when requested), wait for
 * HELLO_ACK, bounded by timeout_ms. False on timeout/failure.
 */
bool launcher_ipc_client_connect_blocking(launcher_ipc_client *client,
					  bool auto_spawn, int timeout_ms);

#endif /* LAUNCHER_IPC_H */
