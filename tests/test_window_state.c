/*
 * Tests for launcher/window_state.h: position clamping, drag
 * delta math (surface-local coordinates, no drift at clamped
 * edges), and the on-disk window-state file. All expected
 * values are hand-derived literals.
 */

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "launcher/window_state.h"

static int failures;

#define CHECK(condition)                                                   \
	do {                                                               \
		if (!(condition)) {                                      \
			fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__,    \
				__LINE__, #condition);                   \
			failures++;                                      \
		}                                                        \
	} while (0)

static bool write_text(const char *path, const char *text)
{
	FILE *fp = fopen(path, "w");

	if (fp == NULL) {
		return false;
	}
	if (fputs(text, fp) == EOF) {
		fclose(fp);
		return false;
	}
	return fclose(fp) == 0;
}

static void test_clamp(void)
{
	int x = -1;
	int y = -1;

	/* Inside bounds: unchanged. */
	launcher_window_clamp_position(100, 50, 600, 200, 1920, 1080, &x,
				       &y);
	CHECK(x == 100 && y == 50);
	/* Negative: clamped to the corner. */
	launcher_window_clamp_position(-5, -9, 600, 200, 1920, 1080, &x,
				       &y);
	CHECK(x == 0 && y == 0);
	/* Past the far edges: whole window kept inside the output. */
	launcher_window_clamp_position(5000, 5000, 600, 200, 1920, 1080, &x,
				       &y);
	CHECK(x == 1320 && y == 880);
	/* Window wider than the output: pinned to 0 on that axis. */
	launcher_window_clamp_position(10, 10, 600, 200, 400, 1080, &x, &y);
	CHECK(x == 0 && y == 10);
	/* Unknown output (0x0): only the negative clamp applies. */
	launcher_window_clamp_position(-3, 7, 600, 200, 0, 0, &x, &y);
	CHECK(x == 0 && y == 7);
	/* Exactly at the far edge stays. */
	launcher_window_clamp_position(1320, 880, 600, 200, 1920, 1080, &x,
				       &y);
	CHECK(x == 1320 && y == 880);
}

static void test_drag(void)
{
	launcher_window_drag drag;
	int x = -1;
	int y = -1;

	memset(&drag, 0, sizeof(drag));
	/* Grabbed at local (50,10) of a window at (100,100). Locals
	 * stay relative to this drag-begin origin for the whole
	 * drag (measured on niri: they never rebase when the
	 * surface moves), so position is absolute:
	 * pos = begin_pos + (latest - grab). */
	launcher_window_drag_begin(&drag, 100, 100, 50.0, 10.0);
	CHECK(drag.active);
	CHECK(launcher_window_drag_motion(&drag, 60.0, 10.0, 600, 200,
					  1920, 1080, &x, &y));
	CHECK(x == 110 && y == 100);
	CHECK(launcher_window_drag_motion(&drag, 65.0, 25.0, 600, 200,
					  1920, 1080, &x, &y));
	CHECK(x == 115 && y == 115);
	/* Slam into the right edge: clamped to 1920-600=1320. */
	CHECK(launcher_window_drag_motion(&drag, 5000.0, 10.0, 600, 200,
					  1920, 1080, &x, &y));
	CHECK(x == 1320 && y == 100);
	/* Same physical spot again: still clamped, no drift. */
	CHECK(!launcher_window_drag_motion(&drag, 5000.0, 10.0, 600, 200,
					   1920, 1080, &x, &y));
	CHECK(x == 1320 && y == 100);
	/* Backing off: the window leaves the clamp exactly when
	 * the computed position re-enters (local 1270 -> 1320),
	 * then tracks 1:1. */
	CHECK(!launcher_window_drag_motion(&drag, 1270.0, 10.0, 600, 200,
					   1920, 1080, &x, &y));
	CHECK(x == 1320 && y == 100);
	CHECK(launcher_window_drag_motion(&drag, 1260.0, 25.0, 600, 200,
					  1920, 1080, &x, &y));
	CHECK(x == 1310 && y == 115);
	launcher_window_drag_end(&drag);
	CHECK(!drag.active);
	/* Motion after end: no-op, position reported unchanged. */
	x = -1;
	y = -1;
	CHECK(!launcher_window_drag_motion(&drag, 9000.0, 9000.0, 600, 200,
					   1920, 1080, &x, &y));
	CHECK(x == 1310 && y == 115);
}

/* Frame-coalesced use (the wayland.c glue): many motion events
 * generated against the same (not yet moved) surface origin
 * within one frame must apply once, from the latest coords
 * only. Applying every event as a fresh delta from the grab
 * point double-counts triangularly (1+2+3+...) and the window
 * accelerates away from the cursor -- the reported bug. */
static void test_drag_coalesced(void)
{
	launcher_window_drag drag;
	int x = -1;
	int y = -1;
	int step;

	memset(&drag, 0, sizeof(drag));
	launcher_window_drag_begin(&drag, 100, 100, 50.0, 10.0);
	/* One frame's worth of lagged events: pointer travelled
	 * +16px while every event still reads local coords
	 * against origin 100 (locals 51..66). Offering them must
	 * not move anything yet. */
	for (step = 1; step <= 16; step++) {
		launcher_window_drag_offer(&drag, 50.0 + (double)step,
					   10.0);
		CHECK(drag.x == 100 && drag.y == 100);
	}
	/* Apply once for the frame: exactly +16, not 1+2+...+16. */
	CHECK(launcher_window_drag_apply(&drag, 600, 200, 1920, 1080, &x,
					 &y));
	CHECK(x == 116 && y == 100);
	/* Nothing new offered: no-op. */
	CHECK(!launcher_window_drag_apply(&drag, 600, 200, 1920, 1080, &x,
					  &y));
	CHECK(x == 116 && y == 100);
	/* Next frame: mouse +5 more, local now 71 rel begin origin
	 * -> exactly 121 (no dependence on apply timing). */
	launcher_window_drag_offer(&drag, 71.0, 10.0);
	CHECK(launcher_window_drag_apply(&drag, 600, 200, 1920, 1080, &x,
					 &y));
	CHECK(x == 121 && y == 100);
	/* Fractional latest rounds half away from zero. */
	launcher_window_drag_offer(&drag, 71.6, 10.5);
	CHECK(launcher_window_drag_apply(&drag, 600, 200, 1920, 1080, &x,
					 &y));
	CHECK(x == 122 && y == 101);
	/* Slam to the edge in one frame, then a no-move frame:
	 * clamped once, no drift. */
	launcher_window_drag_offer(&drag, 5000.0, 10.0);
	CHECK(launcher_window_drag_apply(&drag, 600, 200, 1920, 1080, &x,
					 &y));
	CHECK(x == 1320 && y == 100);
	launcher_window_drag_offer(&drag, 5000.0, 10.0);
	CHECK(!launcher_window_drag_apply(&drag, 600, 200, 1920, 1080, &x,
					  &y));
	CHECK(x == 1320 && y == 100);
	launcher_window_drag_end(&drag);
}

static void test_state_file(void)
{
	char tmpl[] = "/tmp/opencode/launcher-winstate-XXXXXX";
	char *dir = mkdtemp(tmpl);
	char *path;
	char *nested;
	launcher_window_position pos;

	CHECK(dir != NULL);
	if (dir == NULL) {
		return;
	}
	path = malloc(strlen(dir) + 32);
	CHECK(path != NULL);
	snprintf(path, strlen(dir) + 32, "%s/state", dir);

	/* Missing file: false, output untouched. */
	pos.x = 777;
	pos.y = 888;
	CHECK(!launcher_window_state_load(path, &pos));
	CHECK(pos.x == 777 && pos.y == 888);

	/* Roundtrip. */
	CHECK(launcher_window_state_save(path, 123, 45));
	pos.x = 0;
	pos.y = 0;
	CHECK(launcher_window_state_load(path, &pos));
	CHECK(pos.x == 123 && pos.y == 45);

	/* Saving into a not-yet-existing directory creates it. */
	nested = malloc(strlen(dir) + 40);
	CHECK(nested != NULL);
	snprintf(nested, strlen(dir) + 40, "%s/new/deep/state", dir);
	CHECK(launcher_window_state_save(nested, 7, 9));
	pos.x = 0;
	pos.y = 0;
	CHECK(launcher_window_state_load(nested, &pos));
	CHECK(pos.x == 7 && pos.y == 9);
	free(nested);

	/* Garbage content: false, untouched. */
	CHECK(write_text(path, "not a state file\n"));
	pos.x = 777;
	pos.y = 888;
	CHECK(!launcher_window_state_load(path, &pos));
	CHECK(pos.x == 777 && pos.y == 888);

	/* Only one coordinate: false. */
	CHECK(write_text(path, "x=10\n"));
	CHECK(!launcher_window_state_load(path, &pos));
	CHECK(pos.x == 777 && pos.y == 888);

	/* Negative coordinate: invalid (positions are clamped >= 0
	 * when written). */
	CHECK(write_text(path, "x=-1\ny=5\n"));
	CHECK(!launcher_window_state_load(path, &pos));
	CHECK(pos.x == 777 && pos.y == 888);

	/* Trailing junk on a value: invalid. */
	CHECK(write_text(path, "x=10px\ny=5\n"));
	CHECK(!launcher_window_state_load(path, &pos));

	/* Unknown lines are tolerated; both coordinates present. */
	CHECK(write_text(path, "# comment\nx=42\nextra=zzz\ny=24\n"));
	pos.x = 0;
	pos.y = 0;
	CHECK(launcher_window_state_load(path, &pos));
	CHECK(pos.x == 42 && pos.y == 24);

	/* Invalid save arguments fail without creating the file. */
	unlink(path);
	CHECK(!launcher_window_state_save(path, -1, 5));
	CHECK(access(path, F_OK) != 0);
	CHECK(!launcher_window_state_save(NULL, 1, 2));
	CHECK(!launcher_window_state_load(NULL, &pos));

	free(path);
	rmdir(dir);
}

static void test_default_path(void)
{
	char buf[1024];
	const char *old_override = getenv("LAUNCHER_UI_STATE");
	const char *old_xdg = getenv("XDG_CONFIG_HOME");
	const char *old_home = getenv("HOME");
	char *saved_override = old_override != NULL ? strdup(old_override)
						    : NULL;
	char *saved_xdg = old_xdg != NULL ? strdup(old_xdg) : NULL;
	char *saved_home = old_home != NULL ? strdup(old_home) : NULL;

	/* Explicit override wins. */
	setenv("LAUNCHER_UI_STATE", "/tmp/opencode/custom-state", 1);
	CHECK(launcher_window_state_default_path(buf, sizeof(buf)));
	CHECK(strcmp(buf, "/tmp/opencode/custom-state") == 0);
	/* XDG_CONFIG_HOME next. */
	unsetenv("LAUNCHER_UI_STATE");
	setenv("XDG_CONFIG_HOME", "/tmp/opencode/cfg", 1);
	CHECK(launcher_window_state_default_path(buf, sizeof(buf)));
	CHECK(strcmp(buf, "/tmp/opencode/cfg/launcher/ui-state") == 0);
	/* HOME fallback. */
	unsetenv("XDG_CONFIG_HOME");
	setenv("HOME", "/tmp/opencode/home", 1);
	CHECK(launcher_window_state_default_path(buf, sizeof(buf)));
	CHECK(strcmp(buf, "/tmp/opencode/home/.config/launcher/ui-state") ==
	      0);
	/* No HOME either: no path. */
	unsetenv("HOME");
	CHECK(!launcher_window_state_default_path(buf, sizeof(buf)));

	if (saved_override != NULL) {
		setenv("LAUNCHER_UI_STATE", saved_override, 1);
	} else {
		unsetenv("LAUNCHER_UI_STATE");
	}
	if (saved_xdg != NULL) {
		setenv("XDG_CONFIG_HOME", saved_xdg, 1);
	} else {
		unsetenv("XDG_CONFIG_HOME");
	}
	if (saved_home != NULL) {
		setenv("HOME", saved_home, 1);
	} else {
		unsetenv("HOME");
	}
	free(saved_override);
	free(saved_xdg);
	free(saved_home);
}

int main(void)
{
	test_clamp();
	test_drag();
	test_drag_coalesced();
	test_state_file();
	test_default_path();
	if (failures != 0) {
		fprintf(stderr, "%d check(s) failed\n", failures);
		return 1;
	}
	printf("test_window_state: ok\n");
	return 0;
}
