#ifndef LAUNCHER_ARRAY_H
#define LAUNCHER_ARRAY_H

#include <stdbool.h>
#include <stddef.h>

#include "launcher/common.h"

/*
 * Type-erased dynamic array: a contiguous buffer of fixed-size
 * elements, copied in/out by value (memcpy of elem_size bytes).
 *
 * Ownership: the array owns `data`; elements are shallow copies, so
 * pointees inside elements (e.g. char *) stay owned by the caller.
 * Growth doubles capacity (starting at 8) and may realloc `data`;
 * pointers into `data` are invalidated by push/reserve. On any
 * failure the array is unchanged.
 */
typedef struct {
	void *data;	   /* owned buffer, NULL when cap == 0 */
	size_t len;	   /* number of elements stored */
	size_t cap;	   /* allocated capacity, in elements */
	size_t elem_size;  /* size of one element; 0 = uninitialised */
} launcher_array;

/*
 * Initialise with the element size (must be > 0). Zeroes `arr` first,
 * including on failure. No allocation happens here.
 */
bool launcher_array_init(launcher_array *arr, size_t elem_size);

/* Free the buffer and reset to the zero state. Safe on NULL/repeat. */
void launcher_array_deinit(launcher_array *arr);

/* Append a copy of *elem. False on NULL args, overflow, or OOM. */
bool launcher_array_push(launcher_array *arr, const void *elem);

/* Ensure room for `additional` more elements. False if it cannot. */
bool launcher_array_reserve(launcher_array *arr, size_t additional);

/* len = 0, capacity and buffer kept. Safe on NULL. */
void launcher_array_clear(launcher_array *arr);

/* Copy element `index` into *out. False if out of range or bad args. */
bool launcher_array_get(const launcher_array *arr, size_t index, void *out);

#endif /* LAUNCHER_ARRAY_H */
