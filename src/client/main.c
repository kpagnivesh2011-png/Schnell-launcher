/*
 * launcher (UI client) entry point: thin main over the Wayland
 * UI in src/ui/. The compositor invokes this binary (e.g. a
 * niri keybind); it shows the search surface, talks to launcherd
 * over IPC, and exits on activation or Escape. If the daemon is
 * not running it is auto-started (sibling binary) in the
 * background while the empty UI is already on screen.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "launcher/config.h"
#include "../ui/ui.h"

static void usage(FILE *out)
{
	fprintf(out,
		"Usage: launcher [--version|--help]\n"
		"  Opens the Wayland search surface and connects to\n"
		"  launcherd over $XDG_RUNTIME_DIR/launcher.sock\n"
		"  (auto-starting it when needed).\n"
		"Environment: LAUNCHER_SOCK, LAUNCHER_DAEMON_BIN\n");
}

int main(int argc, char **argv)
{
	launcher_ui *ui;
	int exit_code;

	if (argc == 2 && strcmp(argv[1], "--version") == 0) {
		printf("launcher %s\n", LAUNCHER_VERSION_STRING);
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
		fprintf(stderr, "launcher: out of memory\n");
		return 1;
	}
	if (!ui_init(ui)) {
		fprintf(stderr, "launcher: failed to initialise "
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
