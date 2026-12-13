/*
 * Google fallback URL construction and browser opening. Pure local
 * string work plus one argument-vector spawn of xdg-open; this
 * module never performs network I/O.
 */

#include "launcher/web.h"

#include <spawn.h>
#include <string.h>
#include <unistd.h>

#include "launcher/memory.h"
#include "launcher/strbuf.h"

extern char **environ;

static const char url_prefix[] = "https://www.google.com/search?q=";

static void trim_range(const char *text, const char **start_out,
		       const char **end_out)
{
	const char *start = text;
	const char *end = text + strlen(text);

	while (*start == ' ' || *start == '\t') {
		start++;
	}
	while (end > start && (end[-1] == ' ' || end[-1] == '\t')) {
		end--;
	}
	*start_out = start;
	*end_out = end;
}

static bool is_unreserved(unsigned char c)
{
	return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
	       (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' ||
	       c == '~';
}

static bool append_encoded(launcher_strbuf *sb, const char *start,
			   const char *end)
{
	static const char hex[] = "0123456789ABCDEF";
	const unsigned char *p;

	for (p = (const unsigned char *)start; p < (const unsigned char *)end;
	     p++) {
		if (is_unreserved(*p)) {
			if (!launcher_strbuf_append_char(sb, (char)*p)) {
				return false;
			}
		} else {
			char encoded[3];

			encoded[0] = '%';
			encoded[1] = hex[*p >> 4];
			encoded[2] = hex[*p & 0xF];
			if (!launcher_strbuf_append_n(sb, encoded, 3)) {
				return false;
			}
		}
	}
	return true;
}

static bool build_url_into(const char *query, launcher_strbuf *out)
{
	const char *start;
	const char *end;

	trim_range(query, &start, &end);
	if (start == end) {
		return false;
	}
	return launcher_strbuf_append(out, url_prefix) &&
	       append_encoded(out, start, end);
}

bool launcher_web_build_google_url(const char *query, char *buffer,
				   size_t buffer_size)
{
	launcher_strbuf sb = {0};
	bool ok;

	if (buffer == NULL || buffer_size == 0 || query == NULL) {
		return false;
	}
	buffer[0] = '\0';
	launcher_strbuf_init(&sb);
	ok = build_url_into(query, &sb);
	if (ok && sb.len < buffer_size) {
		memcpy(buffer, launcher_strbuf_cstr(&sb), sb.len + 1);
	} else {
		ok = false;
	}
	launcher_strbuf_deinit(&sb);
	return ok;
}

bool launcher_web_is_explicit_query(const char *query, const char **out_term)
{
	const char *p = query;

	if (query == NULL) {
		return false;
	}
	while (*p == ' ' || *p == '\t') {
		p++;
	}
	if (*p != '?') {
		return false;
	}
	p++;
	while (*p == ' ' || *p == '\t') {
		p++;
	}
	if (out_term != NULL) {
		*out_term = p;
	}
	return true;
}

bool launcher_web_open_url(const char *url)
{
	char *const argv[] = {(char *)"xdg-open", (char *)url, NULL};
	pid_t pid;

	if (url == NULL ||
	    (strncmp(url, "http://", 7) != 0 &&
	     strncmp(url, "https://", 8) != 0)) {
		return false;
	}
	return posix_spawnp(&pid, "xdg-open", NULL, NULL, argv, environ) == 0;
}

bool launcher_web_open_google_search(const char *term)
{
	launcher_strbuf sb = {0};
	bool ok;

	if (term == NULL) {
		return false;
	}
	launcher_strbuf_init(&sb);
	ok = build_url_into(term, &sb);
	if (ok) {
		ok = launcher_web_open_url(launcher_strbuf_cstr(&sb));
	}
	launcher_strbuf_deinit(&sb);
	return ok;
}
