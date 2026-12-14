/*
 * Inline dictionary lookup: "dict <word>" prefix detection, sdcv
 * output parsing (JSON primary, plain text fallback), and the
 * single subprocess lookup run by the search worker. See
 * launcher/dictionary.h for the contract. One short-lived sdcv
 * process per lookup, argv only, stdout through a pipe, killed if
 * the caller's generation goes stale or the deadline passes.
 */

#include "launcher/dictionary.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "launcher/strbuf.h"

extern char **environ;

/* ---------------- prefix detection ---------------- */

static char ascii_lower_byte(char c)
{
	return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

bool launcher_dictionary_is_dict_query(const char *query,
				       const char **out_term,
				       size_t *out_term_len)
{
	const char *p = query;

	if (query == NULL) {
		return false;
	}
	while (*p == ' ' || *p == '\t') {
		p++;
	}
	if (ascii_lower_byte(p[0]) != 'd' ||
	    ascii_lower_byte(p[1]) != 'i' ||
	    ascii_lower_byte(p[2]) != 'c' ||
	    ascii_lower_byte(p[3]) != 't') {
		return false;
	}
	p += 4;
	if (*p != ' ' && *p != '\t') {
		return false; /* "dict", "dictionary", "dictx", ... */
	}
	while (*p == ' ' || *p == '\t') {
		p++;
	}
	if (out_term != NULL) {
		*out_term = p;
	}
	if (out_term_len != NULL) {
		const char *end = p + strlen(p);

		while (end > p && (end[-1] == ' ' || end[-1] == '\t')) {
			end--;
		}
		*out_term_len = (size_t)(end - p);
	}
	return true;
}

/* ---------------- definition normalisation ---------------- */

/* Collapse whitespace runs to single spaces, trim, copy into
 * buffer capped at buffer_size - 1 bytes without splitting a
 * UTF-8 sequence. */
static void normalize_into(const char *raw, char *buffer, size_t buffer_size)
{
	size_t len = 0;
	bool pending_space = false;
	const unsigned char *p;

	if (buffer_size == 0) {
		return;
	}
	for (p = (const unsigned char *)raw; *p != '\0'; p++) {
		if (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r' ||
		    *p == '\f' || *p == '\v') {
			if (len > 0) {
				pending_space = true;
			}
			continue;
		}
		if (pending_space && len + 1 < buffer_size) {
			buffer[len++] = ' ';
		}
		pending_space = false;
		if (len + 1 >= buffer_size) {
			break;
		}
		buffer[len++] = (char)*p;
	}
	/* Drop a partial UTF-8 sequence at the cut point: walk
	 * back over continuation bytes to the lead byte of the last
	 * sequence and check it is complete within len. */
	while (len > 0) {
		size_t i = len - 1;
		size_t need;
		unsigned char lead;

		while (i > 0 && ((unsigned char)buffer[i] & 0xC0) == 0x80) {
			i--;
		}
		lead = (unsigned char)buffer[i];
		need = (lead & 0xE0) == 0xC0 ? 2
		       : (lead & 0xF0) == 0xE0 ? 3
		       : (lead & 0xF8) == 0xF0 ? 4
					       : 1;
		if (len - i >= need) {
			break;
		}
		len = i;
	}
	buffer[len] = '\0';
}

/* ---------------- JSON output parsing ---------------- */

static int hex_value(char c)
{
	if (c >= '0' && c <= '9') {
		return c - '0';
	}
	if (c >= 'a' && c <= 'f') {
		return c - 'a' + 10;
	}
	if (c >= 'A' && c <= 'F') {
		return c - 'A' + 10;
	}
	return -1;
}

static bool parse_hex4(const char *p, unsigned *out)
{
	unsigned value = 0;
	int i;

	for (i = 0; i < 4; i++) {
		int digit = hex_value(p[i]);

		if (digit < 0) {
			return false;
		}
		value = (value << 4) | (unsigned)digit;
	}
	*out = value;
	return true;
}

static bool append_utf8(launcher_strbuf *sb, unsigned codepoint)
{
	char bytes[4];
	size_t count;

	if (codepoint < 0x80u) {
		bytes[0] = (char)codepoint;
		count = 1;
	} else if (codepoint < 0x800u) {
		bytes[0] = (char)(0xC0u | (codepoint >> 6));
		bytes[1] = (char)(0x80u | (codepoint & 0x3Fu));
		count = 2;
	} else if (codepoint < 0x10000u) {
		bytes[0] = (char)(0xE0u | (codepoint >> 12));
		bytes[1] = (char)(0x80u | ((codepoint >> 6) & 0x3Fu));
		bytes[2] = (char)(0x80u | (codepoint & 0x3Fu));
		count = 3;
	} else {
		bytes[0] = (char)(0xF0u | (codepoint >> 18));
		bytes[1] = (char)(0x80u | ((codepoint >> 12) & 0x3Fu));
		bytes[2] = (char)(0x80u | ((codepoint >> 6) & 0x3Fu));
		bytes[3] = (char)(0x80u | (codepoint & 0x3Fu));
		count = 4;
	}
	return launcher_strbuf_append_n(sb, bytes, count);
}

/* Decode a JSON string starting at *p == '"'. Appends the decoded
 * bytes (escapes resolved) to out. Tolerant of truncation at the
 * end of output (capped captures). */
static void decode_json_string(const char *p, launcher_strbuf *out)
{
	p++; /* opening quote */
	while (*p != '\0' && *p != '"') {
		if (*p != '\\') {
			launcher_strbuf_append_char(out, *p);
			p++;
			continue;
		}
		p++;
		switch (*p) {
		case 'n':
			launcher_strbuf_append_char(out, '\n');
			p++;
			break;
		case 't':
			launcher_strbuf_append_char(out, '\t');
			p++;
			break;
		case 'r':
			launcher_strbuf_append_char(out, '\r');
			p++;
			break;
		case 'b':
			launcher_strbuf_append_char(out, '\b');
			p++;
			break;
		case 'f':
			launcher_strbuf_append_char(out, '\f');
			p++;
			break;
		case 'u': {
			unsigned codepoint = 0;

			if (parse_hex4(p + 1, &codepoint)) {
				p += 5;
				if (codepoint >= 0xD800u &&
				    codepoint <= 0xDBFFu &&
				    p[0] == '\\' && p[1] == 'u') {
					unsigned low = 0;

					if (parse_hex4(p + 2, &low) &&
					    low >= 0xDC00u &&
					    low <= 0xDFFFu) {
						codepoint = 0x10000u +
							((codepoint - 0xD800u)
							 << 10) +
							(low - 0xDC00u);
						p += 6;
					}
				}
				if (codepoint >= 0xD800u &&
				    codepoint <= 0xDFFFu) {
					codepoint = '?'; /* lone surrogate */
				}
				append_utf8(out, codepoint);
			} else {
				p++;
			}
			break;
		}
		case '\0':
			return;
		default: /* \", \\, \/, and anything else: literal */
			launcher_strbuf_append_char(out, *p);
			p++;
			break;
		}
	}
}

/* First "definition":"..." value in a JSON results array. False
 * when the array holds no object (empty) or no definition key. */
static bool json_first_definition(const char *output, launcher_strbuf *out)
{
	const char *key = strstr(output, "\"definition\"");
	const char *p;

	if (key == NULL) {
		return false;
	}
	p = key + strlen("\"definition\"");
	while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r' ||
	       *p == ':') {
		if (*p == '\0') {
			return false;
		}
		p++;
	}
	if (*p != '"') {
		return false;
	}
	decode_json_string(p, out);
	return true;
}

/* ---------------- plain-text fallback parsing ---------------- */

/* Plain sdcv shape for an exact hit:
 *   Found 1 items, similar to <term>.
 *   --><dictionary bookname>
 *   --><term>
 *   <blank>
 *   <definition lines>
 *   <blank>
 * Collects the definition block after the "--><term>" line. */
static bool plain_definition(const char *output, const char *term,
			     launcher_strbuf *out)
{
	size_t term_len = strlen(term);
	const char *p = output;
	const char *hit = NULL;

	while (*p != '\0') {
		const char *line_end = strchr(p, '\n');
		size_t line_len = line_end != NULL ? (size_t)(line_end - p)
						   : strlen(p);

		if (line_len == term_len + 3 && p[0] == '-' && p[1] == '-' &&
		    p[2] == '>' && strncmp(p + 3, term, term_len) == 0) {
			hit = line_end != NULL ? line_end + 1 : p + line_len;
			break;
		}
		if (line_end == NULL) {
			break;
		}
		p = line_end + 1;
	}
	if (hit == NULL) {
		return false;
	}
	/* Skip blank lines, then take lines until a blank line, the
	 * next dictionary marker, or the end of output. */
	while (*hit == '\n' || *hit == '\r') {
		hit++;
	}
	while (*hit != '\0') {
		const char *line_end = strchr(hit, '\n');
		size_t line_len = line_end != NULL ? (size_t)(line_end - hit)
						   : strlen(hit);

		if (line_len == 0) {
			break;
		}
		if (line_len >= 3 && hit[0] == '-' && hit[1] == '-' &&
		    hit[2] == '>') {
			break;
		}
		launcher_strbuf_append_n(out, hit, line_len);
		launcher_strbuf_append_char(out, '\n');
		if (line_end == NULL) {
			break;
		}
		hit = line_end + 1;
	}
	return out->len > 0;
}

/* ---------------- parse entry point ---------------- */

bool launcher_dictionary_parse_output(const char *output, const char *term,
				      char *buffer, size_t buffer_size,
				      launcher_dictionary_status *out_status)
{
	launcher_strbuf raw = {0};
	launcher_dictionary_status status;
	const char *p;
	bool have_definition = false;

	if (output == NULL || term == NULL || buffer == NULL ||
	    buffer_size == 0) {
		return false;
	}
	buffer[0] = '\0';
	p = output;
	while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') {
		p++;
	}
	launcher_strbuf_init(&raw);
	if (*p == '[') {
		if (strchr(p, '{') == NULL) {
			status = LAUNCHER_DICT_NOT_FOUND; /* "[]" */
		} else if (json_first_definition(p, &raw)) {
			have_definition = true;
			status = LAUNCHER_DICT_FOUND;
		} else {
			status = LAUNCHER_DICT_UNAVAILABLE;
		}
	} else if (strstr(output, "Nothing similar") != NULL) {
		status = LAUNCHER_DICT_NOT_FOUND;
	} else if (plain_definition(output, term, &raw)) {
		have_definition = true;
		status = LAUNCHER_DICT_FOUND;
	} else {
		status = LAUNCHER_DICT_UNAVAILABLE;
	}
	if (have_definition) {
		normalize_into(launcher_strbuf_cstr(&raw), buffer, buffer_size);
		if (buffer[0] == '\0') {
			status = LAUNCHER_DICT_NOT_FOUND;
		}
	}
	launcher_strbuf_deinit(&raw);
	if (out_status != NULL) {
		*out_status = status;
	}
	return true;
}

/* ---------------- subprocess lookup ---------------- */

static int64_t monotonic_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

launcher_dictionary_status launcher_dictionary_lookup(
	const char *term, char *buffer, size_t buffer_size,
	launcher_dictionary_still_current_fn still_current, void *context)
{
	posix_spawn_file_actions_t actions;
	launcher_strbuf output = {0};
	int pipe_fds[2];
	int devnull_fd;
	pid_t pid;
	char *const argv[] = {(char *)"sdcv", (char *)"-n",
			      (char *)"-e", (char *)"-j",
			      (char *)"--utf8-output", (char *)"--",
			      (char *)term, NULL};
	launcher_dictionary_status outcome = LAUNCHER_DICT_UNAVAILABLE;
	bool spawned = false;
	bool terminated = false;
	int64_t deadline;

	if (buffer != NULL && buffer_size > 0) {
		buffer[0] = '\0';
	}
	if (term == NULL || buffer == NULL || buffer_size == 0) {
		return LAUNCHER_DICT_UNAVAILABLE;
	}
	if (term[0] == '\0') {
		return LAUNCHER_DICT_NOT_FOUND;
	}
	if (pipe(pipe_fds) != 0) {
		return LAUNCHER_DICT_UNAVAILABLE;
	}
	/* pipe2() is unavailable under the project's feature macros;
	 * set close-on-exec on both ends instead. */
	if (fcntl(pipe_fds[0], F_SETFD, FD_CLOEXEC) != 0 ||
	    fcntl(pipe_fds[1], F_SETFD, FD_CLOEXEC) != 0) {
		close(pipe_fds[0]);
		close(pipe_fds[1]);
		return LAUNCHER_DICT_UNAVAILABLE;
	}
	devnull_fd = open("/dev/null", O_WRONLY | O_CLOEXEC);
	if (devnull_fd < 0) {
		close(pipe_fds[0]);
		close(pipe_fds[1]);
		return LAUNCHER_DICT_UNAVAILABLE;
	}
	if (posix_spawn_file_actions_init(&actions) != 0) {
		close(pipe_fds[0]);
		close(pipe_fds[1]);
		close(devnull_fd);
		return LAUNCHER_DICT_UNAVAILABLE;
	}
	/* stdout -> pipe, stderr -> /dev/null (sdcv writes cache and
	 * diagnostic notes there; only stdout carries results). */
	posix_spawn_file_actions_adddup2(&actions, pipe_fds[1], STDOUT_FILENO);
	posix_spawn_file_actions_adddup2(&actions, devnull_fd, STDERR_FILENO);
	posix_spawn_file_actions_addclose(&actions, pipe_fds[0]);
	posix_spawn_file_actions_addclose(&actions, pipe_fds[1]);
	posix_spawn_file_actions_addclose(&actions, devnull_fd);
	if (posix_spawnp(&pid, "sdcv", &actions, NULL, argv, environ) == 0) {
		spawned = true;
	}
	posix_spawn_file_actions_destroy(&actions);
	close(devnull_fd);
	close(pipe_fds[1]);
	if (!spawned) {
		close(pipe_fds[0]);
		return LAUNCHER_DICT_UNAVAILABLE;
	}

	launcher_strbuf_init(&output);
	deadline = monotonic_ms() + LAUNCHER_DICTIONARY_TIMEOUT_MS;
	outcome = LAUNCHER_DICT_FOUND; /* overwritten below */
	for (;;) {
		struct pollfd pfd;
		int slice_ms;
		int64_t now;
		int rc;

		if (still_current != NULL && !still_current(context)) {
			outcome = LAUNCHER_DICT_CANCELLED;
			terminated = true;
			break;
		}
		now = monotonic_ms();
		if (now >= deadline) {
			outcome = LAUNCHER_DICT_TIMEOUT;
			terminated = true;
			break;
		}
		slice_ms = (int)(deadline - now);
		if (slice_ms > 10) {
			slice_ms = 10;
		}
		pfd.fd = pipe_fds[0];
		pfd.events = POLLIN;
		pfd.revents = 0;
		rc = poll(&pfd, 1, slice_ms);
		if (rc < 0) {
			if (errno == EINTR) {
				continue;
			}
			outcome = LAUNCHER_DICT_UNAVAILABLE;
			terminated = true;
			break;
		}
		if (rc == 0) {
			continue; /* re-check stale/deadline promptly */
		}
		if ((pfd.revents & POLLIN) != 0) {
			char chunk[8192];
			ssize_t got = read(pipe_fds[0], chunk, sizeof(chunk));

			if (got > 0) {
				if (output.len < LAUNCHER_DICTIONARY_MAX_OUTPUT) {
					size_t room = LAUNCHER_DICTIONARY_MAX_OUTPUT -
						      output.len;
					size_t take = (size_t)got < room
						      ? (size_t)got
						      : room;

					launcher_strbuf_append_n(&output, chunk,
								 take);
				}
				/* Past the cap: keep draining and
				 * discard; the first definition is at
				 * the head of the output. */
				continue;
			}
			if (got == 0) {
				/* EOF: the parser below classifies
				 * the captured output (FOUND is the
				 * placeholder until it runs). */
				outcome = LAUNCHER_DICT_FOUND;
				terminated = false;
				break;
			}
			if (errno == EINTR || errno == EAGAIN) {
				continue;
			}
			outcome = LAUNCHER_DICT_UNAVAILABLE;
			terminated = true;
			break;
		}
		if ((pfd.revents & (POLLHUP | POLLERR)) != 0) {
			char chunk[8192];
			ssize_t got = read(pipe_fds[0], chunk, sizeof(chunk));

			if (got > 0) {
				if (output.len < LAUNCHER_DICTIONARY_MAX_OUTPUT) {
					size_t room = LAUNCHER_DICTIONARY_MAX_OUTPUT -
						      output.len;
					size_t take = (size_t)got < room
						      ? (size_t)got
						      : room;

					launcher_strbuf_append_n(&output, chunk,
								 take);
				}
				continue;
			}
			outcome = LAUNCHER_DICT_FOUND; /* parser classifies */
			terminated = false;
			break;
		}
	}
	close(pipe_fds[0]);
	if (terminated) {
		int child_status;
		pid_t waited;

		(void)kill(pid, SIGKILL);
		do {
			waited = waitpid(pid, &child_status, 0);
		} while (waited < 0 && errno == EINTR);
		/* ECHILD (SIGCHLD ignored by the daemon) means the
		 * child was already auto-reaped; that is fine. */
		launcher_strbuf_deinit(&output);
		return outcome;
	}
	{
		int child_status;
		pid_t waited;

		do {
			waited = waitpid(pid, &child_status, 0);
		} while (waited < 0 && errno == EINTR);
	}
	(void)launcher_dictionary_parse_output(launcher_strbuf_cstr(&output),
					       term, buffer, buffer_size,
					       &outcome);
	launcher_strbuf_deinit(&output);
	return outcome;
}
