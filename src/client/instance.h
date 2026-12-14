#ifndef LAUNCHER_CLIENT_INSTANCE_H
#define LAUNCHER_CLIENT_INSTANCE_H

#include <stdbool.h>
#include <stddef.h>

/*
 * Single-instance guard for the schnell GUI (internal).
 *
 * Only one UI window may exist at a time: the first invocation
 * takes an exclusive flock on a lockfile and binds a wakeup
 * datagram socket next to the daemon socket (both paths derive
 * from launcher_ipc_socket_path(), so LAUNCHER_SOCK isolates
 * parallel setups just like the daemon socket). A second
 * invocation finds the lock held, sends a wake datagram via
 * launcher_ui_instance_wake_existing(), and exits without
 * creating a Wayland surface; the first instance's poll loop
 * sees launcher_ui_instance_fd() readable and re-focuses its
 * existing window (state such as the query is untouched).
 *
 * The lock is released by the OS when the holding process
 * exits or dies, so there is no stale pidfile to recover from;
 * a crashed holder's control socket file is unlinked by the
 * next acquirer (which holds the lock, so no live owner races).
 */
typedef struct launcher_ui_instance launcher_ui_instance;

/* Derive lockfile/control-socket paths from the daemon socket
 * path: "<sock>.ui.lock" and "<sock>.ui". Either output may be
 * NULL to skip it. False when the daemon path is unavailable,
 * a requested buffer is too small, or the control path would
 * not fit in sockaddr_un.sun_path. */
bool launcher_ui_instance_paths(char *lock_path, size_t lock_size,
				char *control_path, size_t control_size);

/* Try to become the single instance. On success *out is a new
 * handle the caller owns (release with
 * launcher_ui_instance_release()). When another instance holds
 * the lock, returns false with *already_running true and *out
 * NULL. Any other failure (paths too long, IO error) also
 * returns false with *already_running false: callers should
 * fail open and launch normally rather than refuse to start. */
bool launcher_ui_instance_try_acquire(launcher_ui_instance **out,
				      bool *already_running);

/* Control socket fd for poll() (-1 when instance is NULL). */
int launcher_ui_instance_fd(const launcher_ui_instance *instance);

/* Send one wake datagram to the running instance. Bounded
 * retry tolerates racing a just-started holder that has the
 * lock but has not bound the socket yet. False when no
 * instance answers (it may have just exited). */
bool launcher_ui_instance_wake_existing(void);

/* Drain pending wake datagrams without blocking. True when
 * at least one arrived since the last call (rapid repeats
 * coalesce into one true). */
bool launcher_ui_instance_handle_wakeup(launcher_ui_instance *instance);

/* Close fds and unlink the control socket, releasing the
 * lock. NULL/repeat-safe; the lock file itself is left behind
 * (unlinking it would break flock exclusion for new openers). */
void launcher_ui_instance_release(launcher_ui_instance *instance);

#endif /* LAUNCHER_CLIENT_INSTANCE_H */
