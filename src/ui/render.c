/*
 * Cairo rendering over double-buffered wl_shm surfaces (plan
 * §11.4: redraw only on change, reuse buffers, no animations).
 * Fonts come from fontconfig + FreeType (one family, fixed
 * sizes, no configuration UI), drawn through cairo-ft. If
 * fontconfig/FreeType setup fails, the cairo toy font is the
 * fallback so the launcher still works.
 */

#define _GNU_SOURCE 1
#include "ui.h"

#include <errno.h>
#include <fcntl.h>
#include <fontconfig/fontconfig.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include <cairo-ft.h>

#include "launcher/logging.h"

#define COLOUR_BG_R 0.09
#define COLOUR_BG_G 0.10
#define COLOUR_BG_B 0.12
#define COLOUR_BG_A 0.96
#define COLOUR_TEXT_R 0.95
#define COLOUR_TEXT_G 0.95
#define COLOUR_TEXT_B 0.96
#define COLOUR_SUB_R 0.62
#define COLOUR_SUB_G 0.65
#define COLOUR_SUB_B 0.70
#define COLOUR_PLACEHOLDER_R 0.50
#define COLOUR_BORDER_R 1.0
#define COLOUR_BORDER_G 1.0
#define COLOUR_BORDER_B 1.0
#define COLOUR_BORDER_A 0.18
#define COLOUR_SELECTED_R 1.0
#define COLOUR_SELECTED_G 1.0
#define COLOUR_SELECTED_B 1.0
#define COLOUR_SELECTED_A 0.15

static const char PLACEHOLDER[] =
	"Search applications, files, calculate\xe2\x80\xa6";

/* ---------------- font ---------------- */

bool ui_render_init(launcher_ui *ui)
{
	FcPattern *pattern;
	FcPattern *match;
	FcChar8 *file = NULL;
	int face_index = 0;
	FT_Face face = NULL;

	ui->font_fallback = true;
	if (FT_Init_FreeType(&ui->ft_library) != 0) {
		LAUNCHER_LOG_ERROR("ui: FreeType initialisation failed, "
				   "using cairo toy font");
		ui->ft_library = NULL;
		return true;
	}
	if (FcInit() == FcFalse) {
		goto fallback;
	}
	pattern = FcPatternCreate();
	if (pattern == NULL) {
		goto fallback;
	}
	FcPatternAddString(pattern, FC_FAMILY, (const FcChar8 *)"sans");
	FcPatternAddInteger(pattern, FC_PIXEL_SIZE, 16);
	FcPatternAddInteger(pattern, FC_WEIGHT, FC_WEIGHT_REGULAR);
	FcPatternAddInteger(pattern, FC_SLANT, FC_SLANT_ROMAN);
	{
		FcResult fc_result = FcResultMatch;

		match = FcFontMatch(NULL, pattern, &fc_result);
		if (fc_result != FcResultMatch) {
			if (match != NULL) {
				FcPatternDestroy(match);
			}
			match = NULL;
		}
	}
	FcPatternDestroy(pattern);
	if (match == NULL) {
		goto fallback;
	}
	if (FcPatternGetString(match, FC_FILE, 0, &file) != FcResultMatch ||
	    file == NULL ||
	    FcPatternGetInteger(match, FC_INDEX, 0, &face_index) !=
		    FcResultMatch) {
		FcPatternDestroy(match);
		goto fallback;
	}
	if (FT_New_Face(ui->ft_library, (const char *)file, face_index,
			&face) != 0 ||
	    face == NULL) {
		FcPatternDestroy(match);
		goto fallback;
	}
	FcPatternDestroy(match);
	FT_Set_Pixel_Sizes(face, 0, 16);
	ui->ft_face = face;
	ui->font_face = cairo_ft_font_face_create_for_ft_face(face, 0);
	if (ui->font_face == NULL) {
		LAUNCHER_LOG_ERROR("ui: cairo-ft font face failed, using "
				   "cairo toy font");
		goto fallback_keep_face;
	}
	ui->font_fallback = false;
	return true;

fallback_keep_face:
	ui->font_fallback = true;
	return true;
fallback:
	if (ui->ft_library != NULL) {
		FT_Done_FreeType(ui->ft_library);
		ui->ft_library = NULL;
	}
	return true;
}

void ui_render_fini(launcher_ui *ui)
{
	if (ui->font_face != NULL) {
		cairo_font_face_destroy(ui->font_face);
		ui->font_face = NULL;
	}
	if (ui->ft_face != NULL) {
		FT_Done_Face(ui->ft_face);
		ui->ft_face = NULL;
	}
	if (ui->ft_library != NULL) {
		FT_Done_FreeType(ui->ft_library);
		ui->ft_library = NULL;
	}
}

/* ---------------- text helpers ---------------- */

static void apply_font(cairo_t *cr, const launcher_ui *ui, double size)
{
	cairo_set_font_size(cr, size);
	if (!ui->font_fallback && ui->font_face != NULL) {
		cairo_set_font_face(cr, ui->font_face);
	} else {
		cairo_select_font_face(cr, "sans", CAIRO_FONT_SLANT_NORMAL,
				       CAIRO_FONT_WEIGHT_NORMAL);
	}
}

static double text_width(cairo_t *cr, const launcher_ui *ui,
			 const char *text, size_t len, double size)
{
	char *copy;
	cairo_text_extents_t extents;
	double width;

	if (len == 0) {
		return 0.0;
	}
	copy = malloc(len + 1);
	if (copy == NULL) {
		return 0.0;
	}
	memcpy(copy, text, len);
	copy[len] = '\0';
	apply_font(cr, ui, size);
	cairo_text_extents(cr, copy, &extents);
	width = extents.x_advance;
	free(copy);
	return width;
}

/* Copy of text ellipsised with "…" to fit max_width (caller frees). */
static char *ellipsised(cairo_t *cr, const launcher_ui *ui,
			const char *text, double size, double max_width)
{
	static const char ellipsis[] = "\xe2\x80\xa6";
	size_t len;
	size_t keep;

	len = strlen(text);
	if (text_width(cr, ui, text, len, size) <= max_width) {
		char *copy = malloc(len + 1);

		if (copy != NULL) {
			memcpy(copy, text, len + 1);
		}
		return copy;
	}
	keep = len;
	while (keep > 0) {
		char *candidate;
		size_t candidate_len;
		double width;

		/* Step back one codepoint. */
		keep--;
		while (keep > 0 &&
		       ((unsigned char)text[keep] & 0xC0) == 0x80) {
			keep--;
		}
		candidate_len = keep + 3;
		candidate = malloc(candidate_len + 1);
		if (candidate == NULL) {
			return NULL;
		}
		memcpy(candidate, text, keep);
		memcpy(candidate + keep, ellipsis, 3);
		candidate[candidate_len] = '\0';
		width = text_width(cr, ui, candidate, candidate_len, size);
		if (width <= max_width) {
			return candidate;
		}
		free(candidate);
	}
	return malloc(1);
}

static void draw_text(cairo_t *cr, const launcher_ui *ui, const char *text,
		      double x, double baseline, double size, double max_width,
		      double r, double g, double b, double a)
{
	char *shown;

	shown = ellipsised(cr, ui, text, size, max_width);
	if (shown == NULL) {
		return;
	}
	apply_font(cr, ui, size);
	cairo_set_source_rgba(cr, r, g, b, a);
	cairo_move_to(cr, x, baseline);
	cairo_show_text(cr, shown);
	free(shown);
}

static void rounded_rect(cairo_t *cr, double x, double y, double w, double h,
			 double radius)
{
	cairo_new_path(cr);
	cairo_move_to(cr, x + radius, y);
	cairo_line_to(cr, x + w - radius, y);
	cairo_arc(cr, x + w - radius, y + radius, radius, -M_PI / 2.0, 0.0);
	cairo_line_to(cr, x + w, y + h - radius);
	cairo_arc(cr, x + w - radius, y + h - radius, radius, 0.0, M_PI / 2.0);
	cairo_line_to(cr, x + radius, y + h);
	cairo_arc(cr, x + radius, y + h - radius, radius, M_PI / 2.0, M_PI);
	cairo_line_to(cr, x, y + radius);
	cairo_arc(cr, x + radius, y + radius, radius, M_PI, 3.0 * M_PI / 2.0);
	cairo_close_path(cr);
}

/* ---------------- buffers ---------------- */

typedef struct {
	launcher_ui *ui;
	int slot;
} ui_buffer_slot_info;

static void buffer_release(void *data, struct wl_buffer *buffer)
{
	ui_buffer_slot_info *info = data;

	(void)buffer;
	if (info != NULL && info->ui != NULL && info->slot >= 0 &&
	    info->slot < 2) {
		info->ui->buffers[info->slot].busy = false;
		info->ui->dirty = true;
	}
}

static const struct wl_buffer_listener buffer_listener = {
	.release = buffer_release,
};

static void slot_destroy(launcher_ui *ui, int slot)
{
	(void)ui;
	if (ui->buffers[slot].surface != NULL) {
		cairo_surface_destroy(ui->buffers[slot].surface);
		ui->buffers[slot].surface = NULL;
	}
	if (ui->buffers[slot].buffer != NULL) {
		wl_buffer_destroy(ui->buffers[slot].buffer);
		ui->buffers[slot].buffer = NULL;
	}
	if (ui->buffers[slot].pool != NULL) {
		wl_shm_pool_destroy(ui->buffers[slot].pool);
		ui->buffers[slot].pool = NULL;
	}
	if (ui->buffers[slot].data != NULL) {
		munmap(ui->buffers[slot].data, ui->buffers[slot].data_size);
		ui->buffers[slot].data = NULL;
	}
	free(ui->buffers[slot].listener_data);
	ui->buffers[slot].listener_data = NULL;
	ui->buffers[slot].busy = false;
	ui->buffers[slot].width = 0;
	ui->buffers[slot].height = 0;
	ui->buffers[slot].data_size = 0;
}

void ui_render_buffers_reset(launcher_ui *ui)
{
	slot_destroy(ui, 0);
	slot_destroy(ui, 1);
	ui->buffer_size_width = 0;
	ui->buffer_size_height = 0;
}

static bool slot_create(launcher_ui *ui, int slot, int width_px, int height_px,
			int scale)
{
	size_t stride;
	size_t size;
	int fd;

	stride = (size_t)width_px * 4;
	if (height_px <= 0 || stride / 4 != (size_t)width_px ||
	    (size_t)height_px > SIZE_MAX / stride) {
		return false;
	}
	size = stride * (size_t)height_px;
	fd = memfd_create("launcher-ui", MFD_CLOEXEC);
	if (fd < 0) {
		return false;
	}
	if (ftruncate(fd, (off_t)size) != 0) {
		close(fd);
		return false;
	}
	ui->buffers[slot].data =
		mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (ui->buffers[slot].data == MAP_FAILED) {
		ui->buffers[slot].data = NULL;
		close(fd);
		return false;
	}
	ui->buffers[slot].data_size = size;
	ui->buffers[slot].pool = wl_shm_create_pool(ui->shm, fd,
						    (int32_t)size);
	close(fd);
	if (ui->buffers[slot].pool == NULL) {
		slot_destroy(ui, slot);
		return false;
	}
	ui->buffers[slot].buffer = wl_shm_pool_create_buffer(
		ui->buffers[slot].pool, 0, width_px, height_px,
		(int32_t)stride, WL_SHM_FORMAT_ARGB8888);
	if (ui->buffers[slot].buffer == NULL) {
		slot_destroy(ui, slot);
		return false;
	}
	{
		ui_buffer_slot_info *info = malloc(sizeof(*info));

		if (info == NULL) {
			slot_destroy(ui, slot);
			return false;
		}
		info->ui = ui;
		info->slot = slot;
		ui->buffers[slot].listener_data = info;
		wl_buffer_add_listener(ui->buffers[slot].buffer,
				       &buffer_listener, info);
	}
	ui->buffers[slot].surface = cairo_image_surface_create_for_data(
		ui->buffers[slot].data, CAIRO_FORMAT_ARGB32, width_px,
		height_px, (int)stride);
	if (ui->buffers[slot].surface == NULL ||
	    cairo_surface_status(ui->buffers[slot].surface) !=
		    CAIRO_STATUS_SUCCESS) {
		slot_destroy(ui, slot);
		return false;
	}
	ui->buffers[slot].width = width_px;
	ui->buffers[slot].height = height_px;
	ui->buffers[slot].scale = scale;
	ui->buffers[slot].busy = false;
	return true;
}

static bool slot_matches(const launcher_ui *ui, int slot, int width_px,
			 int height_px, int scale)
{
	return ui->buffers[slot].buffer != NULL &&
	       ui->buffers[slot].width == width_px &&
	       ui->buffers[slot].height == height_px &&
	       ui->buffers[slot].scale == scale;
}

static bool ensure_buffers(launcher_ui *ui, int *out_scale)
{
	int scale = ui_surface_scale(ui);
	int width_px;
	int height_px;
	int i;
	bool have_current = false;

	if (scale < 1) {
		scale = 1;
	}
	*out_scale = scale;
	if (ui->surface == NULL || ui->surf_width <= 0 ||
	    ui->surf_height <= 0 || ui->shm == NULL) {
		return false;
	}
	width_px = ui->surf_width * scale;
	height_px = ui->surf_height * scale;
	for (i = 0; i < 2; i++) {
		if (slot_matches(ui, i, width_px, height_px, scale)) {
			have_current = true;
			break;
		}
	}
	if (!have_current) {
		/* Size/scale changed (result count growth). The
		 * currently displayed buffer stays busy until it is
		 * replaced, so recreating only a *free* slot at the
		 * new size and drawing into it is the way out;
		 * requiring both slots free would deadlock resize. */
		bool created = false;

		for (i = 0; i < 2 && !created; i++) {
			if (!ui->buffers[i].busy) {
				slot_destroy(ui, i);
				created = slot_create(ui, i, width_px,
						      height_px, scale);
			}
		}
		if (!created) {
			return false; /* retry when a buffer releases */
		}
		have_current = true;
	}
	/* Opportunistically rebuild a stale free slot too, restoring
	 * double buffering at the new size. */
	for (i = 0; i < 2; i++) {
		if (!ui->buffers[i].busy &&
		    !slot_matches(ui, i, width_px, height_px, scale)) {
			slot_destroy(ui, i);
			(void)slot_create(ui, i, width_px, height_px, scale);
		}
	}
	ui->buffer_size_width = ui->surf_width;
	ui->buffer_size_height = ui->surf_height;
	return have_current;
}

/* ---------------- drawing ---------------- */

void ui_render_invalidate(launcher_ui *ui)
{
	if (ui != NULL) {
		ui->dirty = true;
	}
}

/* Byte offset into the query where the visible window starts, so
 * the cursor stays visible in `avail` px. */
static size_t query_display_start(cairo_t *cr, const launcher_ui *ui,
				  double avail)
{
	const char *q = launcher_strbuf_cstr(&ui->query);
	size_t start = 0;

	while (start < ui->cursor &&
	       text_width(cr, ui, q + start, ui->query.len - start, 17.0) >
		       avail) {
		size_t next = start + 1;

		while (next < ui->query.len &&
		       ((unsigned char)q[next] & 0xC0) == 0x80) {
			next++;
		}
		start = next;
	}
	return start;
}

void ui_render_draw(launcher_ui *ui)
{
	int scale = 1;
	int slot = -1;
	int i;
	cairo_t *cr;
	double width;
	double height;
	size_t visible;
	size_t row;

	if (ui == NULL || !ui->configured || ui->surface == NULL ||
	    ui->surf_width <= 0 || ui->surf_height <= 0) {
		return;
	}
	if (!ui->dirty) {
		return;
	}
	if (!ensure_buffers(ui, &scale)) {
		ui->dirty = true; /* retry when a buffer releases */
		return;
	}
	for (i = 0; i < 2; i++) {
		if (!ui->buffers[i].busy &&
		    ui->buffers[i].width == ui->surf_width * scale &&
		    ui->buffers[i].height == ui->surf_height * scale &&
		    ui->buffers[i].scale == scale) {
			slot = i;
			break;
		}
	}
	if (slot < 0) {
		ui->dirty = true;
		return;
	}
	ui->dirty = false;
	width = (double)ui->surf_width;
	height = (double)ui->surf_height;

	cr = cairo_create(ui->buffers[slot].surface);
	if (cr == NULL) {
		ui->dirty = true;
		return;
	}
	cairo_scale(cr, (double)scale, (double)scale);
	cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
	cairo_paint(cr);
	cairo_set_operator(cr, CAIRO_OPERATOR_OVER);

	/* Container. */
	rounded_rect(cr, 0.5, 0.5, width - 1.0, height - 1.0, 10.0);
	cairo_set_source_rgba(cr, COLOUR_BG_R, COLOUR_BG_G, COLOUR_BG_B,
			      COLOUR_BG_A);
	cairo_fill_preserve(cr);
	cairo_set_source_rgba(cr, COLOUR_BORDER_R, COLOUR_BORDER_G,
			      COLOUR_BORDER_B, COLOUR_BORDER_A);
	cairo_set_line_width(cr, 1.0);
	cairo_stroke(cr);

	/* Input text. */
	{
		cairo_font_extents_t font_extents;
		double baseline;
		double avail = width - 2.0 * (double)UI_PADDING;

		apply_font(cr, ui, 17.0);
		cairo_font_extents(cr, &font_extents);
		baseline = (double)UI_INPUT_HEIGHT / 2.0 +
			   (font_extents.ascent - font_extents.descent) /
				   2.0;
		if (ui->query.len == 0) {
			draw_text(cr, ui, PLACEHOLDER, (double)UI_PADDING,
				  baseline, 17.0, avail, COLOUR_PLACEHOLDER_R,
				  COLOUR_PLACEHOLDER_R, COLOUR_PLACEHOLDER_R + 0.04,
				  1.0);
		} else {
			const char *q = launcher_strbuf_cstr(&ui->query);
			size_t start = query_display_start(cr, ui, avail);
			double cursor_x;
			double text_top = baseline - font_extents.ascent;
			double text_height =
				font_extents.ascent + font_extents.descent;

			if (ui->sel_active && ui->sel_end > ui->sel_start) {
				double sel_x0 = (double)UI_PADDING +
					text_width(cr, ui, q + start,
						   ui->sel_start - start, 17.0);
				double sel_x1 = (double)UI_PADDING +
					text_width(cr, ui, q + start,
						   ui->sel_end - start, 17.0);

				cairo_rectangle(cr, sel_x0, text_top,
						sel_x1 - sel_x0, text_height);
				cairo_set_source_rgba(cr, 0.30, 0.45, 0.85, 0.55);
				cairo_fill(cr);
			}
			cairo_save(cr);
			cairo_rectangle(cr, (double)UI_PADDING, 0.0, avail,
					(double)UI_INPUT_HEIGHT);
			cairo_clip(cr);
			cairo_set_source_rgba(cr, COLOUR_TEXT_R, COLOUR_TEXT_G,
					      COLOUR_TEXT_B, 1.0);
			apply_font(cr, ui, 17.0);
			cairo_move_to(cr, (double)UI_PADDING, baseline);
			cairo_show_text(cr, q + start);
			cairo_restore(cr);
			cursor_x = (double)UI_PADDING +
				   text_width(cr, ui, q + start,
					      ui->cursor - start, 17.0);
			cairo_set_source_rgba(cr, COLOUR_TEXT_R, COLOUR_TEXT_G,
					      COLOUR_TEXT_B, 1.0);
			cairo_set_line_width(cr, 1.5);
			cairo_move_to(cr, cursor_x, text_top);
			cairo_line_to(cr, cursor_x, text_top + text_height);
			cairo_stroke(cr);
		}
	}

	/* Separator under the input when results are present. */
	if (ui->result_count > 0) {
		cairo_rectangle(cr, (double)UI_PADDING,
				(double)UI_INPUT_HEIGHT - 1.0,
				width - 2.0 * (double)UI_PADDING, 1.0);
		cairo_set_source_rgba(cr, COLOUR_BORDER_R, COLOUR_BORDER_G,
				      COLOUR_BORDER_B, COLOUR_BORDER_A);
		cairo_fill(cr);
	}

	/* Result rows. */
	visible = ui_visible_rows(ui);
	for (row = 0; row < visible; row++) {
		size_t index = ui->scroll_offset + row;
		const launcher_ipc_result *result;
		double y0;
		double avail;
		bool selected;

		if (index >= ui->result_count) {
			break;
		}
		result = &ui->results[index];
		y0 = (double)UI_INPUT_HEIGHT + (double)row * (double)UI_ROW_HEIGHT;
		avail = width - 2.0 * (double)UI_PADDING;
		selected = index == ui->selected;
		if (selected) {
			rounded_rect(cr, 6.0, y0 + 4.0, width - 12.0,
				     (double)UI_ROW_HEIGHT - 8.0, 6.0);
			cairo_set_source_rgba(cr, COLOUR_SELECTED_R,
					      COLOUR_SELECTED_G,
					      COLOUR_SELECTED_B,
					      COLOUR_SELECTED_A);
			cairo_fill(cr);
		}
		if (result->subtitle != NULL && result->subtitle[0] != '\0') {
			draw_text(cr, ui,
				  result->title != NULL ? result->title : "",
				  (double)UI_PADDING, y0 + 22.0, 15.0, avail,
				  COLOUR_TEXT_R, COLOUR_TEXT_G, COLOUR_TEXT_B,
				  1.0);
			draw_text(cr, ui, result->subtitle, (double)UI_PADDING,
				  y0 + 41.0, 12.0, avail, COLOUR_SUB_R,
				  COLOUR_SUB_G, COLOUR_SUB_B, 1.0);
		} else {
			cairo_font_extents_t font_extents;
			double baseline;

			apply_font(cr, ui, 15.0);
			cairo_font_extents(cr, &font_extents);
			baseline = y0 + (double)UI_ROW_HEIGHT / 2.0 +
				   (font_extents.ascent -
				    font_extents.descent) /
					   2.0;
			draw_text(cr, ui,
				  result->title != NULL ? result->title : "",
				  (double)UI_PADDING, baseline, 15.0, avail,
				  COLOUR_TEXT_R, COLOUR_TEXT_G, COLOUR_TEXT_B,
				  1.0);
		}
	}

	cairo_destroy(cr);
	ui->buffers[slot].busy = true;
	wl_surface_set_buffer_scale(ui->surface, scale);
	wl_surface_attach(ui->surface, ui->buffers[slot].buffer, 0, 0);
	wl_surface_damage_buffer(ui->surface, 0, 0,
				 ui->buffers[slot].width,
				 ui->buffers[slot].height);
	wl_surface_commit(ui->surface);
}
