/*
 * Service-level Recent Activity tests (direct daemon-service
 * API, the same surface tests/test_ipc.c drives progressively):
 * successful app/file/directory activations appear on the
 * empty query most-recent-first, re-activation moves to the
 * front without duplicating, calculator and failed activations
 * are not recorded, typing switches back to normal search,
 * clearing restores recents, and history persists across a
 * service restart on the same database. Activation targets
 * are fake capture scripts on PATH, never real apps.
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <dirent.h>

#include "launcher/ipc.h"
#include "launcher/memory.h"
#include "../src/daemon/service.h"

static int failures;

#define CHECK(condition)                                                   \
	do {                                                               \
		if (!(condition)) {                                      \
			fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__,    \
				__LINE__, #condition);                   \
			failures++;                                      \
		}                                                        \
	} while (0)

static int64_t now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + (int64_t)(ts.tv_nsec / 1000000);
}

static bool write_file(const char *path, const char *content)
{
	FILE *fp = fopen(path, "w");

	if (fp == NULL) {
		return false;
	}
	if (fputs(content, fp) == EOF) {
		fclose(fp);
		return false;
	}
	return fclose(fp) == 0;
}

static char *path_join(const char *a, const char *b)
{
	size_t len = strlen(a) + strlen(b) + 2;
	char *result = malloc(len);

	if (result != NULL) {
		snprintf(result, len, "%s/%s", a, b);
	}
	return result;
}

static bool make_script(const char *path, const char *capture_path)
{
	char content[1024];

	snprintf(content, sizeof(content),
		 "#!/bin/sh\nprintf '%%s\\n' \"$@\" > \"%s\"\n",
		 capture_path);
	return write_file(path, content) && chmod(path, 0755) == 0;
}

static void remove_tree(const char *path)
{
	DIR *dir = opendir(path);
	struct dirent *entry;

	if (dir == NULL) {
		unlink(path);
		return;
	}
	while ((entry = readdir(dir)) != NULL) {
		char *child;

		if (strcmp(entry->d_name, ".") == 0 ||
		    strcmp(entry->d_name, "..") == 0) {
			continue;
		}
		child = path_join(path, entry->d_name);
		if (child != NULL) {
			struct stat st;

			if (stat(child, &st) == 0 && S_ISDIR(st.st_mode)) {
				remove_tree(child);
			} else {
				unlink(child);
			}
			free(child);
		}
	}
	closedir(dir);
	rmdir(path);
}

static bool copy_string_field(launcher_ipc_reader *reader, char **out)
{
	const unsigned char *bytes = NULL;
	size_t len = 0;
	char *copy;

	if (!launcher_ipc_reader_get_bytes(reader, &bytes, &len)) {
		return false;
	}
	copy = malloc(len + 1);
	if (copy == NULL) {
		return false;
	}
	memcpy(copy, bytes, len);
	copy[len] = '\0';
	*out = copy;
	return true;
}

/* Decode a RESULTS frame body produced by poll_results(). */
static bool decode_results(const unsigned char *body, size_t len,
			   launcher_ipc_result **out, size_t *out_count)
{
	launcher_ipc_reader reader;
	launcher_ipc_result *results = NULL;
	uint32_t count = 0;
	uint32_t i;

	*out = NULL;
	*out_count = 0;
	launcher_ipc_reader_init(&reader, body, len);
	if (!launcher_ipc_reader_get_u32be(&reader, &count)) {
		return false;
	}
	if (count > 0) {
		results = calloc(count, sizeof(*results));
		if (results == NULL) {
			return false;
		}
	}
	for (i = 0; i < count; i++) {
		uint8_t type = 0;
		uint8_t padding0 = 0;
		uint8_t padding1 = 0;
		uint8_t padding2 = 0;
		uint64_t candidate_id = 0;

		/* Wire shape: u8 type, u8[3] raw padding, u64be id,
		 * then length-prefixed strings (see ipc.h). */
		if (!launcher_ipc_reader_get_u8(&reader, &type) ||
		    !launcher_ipc_reader_get_u8(&reader, &padding0) ||
		    !launcher_ipc_reader_get_u8(&reader, &padding1) ||
		    !launcher_ipc_reader_get_u8(&reader, &padding2) ||
		    !launcher_ipc_reader_get_u64be(&reader, &candidate_id) ||
		    !copy_string_field(&reader, &results[i].title) ||
		    !copy_string_field(&reader, &results[i].subtitle) ||
		    !copy_string_field(&reader, &results[i].text)) {
			launcher_ipc_results_free(results, count);
			return false;
		}
		results[i].type = (launcher_result_type)type;
		results[i].candidate_id = candidate_id;
	}
	*out = results;
	*out_count = count;
	return true;
}

/* One query + bounded poll for its RESULTS frame. */
static bool query_once(launcher_daemon_service *service, uint64_t gen,
		       const char *text, launcher_ipc_result **out,
		       size_t *out_count, int timeout_ms)
{
	int64_t deadline = now_ms() + timeout_ms;

	if (!launcher_daemon_service_query(service, gen, text)) {
		return false;
	}
	while (now_ms() < deadline) {
		launcher_ipc_writer body;
		uint64_t got_gen = 0;
		int rc;

		launcher_ipc_writer_init(&body);
		rc = launcher_daemon_service_poll_results(service, &body,
							  &got_gen);
		if (rc == 1 && got_gen == gen) {
			bool ok = decode_results(body.data, body.len, out,
						 out_count);

			launcher_ipc_writer_reset(&body);
			return ok;
		}
		launcher_ipc_writer_reset(&body);
		{
			struct timespec ts = {0, 5 * 1000 * 1000};

			nanosleep(&ts, NULL);
		}
	}
	return false;
}

static uint64_t next_gen;

static bool query_fresh(launcher_daemon_service *service, const char *text,
			launcher_ipc_result **out, size_t *out_count,
			uint64_t *out_gen, int timeout_ms)
{
	next_gen++;
	*out_gen = next_gen;
	return query_once(service, next_gen, text, out, out_count,
			 timeout_ms);
}

static int find_result(const launcher_ipc_result *results, size_t count,
		       launcher_result_type type, const char *needle)
{
	size_t i;

	for (i = 0; i < count; i++) {
		if (results[i].type == type &&
		    (needle == NULL ||
		     strstr(results[i].title, needle) != NULL ||
		     strstr(results[i].text, needle) != NULL)) {
			return (int)i;
		}
	}
	return -1;
}

/* Re-query until the wanted result appears (catalogue sync is
 * asynchronous). Returns its index; results stay owned. */
static int query_until(launcher_daemon_service *service, const char *text,
		       launcher_result_type type, const char *needle,
		       launcher_ipc_result **out, size_t *out_count,
		       uint64_t *out_gen, int timeout_ms)
{
	int64_t deadline = now_ms() + timeout_ms;

	while (now_ms() < deadline) {
		int index;

		if (!query_fresh(service, text, out, out_count, out_gen,
				 2000)) {
			continue;
		}
		index = find_result(*out, *out_count, type, needle);
		if (index >= 0) {
			return index;
		}
		launcher_ipc_results_free(*out, *out_count);
		*out = NULL;
		*out_count = 0;
	}
	return -1;
}

static int activate_result(launcher_daemon_service *service, uint64_t gen,
			   const launcher_ipc_result *result, uint32_t index)
{
	launcher_result_type out_type = LAUNCHER_RESULT_APPLICATION;
	char *payload = NULL;
	char *message = NULL;
	uint32_t error_code = 0;
	int rc = launcher_daemon_service_activate(
		service, gen, result->type, index, result->candidate_id, NULL,
		LAUNCHER_ACTIVATION_NORMAL, &out_type, &payload, &error_code,
		&message);

	free(payload);
	free(message);
	return rc;
}

static bool title_is(const launcher_ipc_result *results, size_t index,
		     const char *needle)
{
	return results != NULL && needle != NULL &&
	       strstr(results[index].title, needle) != NULL;
}

int main(void)
{
	char tmpl[] = "/tmp/opencode/launcher-recent-svc-XXXXXX";
	char *root = mkdtemp(tmpl);
	char *tree;
	char *apps_root;
	char *apps_dir;
	char *bin_dir;
	char *db_path;
	char *script;
	char *desktop;
	char *content;
	char *saved_path;
	launcher_daemon_service_config config;
	launcher_daemon_service *service;
	const char *roots[1];
	const char *app_dirs[1];
	launcher_ipc_result *results = NULL;
	size_t count = 0;
	uint64_t gen = 0;
	int index = -1;
	int rc = -1;

	CHECK(root != NULL);
	if (root == NULL) {
		return 1;
	}
	root = launcher_strdup(tmpl);
	tree = path_join(root, "tree");
	apps_root = path_join(root, "apps");
	apps_dir = path_join(apps_root, "applications");
	bin_dir = path_join(root, "bin");
	db_path = path_join(root, "index.sqlite");
	CHECK(tree != NULL && apps_root != NULL && apps_dir != NULL &&
	      bin_dir != NULL && db_path != NULL);
	CHECK(mkdir(tree, 0755) == 0 && mkdir(apps_root, 0755) == 0 &&
	      mkdir(apps_dir, 0755) == 0 && mkdir(bin_dir, 0755) == 0);
	{
		char *sub = path_join(tree, "docs-gamma");
		char *file = path_join(tree, "notes-alpha.txt");
		char *file2 = path_join(tree, "report-beta.txt");

		CHECK(sub != NULL && mkdir(sub, 0755) == 0);
		CHECK(file != NULL && write_file(file, "alpha\n"));
		CHECK(file2 != NULL && write_file(file2, "beta\n"));
		free(sub);
		free(file);
		free(file2);
	}
	script = path_join(bin_dir, "fakeapp.sh");
	{
		char *capture = path_join(root, "app.capture");

		CHECK(script != NULL && capture != NULL &&
		      make_script(script, capture));
		free(capture);
	}
	{
		char *xdg = path_join(bin_dir, "xdg-open");
		char *capture = path_join(root, "xdg.capture");

		CHECK(xdg != NULL && capture != NULL &&
		      make_script(xdg, capture));
		free(xdg);
		free(capture);
	}
	desktop = path_join(apps_dir, "fakeapp.desktop");
	content = malloc(1024);
	CHECK(desktop != NULL && content != NULL && script != NULL);
	snprintf(content, 1024,
		 "[Desktop Entry]\nType=Application\n"
		 "Name=FakeAppUnique\nGenericName=Fake Application\n"
		 "Exec=%s --launched\n",
		 script);
	CHECK(write_file(desktop, content));
	free(desktop);
	free(content);
	free(script);

	saved_path = launcher_strdup(getenv("PATH") != NULL
					     ? getenv("PATH")
					     : "/usr/bin:/bin");
	{
		char new_path[1024];

		snprintf(new_path, sizeof(new_path), "%s:%s", bin_dir,
			 saved_path);
		setenv("PATH", new_path, 1);
	}

	memset(&config, 0, sizeof(config));
	config.db_path = db_path;
	roots[0] = tree;
	config.roots = roots;
	config.root_count = 1;
	app_dirs[0] = apps_root;
	config.application_dirs = app_dirs;
	config.application_dir_count = 1;

	next_gen = 0;
	service = launcher_daemon_service_create(&config);
	CHECK(service != NULL);
	if (service == NULL) {
		goto out;
	}
	launcher_daemon_service_begin_session(service);

	/* Fresh install: empty query, no history -> no results. */
	CHECK(query_fresh(service, "", &results, &count, &gen, 5000));
	CHECK(count == 0);
	launcher_ipc_results_free(results, count);
	results = NULL;
	count = 0;

	/* Launch the app through a normal search. */
	index = query_until(service, "FakeAppUnique",
			    LAUNCHER_RESULT_APPLICATION, "FakeAppUnique",
			    &results, &count, &gen, 15000);
	CHECK(index >= 0);
	if (index >= 0) {
		rc = activate_result(service, gen, &results[index],
				     (uint32_t)index);
	}
	CHECK(rc == 1);
	launcher_ipc_results_free(results, count);
	results = NULL;
	count = 0;

	/* Empty query now shows the app as the only recent. */
	CHECK(query_fresh(service, "", &results, &count, &gen, 5000));
	CHECK(count == 1);
	if (count == 1) {
		CHECK(results[0].type == LAUNCHER_RESULT_APPLICATION);
		CHECK(title_is(results, 0, "FakeAppUnique"));
		CHECK(strcmp(results[0].text, "fakeapp.desktop") == 0);
	}
	launcher_ipc_results_free(results, count);
	results = NULL;
	count = 0;

	/* Open a file. */
	index = query_until(service, "notes-alpha", LAUNCHER_RESULT_FILE,
			    "notes-alpha", &results, &count, &gen, 15000);
	CHECK(index >= 0);
	rc = index >= 0 ? activate_result(service, gen, &results[index],
					 (uint32_t)index)
			: -1;
	CHECK(rc == 1);
	launcher_ipc_results_free(results, count);
	results = NULL;
	count = 0;

	/* Open a second file; recents are MRU: [second, first, app]. */
	index = query_until(service, "report-beta", LAUNCHER_RESULT_FILE,
			    "report-beta", &results, &count, &gen, 15000);
	CHECK(index >= 0);
	rc = index >= 0 ? activate_result(service, gen, &results[index],
					 (uint32_t)index)
			: -1;
	CHECK(rc == 1);
	launcher_ipc_results_free(results, count);
	results = NULL;
	count = 0;

	CHECK(query_fresh(service, "", &results, &count, &gen, 5000));
	CHECK(count == 3);
	if (count == 3) {
		CHECK(results[0].type == LAUNCHER_RESULT_FILE &&
		      title_is(results, 0, "report-beta"));
		CHECK(results[1].type == LAUNCHER_RESULT_FILE &&
		      title_is(results, 1, "notes-alpha"));
		CHECK(results[2].type == LAUNCHER_RESULT_APPLICATION);
	}
	/* Re-activate from the recent list itself (index 1): must
	 * work against the recent cache and move it to the front
	 * without duplicating. */
	rc = count == 3 ? activate_result(service, gen, &results[1], 1) : -1;
	CHECK(rc == 1);
	launcher_ipc_results_free(results, count);
	results = NULL;
	count = 0;

	CHECK(query_fresh(service, "", &results, &count, &gen, 5000));
	CHECK(count == 3);
	if (count == 3) {
		CHECK(title_is(results, 0, "notes-alpha"));
		CHECK(title_is(results, 1, "report-beta"));
		CHECK(results[2].type == LAUNCHER_RESULT_APPLICATION);
	}
	launcher_ipc_results_free(results, count);
	results = NULL;
	count = 0;

	/* Calculator activation is not recorded. */
	index = query_until(service, "2+3", LAUNCHER_RESULT_CALCULATOR,
			    NULL, &results, &count, &gen, 5000);
	CHECK(index >= 0);
	rc = index >= 0 ? activate_result(service, gen, &results[index],
					 (uint32_t)index)
			: -1;
	CHECK(rc == 1);
	launcher_ipc_results_free(results, count);
	results = NULL;
	count = 0;

	/* Failed activation (xdg-open unfindable) is not recorded
	 * and does not reorder. */
	{
		char *empty_bin = path_join(root, "emptybin");

		CHECK(empty_bin != NULL && mkdir(empty_bin, 0755) == 0);
		setenv("PATH", empty_bin, 1);
		free(empty_bin);
	}
	index = query_until(service, "report-beta", LAUNCHER_RESULT_FILE,
			    "report-beta", &results, &count, &gen, 15000);
	CHECK(index >= 0);
	rc = index >= 0 ? activate_result(service, gen, &results[index],
					 (uint32_t)index)
			: -1;
	CHECK(rc == 0); /* ERROR: failed to open file */
	{
		char new_path[1024];

		snprintf(new_path, sizeof(new_path), "%s:%s", bin_dir,
			 saved_path);
		setenv("PATH", new_path, 1);
	}
	launcher_ipc_results_free(results, count);
	results = NULL;
	count = 0;

	CHECK(query_fresh(service, "", &results, &count, &gen, 5000));
	CHECK(count == 3);
	if (count == 3) {
		CHECK(title_is(results, 0, "notes-alpha"));
		CHECK(title_is(results, 1, "report-beta"));
	}
	launcher_ipc_results_free(results, count);
	results = NULL;
	count = 0;

	/* Directory activation is recorded as a directory. */
	index = query_until(service, "docs-gamma",
			    LAUNCHER_RESULT_DIRECTORY, "docs-gamma",
			    &results, &count, &gen, 15000);
	CHECK(index >= 0);
	rc = index >= 0 ? activate_result(service, gen, &results[index],
					 (uint32_t)index)
			: -1;
	CHECK(rc == 1);
	launcher_ipc_results_free(results, count);
	results = NULL;
	count = 0;

	/* Typing searches normally; clearing restores recents. */
	index = query_until(service, "FakeApp", LAUNCHER_RESULT_APPLICATION,
			    "FakeApp", &results, &count, &gen, 5000);
	CHECK(index >= 0);
	launcher_ipc_results_free(results, count);
	results = NULL;
	count = 0;

	CHECK(query_fresh(service, "", &results, &count, &gen, 5000));
	CHECK(count == 4);
	if (count == 4) {
		CHECK(results[0].type == LAUNCHER_RESULT_DIRECTORY &&
		      title_is(results, 0, "docs-gamma"));
		CHECK(title_is(results, 1, "notes-alpha"));
		CHECK(results[3].type == LAUNCHER_RESULT_APPLICATION);
	}
	launcher_ipc_results_free(results, count);
	results = NULL;
	count = 0;

	/* Persistence: a fresh service on the same database sees
	 * the same history without any new activation. */
	launcher_daemon_service_destroy(service);
	service = launcher_daemon_service_create(&config);
	CHECK(service != NULL);
	if (service != NULL) {
		launcher_daemon_service_begin_session(service);
		CHECK(query_fresh(service, "", &results, &count, &gen,
				  5000));
		CHECK(count == 4);
		if (count == 4) {
			CHECK(results[0].type ==
				      LAUNCHER_RESULT_DIRECTORY &&
			      title_is(results, 0, "docs-gamma"));
			CHECK(title_is(results, 1, "notes-alpha"));
			CHECK(results[3].type ==
			      LAUNCHER_RESULT_APPLICATION);
		}
		launcher_ipc_results_free(results, count);
		results = NULL;
		count = 0;
		launcher_daemon_service_destroy(service);
		service = NULL;
	}

out:
	launcher_ipc_results_free(results, count);
	if (service != NULL) {
		launcher_daemon_service_destroy(service);
	}
	setenv("PATH", saved_path != NULL ? saved_path : "/usr/bin:/bin", 1);
	free(saved_path);
	remove_tree(root);
	free(tree);
	free(apps_root);
	free(apps_dir);
	free(bin_dir);
	free(db_path);
	free(root);

	if (failures != 0) {
		fprintf(stderr, "%d check(s) failed\n", failures);
		return 1;
	}
	printf("test_recent: ok\n");
	return 0;
}
