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
#include "launcher/matcher.h"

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
	free(ui->text_scratch);
	ui->text_scratch = NULL;
	ui->text_scratch_cap = 0;
	free(ui->highlight_positions);
	ui->highlight_positions = NULL;
	ui->highlight_cap = 0;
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

/* Reused scratch for cairo measurement: cairo's toy text API
 * needs a NUL-terminated string, but measuring must not malloc
 * per call (the old code did, per codepoint-step). One buffer in
 * the ui struct grows to the longest measurement and is reused;
 * measurement calls are never nested across a held pointer. */
static bool scratch_ensure(launcher_ui *ui, size_t needed)
{
	char *grown;
	size_t capacity;

	if (needed <= ui->text_scratch_cap) {
		return true;
	}
	capacity = ui->text_scratch_cap != 0 ? ui->text_scratch_cap : 256;
	while (capacity < needed) {
		capacity *= 2;
	}
	grown = realloc(ui->text_scratch, capacity);
	if (grown == NULL) {
		return false;
	}
	ui->text_scratch = grown;
	ui->text_scratch_cap = capacity;
	return true;
}

/* Width of text[0..len) plus an optional suffix, measured via
 * the scratch buffer (left holding the measured string). */
static double measure_parts(cairo_t *cr, const launcher_ui *ui,
			    const char *text, size_t len,
			    const char *suffix, size_t suffix_len,
			    double size)
{
	cairo_text_extents_t extents;
	double width;
	launcher_ui *mutable_ui = (launcher_ui *)ui;

	if (len > SIZE_MAX - suffix_len - 1 ||
	    !scratch_ensure(mutable_ui, len + suffix_len + 1)) {
		return 0.0;
	}
	memcpy(mutable_ui->text_scratch, text, len);
	if (suffix_len > 0) {
		memcpy(mutable_ui->text_scratch + len, suffix, suffix_len);
	}
	mutable_ui->text_scratch[len + suffix_len] = '\0';
	apply_font(cr, ui, size);
	cairo_text_extents(cr, mutable_ui->text_scratch, &extents);
	width = extents.x_advance;
	return width;
}

static double text_width(cairo_t *cr, const launcher_ui *ui,
			 const char *text, size_t len, double size)
{
	if (len == 0) {
		return 0.0;
	}
	return measure_parts(cr, ui, text, len, NULL, 0, size);
}

static size_t utf8_prev_boundary(const char *text, size_t len, size_t pos)
{
	if (pos > len) {
		pos = len;
	}
	while (pos > 0 && pos < len &&
	       ((unsigned char)text[pos] & 0xC0) == 0x80) {
		pos--;
	}
	return pos;
}

static size_t utf8_next_boundary(const char *text, size_t len, size_t pos)
{
	size_t next;

	if (pos >= len) {
		return len;
	}
	next = pos + 1;
	while (next < len && ((unsigned char)text[next] & 0xC0) == 0x80) {
		next++;
	}
	return next;
}

/* Copy of text ellipsised with "…" to fit max_width (caller
 * frees). Binary search over codepoint boundaries (widths are
 * monotonic in the kept prefix for positive glyph advances),
 * measuring through the scratch buffer: O(log n) measurements,
 * no per-measurement allocation. */
static char *ellipsised(cairo_t *cr, const launcher_ui *ui,
			const char *text, double size, double max_width)
{
	static const char ellipsis[] = "\xe2\x80\xa6";
	size_t len = strlen(text);
	size_t lo;
	size_t hi;
	char *copy;

	if (text_width(cr, ui, text, len, size) <= max_width) {
		copy = malloc(len + 1);
		if (copy != NULL) {
			memcpy(copy, text, len + 1);
		}
		return copy;
	}
	if (measure_parts(cr, ui, "", 0, ellipsis, 3, size) > max_width) {
		return malloc(1); /* even "…" alone does not fit */
	}
	lo = 0; /* prefix+ellipsis fits (just checked) */
	hi = len;
	if (measure_parts(cr, ui, text, len, ellipsis, 3, size) <=
	    max_width) {
		hi = len; /* whole text + ellipsis fits (kerning edge) */
		lo = len;
	} else {
		while (utf8_next_boundary(text, len, lo) < hi) {
			size_t mid = utf8_prev_boundary(text, len,
							(lo + hi) / 2);

			if (mid <= lo) {
				mid = utf8_next_boundary(text, len, lo);
			}
			if (mid >= hi) {
				break;
			}
			if (measure_parts(cr, ui, text, mid, ellipsis, 3,
					  size) <= max_width) {
				lo = mid;
			} else {
				hi = mid;
			}
		}
	}
	copy = malloc(lo + 4);
	if (copy == NULL) {
		return NULL;
	}
	memcpy(copy, text, lo);
	memcpy(copy + lo, ellipsis, 3);
	copy[lo + 3] = '\0';
	return copy;
}

/* Highlight positions for one displayed field (query vs text),
 * computed into the ui scratch. Returns the count (0 = none).
 * Capped so a pathological paste cannot make per-frame DP
 * allocation unbounded; overlong candidates simply skip. */
static size_t compute_highlight_positions(launcher_ui *ui,
					  const char *query,
					  const char *text)
{
	size_t query_len = strlen(query);
	double score = 0.0;
	size_t count = 0;

	if (query_len == 0 || query_len > 256 || text == NULL ||
	    strlen(text) > 1024) {
		return 0;
	}
	if (query_len > ui->highlight_cap) {
		size_t *grown = realloc(ui->highlight_positions,
					query_len * sizeof(*grown));

		if (grown == NULL) {
			return 0;
		}
		ui->highlight_positions = grown;
		ui->highlight_cap = query_len;
	}
	if (!launcher_matcher_score_with_positions(
		    query, text, &score, ui->highlight_positions,
		    ui->highlight_cap, &count)) {
		return 0;
	}
	return count;
}

static void draw_text(cairo_t *cr, const launcher_ui *ui, const char *text,
		      double x, double baseline, double size, double max_width,
		      double r, double g, double b, double a,
		      const size_t *positions, size_t position_count)
{
	char *shown;
	size_t shown_len;
	size_t i;
	double cursor_x;

	shown = ellipsised(cr, ui, text, size, max_width);
	if (shown == NULL) {
		return;
	}
	shown_len = strlen(shown);
	apply_font(cr, ui, size);
	cairo_set_source_rgba(cr, r, g, b, a);
	if (positions == NULL || position_count == 0) {
		cairo_move_to(cr, x, baseline);
		cairo_show_text(cr, shown);
		free(shown);
		return;
	}
	/* Draw in same-highlight runs; matched codepoints (any
	 * query byte position inside them) use the accent colour.
	 * Positions index the original text; the ellipsised form
	 * is its prefix, so indices map directly. */
	cursor_x = x;
	i = 0;
	while (i < shown_len) {
		size_t run_next = utf8_next_boundary(shown, shown_len, i);
		size_t p;
		bool highlighted = false;
		double run_width;

		for (p = 0; p < position_count; p++) {
			if (positions[p] >= i && positions[p] < run_next) {
				highlighted = true;
				break;
			}
			if (positions[p] >= run_next) {
				break;
			}
		}
		while (run_next < shown_len) {
			size_t next = utf8_next_boundary(shown, shown_len,
							 run_next);
			bool next_highlighted = false;

			for (p = 0; p < position_count; p++) {
				if (positions[p] >= run_next &&
				    positions[p] < next) {
					next_highlighted = true;
					break;
				}
				if (positions[p] >= next) {
					break;
				}
			}
			if (next_highlighted != highlighted) {
				break;
			}
			run_next = next;
		}
		run_width = text_width(cr, ui, shown + i, run_next - i, size);
		if (highlighted) {
			cairo_set_source_rgba(cr, 1.0, 0.72, 0.32, 1.0);
		} else {
			cairo_set_source_rgba(cr, r, g, b, a);
		}
		/* text_width left the run in the scratch buffer
		 * (width 0 only on scratch OOM: skip the run). */
		if (run_width > 0.0 && ui->text_scratch != NULL) {
			cairo_move_to(cr, cursor_x, baseline);
			cairo_show_text(cr, ui->text_scratch);
		}
		cursor_x += run_width;
		i = run_next;
	}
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
		/* A release alone is not a redraw request: only a
		 * draw that was deferred for lack of a free buffer
		 * becomes pending again. Setting dirty here
		 * unconditionally self-sustains a repaint loop
		 * (draw -> release -> dirty -> draw ...). */
		if (info->ui->draw_deferred) {
			info->ui->draw_deferred = false;
			info->ui->dirty = true;
		}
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
	ui->buffers[slot].buffer_height = 0;
	ui->buffers[slot].scale = 0;
	ui->buffers[slot].data_size = 0;
}

void ui_render_buffers_reset(launcher_ui *ui)
{
	slot_destroy(ui, 0);
	slot_destroy(ui, 1);
	ui->buffer_size_width = 0;
	ui->buffer_size_height = 0;
}

/* Buffers are organised as max-height pools with cheap
 * per-height wl_buffer views: the memfd/mmap/pool/cairo surface
 * are created once at capacity height (input + 8 rows) for a
 * given width/scale, and height changes (result-count growth)
 * only swap the wl_buffer view (a single protocol object),
 * instead of recreating both shm buffers per resize. The cairo
 * surface is the capacity; drawing clips to the logical size
 * and the attached view exposes exactly that region. */

static bool slot_create_buffer_view(launcher_ui *ui, int slot,
				    int view_height_px)
{
	int stride = ui->buffers[slot].width * 4;

	if (ui->buffers[slot].pool == NULL || ui->buffers[slot].busy ||
	    view_height_px <= 0 || view_height_px > ui->buffers[slot].height) {
		return false;
	}
	if (ui->buffers[slot].buffer != NULL) {
		wl_buffer_destroy(ui->buffers[slot].buffer);
		ui->buffers[slot].buffer = NULL;
		ui->buffers[slot].buffer_height = 0;
	}
	ui->buffers[slot].buffer = wl_shm_pool_create_buffer(
		ui->buffers[slot].pool, 0, ui->buffers[slot].width,
		view_height_px, stride, WL_SHM_FORMAT_ARGB8888);
	if (ui->buffers[slot].buffer == NULL) {
		return false;
	}
	wl_buffer_add_listener(ui->buffers[slot].buffer, &buffer_listener,
			       ui->buffers[slot].listener_data);
	ui->buffers[slot].buffer_height = view_height_px;
	return true;
}

/* Create a capacity pool (destroying any previous contents; the
 * caller ensured the slot is free) plus a view of view_height_px. */
static bool slot_create_pool(launcher_ui *ui, int slot, int width_px,
			     int cap_height_px, int view_height_px, int scale)
{
	size_t stride;
	size_t size;
	int fd;
	ui_buffer_slot_info *info;

	stride = (size_t)width_px * 4;
	if (width_px <= 0 || cap_height_px <= 0 || view_height_px <= 0 ||
	    view_height_px > cap_height_px ||
	    stride / 4 != (size_t)width_px ||
	    (size_t)cap_height_px > SIZE_MAX / stride) {
		return false;
	}
	slot_destroy(ui, slot);
	size = stride * (size_t)cap_height_px;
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
	ui->buffers[slot].pool =
		wl_shm_create_pool(ui->shm, fd, (int32_t)size);
	close(fd);
	if (ui->buffers[slot].pool == NULL) {
		slot_destroy(ui, slot);
		return false;
	}
	info = malloc(sizeof(*info));
	if (info == NULL) {
		slot_destroy(ui, slot);
		return false;
	}
	info->ui = ui;
	info->slot = slot;
	ui->buffers[slot].listener_data = info;
	ui->buffers[slot].surface = cairo_image_surface_create_for_data(
		ui->buffers[slot].data, CAIRO_FORMAT_ARGB32, width_px,
		cap_height_px, (int)stride);
	if (ui->buffers[slot].surface == NULL ||
	    cairo_surface_status(ui->buffers[slot].surface) !=
		    CAIRO_STATUS_SUCCESS) {
		slot_destroy(ui, slot);
		return false;
	}
	ui->buffers[slot].width = width_px;
	ui->buffers[slot].height = cap_height_px;
	ui->buffers[slot].scale = scale;
	ui->buffers[slot].busy = false;
	ui->buffers[slot].buffer_height = 0;
	return slot_create_buffer_view(ui, slot, view_height_px);
}

/* Pool reusable for this width/scale at at least this height? */
static bool slot_matches_pool(const launcher_ui *ui, int slot, int width_px,
			      int needed_height_px, int scale)
{
	return ui->buffers[slot].pool != NULL &&
	       ui->buffers[slot].data != NULL &&
	       ui->buffers[slot].width == width_px &&
	       ui->buffers[slot].height >= needed_height_px &&
	       ui->buffers[slot].scale == scale;
}

/* Drawable right now: matching pool plus a view at this height. */
static bool slot_matches(const launcher_ui *ui, int slot, int width_px,
			 int height_px, int scale)
{
	return slot_matches_pool(ui, slot, width_px, height_px, scale) &&
	       ui->buffers[slot].buffer != NULL &&
	       ui->buffers[slot].buffer_height == height_px;
}

static bool ensure_buffers(launcher_ui *ui, int *out_scale)
{
	int scale = ui_surface_scale(ui);
	int width_px;
	int height_px;
	int cap_height_px;
	int max_height_px;
	int i;
	bool created_pool = false;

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
	max_height_px = (UI_DRAG_HEIGHT + UI_INPUT_HEIGHT +
			 UI_MAX_VISIBLE * UI_ROW_HEIGHT) *
			scale;
	cap_height_px = height_px > max_height_px ? height_px
						  : max_height_px;
	for (i = 0; i < 2; i++) {
		if (ui->buffers[i].busy) {
			continue; /* compositor-owned: never touch */
		}
		if (slot_matches_pool(ui, i, width_px, height_px, scale)) {
			if (ui->buffers[i].buffer_height != height_px) {
				(void)slot_create_buffer_view(ui, i,
							      height_px);
			}
			continue;
		}
		if (created_pool) {
			continue; /* spread pool recreation over draws */
		}
		created_pool = slot_create_pool(ui, i, width_px,
						cap_height_px, height_px,
						scale);
	}
	ui->buffer_size_width = ui->surf_width;
	ui->buffer_size_height = ui->surf_height;
	for (i = 0; i < 2; i++) {
		if (slot_matches(ui, i, width_px, height_px, scale)) {
			return true;
		}
	}
	return false; /* retry when a buffer releases (draw_deferred) */
}

/* ---------------- drawing ---------------- */

void ui_render_invalidate(launcher_ui *ui)
{
	if (ui != NULL) {
		ui->dirty = true;
	}
}

/* Byte offset into the query where the visible window starts, so
 * the cursor stays visible in `avail` px. Binary search for the
 * smallest codepoint boundary start <= cursor whose suffix fits
 * (suffix widths shrink monotonically as the start advances). */
static size_t query_display_start(cairo_t *cr, const launcher_ui *ui,
				  double avail)
{
	const char *q = launcher_strbuf_cstr(&ui->query);
	size_t lo = 0; /* suffix from lo does not fit (checked below) */
	size_t hi = ui->cursor; /* answer is in (lo, hi], or 0 */

	if (ui->cursor == 0 ||
	    text_width(cr, ui, q, ui->query.len, 17.0) <= avail) {
		return 0;
	}
	while (utf8_next_boundary(q, ui->query.len, lo) < hi) {
		size_t mid = utf8_prev_boundary(q, ui->query.len,
						(lo + hi) / 2);

		if (mid <= lo) {
			mid = utf8_next_boundary(q, ui->query.len, lo);
		}
		if (mid >= hi) {
			break;
		}
		if (text_width(cr, ui, q + mid, ui->query.len - mid, 17.0) <=
		    avail) {
			hi = mid;
		} else {
			lo = mid;
		}
	}
	/* hi is either feasible, or adjacent to lo (the first
	 * feasible boundary or the cursor itself, matching the old
	 * step-by-step scan's stopping point). */
	if (hi < ui->cursor &&
	    text_width(cr, ui, q + hi, ui->query.len - hi, 17.0) > avail) {
		size_t next = utf8_next_boundary(q, ui->query.len, hi);

		if (next <= ui->cursor) {
			hi = next;
		}
	}
	return hi;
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
		/* No usable buffer right now: park the request in
		 * draw_deferred. The buffer release path re-arms
		 * dirty exactly once when a slot frees up. */
		ui->dirty = false;
		ui->draw_deferred = true;
		return;
	}
	for (i = 0; i < 2; i++) {
		if (!ui->buffers[i].busy &&
		    slot_matches(ui, i, ui->surf_width * scale,
				 ui->surf_height * scale, scale)) {
			slot = i;
			break;
		}
	}
	if (slot < 0) {
		ui->dirty = false;
		ui->draw_deferred = true; /* retry on buffer release */
		return;
	}
	ui->dirty = false;
	ui->draw_deferred = false;
	width = (double)ui->surf_width;
	height = (double)ui->surf_height;

	cr = cairo_create(ui->buffers[slot].surface);
	if (cr == NULL) {
		ui->dirty = true;
		return;
	}
	cairo_scale(cr, (double)scale, (double)scale);
	/* Clear only the logical region: the cairo surface is the
	 * max-height capacity, the wl_buffer view may be shorter. */
	cairo_rectangle(cr, 0.0, 0.0, width, height);
	cairo_clip(cr);
	cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
	cairo_paint(cr);
	cairo_reset_clip(cr);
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

	/* Drag grip: three quiet dots centred in the top strip,
	 * the only mouse affordance (press there + move drags). */
	{
		double grip_x = width / 2.0;
		double grip_y = (double)UI_DRAG_HEIGHT / 2.0;
		int dot;

		cairo_set_source_rgba(cr, COLOUR_SUB_R, COLOUR_SUB_G,
				      COLOUR_SUB_B, 0.55);
		for (dot = -1; dot <= 1; dot++) {
			cairo_arc(cr, grip_x + (double)dot * 9.0, grip_y,
				  1.6, 0.0, 2.0 * M_PI);
			cairo_fill(cr);
		}
	}

	/* Input text. */
	{
		cairo_font_extents_t font_extents;
		double baseline;
		double avail = width - 2.0 * (double)UI_PADDING;
		const char *catalogue_indicator = NULL;
		double catalogue_indicator_width = 0.0;

		if (ui->catalogue_state_known &&
		    ui->catalogue_state !=
			    (uint32_t)LAUNCHER_CATALOGUE_READY &&
		    ui->catalogue_state !=
			    (uint32_t)LAUNCHER_CATALOGUE_NOT_INITIALIZED) {
			catalogue_indicator =
				ui->catalogue_state ==
						(uint32_t)LAUNCHER_CATALOGUE_FAILED
					? "index incomplete"
					: "indexing\xe2\x80\xa6";
			catalogue_indicator_width = text_width(
				cr, ui, catalogue_indicator,
				strlen(catalogue_indicator), 11.0);
			if (avail > catalogue_indicator_width + 24.0) {
				avail -= catalogue_indicator_width + 12.0;
			} else {
				catalogue_indicator = NULL;
			}
		}

		apply_font(cr, ui, 17.0);
		cairo_font_extents(cr, &font_extents);
		baseline = (double)UI_DRAG_HEIGHT +
			   (double)UI_INPUT_HEIGHT / 2.0 +
			   (font_extents.ascent - font_extents.descent) /
				   2.0;
		if (ui->query.len == 0) {
			draw_text(cr, ui, PLACEHOLDER, (double)UI_PADDING,
				  baseline, 17.0, avail, COLOUR_PLACEHOLDER_R,
				  COLOUR_PLACEHOLDER_R, COLOUR_PLACEHOLDER_R + 0.04,
				  1.0, NULL, 0);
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
			cairo_rectangle(cr, (double)UI_PADDING,
					(double)UI_DRAG_HEIGHT, avail,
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
		/* Catalogue completeness hint at the right end of the
		 * input row (only while indexing is incomplete). */
		if (catalogue_indicator != NULL) {
			cairo_font_extents_t small_extents;
			double small_baseline;

			apply_font(cr, ui, 11.0);
			cairo_font_extents(cr, &small_extents);
			small_baseline =
				(double)UI_DRAG_HEIGHT +
				(double)UI_INPUT_HEIGHT / 2.0 +
				(small_extents.ascent - small_extents.descent) /
					2.0;
			draw_text(cr, ui, catalogue_indicator,
				  width - (double)UI_PADDING -
					  catalogue_indicator_width,
				  small_baseline, 11.0,
				  catalogue_indicator_width,
				  COLOUR_PLACEHOLDER_R, COLOUR_PLACEHOLDER_R,
				  COLOUR_PLACEHOLDER_R + 0.04, 1.0, NULL, 0);
		}
	}

	/* Separator under the input when results are present. */
	if (ui->result_count > 0) {
		cairo_rectangle(cr, (double)UI_PADDING,
				(double)(UI_DRAG_HEIGHT + UI_INPUT_HEIGHT) -
					1.0,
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
		y0 = (double)(UI_DRAG_HEIGHT + UI_INPUT_HEIGHT) +
		     (double)row * (double)UI_ROW_HEIGHT;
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
			const char *title_text =
				result->title != NULL ? result->title : "";
			size_t highlight = compute_highlight_positions(
				ui, launcher_strbuf_cstr(&ui->query), title_text);

			draw_text(cr, ui, title_text,
				  (double)UI_PADDING, y0 + 22.0, 15.0, avail,
				  COLOUR_TEXT_R, COLOUR_TEXT_G, COLOUR_TEXT_B,
				  1.0,
				  highlight != 0 ? ui->highlight_positions
						 : NULL,
				  highlight);
			highlight = compute_highlight_positions(
				ui, launcher_strbuf_cstr(&ui->query),
				result->subtitle);
			draw_text(cr, ui, result->subtitle, (double)UI_PADDING,
				  y0 + 41.0, 12.0, avail, COLOUR_SUB_R,
				  COLOUR_SUB_G, COLOUR_SUB_B, 1.0,
				  highlight != 0 ? ui->highlight_positions
						 : NULL,
				  highlight);
		} else {
			cairo_font_extents_t font_extents;
			double baseline;

			apply_font(cr, ui, 15.0);
			cairo_font_extents(cr, &font_extents);
			baseline = y0 + (double)UI_ROW_HEIGHT / 2.0 +
				   (font_extents.ascent -
				    font_extents.descent) /
					   2.0;
			{
				const char *title_text =
					result->title != NULL ? result->title : "";
				size_t highlight = compute_highlight_positions(
					ui, launcher_strbuf_cstr(&ui->query),
					title_text);

				draw_text(cr, ui, title_text,
					  (double)UI_PADDING, baseline, 15.0,
					  avail, COLOUR_TEXT_R,
					  COLOUR_TEXT_G, COLOUR_TEXT_B, 1.0,
					  highlight != 0
						  ? ui->highlight_positions
						  : NULL,
					  highlight);
			}
		}
	}

	cairo_destroy(cr);
	ui->buffers[slot].busy = true;
	wl_surface_set_buffer_scale(ui->surface, scale);
	wl_surface_attach(ui->surface, ui->buffers[slot].buffer, 0, 0);
	wl_surface_damage_buffer(ui->surface, 0, 0,
				 ui->buffers[slot].width,
				 ui->buffers[slot].buffer_height);
	wl_surface_commit(ui->surface);
}
