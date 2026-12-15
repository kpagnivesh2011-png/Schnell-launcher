#ifndef LAUNCHER_UI_H
#define LAUNCHER_UI_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <cairo.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include <wayland-client.h>
#include <wayland-client-protocol.h>
#include <xkbcommon/xkbcommon.h>

#include "launcher/ipc.h"
#include "launcher/strbuf.h"
#include "launcher/window_state.h"
#include "../client/instance.h"

/*
 * Native Wayland UI state (internal, plan §11). One rectangle:
 * a text input on top, live results directly underneath, nothing
 * else. All search happens in the daemon over IPC; this process
 * only edits the query string, tracks selection/scroll, and
 * draws. Files are split by concern:
 *   wayland.c     display/registry/outputs/seat, main poll loop
 *   layer_shell.c layer surface lifecycle and resize handling
 *   keyboard.c    xkb keys, repeat, clipboard (paste + copy)
 *   input.c       query editing, selection, activation requests
 *   render.c      cairo/FreeType drawing over wl_shm buffers
 */

#define UI_DEFAULT_WIDTH 600
#define UI_MIN_WIDTH 280
#define UI_EDGE_MARGIN 16
#define UI_DRAG_HEIGHT 12 /* top drag strip (grip dots) */
#define UI_INPUT_HEIGHT 52
#define UI_ROW_HEIGHT 52
#define UI_MAX_VISIBLE 8
#define UI_PADDING 16

typedef struct {
	struct wl_output *output;
	uint32_t global_name; /* registry name, for removal handling */
	int mode_width;	 /* physical px from wl_output.mode */
	int mode_height; /* physical px */
	int scale;	 /* wl_output.scale (integer, >= 1) */
	bool done;	 /* wl_output.done received */
} ui_output;

typedef struct {
	/* Wayland globals */
	struct wl_display *display;
	struct wl_compositor *compositor;
	struct wl_shm *shm;
	struct wl_seat *seat;
	struct zwlr_layer_shell_v1 *layer_shell;
	struct wl_data_device_manager *data_manager;

	ui_output *outputs;
	size_t output_count;
	size_t output_cap;
	int chosen_output; /* index into outputs, -1 = compositor choice */

	/* Layer surface */
	struct wl_surface *surface;
	struct zwlr_layer_surface_v1 *layer_surface;
	int surf_width;	 /* configured logical size */
	int surf_height;
	bool configured;
	bool recreate_surface;
	bool surface_closed;
	int requested_width; /* last size sent via set_size */
	int requested_height;
	/* Window position = layer margins from the output's
	 * top-left (logical px). pos_custom is set once a saved
	 * or dragged position exists; until then the surface is
	 * centred exactly as before. requested_margin_* is the
	 * last pair sent via set_margin (redundant-commit skip). */
	int pos_x;
	int pos_y;
	bool pos_custom;
	bool pos_dirty; /* moved since last successful save */
	int requested_margin_left;
	int requested_margin_top;
	launcher_window_drag drag;

	/* Seat objects */
	struct wl_keyboard *keyboard;
	struct wl_pointer *pointer;
	struct wl_data_device *data_device;
	uint32_t keyboard_serial;
	uint32_t pointer_serial;
	double pointer_x;
	double pointer_y;

	/* Keyboard / repeat */
	struct xkb_context *xkb_context;
	struct xkb_keymap *xkb_keymap;
	struct xkb_state *xkb_state;
	uint32_t repeat_rate;  /* keys/sec, 0 = disabled */
	uint32_t repeat_delay; /* ms before repeat starts */
	int repeat_keycode;	   /* evdev+8 code held for repeat, -1 none */
	int64_t repeat_next_ms;  /* CLOCK_MONOTONIC deadline */
	bool key_pressed[256];   /* indexed by (keycode & 0xff) scratch */

	/* Clipboard */
	struct wl_data_offer *selection_offer;
	char **offer_mimes;
	size_t offer_mime_count;
	struct wl_data_source *copy_source;
	char *copy_text; /* owned by copy_source lifetime */
	int paste_read_fd; /* -1 none */
	launcher_strbuf paste_text;

	/* Query editing (input.c) */
	launcher_strbuf query;
	size_t cursor;		   /* byte offset into query */
	size_t sel_start;	   /* selection [sel_start, sel_end) bytes */
	size_t sel_end;
	bool sel_active;

	/* Results + selection (input.c owns the array) */
	launcher_ipc_result *results;
	size_t result_count;
	uint64_t results_generation; /* generation the list belongs to */
	uint64_t latest_generation;  /* last submitted generation */
	size_t selected;
	size_t scroll_offset;
	bool awaiting_ack;
	/* Catalogue completeness from the daemon (RESULTS/STATUS);
	 * known=false until the daemon reports it (older daemon or
	 * not yet connected), in which case no indicator is shown. */
	uint32_t catalogue_state;
	bool catalogue_state_known;

	/* IPC */
	launcher_ipc_client *ipc;
	/* Single-instance guard: non-NULL while this process is
	 * the one live window; a second invocation wakes it via
	 * the control socket and exits (may be NULL when the
	 * guard was unavailable, i.e. failed open). */
	launcher_ui_instance *instance;
	int64_t ipc_retry_ms; /* next connect-retry deadline (-1 = now) */
	int64_t ipc_retry_delay_ms; /* current backoff step (10..200 ms) */
	double wheel_accum;	       /* fractional wheel-step accumulator */
	bool ipc_spawn_attempted;

	/* Render (render.c) */
	struct {
		bool busy;
		struct wl_buffer *buffer;
		struct wl_shm_pool *pool;
		unsigned char *data; /* mmap */
		size_t data_size;
		cairo_surface_t *surface;
		void *listener_data; /* owned slot info for release cb */
		int width;  /* buffer px */
		int height; /* buffer px */
		int scale;
		int buffer_height; /* wl_buffer view height in px (<= the
				    pool capacity height in `height`) */
	} buffers[2];
	int buffer_size_width; /* logical size buffers were built for */
	char *text_scratch;	 /* reused measurement buffer (render.c) */
	size_t text_scratch_cap;
	size_t *highlight_positions; /* reused match-position scratch */
	size_t highlight_cap;
	int buffer_size_height;
	bool draw_deferred; /* a draw was requested while every
			     buffer was busy/compositor-owned; the
			     next buffer release turns this (and
			     only this) back into dirty. A plain
			     release must never redraw by itself. */
	bool dirty;
	FT_Library ft_library;
	FT_Face ft_face;
	cairo_font_face_t *font_face;
	bool font_fallback; /* cairo toy font instead of FreeType */

	/* Loop control */
	bool done;
	int exit_code;
} launcher_ui;

/* wayland.c */
int64_t ui_now_ms(void);
bool ui_init(launcher_ui *ui);
void ui_destroy(launcher_ui *ui);
int ui_run(launcher_ui *ui);
void ui_request_close(launcher_ui *ui, int exit_code);
int ui_output_logical_width(const launcher_ui *ui);
int ui_output_logical_height(const launcher_ui *ui);
int ui_surface_scale(const launcher_ui *ui);
int ui_desired_width(const launcher_ui *ui);
int ui_desired_height(const launcher_ui *ui);

/* layer_shell.c */
bool ui_layer_create_surface(launcher_ui *ui);
void ui_layer_destroy_surface(launcher_ui *ui);
void ui_layer_focus(launcher_ui *ui); /* re-invocation while open */
void ui_layer_update_size(launcher_ui *ui); /* set_size/set_margin when changed */
void ui_layer_move_to(launcher_ui *ui, int x, int y); /* drag: margins + commit */

/* input.c */
void ui_input_on_query_changed(launcher_ui *ui);
bool ui_input_insert_bytes(launcher_ui *ui, const char *bytes, size_t len);
void ui_input_backspace(launcher_ui *ui);
void ui_input_delete(launcher_ui *ui);
void ui_input_move_left(launcher_ui *ui);
void ui_input_move_right(launcher_ui *ui);
void ui_input_home(launcher_ui *ui);
void ui_input_end(launcher_ui *ui);
void ui_input_select_all(launcher_ui *ui);
void ui_input_move_selection(launcher_ui *ui, int delta);
void ui_input_move_selection_clamped(launcher_ui *ui, int delta);
void ui_input_apply_results(launcher_ui *ui, uint64_t generation,
			     launcher_ipc_result *results, size_t count);
void ui_input_activate_selected(launcher_ui *ui);
void ui_input_activate_selected_alternate(launcher_ui *ui);
void ui_input_handle_ack(launcher_ui *ui);
void ui_input_handle_error(launcher_ui *ui);
void ui_input_handle_ipc(launcher_ui *ui); /* results/ack/error slots */
size_t ui_visible_rows(const launcher_ui *ui);

/* keyboard.c */
void ui_keyboard_handle_key(launcher_ui *ui, uint32_t keycode, bool pressed);
void ui_keyboard_repeat_tick(launcher_ui *ui);
bool ui_clipboard_copy(launcher_ui *ui, const char *text);
void ui_clipboard_paste_request(launcher_ui *ui);
void ui_clipboard_paste_readable(launcher_ui *ui);
void ui_clipboard_attach_listener(launcher_ui *ui);
bool ui_keyboard_mod_control(const launcher_ui *ui);

/* render.c */
bool ui_render_init(launcher_ui *ui);
void ui_render_fini(launcher_ui *ui);
void ui_render_draw(launcher_ui *ui);
void ui_render_invalidate(launcher_ui *ui);
void ui_render_buffers_reset(launcher_ui *ui);

#endif /* LAUNCHER_UI_H */
