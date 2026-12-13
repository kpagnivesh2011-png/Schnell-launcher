/* Tests for launcher/array.h dynamic array. */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "launcher/array.h"

static int failures;

#define CHECK(condition)                                                   \
	do {                                                               \
		if (!(condition)) {                                      \
			fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__,    \
				__LINE__, #condition);                   \
			failures++;                                      \
		}                                                        \
	} while (0)

struct pair {
	int a;
	char b[8];
};

int main(void)
{
	launcher_array ints = {0};
	launcher_array strings = {0};
	launcher_array pairs = {0};
	int value;
	int got_int;
	const char *got_str;
	struct pair p;
	struct pair got_pair;
	size_t i;

	/* init: elem_size 0 invalid, NULL array invalid */
	CHECK(!launcher_array_init(&ints, 0));
	CHECK(ints.data == NULL && ints.len == 0 && ints.cap == 0);
	CHECK(!launcher_array_init(NULL, sizeof(int)));
	CHECK(launcher_array_init(&ints, sizeof(int)));
	CHECK(ints.data == NULL && ints.len == 0 && ints.cap == 0 &&
	      ints.elem_size == sizeof(int));

	/* push/get, including growth well past the initial capacity */
	for (i = 0; i < 1000; i++) {
		value = (int)i;
		CHECK(launcher_array_push(&ints, &value));
	}
	CHECK(ints.len == 1000);
	CHECK(launcher_array_get(&ints, 0, &got_int) && got_int == 0);
	CHECK(launcher_array_get(&ints, 999, &got_int) && got_int == 999);
	CHECK(!launcher_array_get(&ints, 1000, &got_int));
	CHECK(!launcher_array_get(&ints, 0, NULL));
	CHECK(!launcher_array_get(NULL, 0, &got_int));
	CHECK(!launcher_array_push(&ints, NULL));
	CHECK(!launcher_array_push(NULL, &value));

	/* reserve grows capacity without changing length */
	CHECK(launcher_array_reserve(&ints, 500));
	CHECK(ints.len == 1000 && ints.cap >= 1500);
	/* reserve overflow fails and leaves the array unchanged */
	CHECK(!launcher_array_reserve(&ints, SIZE_MAX));
	CHECK(ints.len == 1000);

	/* clear resets length, keeps capacity */
	launcher_array_clear(&ints);
	CHECK(ints.len == 0 && ints.cap >= 1000);
	CHECK(!launcher_array_get(&ints, 0, &got_int));

	/* struct elements are copied by value (elem_size bytes) */
	CHECK(launcher_array_init(&pairs, sizeof(struct pair)));
	p.a = 7;
	strcpy(p.b, "seven");
	CHECK(launcher_array_push(&pairs, &p));
	p.a = 8; /* mutating the source must not affect the stored copy */
	CHECK(launcher_array_get(&pairs, 0, &got_pair));
	CHECK(got_pair.a == 7 && strcmp(got_pair.b, "seven") == 0);

	/* char* elements: shallow copy, pointee owned by the caller */
	CHECK(launcher_array_init(&strings, sizeof(char *)));
	{
		const char *one = "one";
		const char *two = "two";
		CHECK(launcher_array_push(&strings, &one));
		CHECK(launcher_array_push(&strings, &two));
	}
	CHECK(launcher_array_get(&strings, 1, &got_str));
	CHECK(got_str != NULL && strcmp(got_str, "two") == 0);

	/* deinit frees, resets to zero, and is safe to repeat / pass NULL */
	launcher_array_deinit(&ints);
	CHECK(ints.data == NULL && ints.len == 0 && ints.cap == 0 &&
	      ints.elem_size == 0);
	launcher_array_deinit(&ints);
	launcher_array_deinit(NULL);
	launcher_array_deinit(&pairs);
	launcher_array_deinit(&strings);

	if (failures != 0) {
		fprintf(stderr, "test_array: %d check(s) failed\n", failures);
		return 1;
	}
	printf("test_array: all checks passed\n");
	return 0;
}
