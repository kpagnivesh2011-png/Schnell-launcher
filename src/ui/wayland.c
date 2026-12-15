/*
 * Wayland connection, globals (outputs/seat), and the main
 * event loop integrating the wl_display fd, the IPC socket fd,
 * clipboard paste reads and keyboard-repeat timers in one poll.
 * The loop never blocks on the daemon: IPC is drained
 * non-blocking each iteration and connection retries happen on
 * a short deadline while the (empty) UI is already visible.
 */

#include "ui.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "wlr-layer-shell-unstable-v1-client-protocol.h"

#include "launcher/logging.h"
#include "launcher/memory.h"

int64_t ui_now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + (int64_t)(ts.tv_nsec / 1000000);
}

void ui_request_close(launcher_ui *ui, int exit_code)
{
	if (ui != NULL && !ui->done) {
		ui->done = true;
		ui->exit_code = exit_code;
	}
}

/* Persist a dragged position (best-effort: no state path or
 * I/O failure just means the next launch recentres). Only
 * called on drag end / destroy, never per motion event. */
static void ui_position_persist(launcher_ui *ui)
{
	if (ui == NULL || !ui->pos_dirty) {
		return;
	}
	if (launcher_window_state_save_default(ui->pos_x, ui->pos_y)) {
		ui->pos_dirty = false;
	} else {
		LAUNCHER_LOG_ERROR("ui: cannot save window position");
	}
}

/* ---------------- outputs ---------------- */

static int add_output(launcher_ui *ui)
{
	ui_output *grown;
	int index;

	if (ui->output_count == ui->output_cap) {
		size_t capacity = ui->output_cap != 0 ? ui->output_cap * 2 : 4;

		grown = realloc(ui->outputs, capacity * sizeof(*grown));
		if (grown == NULL) {
			return -1;
		}
		ui->outputs = grown;
		ui->output_cap = capacity;
	}
	index = (int)ui->output_count++;
	memset(&ui->outputs[index], 0, sizeof(ui->outputs[index]));
	ui->outputs[index].scale = 1;
	return index;
}

static int find_output(const launcher_ui *ui, const struct wl_output *output)
{
	size_t i;

	for (i = 0; i < ui->output_count; i++) {
		if (ui->outputs[i].output == output) {
			return (int)i;
		}
	}
	return -1;
}

static void output_geometry(void *data, struct wl_output *output,
			    int32_t x, int32_t y, int32_t physical_width,
			    int32_t physical_height, int32_t subpixel,
			    const char *make, const char *model,
			    int32_t transform)
{
	(void)data;
	(void)output;
	(void)x;
	(void)y;
	(void)physical_width;
	(void)physical_height;
	(void)subpixel;
	(void)make;
	(void)model;
	(void)transform;
}

static void output_mode(void *data, struct wl_output *output, uint32_t flags,
			int32_t width, int32_t height, int32_t refresh)
{
	launcher_ui *ui = data;
	int index = find_output(ui, output);

	(void)flags;
	(void)refresh;
	if (index >= 0) {
		ui->outputs[index].mode_width = width;
		ui->outputs[index].mode_height = height;
	}
}

static void output_done(void *data, struct wl_output *output)
{
	launcher_ui *ui = data;
	int index = find_output(ui, output);

	if (index >= 0) {
		ui->outputs[index].done = true;
		if (ui->chosen_output < 0) {
			ui->chosen_output = index;
		}
		if (ui->layer_surface != NULL) {
			/* Force a reapply: default placement
			 * recentres on the new output, a custom
			 * position is re-clamped into it. */
			ui->requested_width = 0;
			ui_layer_update_size(ui);
		}
	}
}

static void output_scale(void *data, struct wl_output *output,
			 int32_t factor)
{
	launcher_ui *ui = data;
	int index = find_output(ui, output);

	if (index >= 0 && factor >= 1) {
		ui->outputs[index].scale = factor;
		ui->dirty = true;
	}
}

static void output_name(void *data, struct wl_output *output,
			const char *name)
{
	(void)data;
	(void)output;
	(void)name;
}

static const struct wl_output_listener output_listener = {
	.geometry = output_geometry,
	.mode = output_mode,
	.done = output_done,
	.scale = output_scale,
#ifdef WL_OUTPUT_NAME_SINCE_VERSION
	.name = output_name,
#endif
};

int ui_output_logical_width(const launcher_ui *ui)
{
	const ui_output *out;

	if (ui == NULL || ui->chosen_output < 0 ||
	    (size_t)ui->chosen_output >= ui->output_count) {
		return 0;
	}
	out = &ui->outputs[ui->chosen_output];
	if (out->mode_width <= 0 || out->scale <= 0) {
		return 0;
	}
	return (out->mode_width + out->scale - 1) / out->scale;
}

int ui_output_logical_height(const launcher_ui *ui)
{
	const ui_output *out;

	if (ui == NULL || ui->chosen_output < 0 ||
	    (size_t)ui->chosen_output >= ui->output_count) {
		return 0;
	}
	out = &ui->outputs[ui->chosen_output];
	if (out->mode_height <= 0 || out->scale <= 0) {
		return 0;
	}
	return (out->mode_height + out->scale - 1) / out->scale;
}

int ui_surface_scale(const launcher_ui *ui)
{
	if (ui == NULL || ui->chosen_output < 0 ||
	    (size_t)ui->chosen_output >= ui->output_count) {
		return 1;
	}
	return ui->outputs[ui->chosen_output].scale >= 1
		       ? ui->outputs[ui->chosen_output].scale
		       : 1;
}

int ui_desired_width(const launcher_ui *ui)
{
	int out_w = ui_output_logical_width(ui);
	int width = UI_DEFAULT_WIDTH;

	if (out_w > 0) {
		int avail = out_w - 2 * UI_EDGE_MARGIN;

		if (avail < width) {
			width = avail;
		}
		if (width < UI_MIN_WIDTH) {
			width = out_w > UI_MIN_WIDTH + 16
					? UI_MIN_WIDTH
					: out_w - 16;
		}
	}
	if (width < 1) {
		width = 1;
	}
	return width;
}

int ui_desired_height(const launcher_ui *ui)
{
	return UI_DRAG_HEIGHT + UI_INPUT_HEIGHT +
	       (int)ui_visible_rows(ui) * UI_ROW_HEIGHT;
}

/* ---------------- keyboard / pointer ---------------- */

static void keyboard_keymap(void *data, struct wl_keyboard *keyboard,
			    uint32_t format, int32_t fd, uint32_t size)
{
	launcher_ui *ui = data;
	char *text;
	ssize_t got;
	size_t read_total = 0;

	(void)keyboard;
	(void)format;
	if (ui->xkb_keymap != NULL) {
		xkb_keymap_unref(ui->xkb_keymap);
		ui->xkb_keymap = NULL;
		xkb_state_unref(ui->xkb_state);
		ui->xkb_state = NULL;
	}
	text = malloc((size_t)size + 1);
	if (text == NULL) {
		close(fd);
		return;
	}
	/* The compositor may leave the fd offset at EOF after
	 * writing (niri does); mmap ignores the offset. Fall back
	 * to a rewound read if mmap is unavailable. */
	{
		void *mapped = size > 0 ? mmap(NULL, size, PROT_READ,
					      MAP_PRIVATE, fd, 0)
					: MAP_FAILED;

		if (mapped != MAP_FAILED) {
			memcpy(text, mapped, size);
			read_total = (size_t)size;
			munmap(mapped, size);
		} else {
			(void)lseek(fd, 0, SEEK_SET);
			while (read_total < (size_t)size) {
				got = read(fd, text + read_total,
					   (size_t)size - read_total);
				if (got < 0) {
					if (errno == EINTR) {
						continue;
					}
					break;
				}
				if (got == 0) {
					break;
				}
				read_total += (size_t)got;
			}
		}
	}
	close(fd);
	text[read_total] = '\0';
	ui->xkb_keymap = xkb_keymap_new_from_string(
		ui->xkb_context, text, XKB_KEYMAP_FORMAT_TEXT_V1,
		XKB_KEYMAP_COMPILE_NO_FLAGS);
	if (ui->xkb_keymap == NULL) {
		LAUNCHER_LOG_ERROR("ui: keymap parse failed format=%u "
				   "size=%u read=%zu head=%.120s",
				   format, size, read_total, text);
	}
	free(text);
	if (ui->xkb_keymap != NULL) {
		ui->xkb_state = xkb_state_new(ui->xkb_keymap);
	}
}

static void keyboard_enter(void *data, struct wl_keyboard *keyboard,
			   uint32_t serial, struct wl_surface *surface,
			   struct wl_array *keys)
{
	launcher_ui *ui = data;

	(void)keyboard;
	(void)surface;
	(void)keys;
	ui->keyboard_serial = serial;
}

static void keyboard_leave(void *data, struct wl_keyboard *keyboard,
			   uint32_t serial, struct wl_surface *surface)
{
	launcher_ui *ui = data;

	(void)keyboard;
	(void)serial;
	(void)surface;
	/* Exclusive layer keyboard loses focus only when the user
	 * deliberately moves away; closing matches launcher CLIs. */
	if (ui->configured) {
		ui_request_close(ui, 0);
	}
}

static void keyboard_key(void *data, struct wl_keyboard *keyboard,
			 uint32_t serial, uint32_t time, uint32_t key,
			 uint32_t state)
{
	launcher_ui *ui = data;

	(void)keyboard;
	(void)serial;
	(void)time;
	ui_keyboard_handle_key(ui, key + 8,
			       state == WL_KEYBOARD_KEY_STATE_PRESSED);
}

static void keyboard_modifiers(void *data, struct wl_keyboard *keyboard,
			       uint32_t serial, uint32_t mods_depressed,
			       uint32_t mods_latched, uint32_t mods_locked,
			       uint32_t group)
{
	launcher_ui *ui = data;

	(void)keyboard;
	(void)serial;
	if (ui->xkb_state != NULL) {
		xkb_state_update_mask(ui->xkb_state, mods_depressed,
				      mods_latched, mods_locked, 0, 0, group);
	}
}

static void keyboard_repeat_info(void *data, struct wl_keyboard *keyboard,
				 int32_t rate, int32_t delay)
{
	launcher_ui *ui = data;

	(void)keyboard;
	ui->repeat_rate = rate > 0 ? (uint32_t)rate : 0;
	ui->repeat_delay = delay > 0 ? (uint32_t)delay : 600;
}

static const struct wl_keyboard_listener keyboard_listener = {
	.keymap = keyboard_keymap,
	.enter = keyboard_enter,
	.leave = keyboard_leave,
	.key = keyboard_key,
	.modifiers = keyboard_modifiers,
	.repeat_info = keyboard_repeat_info,
};

static void hover_row(launcher_ui *ui)
{
	int row;
	size_t index;

	if (ui->pointer_y <
		    (double)(UI_DRAG_HEIGHT + UI_INPUT_HEIGHT) ||
	    ui->result_count == 0) {
		return;
	}
	row = (int)((ui->pointer_y -
		     (double)(UI_DRAG_HEIGHT + UI_INPUT_HEIGHT)) /
		    (double)UI_ROW_HEIGHT);
	if (row < 0 || row >= (int)ui_visible_rows(ui)) {
		return;
	}
	index = ui->scroll_offset + (size_t)row;
	if (index < ui->result_count && index != ui->selected) {
		ui->selected = index;
		ui_render_invalidate(ui);
	}
}

/* Drag moves are applied once per input batch, not per
 * motion event. Positioning is absolute from the drag-begin
 * origin (see launcher_window_drag_apply): on niri the
 * surface-local coords stay relative to that origin for the
 * whole drag, so the newest coords always give the exact
 * position regardless of apply/commit timing — applying per
 * batch (input rate) is smooth and lag-free. (Delta-from-
 * grab models measured on niri either accelerate away from
 * the cursor, when locals don't rebase, or bunch up waiting
 * for frame callbacks that margin-only commits don't fire.) */
/* Temporary diagnostics (LAUNCHER_DRAG_DEBUG=1): motion-event
 * locals, frame callbacks, and applied positions. */
static bool ui_drag_debug(void)
{
	static int enabled = -1;

	if (enabled < 0) {
		enabled = getenv("LAUNCHER_DRAG_DEBUG") != NULL ? 1 : 0;
	}
	return enabled != 0;
}

static void ui_drag_apply_latest(launcher_ui *ui)
{
	int new_x;
	int new_y;

	if (!ui->drag.active) {
		return;
	}
	if (ui_drag_debug()) {
		fprintf(stderr,
			"[drag] t=%lld apply latest=%.2f,%.2f "
			"grab=%.2f,%.2f ref=%d,%d pos=%d,%d\n",
			(long long)ui_now_ms(), ui->drag.latest_x,
			ui->drag.latest_y, ui->drag.grab_x, ui->drag.grab_y,
			ui->drag.ref_x, ui->drag.ref_y, ui->drag.x,
			ui->drag.y);
	}
	if (launcher_window_drag_apply(&ui->drag, ui_desired_width(ui),
				       ui_desired_height(ui),
				       ui_output_logical_width(ui),
				       ui_output_logical_height(ui), &new_x,
				       &new_y)) {
		ui->pos_dirty = true;
		ui_layer_move_to(ui, new_x, new_y);
	}
}

static void pointer_enter(void *data, struct wl_pointer *pointer,
			  uint32_t serial, struct wl_surface *surface,
			  wl_fixed_t x, wl_fixed_t y)
{
	launcher_ui *ui = data;

	(void)pointer;
	(void)surface;
	ui->pointer_serial = serial;
	ui->pointer_x = wl_fixed_to_double(x);
	ui->pointer_y = wl_fixed_to_double(y);
}

static void pointer_leave(void *data, struct wl_pointer *pointer,
			  uint32_t serial, struct wl_surface *surface)
{
	launcher_ui *ui = data;

	(void)pointer;
	(void)serial;
	(void)surface;
	/* Escaped the surface mid-drag (e.g. clamped edge): end
	 * the drag here and keep the position reached. */
	if (ui->drag.active) {
		ui_drag_apply_latest(ui);
		launcher_window_drag_end(&ui->drag);
		ui_position_persist(ui);
	}
}

static void pointer_motion(void *data, struct wl_pointer *pointer,
			   uint32_t time, wl_fixed_t x, wl_fixed_t y)
{
	launcher_ui *ui = data;

	(void)pointer;
	(void)time;
	ui->pointer_x = wl_fixed_to_double(x);
	ui->pointer_y = wl_fixed_to_double(y);
	if (ui->drag.active) {
		if (ui_drag_debug()) {
			fprintf(stderr, "[drag] t=%lld motion local=%.2f,%.2f\n",
				(long long)ui_now_ms(), ui->pointer_x,
				ui->pointer_y);
		}
		/* Record only; the main loop applies the latest
		 * once per dispatch batch (see above). No hover,
		 * no redraw, no allocation here. */
		launcher_window_drag_offer(&ui->drag, ui->pointer_x,
					   ui->pointer_y);
		return;
	}
	hover_row(ui);
}

static void pointer_button(void *data, struct wl_pointer *pointer,
			   uint32_t serial, uint32_t time, uint32_t button,
			   uint32_t state)
{
	launcher_ui *ui = data;

	(void)pointer;
	(void)time;
	ui->pointer_serial = serial;
	if (button == 272 /* BTN_LEFT */) {
		if (state == WL_POINTER_BUTTON_STATE_PRESSED) {
			if (ui->pointer_y < (double)UI_DRAG_HEIGHT) {
				/* Drag strip: grab, never activate. */
				ui->pos_custom = true;
				launcher_window_drag_begin(
					&ui->drag, ui->pos_x, ui->pos_y,
					ui->pointer_x, ui->pointer_y);
				return;
			}
			if (ui->drag.active) {
				return;
			}
			hover_row(ui);
			ui_input_activate_selected(ui);
		} else if (state == WL_POINTER_BUTTON_STATE_RELEASED &&
			   ui->drag.active) {
			/* Final position must not wait for a frame
			 * that may never come after release. */
			ui_drag_apply_latest(ui);
			launcher_window_drag_end(&ui->drag);
			ui_position_persist(ui);
		}
	}
}

static void pointer_axis(void *data, struct wl_pointer *pointer,
			 uint32_t time, uint32_t axis, wl_fixed_t value)
{
	launcher_ui *ui = data;
	double delta;
	int steps;

	(void)pointer;
	(void)time;
	if (ui->drag.active) {
		return;
	}
	if (axis != 0) { /* WL_POINTER_AXIS_VERTICAL (0); horizontal is 1 */
		return;
	}
	/* libinput/wlroots report 15.0 fixed units per discrete
	 * wheel click; smooth scrolling sends fractional deltas.
	 * Accumulate and move in whole steps (clamped, no wrap),
	 * so a flood of smooth events yields one redraw per step
	 * batch actually crossed. */
	delta = wl_fixed_to_double(value);
	ui->wheel_accum += delta;
	steps = (int)(ui->wheel_accum / 15.0);
	if (steps != 0) {
		ui->wheel_accum -= (double)steps * 15.0;
		ui_input_move_selection_clamped(ui, steps);
	}
}

static void pointer_noop_frame(void *data, struct wl_pointer *pointer)
{
	(void)data;
	(void)pointer;
}

static const struct wl_pointer_listener pointer_listener = {
	.enter = pointer_enter,
	.leave = pointer_leave,
	.motion = pointer_motion,
	.button = pointer_button,
	.axis = pointer_axis,
	.frame = pointer_noop_frame,
};

static void seat_capabilities(void *data, struct wl_seat *seat,
			      uint32_t capabilities)
{
	launcher_ui *ui = data;
	uint32_t version = wl_proxy_get_version((struct wl_proxy *)seat);

	(void)capabilities;
	if ((capabilities & WL_SEAT_CAPABILITY_KEYBOARD) != 0 &&
	    ui->keyboard == NULL) {
		ui->keyboard = wl_seat_get_keyboard(seat);
		if (ui->keyboard != NULL) {
			wl_keyboard_add_listener(ui->keyboard,
						 &keyboard_listener, ui);
		}
	}
	if ((capabilities & WL_SEAT_CAPABILITY_POINTER) != 0 &&
	    ui->pointer == NULL) {
		ui->pointer = wl_seat_get_pointer(seat);
		if (ui->pointer != NULL) {
			wl_pointer_add_listener(ui->pointer,
						&pointer_listener, ui);
		}
	}
	(void)version;
}

static void seat_name(void *data, struct wl_seat *seat, const char *name)
{
	(void)data;
	(void)seat;
	(void)name;
}

static const struct wl_seat_listener seat_listener = {
	.capabilities = seat_capabilities,
	.name = seat_name,
};

/* ---------------- registry ---------------- */

static uint32_t bind_version(uint32_t advertised, uint32_t wanted)
{
	return advertised < wanted ? advertised : wanted;
}

static void registry_global(void *data, struct wl_registry *registry,
			    uint32_t name, const char *interface,
			    uint32_t version)
{
	launcher_ui *ui = data;

	if (strcmp(interface, wl_compositor_interface.name) == 0) {
		ui->compositor = wl_registry_bind(
			registry, name, &wl_compositor_interface,
			bind_version(version, 4));
	} else if (strcmp(interface, wl_shm_interface.name) == 0) {
		ui->shm = wl_registry_bind(registry, name, &wl_shm_interface,
					   1);
	} else if (strcmp(interface, wl_seat_interface.name) == 0) {
		ui->seat = wl_registry_bind(registry, name,
					    &wl_seat_interface,
					    bind_version(version, 4));
		if (ui->seat != NULL) {
			wl_seat_add_listener(ui->seat, &seat_listener, ui);
		}
	} else if (strcmp(interface, wl_output_interface.name) == 0) {
		int index = add_output(ui);

		if (index >= 0) {
			ui->outputs[index].global_name = name;
			ui->outputs[index].output = wl_registry_bind(
				registry, name, &wl_output_interface,
				bind_version(version, 2));
			if (ui->outputs[index].output != NULL) {
				wl_output_add_listener(
					ui->outputs[index].output,
					&output_listener, ui);
			}
		}
	} else if (strcmp(interface,
			  zwlr_layer_shell_v1_interface.name) == 0) {
		ui->layer_shell = wl_registry_bind(
			registry, name, &zwlr_layer_shell_v1_interface,
			bind_version(version, 4));
	} else if (strcmp(interface,
			  wl_data_device_manager_interface.name) == 0) {
		ui->data_manager = wl_registry_bind(
			registry, name, &wl_data_device_manager_interface,
			bind_version(version, 3));
	}
}

static void registry_global_remove(void *data, struct wl_registry *registry,
				   uint32_t name)
{
	launcher_ui *ui = data;
	size_t i;
	int removed = -1;

	(void)registry;
	for (i = 0; i < ui->output_count; i++) {
		if (ui->outputs[i].global_name == name) {
			removed = (int)i;
			break;
		}
	}
	if (removed < 0) {
		return;
	}
	if (ui->outputs[removed].output != NULL) {
		wl_output_destroy(ui->outputs[removed].output);
	}
	if ((size_t)removed + 1 < ui->output_count) {
		memmove(&ui->outputs[removed], &ui->outputs[removed + 1],
			(ui->output_count - (size_t)removed - 1) *
				sizeof(ui->outputs[0]));
	}
	ui->output_count--;
	if (ui->chosen_output == removed) {
		ui->chosen_output = ui->output_count > 0 ? 0 : -1;
		ui->recreate_surface = true;
	} else if (ui->chosen_output > removed) {
		ui->chosen_output--;
	}
	if (ui->chosen_output < 0 && ui->output_count > 0) {
		ui->chosen_output = 0;
	}
}

static const struct wl_registry_listener registry_listener = {
	.global = registry_global,
	.global_remove = registry_global_remove,
};

/* ---------------- lifecycle ---------------- */

bool ui_init(launcher_ui *ui)
{
	struct wl_registry *registry;

	if (ui == NULL) {
		return false;
	}
	ui->chosen_output = -1;
	ui->paste_read_fd = -1;
	ui->repeat_keycode = -1;
	ui->repeat_rate = 25;
	ui->repeat_delay = 600;
	ui->ipc_retry_ms = 0;
	ui->ipc_retry_delay_ms = 10;
	launcher_strbuf_init(&ui->query);
	launcher_strbuf_init(&ui->paste_text);

	ui->xkb_context = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
	ui->display = wl_display_connect(NULL);
	if (ui->display == NULL) {
		LAUNCHER_LOG_ERROR("ui: cannot connect to Wayland display "
				   "(WAYLAND_DISPLAY=%s)",
				   getenv("WAYLAND_DISPLAY") != NULL
					   ? getenv("WAYLAND_DISPLAY")
					   : "<unset>");
		return false;
	}
	registry = wl_display_get_registry(ui->display);
	if (registry == NULL) {
		return false;
	}
	wl_registry_add_listener(registry, &registry_listener, ui);
	if (wl_display_roundtrip(ui->display) < 0) {
		wl_registry_destroy(registry);
		return false;
	}
	wl_registry_destroy(registry);
	/* Second roundtrip: the binds issued while dispatching the
	 * first roundtrip's globals need their own flush+sync for
	 * the compositor's follow-up events (wl_output mode/done,
	 * wl_seat capabilities) to arrive before we create surfaces. */
	if (wl_display_roundtrip(ui->display) < 0) {
		return false;
	}
	if (ui->compositor == NULL || ui->shm == NULL ||
	    ui->layer_shell == NULL) {
		LAUNCHER_LOG_ERROR("ui: compositor lacks required globals "
				   "(compositor/shm/layer-shell)");
		return false;
	}
	if (ui->seat != NULL && ui->data_manager != NULL &&
	    ui->data_device == NULL) {
		ui->data_device =
			wl_data_device_manager_get_data_device(ui->data_manager,
							       ui->seat);
		if (ui->data_device != NULL) {
			ui_clipboard_attach_listener(ui);
		}
	}
	{
		launcher_window_position saved;

		if (launcher_window_state_load_default(&saved)) {
			ui->pos_x = saved.x;
			ui->pos_y = saved.y;
			ui->pos_custom = true;
		}
	}
	ui->ipc = launcher_ipc_client_create(NULL);
	if (ui->ipc == NULL) {
		return false;
	}
	if (!ui_render_init(ui)) {
		return false;
	}
	ui->dirty = true;
	return true;
}

void ui_destroy(launcher_ui *ui)
{
	size_t i;

	if (ui == NULL) {
		return;
	}
	/* A drag interrupted by close (e.g. Escape mid-drag)
	 * still keeps the position it reached. */
	ui_position_persist(ui);
	ui_layer_destroy_surface(ui);
	if (ui->data_device != NULL) {
		wl_data_device_destroy(ui->data_device);
		ui->data_device = NULL;
	}
	if (ui->data_manager != NULL) {
		wl_data_device_manager_destroy(ui->data_manager);
		ui->data_manager = NULL;
	}
	if (ui->selection_offer != NULL) {
		wl_data_offer_destroy(ui->selection_offer);
		ui->selection_offer = NULL;
	}
	if (ui->copy_source != NULL) {
		wl_data_source_destroy(ui->copy_source);
		ui->copy_source = NULL;
	}
	if (ui->paste_read_fd >= 0) {
		close(ui->paste_read_fd);
		ui->paste_read_fd = -1;
	}
	for (i = 0; i < ui->offer_mime_count; i++) {
		free(ui->offer_mimes[i]);
	}
	free(ui->offer_mimes);
	free(ui->copy_text);
	ui_render_fini(ui);
	if (ui->keyboard != NULL) {
		wl_keyboard_destroy(ui->keyboard);
		ui->keyboard = NULL;
	}
	if (ui->pointer != NULL) {
		wl_pointer_destroy(ui->pointer);
		ui->pointer = NULL;
	}
	if (ui->seat != NULL) {
		wl_seat_destroy(ui->seat);
		ui->seat = NULL;
	}
	if (ui->xkb_state != NULL) {
		xkb_state_unref(ui->xkb_state);
		ui->xkb_state = NULL;
	}
	if (ui->xkb_keymap != NULL) {
		xkb_keymap_unref(ui->xkb_keymap);
		ui->xkb_keymap = NULL;
	}
	if (ui->xkb_context != NULL) {
		xkb_context_unref(ui->xkb_context);
		ui->xkb_context = NULL;
	}
	for (i = 0; i < ui->output_count; i++) {
		if (ui->outputs[i].output != NULL) {
			wl_output_destroy(ui->outputs[i].output);
		}
	}
	free(ui->outputs);
	if (ui->layer_shell != NULL) {
		zwlr_layer_shell_v1_destroy(ui->layer_shell);
		ui->layer_shell = NULL;
	}
	if (ui->shm != NULL) {
		wl_shm_destroy(ui->shm);
		ui->shm = NULL;
	}
	if (ui->compositor != NULL) {
		wl_compositor_destroy(ui->compositor);
		ui->compositor = NULL;
	}
	launcher_ipc_results_free(ui->results, ui->result_count);
	launcher_ipc_client_destroy(ui->ipc);
	launcher_strbuf_deinit(&ui->query);
	launcher_strbuf_deinit(&ui->paste_text);
	/* Released late: the flock must stay held until the
	 * surface is gone, or a fresh invocation could overlap
	 * this one's teardown. */
	launcher_ui_instance_release(ui->instance);
	ui->instance = NULL;
	if (ui->display != NULL) {
		wl_display_disconnect(ui->display);
		ui->display = NULL;
	}
}

/* ---------------- main loop ---------------- */

static int compute_timeout_ms(const launcher_ui *ui)
{
	int64_t now = ui_now_ms();
	int timeout = 50;
	int64_t until;

	if (ui->repeat_keycode >= 0 && ui->repeat_rate > 0) {
		until = ui->repeat_next_ms - now;
		if (until < 0) {
			until = 0;
		}
		if (until < timeout) {
			timeout = (int)until;
		}
	}
	if (!launcher_ipc_client_connected(ui->ipc)) {
		until = ui->ipc_retry_ms - now;
		if (until < 0) {
			until = 0;
		}
		if (until < timeout) {
			timeout = (int)until;
		}
	}
	return timeout;
}

int ui_run(launcher_ui *ui)
{
	bool hello_done_prev = false;

	if (ui == NULL || ui->display == NULL) {
		return 1;
	}
	if (!ui_layer_create_surface(ui)) {
		return 1;
	}
	if (ui->seat != NULL && ui->data_manager != NULL &&
	    ui->data_device == NULL) {
		ui->data_device =
			wl_data_device_manager_get_data_device(ui->data_manager,
							       ui->seat);
		if (ui->data_device != NULL) {
			ui_clipboard_attach_listener(ui);
		}
	}

	while (!ui->done) {
		struct pollfd fds[4];
		nfds_t nfds = 0;
		int display_index;
		int ipc_index = -1;
		int paste_index = -1;
		int instance_index = -1;
		int timeout;
		int rc;

		while (wl_display_prepare_read(ui->display) != 0) {
			if (wl_display_dispatch_pending(ui->display) < 0) {
				ui_request_close(ui, 1);
				break;
			}
		}
		if (ui->done) {
			wl_display_cancel_read(ui->display);
			break;
		}
		/* Requests queued since the last read (commits from
		 * surface creation, resizes, acks) only reach the
		 * compositor once flushed; without this the server
		 * never sees our first commit and never configures us. */
		if (wl_display_flush(ui->display) < 0 && errno != EAGAIN) {
			wl_display_cancel_read(ui->display);
			ui_request_close(ui, 1);
			break;
		}
		display_index = (int)nfds;
		fds[nfds].fd = wl_display_get_fd(ui->display);
		fds[nfds].events = POLLIN;
		fds[nfds].revents = 0;
		nfds++;
		if (launcher_ipc_client_connected(ui->ipc)) {
			ipc_index = (int)nfds;
			fds[nfds].fd = launcher_ipc_client_fd(ui->ipc);
			fds[nfds].events = POLLIN;
			fds[nfds].revents = 0;
			nfds++;
		}
		if (ui->paste_read_fd >= 0) {
			paste_index = (int)nfds;
			fds[nfds].fd = ui->paste_read_fd;
			fds[nfds].events = POLLIN;
			fds[nfds].revents = 0;
			nfds++;
		}
		if (launcher_ui_instance_fd(ui->instance) >= 0) {
			instance_index = (int)nfds;
			fds[nfds].fd =
				launcher_ui_instance_fd(ui->instance);
			fds[nfds].events = POLLIN;
			fds[nfds].revents = 0;
			nfds++;
		}
		timeout = compute_timeout_ms(ui);
		rc = poll(fds, nfds, timeout);
		if (rc < 0) {
			wl_display_cancel_read(ui->display);
			if (errno == EINTR) {
				continue;
			}
			ui_request_close(ui, 1);
			break;
		}
		if (rc > 0 && (fds[display_index].revents & POLLIN) != 0) {
			if (wl_display_read_events(ui->display) < 0 ||
			    wl_display_dispatch_pending(ui->display) < 0) {
				ui_request_close(ui, 1);
				break;
			}
		} else {
			wl_display_cancel_read(ui->display);
			(void)wl_display_dispatch_pending(ui->display);
		}

		/* Drag: apply the newest coords from the batch
		 * just dispatched (absolute positioning makes
		 * this timing-independent; see above). The
		 * commit goes out at the top of the next
		 * iteration, before the next poll. */
		if (ui->drag.active) {
			ui_drag_apply_latest(ui);
		}

		/* IPC: connect retries, then drain + consume slots. */
		if (!launcher_ipc_client_connected(ui->ipc)) {
			if (ui->catalogue_state_known) {
				/* Daemon went away: its last reported
				 * completeness no longer describes the
				 * (future) reconnected catalogue. */
				ui->catalogue_state_known = false;
				ui->catalogue_state =
					LAUNCHER_CATALOGUE_NOT_INITIALIZED;
				ui_render_invalidate(ui);
			}
			int64_t now = ui_now_ms();

			if (now >= ui->ipc_retry_ms) {
				/* Bounded exponential backoff from
				 * 10 ms (a daemon becoming ready at
				 * 120 ms is then found within ~10-20 ms,
				 * not up to a fixed 200 ms tick). */
				int64_t delay = ui->ipc_retry_delay_ms;

				if (delay < 10) {
					delay = 10;
				}
				if (launcher_ipc_client_try_connect(ui->ipc,
								    true)) {
					ui->ipc_retry_delay_ms = 10;
				} else {
					ui->ipc_retry_ms = now + delay;
					ui->ipc_retry_delay_ms =
						delay * 2 > 200 ? 200
								: delay * 2;
				}
			}
		} else {
			bool hello_done;

			launcher_ipc_client_process(ui->ipc);
			hello_done = launcher_ipc_client_hello_done(ui->ipc);
			if (hello_done && !hello_done_prev) {
				/* (Re)connect: submit the current query
				 * text so results (and completeness)
				 * refresh for this session instead of
				 * showing a dead session's leftovers. */
				ui_input_on_query_changed(ui);
			}
			hello_done_prev = hello_done;
			ui_input_handle_ipc(ui);
		}

		/* Clipboard paste data. */
		if (paste_index >= 0 && rc > 0 &&
		    (fds[paste_index].revents & (POLLIN | POLLHUP)) != 0) {
			ui_clipboard_paste_readable(ui);
		}

		/* Single-instance wake-up: a second invocation
		 * wants this window focused (handled below via
		 * the recreate path; query state untouched). */
		if (instance_index >= 0 && rc > 0 &&
		    (fds[instance_index].revents & POLLIN) != 0 &&
		    launcher_ui_instance_handle_wakeup(ui->instance)) {
			ui_layer_focus(ui);
		}

		ui_keyboard_repeat_tick(ui);

		if (ui->recreate_surface) {
			ui->recreate_surface = false;
			ui_layer_destroy_surface(ui);
			(void)ui_layer_create_surface(ui);
		}
		if (ui->dirty) {
			ui_render_draw(ui);
		}
		(void)ipc_index;
	}
	return ui->exit_code;
}
