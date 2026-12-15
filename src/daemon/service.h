#ifndef LAUNCHER_DAEMON_SERVICE_H
#define LAUNCHER_DAEMON_SERVICE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "launcher/ipc.h"

/*
 * Daemon service (internal): owns the index system, application
 * catalogue and search engine, and turns client QUERYs into
 * RESULTS and ACTIVATEs into safe launches (plan §5.1, §11/§16
 * Milestones 6-7). Used only by the daemon's IPC server thread;
 * the index coordinator and search worker are the only other
 * threads, exactly as in tools/launcher_cli.c (whose reload
 * pattern this follows).
 *
 * Google activation opens the built Google URL with the system
 * default browser via launcher_web_open_url() (xdg-open,
 * posix_spawnp, argv only, http(s)-validated). The URL is never
 * part of a shell string.
 */
typedef struct launcher_daemon_service launcher_daemon_service;

typedef struct {
	const char *db_path; /* NULL -> XDG cache launcher/index.sqlite */
	const char *recent_db_path; /* NULL -> <db_path>.recent */
	const char *const *roots; /* NULL/0 -> $HOME */
	size_t root_count;
	const char *const *application_dirs; /* NULL/0 -> standard XDG */
	size_t application_dir_count;
} launcher_daemon_service_config;

launcher_daemon_service *launcher_daemon_service_create(
	const launcher_daemon_service_config *config);
void launcher_daemon_service_destroy(launcher_daemon_service *service);

/*
 * Client session lifecycle (called by the IPC server on
 * accept/disconnect): begin resets all per-client state (current
 * query, generation mapping, cached RESULTS) so a reconnecting
 * client can never receive the previous session's results, and
 * end clears it again. poll_results() delivers nothing while no
 * session is active. Catalogue state is global and unaffected.
 */
void launcher_daemon_service_begin_session(launcher_daemon_service *service);
void launcher_daemon_service_end_session(launcher_daemon_service *service);

/*
 * Submit a client query for `client_generation`. Returns false on
 * error (empty engine generation). Only the latest query is kept;
 * the search engine supersedes older work itself.
 */
bool launcher_daemon_service_query(launcher_daemon_service *service,
				   uint64_t client_generation,
				   const char *text);

/*
 * Non-blocking: if the engine has published results for the
 * latest submitted client query (and they were not sent yet),
 * copy them into the service's last-results cache and encode a
 * RESULTS frame body into `out_body` (caller owns out_body data
 * via the writer: build the frame with launcher_ipc_build_frame
 * using the echoed client generation). Returns 1 when a frame
 * body was produced, 0 when nothing new is ready, -1 on error.
 * Also applies a prepared catalogue delta (prepared off-thread
 * by the sync thread from DB changelog entries) when the engine
 * is between searches, re-running the current query afterwards
 * so the client picks up index updates live. Performs no
 * status measurement; STATUS replies are the only caller of
 * the expensive status path.
 */
int launcher_daemon_service_poll_results(launcher_daemon_service *service,
					 launcher_ipc_writer *out_body,
					 uint64_t *out_client_generation);

/*
 * Dispatch an ACTIVATE against the last RESULTS sent for
 * `client_generation`. On success returns 1 and fills *out_type /
 * *out_payload (owned; calculator gets the exact formatted value,
 * other types get the launched target or ""). On failure returns
 * 0 with *out_error set to a launcher_ipc_error code and
 * *out_message owned.
 *
 * `action` is the wire activation flavour: NORMAL is plain
 * activation. SECONDARY (Alt+Space) opens applications on the
 * workspace below via niri, files/directories at their
 * containing folder, and is rejected for the synthesized types.
 */
int launcher_daemon_service_activate(launcher_daemon_service *service,
				     uint64_t client_generation,
				     launcher_result_type type,
				     uint32_t index, uint64_t candidate_id,
				     const char *payload,
				     launcher_activation_action action,
				     launcher_result_type *out_type,
				     char **out_payload, uint32_t *out_error,
				     char **out_message);

/* Latest index/status snapshot for STATUS replies. */
void launcher_daemon_service_status(launcher_daemon_service *service,
				    launcher_ipc_status *out_status);

/* Cheap atomic read of the last derived catalogue completeness
 * state (launcher_catalogue_state); refreshed whenever the
 * serving/status paths derive it. For transition detection in
 * the IPC server loop (STATUS pushes). */
uint32_t launcher_daemon_service_catalogue_state(
	const launcher_daemon_service *service);

/*
 * Notification fds for the serving loop's poll(): the engine fd
 * becomes readable when new results are published; the catalogue
 * fd becomes readable when a prepared catalogue delta is waiting
 * to be applied. Drain either with read() until EAGAIN. -1 when
 * unavailable. Owned by the service; do not use after destroy.
 */
int launcher_daemon_service_results_notification_fd(
	const launcher_daemon_service *service);
int launcher_daemon_service_catalogue_notification_fd(
	const launcher_daemon_service *service);

/* Number of candidates currently registered in the engine. */
size_t launcher_daemon_service_candidate_count(
	const launcher_daemon_service *service);

#endif /* LAUNCHER_DAEMON_SERVICE_H */
