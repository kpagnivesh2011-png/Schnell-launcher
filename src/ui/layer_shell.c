/*
 * Layer-shell surface lifecycle (top layer, exclusive
 * keyboard interactivity) and size/position management. The
 * surface is anchored top-left with explicit margins: centred
 * from the chosen output's logical size until a saved/dragged
 * position exists (ui->pos_custom), then those margins are
 * the position, clamped whole-window inside the output.
 * Resizes go through layer-shell configure events (ack +
 * redraw at the configured size); drags only re-send margins
 * + commit (ui_layer_move_to), which needs no configure.
 */

#include "ui.h"

#include <stdlib.h>

#include "wlr-layer-shell-unstable-v1-client-protocol.h"

#include "launcher/logging.h"

static void layer_configure(void *data,
			    struct zwlr_layer_surface_v1 *surface,
			    uint32_t serial, uint32_t width, uint32_t height)
{
	launcher_ui *ui = data;

	(void)surface;
	zwlr_layer_surface_v1_ack_configure(surface, serial);
	if (width > 0) {
		ui->surf_width = (int)width;
	}
	if (height > 0) {
		ui->surf_height = (int)height;
	}
	ui->configured = true;
	ui->dirty = true;
	ui_render_draw(ui);
}

static void layer_closed(void *data,
			 struct zwlr_layer_surface_v1 *surface)
{
	launcher_ui *ui = data;

	(void)surface;
	ui->surface_closed = true;
	ui->configured = false;
	ui_request_close(ui, 0);
}

static const struct zwlr_layer_surface_v1_listener layer_listener = {
	.configure = layer_configure,
	.closed = layer_closed,
};

static struct wl_output *chosen_output_object(const launcher_ui *ui)
{
	if (ui->chosen_output >= 0 &&
	    (size_t)ui->chosen_output < ui->output_count) {
		return ui->outputs[ui->chosen_output].output;
	}
	return NULL;
}

bool ui_layer_create_surface(launcher_ui *ui)
{
	struct zwlr_layer_surface_v1 *layer;

	if (ui == NULL || ui->layer_shell == NULL ||
	    ui->compositor == NULL || ui->surface != NULL) {
		return false;
	}
	ui->surface = wl_compositor_create_surface(ui->compositor);
	if (ui->surface == NULL) {
		LAUNCHER_LOG_ERROR("ui: cannot create wl_surface");
		return false;
	}
	/* TOP layer, not OVERLAY: still above normal/fullscreen
	 * windows, but below overlay surfaces (screenshot selection
	 * UI, notifications) so those tools stay usable over the
	 * launcher instead of being hidden underneath it. */
	layer = zwlr_layer_shell_v1_get_layer_surface(
		ui->layer_shell, ui->surface, chosen_output_object(ui),
		ZWLR_LAYER_SHELL_V1_LAYER_TOP, "schnell");
	if (layer == NULL) {
		LAUNCHER_LOG_ERROR("ui: cannot create layer surface");
		wl_surface_destroy(ui->surface);
		ui->surface = NULL;
		return false;
	}
	ui->layer_surface = layer;
	zwlr_layer_surface_v1_add_listener(layer, &layer_listener, ui);
	zwlr_layer_surface_v1_set_anchor(
		layer, ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP |
			      ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT);
	zwlr_layer_surface_v1_set_keyboard_interactivity(
		layer, ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE);
	zwlr_layer_surface_v1_set_exclusive_zone(layer, 0);
	ui->requested_width = 0;
	ui->requested_height = 0;
	ui->configured = false;
	ui->surface_closed = false;
	ui_layer_update_size(ui);
	wl_surface_commit(ui->surface);
	return true;
}

/* A second invocation asked us to come forward. Wayland gives
 * clients no way to request focus for an existing surface, and
 * compositors grant keyboard focus to the newest exclusive
 * layer surface, so re-stamp exclusivity and recreate the
 * surface (the main loop's recreate path, also used on output
 * removal). Query/results/selection live in launcher_ui, not
 * the surface, so they survive untouched. */
void ui_layer_focus(launcher_ui *ui)
{
	if (ui == NULL || ui->layer_surface == NULL ||
	    ui->surface == NULL) {
		return;
	}
	zwlr_layer_surface_v1_set_keyboard_interactivity(
		ui->layer_surface,
		ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE);
	ui->recreate_surface = true;
	ui_render_invalidate(ui);
}

void ui_layer_destroy_surface(launcher_ui *ui)
{
	if (ui == NULL) {
		return;
	}
	/* A recreated surface gets fresh surface-local pointer
	 * coordinates; a drag in flight across it would jump. */
	launcher_window_drag_end(&ui->drag);
	ui_render_buffers_reset(ui);
	if (ui->layer_surface != NULL) {
		zwlr_layer_surface_v1_destroy(ui->layer_surface);
		ui->layer_surface = NULL;
	}
	if (ui->surface != NULL) {
		wl_surface_destroy(ui->surface);
		ui->surface = NULL;
	}
	ui->configured = false;
	ui->requested_width = 0;
	ui->requested_height = 0;
}

void ui_layer_update_size(launcher_ui *ui)
{
	int width;
	int height;
	int out_w;
	int out_h;
	int keyboard_interactivity;

	if (ui == NULL || ui->layer_surface == NULL) {
		return;
	}
	width = ui_desired_width(ui);
	height = ui_desired_height(ui);
	out_w = ui_output_logical_width(ui);
	out_h = ui_output_logical_height(ui);
	if (!ui->pos_custom) {
		/* Default placement: centred (unchanged behaviour).
		 * Track it as the current position so a later drag
		 * starts from where the window actually is. */
		ui->pos_x = out_w > width ? (out_w - width) / 2 : 0;
		ui->pos_y = out_h > height ? (out_h - height) / 2 : 0;
	} else {
		/* Saved/dragged position, kept wholly inside the
		 * output (height growth near the bottom clamps up). */
		launcher_window_clamp_position(ui->pos_x, ui->pos_y, width,
					       height, out_w, out_h,
					       &ui->pos_x, &ui->pos_y);
	}
	if (width == ui->requested_width &&
	    height == ui->requested_height &&
	    ui->pos_x == ui->requested_margin_left &&
	    ui->pos_y == ui->requested_margin_top && ui->configured) {
		return; /* size and position already requested */
	}
	zwlr_layer_surface_v1_set_size(ui->layer_surface, (uint32_t)width,
				       (uint32_t)height);
	zwlr_layer_surface_v1_set_margin(ui->layer_surface,
					 (int32_t)ui->pos_y, 0, 0,
					 (int32_t)ui->pos_x);
	keyboard_interactivity = 1; /* exclusive */
	zwlr_layer_surface_v1_set_keyboard_interactivity(
		ui->layer_surface, (enum zwlr_layer_surface_v1_keyboard_interactivity)keyboard_interactivity);
	ui->requested_width = width;
	ui->requested_height = height;
	ui->requested_margin_left = ui->pos_x;
	ui->requested_margin_top = ui->pos_y;
	if (ui->surface != NULL) {
		wl_surface_commit(ui->surface);
	}
}

/* Drag move: margins only, no resize/redraw/allocation. The
 * caller (pointer motion) has already computed the clamped
 * target; a no-op move sends nothing. */
void ui_layer_move_to(launcher_ui *ui, int x, int y)
{
	int clamped_x;
	int clamped_y;

	if (ui == NULL || ui->layer_surface == NULL ||
	    ui->surface == NULL) {
		return;
	}
	launcher_window_clamp_position(x, y, ui_desired_width(ui),
				       ui_desired_height(ui),
				       ui_output_logical_width(ui),
				       ui_output_logical_height(ui),
				       &clamped_x, &clamped_y);
	ui->pos_x = clamped_x;
	ui->pos_y = clamped_y;
	ui->pos_custom = true;
	if (clamped_x == ui->requested_margin_left &&
	    clamped_y == ui->requested_margin_top) {
		return;
	}
	zwlr_layer_surface_v1_set_margin(ui->layer_surface,
					 (int32_t)clamped_y, 0, 0,
					 (int32_t)clamped_x);
	ui->requested_margin_left = clamped_x;
	ui->requested_margin_top = clamped_y;
	wl_surface_commit(ui->surface);
}
