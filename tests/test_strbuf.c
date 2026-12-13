/* Tests for launcher/strbuf.h string buffer. */

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "launcher/strbuf.h"

static int failures;

#define CHECK(condition)                                                   \
	do {                                                               \
		if (!(condition)) {                                      \
			fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__,    \
				__LINE__, #condition);                   \
			failures++;                                      \
		}                                                        \
	} while (0)

int main(void)
{
	launcher_strbuf sb = {0};
	char long_text[301];
	size_t i;

	/* zero-initialised / init buffer reads as empty string */
	CHECK(launcher_strbuf_cstr(&sb) != NULL);
	CHECK(strcmp(launcher_strbuf_cstr(&sb), "") == 0);
	CHECK(launcher_strbuf_cstr(NULL) == NULL);

	/* append */
	CHECK(launcher_strbuf_append(&sb, "hel"));
	CHECK(launcher_strbuf_append(&sb, "lo"));
	CHECK(sb.len == 5);
	CHECK(strcmp(launcher_strbuf_cstr(&sb), "hello") == 0);
	CHECK(!launcher_strbuf_append(&sb, NULL));
	CHECK(strcmp(launcher_strbuf_cstr(&sb), "hello") == 0);

	/* append_n, including embedded NUL bytes */
	CHECK(launcher_strbuf_append_n(&sb, "a\0b", 3));
	CHECK(sb.len == 8);
	CHECK(memcmp(launcher_strbuf_cstr(&sb), "hello" "a\0b", 8) == 0);
	CHECK(launcher_strbuf_cstr(&sb)[8] == '\0');
	CHECK(!launcher_strbuf_append_n(&sb, NULL, 1));
	CHECK(launcher_strbuf_append_n(&sb, NULL, 0)); /* no-op */
	CHECK(sb.len == 8);

	/* append overflow fails and leaves contents unchanged */
	CHECK(!launcher_strbuf_append_n(&sb, "x", SIZE_MAX));
	CHECK(sb.len == 8);

	/* append_char */
	CHECK(launcher_strbuf_append_char(&sb, '!'));
	CHECK(sb.len == 9 && launcher_strbuf_cstr(&sb)[8] == '!');

	/* append_format */
	CHECK(launcher_strbuf_append_format(&sb, " %d=%s", 42, "answer"));
	CHECK(strcmp(launcher_strbuf_cstr(&sb) + 9, " 42=answer") == 0);
	CHECK(!launcher_strbuf_append_format(&sb, NULL));
	CHECK(sb.len == 19);

	/* reserve ensures room for len + additional + NUL */
	CHECK(launcher_strbuf_reserve(&sb, 100));
	CHECK(sb.cap >= sb.len + 100 + 1);
	CHECK(!launcher_strbuf_reserve(&sb, SIZE_MAX));
	CHECK(sb.len == 19);

	/* clear keeps capacity, empties contents */
	{
		size_t cap_before = sb.cap;
		launcher_strbuf_clear(&sb);
		CHECK(sb.len == 0 && sb.cap == cap_before);
		CHECK(strcmp(launcher_strbuf_cstr(&sb), "") == 0);
	}

	/* large formatted append grows the buffer */
	memset(long_text, 'x', 300);
	long_text[300] = '\0';
	CHECK(launcher_strbuf_append_format(&sb, "%s", long_text));
	CHECK(sb.len == 300);
	for (i = 0; i < 300; i++) {
		if (launcher_strbuf_cstr(&sb)[i] != 'x') {
			break;
		}
	}
	CHECK(i == 300);

	/* empty formatted append / zero reserve on a fresh buffer: no-op */
	{
		launcher_strbuf fresh = {0};
		CHECK(launcher_strbuf_reserve(&fresh, 0));
		CHECK(fresh.data == NULL && fresh.cap == 0);
		CHECK(launcher_strbuf_append_format(&fresh, ""));
		CHECK(strcmp(launcher_strbuf_cstr(&fresh), "") == 0);
		launcher_strbuf_deinit(&fresh);
	}

	/* deinit frees and resets; repeating / NULL is safe */
	launcher_strbuf_deinit(&sb);
	CHECK(sb.data == NULL && sb.len == 0 && sb.cap == 0);
	CHECK(strcmp(launcher_strbuf_cstr(&sb), "") == 0);
	launcher_strbuf_deinit(&sb);
	launcher_strbuf_deinit(NULL);

	if (failures != 0) {
		fprintf(stderr, "test_strbuf: %d check(s) failed\n", failures);
		return 1;
	}
	printf("test_strbuf: all checks passed\n");
	return 0;
}
