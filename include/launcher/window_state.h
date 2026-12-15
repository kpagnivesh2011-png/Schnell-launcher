#ifndef LAUNCHER_WINDOW_STATE_H
#define LAUNCHER_WINDOW_STATE_H

#include <stdbool.h>
#include <stddef.h>

#include "launcher/common.h"

/*
 * Persisted launcher-window position (client-side only; the
 * daemon never sees it). The state is one logical x/y pair =
 * the layer-surface margins from the output's top-left, kept
 * whole-window inside the output by
 * launcher_window_clamp_position().
 *
 * File: small text ("x=<int>\ny=<int>\n"), written atomically
 * (tmp + rename, parent directories created). Path resolution
 * for the default helpers: $LAUNCHER_UI_STATE, else
 * $XDG_CONFIG_HOME/launcher/ui-state, else
 * $HOME/.config/launcher/ui-state; no path when none apply
 * (persistence then silently disabled). Missing/invalid files
 * load as "no saved position" so first launch keeps the
 * default centred placement.
 */
typedef struct {
	int x; /* logical px from output left */
	int y; /* logical px from output top */
} launcher_window_position;

/* Clamp (x,y) so a width*height window stays wholly inside an
 * output_w*output_h logical output. Negative inputs clamp to
 * 0; a window larger than the output pins that axis to 0; a
 * non-positive output dimension means "unknown" and only the
 * negative clamp applies. Outputs may alias inputs. */
void launcher_window_clamp_position(int x, int y, int width, int height,
				    int output_w, int output_h, int *out_x,
				    int *out_y);

/*
 * Drag state. Wayland pointer coordinates are surface-local.
 * Measured on niri (smithay), the surface-local origin for a
 * pointer does NOT follow the surface when layer margins move
 * it mid-drag: locals stay relative to the surface position
 * at drag begin for the whole drag (in the capture, latest
 * locals fell ~77px while the applied position fell ~480px
 * under the old delta-from-grab model). Positioning is
 * therefore absolute from the drag-begin origin:
 *     pos = begin_pos + (latest_local - grab_local)
 * clamped. This is also apply-timing-independent (any event's
 * latest coords give the right position), so callers may
 * apply per input batch. On a hypothetical compositor that
 * rebases locals to the moving surface, the same formula
 * yields a bounded lag of roughly one frame's mouse movement
 * instead of runaway acceleration — never worse.
 */
typedef struct {
	int x;		  /* current window position (margins) */
	int y;
	int ref_x;	  /* window position at drag begin */
	int ref_y;
	double grab_x; /* grab point, surface-local at begin */
	double grab_y;
	double latest_x; /* newest offered local coords */
	double latest_y;
	bool latest_valid; /* an offer awaits apply */
	bool active;
} launcher_window_drag;

void launcher_window_drag_begin(launcher_window_drag *drag, int x, int y,
				double local_x, double local_y);
void launcher_window_drag_end(launcher_window_drag *drag);

/* Two-phase form for coalesced callers (the Wayland UI):
 * offer() merely records the newest surface-local coords;
 * apply() consumes them once, computing the absolute clamped
 * position from the drag-begin origin. Applying only the
 * latest coords (per input batch) keeps flicks exact. */
void launcher_window_drag_offer(launcher_window_drag *drag,
				double local_x, double local_y);

/* Apply the newest offered coords (no-op when none). True
 * when the clamped position changed (out_x/out_y always
 * receive the current position, also when inactive). Pure
 * arithmetic: no allocation, no I/O. */
bool launcher_window_drag_apply(launcher_window_drag *drag, int width,
				int height, int output_w, int output_h,
				int *out_x, int *out_y);

/* Advance the drag to surface-local (local_x,local_y) in one
 * step: offer + apply. For callers that can apply per event
 * (and for tests); the UI uses offer/apply per input batch. */
bool launcher_window_drag_motion(launcher_window_drag *drag,
				 double local_x, double local_y, int width,
				 int height, int output_w, int output_h,
				 int *out_x, int *out_y);

/* Load/save helpers. False on missing/invalid file or bad
 * arguments; *out is left unchanged on load failure. Saved
 * coordinates must be >= 0 (they are clamped before saving).
 * Unknown lines in the file are ignored; both x= and y= with
 * plain non-negative integers are required. */
bool launcher_window_state_load(const char *path,
				launcher_window_position *out);
bool launcher_window_state_save(const char *path, int x, int y);

/* Default-path resolution (see header notes). False when no
 * base directory is available or the result does not fit. */
bool launcher_window_state_default_path(char *buffer, size_t buffer_size);
bool launcher_window_state_load_default(launcher_window_position *out);
bool launcher_window_state_save_default(int x, int y);

#endif /* LAUNCHER_WINDOW_STATE_H */
