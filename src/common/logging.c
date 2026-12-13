#include "launcher/logging.h"

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>

static launcher_log_level current_level = LAUNCHER_LOG_INFO;
static FILE *sink; /* NULL means stderr */

static const char *level_name(launcher_log_level level)
{
	switch (level) {
	case LAUNCHER_LOG_DEBUG:
		return "DEBUG";
	case LAUNCHER_LOG_INFO:
		return "INFO";
	case LAUNCHER_LOG_WARN:
		return "WARN";
	case LAUNCHER_LOG_ERROR:
		return "ERROR";
	}
	return "UNKNOWN";
}

static bool level_valid(launcher_log_level level)
{
	return level >= LAUNCHER_LOG_DEBUG && level <= LAUNCHER_LOG_ERROR;
}

void launcher_log_set_level(launcher_log_level level)
{
	if (level_valid(level)) {
		current_level = level;
	}
}

launcher_log_level launcher_log_get_level(void)
{
	return current_level;
}

void launcher_log_set_file(FILE *fp)
{
	sink = fp;
}

void launcher_log_write(launcher_log_level level, const char *file, int line,
			const char *fmt, ...)
{
	char message[1024];
	FILE *out;
	va_list ap;

	if (!level_valid(level) || level < current_level || fmt == NULL) {
		return;
	}
	if (file == NULL) {
		file = "?";
	}
	va_start(ap, fmt);
	vsnprintf(message, sizeof(message), fmt, ap);
	va_end(ap);

	out = sink != NULL ? sink : stderr;
	fprintf(out, "[%s] %s:%d: %s\n", level_name(level), file, line,
		message);
}
