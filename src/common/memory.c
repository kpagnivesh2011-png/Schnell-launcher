#include "launcher/memory.h"

#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

bool launcher_mul_overflow(size_t a, size_t b, size_t *out)
{
	if (out == NULL) {
		return false;
	}
	if (a != 0 && b > SIZE_MAX / a) {
		return false;
	}
	*out = a * b;
	return true;
}

void *launcher_calloc(size_t count, size_t size)
{
	size_t total;

	if (!launcher_mul_overflow(count, size, &total)) {
		errno = ENOMEM;
		return NULL;
	}
	return calloc(count, size);
}

void *launcher_reallocarray(void *ptr, size_t count, size_t size)
{
	size_t total;

	if (!launcher_mul_overflow(count, size, &total)) {
		errno = ENOMEM;
		return NULL;
	}
	return realloc(ptr, total);
}

char *launcher_strdup(const char *s)
{
	size_t len;
	char *copy;

	if (s == NULL) {
		return NULL;
	}
	len = strlen(s);
	copy = malloc(len + 1);
	if (copy == NULL) {
		return NULL;
	}
	memcpy(copy, s, len + 1);
	return copy;
}
