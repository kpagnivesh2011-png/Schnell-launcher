/*
 * Tests for the single-instance guard (src/client/instance.c):
 * a second schnell invocation must find the first one's lock,
 * wake it via the control socket, and exit without a window.
 * Breaks caught: lock not actually held (second acquire
 * succeeds -> duplicate windows), wake datagram not delivered
 * or not drained, lock/control socket not released on
 * release (stale state blocks the next launch), and paths
 * ignoring LAUNCHER_SOCK.
 */

#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

#include "../src/client/instance.h"

static int failures;

#define CHECK(condition)                                                   \
	do {                                                               \
		if (!(condition)) {                                      \
			fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__,    \
				__LINE__, #condition);                   \
			failures++;                                      \
		}                                                        \
	} while (0)

static char sock_path[256];
static char lock_path[300];
static char control_path[300];

/* Poll `fd` readable within the timeout (the wake datagram is
 * queued synchronously by sendto, so this should be instant). */
static bool wait_readable(int fd)
{
	struct pollfd pfd;

	pfd.fd = fd;
	pfd.events = POLLIN;
	pfd.revents = 0;
	return poll(&pfd, 1, 1000) > 0 &&
	       (pfd.revents & POLLIN) != 0;
}

static void test_paths(void)
{
	char lock_buffer[300];
	char control_buffer[300];

	/* Hand-derived expectations: the instance paths are the
	 * daemon socket path with fixed suffixes appended. */
	CHECK(launcher_ui_instance_paths(lock_buffer, sizeof(lock_buffer),
					 control_buffer,
					 sizeof(control_buffer)));
	CHECK(strcmp(lock_buffer, lock_path) == 0);
	CHECK(strcmp(control_buffer, control_path) == 0);
	/* Too-small buffers fail instead of truncating. */
	CHECK(!launcher_ui_instance_paths(lock_buffer, 4, control_buffer,
					  sizeof(control_buffer)));
	CHECK(!launcher_ui_instance_paths(lock_buffer, sizeof(lock_buffer),
					  control_buffer, 4));
}

static void test_contention_and_wakeup(void)
{
	launcher_ui_instance *first = NULL;
	launcher_ui_instance *second = NULL;
	bool already_running = false;

	CHECK(launcher_ui_instance_try_acquire(&first, &already_running));
	CHECK(first != NULL);
	CHECK(!already_running);
	CHECK(launcher_ui_instance_fd(first) >= 0);
	/* The control fd must not leak into the auto-spawned
	 * daemon (spawn_daemon relies on close-on-exec). */
	CHECK((fcntl(launcher_ui_instance_fd(first), F_GETFD) &
	       FD_CLOEXEC) != 0);
	/* Nothing wakes a freshly acquired instance. */
	CHECK(!launcher_ui_instance_handle_wakeup(first));

	/* Second acquire in the same process: flock is per open
	 * file description, so this conflicts with the first. */
	already_running = false;
	CHECK(!launcher_ui_instance_try_acquire(&second,
						&already_running));
	CHECK(second == NULL);
	CHECK(already_running);

	/* The wake-up a second invocation sends is delivered
	 * exactly once: handle_wakeup drains pending datagrams. */
	CHECK(launcher_ui_instance_wake_existing());
	CHECK(wait_readable(launcher_ui_instance_fd(first)));
	CHECK(launcher_ui_instance_handle_wakeup(first));
	CHECK(!launcher_ui_instance_handle_wakeup(first));

	/* Two rapid wake-ups coalesce into one reported wake. */
	CHECK(launcher_ui_instance_wake_existing());
	CHECK(launcher_ui_instance_wake_existing());
	CHECK(wait_readable(launcher_ui_instance_fd(first)));
	CHECK(launcher_ui_instance_handle_wakeup(first));
	CHECK(!launcher_ui_instance_handle_wakeup(first));

	/* Release frees the lock: the next launch acquires. */
	launcher_ui_instance_release(first);
	first = NULL;
	already_running = false;
	CHECK(launcher_ui_instance_try_acquire(&first, &already_running));
	CHECK(first != NULL);
	CHECK(!already_running);
	launcher_ui_instance_release(first);
}

/* Regression: the UI auto-spawns schnelld while holding the
 * instance lock. If the lock fd lacks FD_CLOEXEC, the daemon
 * inherits the open file description and keeps the flock held
 * after the UI exits, so every later launch silently exits via
 * the wake path with no window. The probe child (this binary
 * re-exec'd) must be able to acquire once the parent releases;
 * with the leak it never can (its own inherited fd holds it). */
static void test_lock_not_inherited_by_spawned_child(void)
{
	launcher_ui_instance *first = NULL;
	bool already_running = false;
	char *const probe_argv[] = {(char *)"/proc/self/exe",
				    (char *)"--probe-lock", NULL};
	pid_t pid = 0;
	int status = 0;
	struct timespec delay = {0, 300000000L};

	CHECK(launcher_ui_instance_try_acquire(&first, &already_running));
	CHECK(first != NULL && !already_running);
	CHECK(posix_spawnp(&pid, "/proc/self/exe", NULL, NULL, probe_argv,
			   environ) == 0);
	nanosleep(&delay, NULL); /* let the probe exec and inherit */
	launcher_ui_instance_release(first);
	CHECK(waitpid(pid, &status, 0) == pid);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static void test_null_safety(void)
{
	CHECK(launcher_ui_instance_fd(NULL) == -1);
	CHECK(!launcher_ui_instance_handle_wakeup(NULL));
	launcher_ui_instance_release(NULL); /* must not crash */
}

int main(int argc, char **argv)
{
	if (argc > 1 && strcmp(argv[1], "--probe-lock") == 0) {
		/* Retry until the parent holder releases (or fail
		 * after ~5 s). Exit 0 = acquired, 2 = unexpected
		 * error, 3 = still locked (fd leaked across exec). */
		int attempt;

		for (attempt = 0; attempt < 500; attempt++) {
			launcher_ui_instance *probe = NULL;
			bool running = false;
			struct timespec tick = {0, 10000000L};

			if (launcher_ui_instance_try_acquire(&probe,
							     &running)) {
				launcher_ui_instance_release(probe);
				return 0;
			}
			if (!running) {
				return 2;
			}
			nanosleep(&tick, NULL);
		}
		return 3;
	}

	snprintf(sock_path, sizeof(sock_path),
		 "/tmp/schnell-instance-test-%ld.sock", (long)getpid());
	snprintf(lock_path, sizeof(lock_path), "%s.ui.lock", sock_path);
	snprintf(control_path, sizeof(control_path), "%s.ui", sock_path);

	/* Isolate from any real schnell window/daemon: instance
	 * paths derive from LAUNCHER_SOCK. */
	setenv("LAUNCHER_SOCK", sock_path, 1);
	unlink(lock_path);
	unlink(control_path);

	test_paths();
	test_contention_and_wakeup();
	test_lock_not_inherited_by_spawned_child();
	test_null_safety();

	unsetenv("LAUNCHER_SOCK");
	/* The lock file itself is intentionally left by release()
	 * (unlinking it would race the flock); clean up here. */
	unlink(lock_path);
	unlink(control_path);

	if (failures != 0) {
		fprintf(stderr, "%d check(s) failed\n", failures);
		return 1;
	}
	printf("test_instance: all checks passed\n");
	return 0;
}
