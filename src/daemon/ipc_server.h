#ifndef LAUNCHER_DAEMON_IPC_SERVER_H
#define LAUNCHER_DAEMON_IPC_SERVER_H

#include <stdatomic.h>
#include <stdbool.h>

#include "launcher/ipc.h"
#include "service.h"

/*
 * Daemon IPC server (internal): binds the Unix socket at
 * `socket_path` (mode 0700), then serves one client at a time
 * until *stop_requested is set (polled every ~20 ms so shutdown
 * via signal is prompt). A stale socket file from a dead daemon
 * is unlinked before bind; a live second daemon fails to bind.
 * Returns false when setup fails (already logged).
 * `stop_requested` is an _Atomic bool so a signal handler can
 * set it safely (lock-free atomic stores are async-signal-safe).
 */
bool launcher_ipc_server_serve(launcher_daemon_service *service,
			       const char *socket_path,
			       _Atomic bool *stop_requested);

#endif /* LAUNCHER_DAEMON_IPC_SERVER_H */
