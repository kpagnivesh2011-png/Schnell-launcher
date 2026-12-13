#include "launcher/string_util.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

bool launcher_starts_with(const char *s, const char *prefix)
{
	if (s == NULL || prefix == NULL) {
		return false;
	}
	return strncmp(s, prefix, strlen(prefix)) == 0;
}

bool launcher_ends_with(const char *s, const char *suffix)
{
	size_t len;
	size_t suffix_len;

	if (s == NULL || suffix == NULL) {
		return false;
	}
	len = strlen(s);
	suffix_len = strlen(suffix);
	if (suffix_len > len) {
		return false;
	}
	return strcmp(s + (len - suffix_len), suffix) == 0;
}

static char ascii_lower(char c)
{
	if (c >= 'A' && c <= 'Z') {
		return (char)(c + ('a' - 'A'));
	}
	return c;
}

bool launcher_str_eq_ignore_ascii_case(const char *a, const char *b)
{
	if (a == NULL || b == NULL) {
		return false;
	}
	while (*a != '\0' && *b != '\0') {
		if (ascii_lower(*a) != ascii_lower(*b)) {
			return false;
		}
		a++;
		b++;
	}
	return *a == '\0' && *b == '\0';
}

char *launcher_trim(char *s)
{
	char *end;

	if (s == NULL) {
		return NULL;
	}
	while (*s != '\0' && isspace((unsigned char)*s)) {
		s++;
	}
	end = s + strlen(s);
	while (end > s && isspace((unsigned char)end[-1])) {
		end--;
		*end = '\0';
	}
	return s;
}

char *launcher_strndup(const char *s, size_t n)
{
	size_t len;
	size_t copy_len;
	char *copy;

	if (s == NULL) {
		return NULL;
	}
	len = strlen(s);
	copy_len = n < len ? n : len;
	copy = malloc(copy_len + 1);
	if (copy == NULL) {
		return NULL;
	}
	memcpy(copy, s, copy_len);
	copy[copy_len] = '\0';
	return copy;
}
