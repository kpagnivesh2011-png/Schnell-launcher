/*
 * Query editing, selection/scroll state and activation requests
 * for the Wayland UI. No search logic lives here: every edit
 * submits the new query text to the daemon over IPC with a fresh
 * generation, and results are accepted only for the latest
 * submitted generation.
 */

#include "ui.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "launcher/logging.h"
#include "launcher/memory.h"

static bool is_continuation(unsigned char c)
{
	return (c & 0xC0) == 0x80;
}

/* Byte offset of the codepoint boundary at or before `pos`. */
static size_t boundary_before(const char *text, size_t len, size_t pos)
{
	if (pos > len) {
		pos = len;
	}
	while (pos > 0 && is_continuation((unsigned char)text[pos])) {
		pos--;
	}
	return pos;
}

static size_t next_boundary(const char *text, size_t len, size_t pos)
{
	size_t next;

	if (pos >= len) {
		return len;
	}
	next = pos + 1;
	while (next < len && is_continuation((unsigned char)text[next])) {
		next++;
	}
	return next;
}

/* Delete [start,end) from the query strbuf. */
static void delete_range(launcher_ui *ui, size_t start, size_t end)
{
	launcher_strbuf *q = &ui->query;

	if (end > q->len) {
		end = q->len;
	}
	if (start >= end) {
		return;
	}
	memmove(q->data + start, q->data + end, q->len - end);
	q->len -= end - start;
	if (q->data != NULL) {
		q->data[q->len] = '\0';
	}
	ui->cursor = start;
	ui->sel_start = start;
	ui->sel_end = start;
	ui->sel_active = false;
}

void ui_input_on_query_changed(launcher_ui *ui)
{
	ui->latest_generation++;
	ui->selected = 0;
	ui->scroll_offset = 0;
	ui->awaiting_ack = false;
	if (launcher_ipc_client_connected(ui->ipc)) {
		(void)launcher_ipc_client_send_query(
			ui->ipc, ui->latest_generation,
			launcher_strbuf_cstr(&ui->query));
	}
	ui_render_invalidate(ui);
}

bool ui_input_insert_bytes(launcher_ui *ui, const char *bytes, size_t len)
{
	launcher_strbuf *q = &ui->query;
	size_t start;
	size_t end;
	size_t room;
	size_t insert_len;

	if (ui == NULL || bytes == NULL || len == 0) {
		return false;
	}
	start = ui->sel_active ? ui->sel_start : ui->cursor;
	end = ui->sel_active ? ui->sel_end : ui->cursor;
	/* Bound total query size at LAUNCHER_IPC_MAX_QUERY. */
	if (q->len - (end - start) >= LAUNCHER_IPC_MAX_QUERY) {
		return false;
	}
	room = LAUNCHER_IPC_MAX_QUERY - (q->len - (end - start));
	insert_len = len < room ? len : room;
	insert_len = boundary_before(bytes, insert_len, insert_len);
	if (insert_len == 0) {
		return false;
	}
	if (end > start) {
		delete_range(ui, start, end);
	}
	if (!launcher_strbuf_reserve(q, insert_len) ||
	    q->data == NULL) {
		return false;
	}
	memmove(q->data + start + insert_len, q->data + start,
		q->len - start);
	memcpy(q->data + start, bytes, insert_len);
	q->len += insert_len;
	q->data[q->len] = '\0';
	ui->cursor = start + insert_len;
	ui->sel_start = ui->cursor;
	ui->sel_end = ui->cursor;
	ui->sel_active = false;
	ui_input_on_query_changed(ui);
	return true;
}

void ui_input_backspace(launcher_ui *ui)
{
	size_t from;

	if (ui->sel_active && ui->sel_end > ui->sel_start) {
		delete_range(ui, ui->sel_start, ui->sel_end);
		ui_input_on_query_changed(ui);
		return;
	}
	if (ui->cursor == 0) {
		return;
	}
	from = boundary_before(ui->query.data, ui->query.len, ui->cursor - 1);
	delete_range(ui, from, ui->cursor);
	ui_input_on_query_changed(ui);
}

void ui_input_delete(launcher_ui *ui)
{
	size_t to;

	if (ui->sel_active && ui->sel_end > ui->sel_start) {
		delete_range(ui, ui->sel_start, ui->sel_end);
		ui_input_on_query_changed(ui);
		return;
	}
	if (ui->cursor >= ui->query.len) {
		return;
	}
	to = next_boundary(ui->query.data, ui->query.len, ui->cursor);
	delete_range(ui, ui->cursor, to);
	ui_input_on_query_changed(ui);
}

void ui_input_move_left(launcher_ui *ui)
{
	if (ui->sel_active) {
		ui->cursor = ui->sel_start;
		ui->sel_active = false;
		ui->sel_end = ui->sel_start;
		ui_render_invalidate(ui);
		return;
	}
	if (ui->cursor > 0) {
		ui->cursor = boundary_before(ui->query.data, ui->query.len,
					     ui->cursor - 1);
		ui->sel_start = ui->cursor;
		ui->sel_end = ui->cursor;
		ui_render_invalidate(ui);
	}
}

void ui_input_move_right(launcher_ui *ui)
{
	if (ui->sel_active) {
		ui->cursor = ui->sel_end;
		ui->sel_active = false;
		ui->sel_start = ui->cursor;
		ui_render_invalidate(ui);
		return;
	}
	if (ui->cursor < ui->query.len) {
		ui->cursor = next_boundary(ui->query.data, ui->query.len,
					   ui->cursor);
		ui->sel_start = ui->cursor;
		ui->sel_end = ui->cursor;
		ui_render_invalidate(ui);
	}
}

void ui_input_home(launcher_ui *ui)
{
	ui->cursor = 0;
	ui->sel_start = 0;
	ui->sel_end = 0;
	ui->sel_active = false;
	ui_render_invalidate(ui);
}

void ui_input_end(launcher_ui *ui)
{
	ui->cursor = ui->query.len;
	ui->sel_start = ui->cursor;
	ui->sel_end = ui->cursor;
	ui->sel_active = false;
	ui_render_invalidate(ui);
}

void ui_input_select_all(launcher_ui *ui)
{
	ui->sel_start = 0;
	ui->sel_end = ui->query.len;
	ui->cursor = ui->query.len;
	ui->sel_active = ui->query.len > 0;
	ui_render_invalidate(ui);
}

size_t ui_visible_rows(const launcher_ui *ui)
{
	size_t visible = ui->result_count;

	if (visible > UI_MAX_VISIBLE) {
		visible = UI_MAX_VISIBLE;
	}
	return visible;
}

static void move_selection_mode(launcher_ui *ui, int delta, bool wrap)
{
	long next;

	if (ui->result_count == 0) {
		return;
	}
	next = (long)ui->selected + (long)delta;
	if (next < 0) {
		next = wrap ? (long)ui->result_count - 1 : 0;
	} else if (next >= (long)ui->result_count) {
		next = wrap ? 0 : (long)ui->result_count - 1;
	}
	ui->selected = (size_t)next;
	if (ui->selected < ui->scroll_offset) {
		ui->scroll_offset = ui->selected;
	}
	if (ui->selected >= ui->scroll_offset + UI_MAX_VISIBLE) {
		ui->scroll_offset =
			ui->selected - (size_t)UI_MAX_VISIBLE + 1;
	}
	ui_render_invalidate(ui);
}

/* Keyboard navigation wraps (existing behaviour). */
void ui_input_move_selection(launcher_ui *ui, int delta)
{
	move_selection_mode(ui, delta, true);
}

/* Mouse-wheel navigation clamps at the ends. */
void ui_input_move_selection_clamped(launcher_ui *ui, int delta)
{
	move_selection_mode(ui, delta, false);
}

void ui_input_apply_results(launcher_ui *ui, uint64_t generation,
			    launcher_ipc_result *results, size_t count)
{
	launcher_ipc_results_free(ui->results, ui->result_count);
	ui->results = results;
	ui->result_count = count;
	ui->results_generation = generation;
	ui->selected = 0;
	ui->scroll_offset = 0;
	ui_layer_update_size(ui);
	ui_render_invalidate(ui);
}

static void activate_selected_action(launcher_ui *ui,
				     launcher_activation_action action)
{
	const launcher_ipc_result *result;
	const char *payload = "";
	bool sent;

	if (ui->awaiting_ack || ui->result_count == 0 ||
	    ui->results_generation != ui->latest_generation ||
	    ui->selected >= ui->result_count) {
		return; /* stale or nothing to activate */
	}
	result = &ui->results[ui->selected];
	switch (result->type) {
	case LAUNCHER_RESULT_CALCULATOR:
		payload = result->title; /* formatted value */
		break;
	case LAUNCHER_RESULT_WEB:
		payload = result->text; /* search term */
		break;
	case LAUNCHER_RESULT_DICTIONARY:
		payload = result->text; /* looked-up term */
		break;
	default:
		payload = "";
		break;
	}
	if (action == LAUNCHER_ACTIVATION_SECONDARY) {
		sent = launcher_ipc_client_send_activate_with_action(
			ui->ipc, ui->results_generation, result,
			(uint32_t)ui->selected, payload, action);
	} else {
		sent = launcher_ipc_client_send_activate(
			ui->ipc, ui->results_generation, result,
			(uint32_t)ui->selected, payload);
	}
	if (!sent) {
		LAUNCHER_LOG_ERROR("ui: activation request failed to send");
		return;
	}
	ui->awaiting_ack = true;
	LAUNCHER_LOG_INFO("ui: activating result %zu (type=%d action=%d)",
			  ui->selected, (int)result->type, (int)action);
}

void ui_input_activate_selected(launcher_ui *ui)
{
	activate_selected_action(ui, LAUNCHER_ACTIVATION_NORMAL);
}

void ui_input_activate_selected_alternate(launcher_ui *ui)
{
	activate_selected_action(ui, LAUNCHER_ACTIVATION_SECONDARY);
}

void ui_input_handle_ack(launcher_ui *ui)
{
	uint64_t generation = 0;
	launcher_result_type type = LAUNCHER_RESULT_APPLICATION;
	char *payload = NULL;

	if (!launcher_ipc_client_take_ack(ui->ipc, &generation, &type,
					  &payload)) {
		return;
	}
	ui->awaiting_ack = false;
	if (type == LAUNCHER_RESULT_CALCULATOR ||
	    type == LAUNCHER_RESULT_DICTIONARY) {
		/* Calculator/dictionary activation = copy the value
		 * or definition carried in the ACK payload.
		 * Offered as the Wayland selection before closing; a
		 * compositor may drop it once this client exits (the
		 * value is still logged to stderr for scripting). */
		fprintf(stderr, "%s\n", payload != NULL ? payload : "");
		if (payload != NULL) {
			(void)ui_clipboard_copy(ui, payload);
		}
	} else {
		LAUNCHER_LOG_INFO("ui: activated %s",
				  payload != NULL ? payload : "");
	}
	free(payload);
	ui_request_close(ui, 0);
}

void ui_input_handle_error(launcher_ui *ui)
{
	uint64_t generation = 0;
	uint32_t code = 0;
	char *message = NULL;

	if (!launcher_ipc_client_take_error(ui->ipc, &generation, &code,
					    &message)) {
		return;
	}
	/* Design choice: activation failures do not hang or close the
	 * UI. The error is reported on stderr and the launcher stays
	 * open so another result can be chosen (or Escape pressed). */
	ui->awaiting_ack = false;
	fprintf(stderr, "launcher: activation failed: %s\n",
		message != NULL ? message : "unknown error");
	LAUNCHER_LOG_ERROR("ui: activation error code=%u: %s", code,
			   message != NULL ? message : "?");
	free(message);
}

void ui_input_handle_ipc(launcher_ui *ui)
{
	uint64_t generation = 0;
	launcher_ipc_result *results = NULL;
	size_t count = 0;

	if (launcher_ipc_client_take_results(ui->ipc, &generation, &results,
					     &count)) {
		if (generation == ui->latest_generation) {
			uint32_t state = 0;

			ui_input_apply_results(ui, generation, results, count);
			/* Catalogue completeness rides along with
			 * the results just applied; stale generations
			 * never update it (their results are dropped
			 * above without reaching this point... except
			 * the completeness of a superseded frame would
			 * still describe the same catalogue, but keep
			 * the rule simple: only applied results count). */
			if (launcher_ipc_client_results_completeness(
				    ui->ipc, &state, NULL, NULL) &&
			    (!ui->catalogue_state_known ||
			     ui->catalogue_state != state)) {
				ui->catalogue_state = state;
				ui->catalogue_state_known = true;
				ui_render_invalidate(ui);
			}
		} else {
			/* Obsolete generation: never display. */
			launcher_ipc_results_free(results, count);
		}
	}
	{
		/* STATUS pushes (hello + transitions) also carry
		 * completeness; consume without logging anything. */
		launcher_ipc_status status;

		if (launcher_ipc_client_status(ui->ipc, &status) &&
		    (!ui->catalogue_state_known ||
		     ui->catalogue_state != status.catalogue_state)) {
			ui->catalogue_state = status.catalogue_state;
			ui->catalogue_state_known = true;
			ui_render_invalidate(ui);
		}
	}
	ui_input_handle_ack(ui);
	ui_input_handle_error(ui);
}
