/* Tests for launcher/logging.h logging infrastructure. */

#include <stdio.h>
#include <string.h>

#include "launcher/logging.h"

static int failures;

#define CHECK(condition)                                                   \
	do {                                                               \
		if (!(condition)) {                                      \
			fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__,    \
				__LINE__, #condition);                   \
			failures++;                                      \
		}                                                        \
	} while (0)

static size_t read_all(FILE *fp, char *buf, size_t size)
{
	size_t n;

	fflush(fp);
	rewind(fp);
	n = fread(buf, 1, size - 1, fp);
	buf[n] = '\0';
	return n;
}

int main(void)
{
	char buf[4096];
	FILE *tmp;
	FILE *tmp2;
	char long_text[2001];
	size_t len;

	tmp = tmpfile();
	CHECK(tmp != NULL);
	if (tmp == NULL) {
		return 1;
	}
	launcher_log_set_file(tmp); /* borrowed; test keeps ownership */

	/* level round-trip */
	launcher_log_set_level(LAUNCHER_LOG_DEBUG);
	CHECK(launcher_log_get_level() == LAUNCHER_LOG_DEBUG);

	LAUNCHER_LOG_INFO("hello %d", 42);
	LAUNCHER_LOG_DEBUG("dbg-message");
	LAUNCHER_LOG_WARN("careful");
	LAUNCHER_LOG_ERROR("bad: %s", "oops");
	read_all(tmp, buf, sizeof(buf));
	CHECK(strstr(buf, "INFO") != NULL);
	CHECK(strstr(buf, "hello 42") != NULL);
	CHECK(strstr(buf, "DEBUG") != NULL && strstr(buf, "dbg-message") != NULL);
	CHECK(strstr(buf, "WARN") != NULL && strstr(buf, "careful") != NULL);
	CHECK(strstr(buf, "ERROR") != NULL && strstr(buf, "bad: oops") != NULL);

	/* messages below the configured level are dropped */
	launcher_log_set_level(LAUNCHER_LOG_ERROR);
	LAUNCHER_LOG_INFO("hidden-info");
	LAUNCHER_LOG_ERROR("visible-error");
	read_all(tmp, buf, sizeof(buf));
	CHECK(strstr(buf, "hidden-info") == NULL);
	CHECK(strstr(buf, "visible-error") != NULL);

	/* invalid level and NULL format are ignored, not crashes */
	launcher_log_set_level(LAUNCHER_LOG_DEBUG);
	launcher_log_write((launcher_log_level)99, __FILE__, __LINE__, "bad-level");
	launcher_log_write(LAUNCHER_LOG_INFO, __FILE__, __LINE__, NULL);
	read_all(tmp, buf, sizeof(buf));
	CHECK(strstr(buf, "bad-level") == NULL);
	fclose(tmp);

	/* long messages are truncated to the fixed line buffer */
	tmp2 = tmpfile();
	CHECK(tmp2 != NULL);
	if (tmp2 != NULL) {
		memset(long_text, 'y', 2000);
		long_text[2000] = '\0';
		launcher_log_set_file(tmp2);
		launcher_log_set_level(LAUNCHER_LOG_DEBUG);
		LAUNCHER_LOG_INFO("%s", long_text);
		len = read_all(tmp2, buf, sizeof(buf));
		CHECK(strstr(buf, "yyyy") != NULL);
		CHECK(len < 2048);
		fclose(tmp2);
	}

	/* NULL sink restores stderr; a filtered message writes nothing */
	launcher_log_set_file(NULL);
	launcher_log_set_level(LAUNCHER_LOG_ERROR);
	LAUNCHER_LOG_INFO("filtered-out");
	CHECK(launcher_log_get_level() == LAUNCHER_LOG_ERROR);

	if (failures != 0) {
		fprintf(stderr, "test_logging: %d check(s) failed\n", failures);
		return 1;
	}
	printf("test_logging: all checks passed\n");
	return 0;
}
