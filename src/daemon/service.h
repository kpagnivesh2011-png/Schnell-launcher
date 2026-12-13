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
 * Google activation never uses xdg-open / the default browser:
 * it locates the "helium.desktop" record through the normal
 * application discovery and launches it with the Google URL as
 * the launch target (%U expansion, or an appended argv element
 * when the entry has no URI code). Only when no usable Helium
 * desktop entry exists does it fall back to spawning
 * "helium-browser" then "helium" directly with the URL as a
 * separate argv element. The URL is never part of a shell string.
 */
typedef struct launcher_daemon_service launcher_daemon_service;

typedef struct {
	const char *db_path; /* NULL -> XDG cache launcher/index.sqlite */
	const char *const *roots; /* NULL/0 -> $HOME */
	size_t root_count;
	const char *const *application_dirs; /* NULL/0 -> standard XDG */
	size_t application_dir_count;
	/* Overrides for tests: desktop ID treated as the Helium entry
	 * (default "helium.desktop"). */
	const char *helium_desktop_id;
} launcher_daemon_service_config;

launcher_daemon_service *launcher_daemon_service_create(
	const launcher_daemon_service_config *config);
void launcher_daemon_service_destroy(launcher_daemon_service *service);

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
 * Also refreshes the candidate catalogue when the index snapshot
 * generation changed, and re-runs the current query after such a
 * refresh so the client picks up index updates live.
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
 */
int launcher_daemon_service_activate(launcher_daemon_service *service,
				     uint64_t client_generation,
				     launcher_result_type type,
				     uint32_t index, uint64_t candidate_id,
				     const char *payload,
				     launcher_result_type *out_type,
				     char **out_payload, uint32_t *out_error,
				     char **out_message);

/* Latest index/status snapshot for STATUS replies. */
void launcher_daemon_service_status(launcher_daemon_service *service,
				    launcher_ipc_status *out_status);

/* Number of candidates currently registered in the engine. */
size_t launcher_daemon_service_candidate_count(
	const launcher_daemon_service *service);

#endif /* LAUNCHER_DAEMON_SERVICE_H */
