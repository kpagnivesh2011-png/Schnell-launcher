/*
 * Persisted launcher-window position: clamping, surface-local
 * drag arithmetic, and the tiny state file. See
 * launcher/window_state.h for the contracts. No Wayland
 * dependency: the UI glue (set_margin/commit) lives in
 * src/ui/layer_shell.c and src/ui/wayland.c.
 */

#include "launcher/window_state.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

void launcher_window_clamp_position(int x, int y, int width, int height,
				    int output_w, int output_h, int *out_x,
				    int *out_y)
{
	int clamped_x = x < 0 ? 0 : x;
	int clamped_y = y < 0 ? 0 : y;

	if (out_x == NULL || out_y == NULL) {
		return;
	}
	if (output_w > 0) {
		int max_x = output_w - width;

		if (max_x < 0) {
			max_x = 0;
		}
		if (clamped_x > max_x) {
			clamped_x = max_x;
		}
	}
	if (output_h > 0) {
		int max_y = output_h - height;

		if (max_y < 0) {
			max_y = 0;
		}
		if (clamped_y > max_y) {
			clamped_y = max_y;
		}
	}
	*out_x = clamped_x;
	*out_y = clamped_y;
}

/* Round half away from zero (lrint depends on the ambient
 * rounding mode; drag deltas must be deterministic). */
static int round_half_away(double value)
{
	if (value >= 0.0) {
		return (int)(value + 0.5);
	}
	return -(int)(-value + 0.5);
}

void launcher_window_drag_begin(launcher_window_drag *drag, int x, int y,
				double local_x, double local_y)
{
	if (drag == NULL) {
		return;
	}
	drag->x = x;
	drag->y = y;
	drag->ref_x = x;
	drag->ref_y = y;
	drag->grab_x = local_x;
	drag->grab_y = local_y;
	drag->latest_x = local_x;
	drag->latest_y = local_y;
	drag->latest_valid = false;
	drag->active = true;
}

void launcher_window_drag_end(launcher_window_drag *drag)
{
	if (drag != NULL) {
		drag->active = false;
		drag->latest_valid = false;
	}
}

void launcher_window_drag_offer(launcher_window_drag *drag, double local_x,
				double local_y)
{
	if (drag == NULL || !drag->active) {
		return;
	}
	drag->latest_x = local_x;
	drag->latest_y = local_y;
	drag->latest_valid = true;
}

bool launcher_window_drag_apply(launcher_window_drag *drag, int width,
				int height, int output_w, int output_h,
				int *out_x, int *out_y)
{
	int wanted_x;
	int wanted_y;
	int clamped_x;
	int clamped_y;
	int applied_x;
	int applied_y;
	double local_x;
	double local_y;

	if (drag == NULL || out_x == NULL || out_y == NULL) {
		return false;
	}
	if (!drag->active || !drag->latest_valid) {
		*out_x = drag->x;
		*out_y = drag->y;
		return false;
	}
	local_x = drag->latest_x;
	local_y = drag->latest_y;
	drag->latest_valid = false;
	/* Absolute from the drag-begin origin (see header): the
	 * result depends only on the newest locals, never on how
	 * many applies preceded it, so neither event batching nor
	 * commit lag can accumulate error. */
	wanted_x = drag->ref_x + round_half_away(local_x - drag->grab_x);
	wanted_y = drag->ref_y + round_half_away(local_y - drag->grab_y);
	launcher_window_clamp_position(wanted_x, wanted_y, width, height,
				       output_w, output_h, &clamped_x,
				       &clamped_y);
	applied_x = clamped_x - drag->x;
	applied_y = clamped_y - drag->y;
	drag->x = clamped_x;
	drag->y = clamped_y;
	*out_x = clamped_x;
	*out_y = clamped_y;
	return applied_x != 0 || applied_y != 0;
}

bool launcher_window_drag_motion(launcher_window_drag *drag,
				 double local_x, double local_y, int width,
				 int height, int output_w, int output_h,
				 int *out_x, int *out_y)
{
	launcher_window_drag_offer(drag, local_x, local_y);
	return launcher_window_drag_apply(drag, width, height, output_w,
					  output_h, out_x, out_y);
}

/* ---------------- state file ---------------- */

static bool ensure_parent_dirs(const char *path)
{
	char *copy = strdup(path);
	char *slash;

	if (copy == NULL) {
		return false;
	}
	for (slash = copy + 1; *slash != '\0'; slash++) {
		if (*slash == '/') {
			*slash = '\0';
			if (mkdir(copy, 0755) != 0 && errno != EEXIST) {
				free(copy);
				return false;
			}
			*slash = '/';
		}
	}
	free(copy);
	return true;
}

/* Parse one "key=<non-negative int>" line. True when the line
 * is exactly that shape (trailing whitespace tolerated). */
static bool parse_coord_line(const char *line, char key, int *out)
{
	const char *p = line;
	char *end = NULL;
	long value;

	while (*p == ' ' || *p == '\t') {
		p++;
	}
	if (p[0] != key || p[1] != '=') {
		return false;
	}
	p += 2;
	errno = 0;
	value = strtol(p, &end, 10);
	if (errno != 0 || end == p || value < 0 || value > INT_MAX) {
		return false;
	}
	while (*end == ' ' || *end == '\t' || *end == '\r' || *end == '\n') {
		end++;
	}
	if (*end != '\0') {
		return false;
	}
	*out = (int)value;
	return true;
}

bool launcher_window_state_load(const char *path,
				launcher_window_position *out)
{
	FILE *fp;
	char line[256];
	int x = 0;
	int y = 0;
	bool have_x = false;
	bool have_y = false;

	if (path == NULL || out == NULL) {
		return false;
	}
	fp = fopen(path, "r");
	if (fp == NULL) {
		return false;
	}
	while (fgets(line, sizeof(line), fp) != NULL) {
		int v = 0;

		if (parse_coord_line(line, 'x', &v)) {
			x = v;
			have_x = true;
		} else if (parse_coord_line(line, 'y', &v)) {
			y = v;
			have_y = true;
		}
	}
	fclose(fp);
	if (!have_x || !have_y) {
		return false;
	}
	out->x = x;
	out->y = y;
	return true;
}

bool launcher_window_state_save(const char *path, int x, int y)
{
	char tmp_path[1100];
	FILE *fp;
	size_t path_len;

	if (path == NULL || x < 0 || y < 0) {
		return false;
	}
	if (!ensure_parent_dirs(path)) {
		return false;
	}
	path_len = strlen(path);
	if (path_len + 24 >= sizeof(tmp_path)) {
		return false;
	}
	snprintf(tmp_path, sizeof(tmp_path), "%s.tmp%ld", path,
		 (long)getpid());
	fp = fopen(tmp_path, "w");
	if (fp == NULL) {
		return false;
	}
	if (fprintf(fp, "x=%d\ny=%d\n", x, y) < 0 || fclose(fp) != 0) {
		unlink(tmp_path);
		return false;
	}
	if (rename(tmp_path, path) != 0) {
		unlink(tmp_path);
		return false;
	}
	return true;
}

bool launcher_window_state_default_path(char *buffer, size_t buffer_size)
{
	const char *override;
	const char *xdg;
	const char *home;
	int written;

	if (buffer == NULL || buffer_size == 0) {
		return false;
	}
	override = getenv("LAUNCHER_UI_STATE");
	if (override != NULL && override[0] != '\0') {
		written = snprintf(buffer, buffer_size, "%s", override);
		return written >= 0 && (size_t)written < buffer_size;
	}
	xdg = getenv("XDG_CONFIG_HOME");
	if (xdg != NULL && xdg[0] != '\0') {
		written = snprintf(buffer, buffer_size,
				   "%s/launcher/ui-state", xdg);
		return written >= 0 && (size_t)written < buffer_size;
	}
	home = getenv("HOME");
	if (home != NULL && home[0] != '\0') {
		written = snprintf(buffer, buffer_size,
				   "%s/.config/launcher/ui-state", home);
		return written >= 0 && (size_t)written < buffer_size;
	}
	return false;
}

bool launcher_window_state_load_default(launcher_window_position *out)
{
	char path[1024];

	if (!launcher_window_state_default_path(path, sizeof(path))) {
		return false;
	}
	return launcher_window_state_load(path, out);
}

bool launcher_window_state_save_default(int x, int y)
{
	char path[1024];

	if (!launcher_window_state_default_path(path, sizeof(path))) {
		return false;
	}
	return launcher_window_state_save(path, x, y);
}
