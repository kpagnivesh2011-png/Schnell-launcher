#ifndef LAUNCHER_LOGGING_H
#define LAUNCHER_LOGGING_H

#include <stdio.h>

#include "launcher/common.h"

/*
 * Minimal leveled logging (plan §18: log to a file/journal, never
 * spam the terminal during normal operation).
 *
 * Default sink is stderr at INFO level. Set the level and sink once
 * at startup, before creating threads; the configuration is process
 * global and switching it concurrently is not supported. The sink
 * FILE * is borrowed: the logger never closes it.
 *
 * Each call emits one line: "[LEVEL] file:line: message\n".
 * Messages are formatted into a fixed 1024-byte stack buffer, so a
 * longer formatted message is truncated. No heap allocation happens.
 */
typedef enum {
	LAUNCHER_LOG_DEBUG = 0,
	LAUNCHER_LOG_INFO,
	LAUNCHER_LOG_WARN,
	LAUNCHER_LOG_ERROR
} launcher_log_level;

/* Set the minimum level emitted. Invalid levels are ignored. */
void launcher_log_set_level(launcher_log_level level);
launcher_log_level launcher_log_get_level(void);

/* Borrowed sink; NULL restores stderr. Caller keeps ownership. */
void launcher_log_set_file(FILE *fp);

/*
 * Emit one message if level >= the configured level. Invalid levels
 * and a NULL fmt are silently ignored. Prefer the macros below,
 * which supply __FILE__/__LINE__.
 */
void launcher_log_write(launcher_log_level level, const char *file,
			int line, const char *fmt, ...);

#define LAUNCHER_LOG(level, ...) \
	launcher_log_write((level), __FILE__, __LINE__, __VA_ARGS__)
#define LAUNCHER_LOG_DEBUG(...) LAUNCHER_LOG(LAUNCHER_LOG_DEBUG, __VA_ARGS__)
#define LAUNCHER_LOG_INFO(...) LAUNCHER_LOG(LAUNCHER_LOG_INFO, __VA_ARGS__)
#define LAUNCHER_LOG_WARN(...) LAUNCHER_LOG(LAUNCHER_LOG_WARN, __VA_ARGS__)
#define LAUNCHER_LOG_ERROR(...) LAUNCHER_LOG(LAUNCHER_LOG_ERROR, __VA_ARGS__)

#endif /* LAUNCHER_LOGGING_H */
