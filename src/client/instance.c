/*
 * Single-instance guard for the schnell GUI: see instance.h.
 * The holder keeps an exclusive flock for its whole lifetime
 * and polls the control datagram socket; extra invocations
 * wake it and exit instead of stacking up windows (each of
 * which would otherwise queue on the daemon's listen backlog
 * and resurrect after the first window closed).
 */

#include "instance.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "launcher/ipc.h"
#include "launcher/logging.h"
#include "launcher/memory.h"

#define INSTANCE_WAKE_ATTEMPTS 25 /* ~250 ms worst case, see below */
#define INSTANCE_WAKE_DELAY_MS 10

struct launcher_ui_instance {
	int lock_fd;
	int control_fd;
	char *control_path; /* owned; unlinked on release */
};

bool launcher_ui_instance_paths(char *lock_path, size_t lock_size,
				char *control_path, size_t control_size)
{
	char socket_path[512];
	size_t len;
	int written;

	if (!launcher_ipc_socket_path(socket_path, sizeof(socket_path))) {
		return false;
	}
	len = strlen(socket_path);
	if (lock_path != NULL) {
		if (lock_size < len + sizeof(".ui.lock")) {
			return false;
		}
		written = snprintf(lock_path, lock_size, "%s.ui.lock",
				   socket_path);
		if (written < 0 || (size_t)written >= lock_size) {
			return false;
		}
	}
	if (control_path != NULL) {
		struct sockaddr_un address;

		if (len + sizeof(".ui") > sizeof(address.sun_path)) {
			return false;
		}
		if (control_size < len + sizeof(".ui")) {
			return false;
		}
		written = snprintf(control_path, control_size, "%s.ui",
				   socket_path);
		if (written < 0 || (size_t)written >= control_size) {
			return false;
		}
	}
	return true;
}

static bool fill_control_address(const char *control_path,
				 struct sockaddr_un *address)
{
	size_t len = strlen(control_path);

	if (len >= sizeof(address->sun_path)) {
		return false;
	}
	memset(address, 0, sizeof(*address));
	address->sun_family = AF_UNIX;
	memcpy(address->sun_path, control_path, len + 1);
	return true;
}

bool launcher_ui_instance_try_acquire(launcher_ui_instance **out,
				      bool *already_running)
{
	char lock_path[512];
	char control_path[512];
	struct sockaddr_un address;
	launcher_ui_instance *instance;
	mode_t saved_umask;
	int control_fd;

	if (already_running != NULL) {
		*already_running = false;
	}
	if (out == NULL) {
		return false;
	}
	*out = NULL;
	if (!launcher_ui_instance_paths(lock_path, sizeof(lock_path),
					control_path, sizeof(control_path))) {
		LAUNCHER_LOG_WARN("instance: cannot derive runtime paths; "
				  "running without single-instance guard");
		return false;
	}

	instance = launcher_calloc(1, sizeof(*instance));
	if (instance == NULL) {
		return false;
	}
	instance->lock_fd = -1;
	instance->control_fd = -1;

	/* O_CLOEXEC is load-bearing: the UI auto-spawns schnelld
	 * while holding this lock, and an inherited fd would keep
	 * the flock held (same open file description) after the UI
	 * exits, making every later launch take the wake-and-exit
	 * path with no window. */
	instance->lock_fd = open(lock_path, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
	if (instance->lock_fd < 0) {
		LAUNCHER_LOG_WARN("instance: cannot open lock file %s: %s",
				  lock_path, strerror(errno));
		launcher_ui_instance_release(instance);
		return false;
	}
	if (flock(instance->lock_fd, LOCK_EX | LOCK_NB) != 0) {
		if (errno == EWOULDBLOCK) {
			if (already_running != NULL) {
				*already_running = true;
			}
		} else {
			LAUNCHER_LOG_WARN("instance: flock failed: %s",
					  strerror(errno));
		}
		launcher_ui_instance_release(instance);
		return false;
	}

	/* We hold the lock, so any existing socket file is stale
	 * (from a dead holder). Bind the wakeup socket; user-only
	 * like the daemon socket (mode 0700 via umask). */
	unlink(control_path);
	if (!fill_control_address(control_path, &address)) {
		launcher_ui_instance_release(instance);
		return false;
	}
	control_fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC,
			    0);
	if (control_fd < 0) {
		LAUNCHER_LOG_WARN("instance: socket() failed: %s",
				  strerror(errno));
		launcher_ui_instance_release(instance);
		return false;
	}
	saved_umask = umask(0077);
	if (bind(control_fd, (struct sockaddr *)&address,
		 sizeof(address)) != 0) {
		int saved_errno = errno;

		umask(saved_umask);
		close(control_fd);
		LAUNCHER_LOG_WARN("instance: cannot bind %s: %s",
				  control_path, strerror(saved_errno));
		launcher_ui_instance_release(instance);
		return false;
	}
	umask(saved_umask);
	chmod(control_path, 0700);

	instance->control_fd = control_fd;
	instance->control_path = launcher_strdup(control_path);
	if (instance->control_path == NULL) {
		launcher_ui_instance_release(instance);
		return false;
	}
	*out = instance;
	return true;
}

int launcher_ui_instance_fd(const launcher_ui_instance *instance)
{
	return instance != NULL ? instance->control_fd : -1;
}

bool launcher_ui_instance_wake_existing(void)
{
	char control_path[512];
	struct sockaddr_un address;
	struct timespec delay;
	int fd;
	int attempt;

	if (!launcher_ui_instance_paths(NULL, 0, control_path,
					sizeof(control_path)) ||
	    !fill_control_address(control_path, &address)) {
		return false;
	}
	fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (fd < 0) {
		return false;
	}
	delay.tv_sec = 0;
	delay.tv_nsec = INSTANCE_WAKE_DELAY_MS * 1000000L;
	/* The holder takes the lock before binding, so a peer
	 * racing its startup can find no socket yet; retry
	 * briefly instead of losing the wake-up. */
	for (attempt = 0; attempt < INSTANCE_WAKE_ATTEMPTS; attempt++) {
		ssize_t sent = sendto(fd, "F", 1, 0,
				      (struct sockaddr *)&address,
				      sizeof(address));

		if (sent == 1) {
			close(fd);
			return true;
		}
		if (errno != ENOENT && errno != ECONNREFUSED) {
			break;
		}
		if (attempt + 1 < INSTANCE_WAKE_ATTEMPTS) {
			(void)nanosleep(&delay, NULL);
		}
	}
	close(fd);
	return false;
}

bool launcher_ui_instance_handle_wakeup(launcher_ui_instance *instance)
{
	char buffer[64];
	bool woke = false;

	if (instance == NULL || instance->control_fd < 0) {
		return false;
	}
	for (;;) {
		ssize_t got = recv(instance->control_fd, buffer,
				   sizeof(buffer), 0);

		if (got > 0) {
			woke = true;
			continue;
		}
		if (got < 0 && errno == EINTR) {
			continue;
		}
		break; /* EAGAIN: drained */
	}
	return woke;
}

void launcher_ui_instance_release(launcher_ui_instance *instance)
{
	if (instance == NULL) {
		return;
	}
	if (instance->control_fd >= 0) {
		close(instance->control_fd);
	}
	/* Unlink before dropping the lock so the next holder
	 * never binds over a socket file still owned by us. The
	 * lock file intentionally stays (see instance.h). */
	if (instance->control_path != NULL) {
		unlink(instance->control_path);
		free(instance->control_path);
	}
	if (instance->lock_fd >= 0) {
		close(instance->lock_fd); /* releases the flock */
	}
	free(instance);
}
