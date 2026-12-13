#include "launcher/array.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "launcher/memory.h"

static bool ensure_capacity(launcher_array *arr, size_t needed)
{
	size_t new_cap;
	void *grown;

	if (needed <= arr->cap) {
		return true;
	}
	new_cap = arr->cap != 0 ? arr->cap : 8;
	while (new_cap < needed) {
		if (new_cap > SIZE_MAX / 2) {
			new_cap = needed;
			break;
		}
		new_cap *= 2;
	}
	grown = launcher_reallocarray(arr->data, new_cap, arr->elem_size);
	if (grown == NULL) {
		return false;
	}
	arr->data = grown;
	arr->cap = new_cap;
	return true;
}

bool launcher_array_init(launcher_array *arr, size_t elem_size)
{
	if (arr == NULL) {
		return false;
	}
	*arr = (launcher_array){0};
	if (elem_size == 0) {
		return false;
	}
	arr->elem_size = elem_size;
	return true;
}

void launcher_array_deinit(launcher_array *arr)
{
	if (arr == NULL) {
		return;
	}
	free(arr->data);
	*arr = (launcher_array){0};
}

bool launcher_array_reserve(launcher_array *arr, size_t additional)
{
	if (arr == NULL || arr->elem_size == 0) {
		return false;
	}
	if (additional > SIZE_MAX - arr->len) {
		return false;
	}
	return ensure_capacity(arr, arr->len + additional);
}

bool launcher_array_push(launcher_array *arr, const void *elem)
{
	if (arr == NULL || elem == NULL || arr->elem_size == 0) {
		return false;
	}
	if (arr->len == SIZE_MAX ||
	    !launcher_array_reserve(arr, 1)) {
		return false;
	}
	memcpy((char *)arr->data + arr->len * arr->elem_size, elem,
	       arr->elem_size);
	arr->len++;
	return true;
}

void launcher_array_clear(launcher_array *arr)
{
	if (arr != NULL) {
		arr->len = 0;
	}
}

bool launcher_array_get(const launcher_array *arr, size_t index, void *out)
{
	if (arr == NULL || out == NULL || arr->elem_size == 0 ||
	    index >= arr->len) {
		return false;
	}
	memcpy(out, (const char *)arr->data + index * arr->elem_size,
	       arr->elem_size);
	return true;
}
