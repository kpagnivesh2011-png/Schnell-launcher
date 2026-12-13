#include "launcher/strbuf.h"

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "launcher/memory.h"

/* Ensure capacity for needed_len characters plus the NUL terminator. */
static bool ensure_len(launcher_strbuf *sb, size_t needed_len)
{
	size_t new_cap;
	char *grown;

	if (needed_len < sb->cap) {
		return true;
	}
	new_cap = sb->cap != 0 ? sb->cap : 16;
	while (new_cap <= needed_len) {
		if (new_cap > SIZE_MAX / 2) {
			new_cap = needed_len + 1;
			break;
		}
		new_cap *= 2;
	}
	grown = launcher_reallocarray(sb->data, new_cap, sizeof(char));
	if (grown == NULL) {
		return false;
	}
	sb->data = grown;
	sb->cap = new_cap;
	sb->data[sb->len] = '\0';
	return true;
}

void launcher_strbuf_init(launcher_strbuf *sb)
{
	if (sb != NULL) {
		*sb = (launcher_strbuf){0};
	}
}

void launcher_strbuf_deinit(launcher_strbuf *sb)
{
	if (sb == NULL) {
		return;
	}
	free(sb->data);
	*sb = (launcher_strbuf){0};
}

bool launcher_strbuf_reserve(launcher_strbuf *sb, size_t additional)
{
	if (sb == NULL) {
		return false;
	}
	if (additional == 0) {
		return true;
	}
	if (additional > SIZE_MAX - 1 - sb->len) {
		return false;
	}
	return ensure_len(sb, sb->len + additional);
}

bool launcher_strbuf_append_n(launcher_strbuf *sb, const char *s, size_t n)
{
	if (sb == NULL || (s == NULL && n > 0)) {
		return false;
	}
	if (n == 0) {
		return true;
	}
	if (!launcher_strbuf_reserve(sb, n)) {
		return false;
	}
	memcpy(sb->data + sb->len, s, n);
	sb->len += n;
	sb->data[sb->len] = '\0';
	return true;
}

bool launcher_strbuf_append(launcher_strbuf *sb, const char *s)
{
	if (s == NULL) {
		return false;
	}
	return launcher_strbuf_append_n(sb, s, strlen(s));
}

bool launcher_strbuf_append_char(launcher_strbuf *sb, char c)
{
	return launcher_strbuf_append_n(sb, &c, 1);
}

bool launcher_strbuf_append_format(launcher_strbuf *sb, const char *fmt, ...)
{
	va_list ap;
	va_list ap_copy;
	int needed;
	int written;
	size_t add;

	if (sb == NULL || fmt == NULL) {
		return false;
	}
	va_start(ap, fmt);
	va_copy(ap_copy, ap);
	needed = vsnprintf(NULL, 0, fmt, ap);
	va_end(ap);
	if (needed < 0) {
		va_end(ap_copy);
		return false;
	}
	add = (size_t)needed;
	if (add == 0) {
		va_end(ap_copy);
		return true;
	}
	if (!launcher_strbuf_reserve(sb, add)) {
		va_end(ap_copy);
		return false;
	}
	written = vsnprintf(sb->data + sb->len, sb->cap - sb->len, fmt,
			    ap_copy);
	va_end(ap_copy);
	if (written < 0 || (size_t)written != add) {
		sb->data[sb->len] = '\0';
		return false;
	}
	sb->len += add;
	sb->data[sb->len] = '\0';
	return true;
}

void launcher_strbuf_clear(launcher_strbuf *sb)
{
	if (sb == NULL) {
		return;
	}
	sb->len = 0;
	if (sb->data != NULL) {
		sb->data[0] = '\0';
	}
}

const char *launcher_strbuf_cstr(const launcher_strbuf *sb)
{
	if (sb == NULL) {
		return NULL;
	}
	if (sb->data == NULL) {
		return "";
	}
	return sb->data;
}
