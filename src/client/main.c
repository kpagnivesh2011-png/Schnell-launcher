/*
 * schnell (UI client) entry point: thin main over the Wayland
 * UI in src/ui/. The compositor invokes this binary (e.g. a
 * niri keybind); it shows the search surface, talks to schnelld
 * over IPC, and exits on activation or Escape. If the daemon is
 * not running it is auto-started (sibling binary) in the
 * background while the empty UI is already on screen.
 *
 * Single instance: before any Wayland surface exists, this
 * process takes the instance lock (instance.c). When a window
 * is already open the lock is held, so this invocation just
 * wakes the existing window to re-focus it and exits — no
 * duplicate windows stacking up.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "launcher/config.h"
#include "../ui/ui.h"

static void usage(FILE *out)
{
	fprintf(out,
		"Usage: schnell [--version|--help]\n"
		"  Opens the Wayland search surface and connects to\n"
		"  schnelld over $XDG_RUNTIME_DIR/launcher.sock\n"
		"  (auto-starting it when needed). Running it again\n"
		"  while open just focuses the existing window.\n"
		"Environment: LAUNCHER_SOCK, LAUNCHER_DAEMON_BIN, "
		"LAUNCHER_UI_STATE\n");
}

int main(int argc, char **argv)
{
	launcher_ui *ui;
	int exit_code;

	if (argc == 2 && strcmp(argv[1], "--version") == 0) {
		printf("schnell %s\n", LAUNCHER_VERSION_STRING);
		return 0;
	}
	if (argc == 2 &&
	    (strcmp(argv[1], "--help") == 0 || strcmp(argv[1], "-h") == 0)) {
		usage(stdout);
		return 0;
	}
	if (argc != 1) {
		usage(stderr);
		return 2;
	}

	ui = calloc(1, sizeof(*ui));
	if (ui == NULL) {
		fprintf(stderr, "schnell: out of memory\n");
		return 1;
	}
	{
		bool already_running = false;

		if (!launcher_ui_instance_try_acquire(&ui->instance,
						      &already_running)) {
			if (already_running) {
				/* A window is already open: wake
				 * it to re-focus and exit without
				 * creating a second surface (which
				 * would also queue on the daemon's
				 * backlog until the first closed). */
				(void)launcher_ui_instance_wake_existing();
				free(ui);
				return 0;
			}
			/* Guard unavailable: fail open (ui->instance
			 * stays NULL) rather than refuse to launch. */
		}
	}
	if (!ui_init(ui)) {
		fprintf(stderr, "schnell: failed to initialise "
				"(is a Wayland compositor running?)\n");
		ui_destroy(ui);
		free(ui);
		return 1;
	}
	exit_code = ui_run(ui);
	ui_destroy(ui);
	free(ui);
	return exit_code;
}
