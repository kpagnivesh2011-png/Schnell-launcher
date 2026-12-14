/*
 * Keyboard handling (xkbcommon) and clipboard integration for
 * the Wayland UI: printable characters edit the query and submit
 * immediately (via input.c), Backspace/Delete likewise, arrows
 * move the selection, Enter activates, Alt+Space activates the
 * alternate action (daemon dispatches by result type), Escape
 * closes, Ctrl+A selects all and Ctrl+V pastes the current
 * Wayland selection.
 * Calculator activation offers the formatted value as the
 * selection (text/plain) before the client exits.
 *
 * Auto-repeat is synthesized from wl_keyboard.repeat_info with
 * the main loop's CLOCK_MONOTONIC deadlines (keyboard.c owns the
 * state; wayland.c calls ui_keyboard_repeat_tick each iteration).
 */

#include "ui.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "launcher/logging.h"
#include "launcher/memory.h"

#define KEYCODE_OFFSET 8
#define MAX_TRACKED_KEYS 256

bool ui_keyboard_mod_control(const launcher_ui *ui)
{
	if (ui == NULL || ui->xkb_state == NULL) {
		return false;
	}
	return xkb_state_mod_name_is_active(
		       ui->xkb_state, XKB_MOD_NAME_CTRL,
		       XKB_STATE_MODS_DEPRESSED) != 0;
}

static bool mod_active(const launcher_ui *ui, const char *name)
{
	if (ui->xkb_state == NULL) {
		return false;
	}
	return xkb_state_mod_name_is_active(ui->xkb_state, name,
					    XKB_STATE_MODS_DEPRESSED) != 0;
}

/* -------- clipboard: copy (calculator result / Ctrl+C) -------- */

static void copy_source_send(void *data, struct wl_data_source *source,
			     const char *mime_type, int32_t fd)
{
	launcher_ui *ui = data;
	const char *text;
	size_t len;
	size_t sent = 0;

	(void)source;
	(void)mime_type;
	text = ui->copy_text != NULL ? ui->copy_text : "";
	len = strlen(text);
	while (sent < len) {
		ssize_t written = write(fd, text + sent, len - sent);

		if (written < 0) {
			if (errno == EINTR) {
				continue;
			}
			break;
		}
		if (written == 0) {
			break;
		}
		sent += (size_t)written;
	}
	close(fd);
}

static void copy_source_cancelled(void *data,
				  struct wl_data_source *source)
{
	launcher_ui *ui = data;

	(void)source;
	free(ui->copy_text);
	ui->copy_text = NULL;
	if (ui->copy_source != NULL) {
		wl_data_source_destroy(ui->copy_source);
		ui->copy_source = NULL;
	}
}

static const struct wl_data_source_listener copy_source_listener = {
	.send = copy_source_send,
	.cancelled = copy_source_cancelled,
};

bool ui_clipboard_copy(launcher_ui *ui, const char *text)
{
	struct wl_data_source *source;

	if (ui == NULL || ui->data_device == NULL ||
	    ui->data_manager == NULL || text == NULL) {
		return false;
	}
	if (ui->keyboard_serial == 0 && ui->pointer_serial == 0) {
		return false; /* set_selection needs a seat serial */
	}
	free(ui->copy_text);
	ui->copy_text = launcher_strdup(text);
	if (ui->copy_text == NULL) {
		return false;
	}
	if (ui->copy_source != NULL) {
		wl_data_source_destroy(ui->copy_source);
		ui->copy_source = NULL;
	}
	source = wl_data_device_manager_create_data_source(ui->data_manager);
	if (source == NULL) {
		free(ui->copy_text);
		ui->copy_text = NULL;
		return false;
	}
	ui->copy_source = source;
	wl_data_source_add_listener(source, &copy_source_listener, ui);
	wl_data_source_offer(source, "text/plain;charset=utf-8");
	wl_data_source_offer(source, "text/plain");
	wl_data_source_offer(source, "UTF8_STRING");
	wl_data_device_set_selection(ui->data_device, source,
				     ui->keyboard_serial != 0
					     ? ui->keyboard_serial
					     : ui->pointer_serial);
	return true;
}

/* -------- clipboard: paste (Ctrl+V) -------- */

static void clear_offer_mimes(launcher_ui *ui);

static void offer_mime_type(void *data, struct wl_data_offer *offer,
			    const char *mime_type)
{
	launcher_ui *ui = data;
	char **grown;

	(void)offer;
	grown = realloc(ui->offer_mimes,
			(ui->offer_mime_count + 1) * sizeof(*grown));
	if (grown == NULL) {
		return;
	}
	ui->offer_mimes = grown;
	ui->offer_mimes[ui->offer_mime_count] =
		launcher_strdup(mime_type != NULL ? mime_type : "");
	if (ui->offer_mimes[ui->offer_mime_count] != NULL) {
		ui->offer_mime_count++;
	}
}

static void offer_action_ignore(void *data, struct wl_data_offer *offer,
				uint32_t actions)
{
	(void)data;
	(void)offer;
	(void)actions;
}

static const struct wl_data_offer_listener offer_listener = {
	.offer = offer_mime_type,
	.source_actions = offer_action_ignore,
	.action = offer_action_ignore,
};

static void device_data_offer(void *data, struct wl_data_device *device,
			      struct wl_data_offer *offer)
{
	launcher_ui *ui = data;

	(void)device;
	/* Wire order is data_offer, then mime_type events, then
	 * selection: the offer listener must be attached here or
	 * the mime events are discarded by libwayland. */
	clear_offer_mimes(ui);
	if (offer != NULL) {
		wl_data_offer_add_listener(offer, &offer_listener, ui);
	}
}

static void device_enter_ignore(void *data, struct wl_data_device *device,
				uint32_t serial, struct wl_surface *surface,
				wl_fixed_t x, wl_fixed_t y,
				struct wl_data_offer *offer)
{
	(void)data;
	(void)device;
	(void)serial;
	(void)surface;
	(void)x;
	(void)y;
	(void)offer;
}

static void device_leave_ignore(void *data, struct wl_data_device *device)
{
	(void)data;
	(void)device;
}

static void device_motion_ignore(void *data, struct wl_data_device *device,
				 uint32_t time, wl_fixed_t x, wl_fixed_t y)
{
	(void)data;
	(void)device;
	(void)time;
	(void)x;
	(void)y;
}

static void device_drop_ignore(void *data, struct wl_data_device *device)
{
	(void)data;
	(void)device;
}

static void clear_offer_mimes(launcher_ui *ui)
{
	size_t i;

	for (i = 0; i < ui->offer_mime_count; i++) {
		free(ui->offer_mimes[i]);
	}
	free(ui->offer_mimes);
	ui->offer_mimes = NULL;
	ui->offer_mime_count = 0;
}

static void selection_event(void *data, struct wl_data_device *device,
			    struct wl_data_offer *offer)
{
	launcher_ui *ui = data;

	(void)device;
	if (ui->selection_offer != NULL) {
		wl_data_offer_destroy(ui->selection_offer);
		ui->selection_offer = NULL;
	}
	/* Mime types were already collected at data_offer time. */
	LAUNCHER_LOG_INFO("ui: selection offer %p (%zu mime types)",
			  (void *)offer, ui->offer_mime_count);
	ui->selection_offer = offer;
	if (offer != NULL) {
		/* In case selection arrived without a preceding
		 * data_offer dispatch (listener already attached
		 * is harmless to re-add only when count is zero). */
		if (ui->offer_mime_count == 0) {
			wl_data_offer_add_listener(offer, &offer_listener,
						   ui);
		}
	}
}

static const struct wl_data_device_listener data_device_listener = {
	.data_offer = device_data_offer,
	.enter = device_enter_ignore,
	.leave = device_leave_ignore,
	.motion = device_motion_ignore,
	.drop = device_drop_ignore,
	.selection = selection_event,
};

void ui_clipboard_attach_listener(launcher_ui *ui)
{
	if (ui != NULL && ui->data_device != NULL) {
		wl_data_device_add_listener(ui->data_device,
					    &data_device_listener, ui);
	}
}

static const char *preferred_paste_mime(const launcher_ui *ui)
{
	static const char *const preferred[] = {
		"text/plain;charset=utf-8", "UTF-8", "UTF8_STRING",
		"text/plain", "STRING",
	};
	size_t p;
	size_t i;

	for (p = 0; p < sizeof(preferred) / sizeof(preferred[0]); p++) {
		for (i = 0; i < ui->offer_mime_count; i++) {
			if (ui->offer_mimes[i] != NULL &&
			    strcmp(ui->offer_mimes[i], preferred[p]) == 0) {
				return preferred[p];
			}
		}
	}
	if (ui->offer_mime_count > 0) {
		return ui->offer_mimes[0];
	}
	/* No mime recorded (e.g. events raced us): try the usual
	 * text mime; the source owner simply won't write if it
	 * cannot serve it, and the paste finishes empty. */
	return "text/plain;charset=utf-8";
}

void ui_clipboard_paste_request(launcher_ui *ui)
{
	int fds[2];
	const char *mime;

	if (ui == NULL || ui->selection_offer == NULL ||
	    ui->paste_read_fd >= 0) {
		return;
	}
	mime = preferred_paste_mime(ui);
	LAUNCHER_LOG_INFO("ui: paste requested offer=%p mime=%s",
			  (void *)ui->selection_offer,
			  mime != NULL ? mime : "<none>");
	if (mime == NULL) {
		return;
	}
	if (pipe(fds) != 0) {
		return;
	}
	/* Keep the write end for the compositor; we own the read end
	 * until EOF (compositor closes its end after sending). */
	wl_data_offer_receive(ui->selection_offer, mime, fds[1]);
	close(fds[1]);
	{
		int flags = fcntl(fds[0], F_GETFL, 0);

		if (flags >= 0) {
			(void)fcntl(fds[0], F_SETFL, flags | O_NONBLOCK);
		}
	}
	ui->paste_read_fd = fds[0];
	launcher_strbuf_clear(&ui->paste_text);
}

void ui_clipboard_paste_readable(launcher_ui *ui)
{
	char chunk[1024];

	if (ui == NULL || ui->paste_read_fd < 0) {
		return;
	}
	for (;;) {
		ssize_t got = read(ui->paste_read_fd, chunk, sizeof(chunk));

		if (got < 0) {
			if (errno == EINTR) {
				continue;
			}
			if (errno == EAGAIN || errno == EWOULDBLOCK) {
				return;
			}
			break; /* treat errors like EOF below */
		}
		if (got == 0) {
			break; /* EOF: compositor finished sending */
		}
		(void)launcher_strbuf_append_n(&ui->paste_text, chunk,
					       (size_t)got);
		if (ui->paste_text.len > LAUNCHER_IPC_MAX_QUERY) {
			break;
		}
	}
	/* EOF or error: finish the paste. */
	LAUNCHER_LOG_INFO("ui: paste finished bytes=%zu",
			  ui->paste_text.len);
	close(ui->paste_read_fd);
	ui->paste_read_fd = -1;
	{
		launcher_strbuf cleaned = {0};
		size_t i;

		launcher_strbuf_init(&cleaned);
		for (i = 0; i < ui->paste_text.len; i++) {
			unsigned char c =
				(unsigned char)ui->paste_text.data[i];

			if (c == '\n' || c == '\r' || c == '\t') {
				(void)launcher_strbuf_append_char(&cleaned,
								  ' ');
			} else if (c >= 0x20 && c != 0x7f) {
				(void)launcher_strbuf_append_char(&cleaned,
								  (char)c);
			}
		}
		if (cleaned.len > 0) {
			(void)ui_input_insert_bytes(
				ui, launcher_strbuf_cstr(&cleaned), cleaned.len);
		}
		launcher_strbuf_deinit(&cleaned);
		launcher_strbuf_clear(&ui->paste_text);
	}
}

/* -------- key handling -------- */

static bool is_tracked_key(int keycode)
{
	return keycode >= 0 && keycode < MAX_TRACKED_KEYS;
}

static void handle_pressed_key(launcher_ui *ui, uint32_t keycode)
{
	xkb_keysym_t sym;
	bool control;

	if (ui->xkb_state == NULL) {
		return;
	}
	sym = xkb_state_key_get_one_sym(ui->xkb_state, keycode);
	control = mod_active(ui, XKB_MOD_NAME_CTRL);

	switch (sym) {
	case XKB_KEY_Escape:
		ui_request_close(ui, 0);
		return;
	case XKB_KEY_Return:
	case XKB_KEY_KP_Enter:
		ui_input_activate_selected(ui);
		return;
	case XKB_KEY_BackSpace:
		ui_input_backspace(ui);
		return;
	case XKB_KEY_Delete:
		ui_input_delete(ui);
		return;
	case XKB_KEY_Up:
		ui_input_move_selection(ui, -1);
		return;
	case XKB_KEY_Down:
		ui_input_move_selection(ui, 1);
		return;
	case XKB_KEY_Left:
		ui_input_move_left(ui);
		return;
	case XKB_KEY_Right:
		ui_input_move_right(ui);
		return;
	case XKB_KEY_Home:
		ui_input_home(ui);
		return;
	case XKB_KEY_End:
		ui_input_end(ui);
		return;
	case XKB_KEY_space:
		if (mod_active(ui, XKB_MOD_NAME_ALT)) {
			/* Alt+Space: alternate activation of the
			 * selected result (daemon dispatches by
			 * type). Plain space falls through to text
			 * insertion below. */
			ui_input_activate_selected_alternate(ui);
			return;
		}
		break;
	case XKB_KEY_a:
	case XKB_KEY_A:
		if (control) {
			ui_input_select_all(ui);
			return;
		}
		break;
	case XKB_KEY_v:
	case XKB_KEY_V:
		if (control) {
			ui_clipboard_paste_request(ui);
			return;
		}
		break;
	case XKB_KEY_c:
	case XKB_KEY_C:
		if (control) {
			const char *text =
				ui->sel_active
					? launcher_strbuf_cstr(&ui->query)
					: launcher_strbuf_cstr(&ui->query);
			size_t len = ui->sel_active
					     ? ui->sel_end - ui->sel_start
					     : ui->query.len;
			char *copy = malloc(len + 1);

			if (copy != NULL) {
				memcpy(copy,
				       text + (ui->sel_active
						       ? ui->sel_start
						       : 0),
				       len);
				copy[len] = '\0';
				(void)ui_clipboard_copy(ui, copy);
				free(copy);
			}
			return;
		}
		break;
	default:
		break;
	}
	if (control || mod_active(ui, XKB_MOD_NAME_ALT)) {
		return; /* other modified keys are shortcuts, not text */
	}
	{
		char buffer[64];
		int len = xkb_state_key_get_utf8(ui->xkb_state, keycode,
						 buffer, sizeof(buffer));

		if (len > 0) {
			(void)ui_input_insert_bytes(ui, buffer, (size_t)len);
		}
	}
}

void ui_keyboard_handle_key(launcher_ui *ui, uint32_t keycode, bool pressed)
{
	bool was_down;
	bool is_down;

	if (ui == NULL) {
		return;
	}
	if (ui->xkb_state != NULL) {
		(void)xkb_state_update_key(ui->xkb_state, keycode,
					   pressed ? XKB_KEY_DOWN
						   : XKB_KEY_UP);
	}
	was_down = false;
	is_down = false;
	if (is_tracked_key((int)keycode)) {
		was_down = ui->key_pressed[keycode & 0xff];
		ui->key_pressed[keycode & 0xff] = pressed;
		is_down = pressed;
	}
	if (pressed) {
		bool alt_space = false;

		if (ui->xkb_state != NULL) {
			alt_space =
				xkb_state_key_get_one_sym(ui->xkb_state,
							  keycode) ==
					XKB_KEY_space &&
				mod_active(ui, XKB_MOD_NAME_ALT);
		}
		handle_pressed_key(ui, keycode);
		/* Alt+Space activates once; never arm repeat for it
		 * (holding it must not re-activate). */
		if (!alt_space && ui->repeat_rate > 0 &&
		    (int64_t)keycode < INT32_MAX) {
			ui->repeat_keycode = (int)keycode;
			/* First repeat after the configured delay. */
			ui->repeat_next_ms =
				ui_now_ms() + (int64_t)ui->repeat_delay;
		}
	} else {
		(void)is_down;
		if (ui->repeat_keycode == (int)keycode) {
			ui->repeat_keycode = -1;
		}
	}
	(void)was_down;
}

void ui_keyboard_repeat_tick(launcher_ui *ui)
{
	int64_t now;

	if (ui == NULL || ui->repeat_keycode < 0 ||
	    ui->repeat_rate == 0) {
		return;
	}
	now = ui_now_ms();
	while (now >= ui->repeat_next_ms) {
		/* Re-run the press for character/navigation keys; the
		 * xkb state still shows the key down, so utf8/keysym
		 * lookups behave like a fresh press. Escape/Enter
		 * repeats would close/activate repeatedly, so only
		 * editing/navigation keys repeat. */
		xkb_keysym_t sym = XKB_KEY_NoSymbol;

		if (ui->xkb_state != NULL) {
			sym = xkb_state_key_get_one_sym(
				ui->xkb_state, (uint32_t)ui->repeat_keycode);
		}
		switch (sym) {
		case XKB_KEY_Escape:
		case XKB_KEY_Return:
		case XKB_KEY_KP_Enter:
			ui->repeat_keycode = -1;
			return;
		case XKB_KEY_space:
			if (mod_active(ui, XKB_MOD_NAME_ALT)) {
				/* Held Alt+Space must not repeat
				 * the alternate activation. */
				ui->repeat_keycode = -1;
				return;
			}
			handle_pressed_key(ui, (uint32_t)ui->repeat_keycode);
			break;
		default:
			handle_pressed_key(ui, (uint32_t)ui->repeat_keycode);
			break;
		}
		ui->repeat_next_ms += 1000 / (int64_t)ui->repeat_rate;
		if (ui->done) {
			return;
		}
	}
}
