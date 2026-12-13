/* Tests for launcher/applications.h XDG desktop-entry handling. */

#include <dirent.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "launcher/applications.h"
#include "launcher/memory.h"
#include "launcher/search.h"

static int failures;

#define CHECK(condition)                                                   \
	do {                                                               \
		if (!(condition)) {                                      \
			fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__,    \
				__LINE__, #condition);                   \
			failures++;                                      \
		}                                                        \
	} while (0)

static char *join2(const char *a, const char *b)
{
	size_t total = strlen(a) + strlen(b) + 2;
	char *result = malloc(total);

	if (result != NULL) {
		snprintf(result, total, "%s/%s", a, b);
	}
	return result;
}

static char *make_temp_dir(const char *prefix)
{
	char templ[128];
	int written = snprintf(templ, sizeof(templ), "/tmp/opencode/%sXXXXXX",
			       prefix);

	if (written < 0 || (size_t)written >= sizeof(templ) ||
	    mkdtemp(templ) == NULL) {
		return NULL;
	}
	return launcher_strdup(templ);
}

static void make_file(const char *dir, const char *name, const char *content)
{
	char *path = join2(dir, name);
	FILE *fp = fopen(path, "w");

	CHECK(fp != NULL);
	if (fp != NULL) {
		fputs(content, fp);
		fclose(fp);
	}
	free(path);
}

static void remove_tree(const char *path)
{
	struct stat st;

	if (lstat(path, &st) != 0) {
		return;
	}
	if (S_ISDIR(st.st_mode)) {
		DIR *dir = opendir(path);

		if (dir != NULL) {
			struct dirent *entry;

			while ((entry = readdir(dir)) != NULL) {
				char *child;

				if (strcmp(entry->d_name, ".") == 0 ||
				    strcmp(entry->d_name, "..") == 0) {
					continue;
				}
				child = join2(path, entry->d_name);
				remove_tree(child);
				free(child);
			}
			closedir(dir);
		}
		rmdir(path);
	} else {
		unlink(path);
	}
}

/* Write a desktop file into <data_dir>/applications/[<subdir>/]<name>. */
static void write_desktop(const char *data_dir, const char *subdir,
			  const char *name, const char *content)
{
	char *apps = join2(data_dir, "applications");

	if (subdir != NULL) {
		char *sub = join2(apps, subdir);

		CHECK(mkdir(sub, 0755) == 0);
		make_file(sub, name, content);
		free(sub);
	} else {
		make_file(apps, name, content);
	}
	free(apps);
}

static size_t run_query(launcher_search_engine *engine, const char *query,
			launcher_result *results, size_t capacity)
{
	uint64_t generation = 0;
	size_t count = 0;

	CHECK(launcher_search_submit(engine, query) != 0);
	CHECK(launcher_search_wait_results(engine, results, capacity,
					   &generation, &count, 5000));
	return count;
}

int main(void)
{
	char *data1 = make_temp_dir("launcher-apps1-");
	char *data2 = make_temp_dir("launcher-apps2-");
	const char *dirs[2];
	launcher_applications_config config;
	launcher_application_alias aliases[] = {
		{.alias = "browser", .target = "firefox.desktop"},
		{.alias = "tool", .target = "Helper"},
	};
	launcher_applications *index;
	launcher_applications_stats stats;
	const launcher_application *record;
	launcher_search_engine *engine;
	launcher_result results[8];
	size_t count;

	CHECK(data1 != NULL && data2 != NULL);
	if (data1 == NULL || data2 == NULL) {
		return 1;
	}
	{
		char *apps1 = join2(data1, "applications");
		char *apps2 = join2(data2, "applications");

		CHECK(mkdir(apps1, 0755) == 0);
		CHECK(mkdir(apps2, 0755) == 0);
		free(apps1);
		free(apps2);
	}

	write_desktop(data1, NULL, "firefox.desktop",
		      "[Desktop Entry]\n"
		      "Type=Application\n"
		      "Name=Firefox Web Browser\n"
		      "GenericName=Web Browser\n"
		      "Comment=Browse the web\n"
		      "Exec=/bin/true %u\n"
		      "Icon=firefox\n"
		      "Terminal=false\n"
		      "Categories=Network;WebBrowser;\n"
		      "Keywords=web;internet;\n"
		      "TryExec=/bin/true\n"
		      "\n"
		      "[Desktop Action new-window]\n"
		      "Name=Open New Window\n"
		      "Exec=/bin/true --new-window %u\n"
		      "Icon=firefox-new\n");
	write_desktop(data2, NULL, "firefox.desktop",
		      "[Desktop Entry]\nType=Application\n"
		      "Name=Firefox Duplicate\nExec=/bin/true\n");
	write_desktop(data1, NULL, "helper.desktop",
		      "[Desktop Entry]\nType=Application\nName=Helper\n"
		      "Exec=/bin/true\n"
		      "\n[Desktop Action ping]\nName=Ping\n"
		      "Exec=/bin/true --ping\n");
	write_desktop(data2, NULL, "helper.desktop",
		      "[Desktop Entry]\nType=Application\n"
		      "Name=Helper Duplicate\nExec=/bin/true\n");
	write_desktop(data1, NULL, "hidden.desktop",
		      "[Desktop Entry]\nType=Application\nName=HiddenOne\n"
		      "Exec=/bin/true\nHidden=true\n");
	write_desktop(data1, NULL, "nodisplay.desktop",
		      "[Desktop Entry]\nType=Application\nName=NoDisplayOne\n"
		      "Exec=/bin/true\nNoDisplay=true\n");
	write_desktop(data1, NULL, "onlygnome.desktop",
		      "[Desktop Entry]\nType=Application\nName=GnomeOnly\n"
		      "Exec=/bin/true\nOnlyShowIn=GNOME;\n");
	write_desktop(data1, NULL, "onlyniri.desktop",
		      "[Desktop Entry]\nType=Application\nName=NiriOnly\n"
		      "Exec=/bin/true\nOnlyShowIn=niri;\n");
	write_desktop(data1, NULL, "notshow.desktop",
		      "[Desktop Entry]\nType=Application\nName=NotShown\n"
		      "Exec=/bin/true\nNotShowIn=niri;\n");
	write_desktop(data1, NULL, "localized.desktop",
		      "[Desktop Entry]\nType=Application\n"
		      "Name=Localized\nName[en]=English Name\n"
		      "Name[en_US]=American Name\n"
		      "GenericName[en]=Generic EN\n"
		      "Exec=/bin/true\n");
	write_desktop(data1, NULL, "badtry.desktop",
		      "[Desktop Entry]\nType=Application\nName=BadTryApp\n"
		      "Exec=/bin/true\nTryExec=/nonexistent-xyz/nope\n");
	write_desktop(data1, NULL, "quoted.desktop",
		      "[Desktop Entry]\nType=Application\nName=Quoted\n"
		      "Exec=/bin/echo \"hello world\" --field=%k %% \"%c\" %f\n");
	write_desktop(data1, NULL, "badexec.desktop",
		      "[Desktop Entry]\nType=Application\nName=BadExec\n"
		      "Exec=/bin/true \"unbalanced\n");
	write_desktop(data1, NULL, "link.desktop",
		      "[Desktop Entry]\nType=Link\nName=ALink\nURL=http://x\n");
	write_desktop(data1, "sub", "myapp.desktop",
		      "[Desktop Entry]\nType=Application\nName=SubApp\n"
		      "Exec=/bin/true\n");
	write_desktop(data2, "sub", "myapp.desktop",
		      "[Desktop Entry]\nType=Application\nName=SubDuplicate\n"
		      "Exec=/bin/true\n");
	write_desktop(data1, NULL, "term.desktop",
		      "[Desktop Entry]\nType=Application\nName=TermApp\n"
		      "Exec=/bin/true\nTerminal=true\n");

	memset(&config, 0, sizeof(config));
	dirs[0] = data1;
	dirs[1] = data2;
	config.application_dirs = dirs;
	config.application_dir_count = 2;
	config.current_desktop = "niri";
	config.locale = "en_US.UTF-8";
	config.aliases = aliases;
	config.alias_count = 2;

	index = launcher_applications_create(&config);
	CHECK(index != NULL);
	if (index == NULL) {
		return 1;
	}
	CHECK(launcher_applications_discover(index, &stats));
	CHECK(stats.duplicates_skipped == 3); /* firefox, helper, sub-app */
	CHECK(stats.hidden_skipped == 1);
	CHECK(stats.no_display_skipped == 1);
	CHECK(stats.desktop_filtered == 2); /* OnlyShowIn + NotShowIn */
	CHECK(stats.invalid_skipped == 2);  /* bad Exec quoting + Type=Link */
	CHECK(stats.loaded >= 7);

	/* precedence: data1 wins for firefox */
	record = launcher_applications_find(index, "firefox.desktop");
	CHECK(record != NULL);
	if (record != NULL) {
		CHECK(strcmp(record->name, "Firefox Web Browser") == 0);
		CHECK(record->generic_name != NULL &&
		      strcmp(record->generic_name, "Web Browser") == 0);
		CHECK(record->comment != NULL &&
		      strcmp(record->comment, "Browse the web") == 0);
		CHECK(record->icon != NULL && strcmp(record->icon, "firefox") == 0);
		CHECK(record->available);
		CHECK(record->keyword_count == 2);
		CHECK(record->action_count == 1);
		if (record->action_count == 1) {
			CHECK(strcmp(record->actions[0].id, "new-window") == 0);
			CHECK(strcmp(record->actions[0].name,
				     "Open New Window") == 0);
			CHECK(record->actions[0].argc == 3);
		}
	}
	CHECK(launcher_applications_find(index, "sub-myapp.desktop") != NULL);
	record = launcher_applications_find(index, "sub-myapp.desktop");
	CHECK(record != NULL &&
	      strcmp(record->name, "SubApp") == 0); /* data1 wins again */

	/* localized name selection with fallback */
	record = launcher_applications_find(index, "localized.desktop");
	CHECK(record != NULL && strcmp(record->name, "American Name") == 0);
	CHECK(record != NULL && record->generic_name != NULL &&
	      strcmp(record->generic_name, "Generic EN") == 0);

	/* filtered entries are absent */
	CHECK(launcher_applications_find(index, "hidden.desktop") == NULL);
	CHECK(launcher_applications_find(index, "nodisplay.desktop") == NULL);
	CHECK(launcher_applications_find(index, "onlygnome.desktop") == NULL);
	CHECK(launcher_applications_find(index, "notshow.desktop") == NULL);
	CHECK(launcher_applications_find(index, "onlyniri.desktop") != NULL);

	/* bad TryExec: recorded but unavailable */
	record = launcher_applications_find(index, "badtry.desktop");
	CHECK(record != NULL && !record->available);

	/* Exec quoting: tokens keep quoted spaces and raw field codes */
	record = launcher_applications_find(index, "quoted.desktop");
	CHECK(record != NULL);
	if (record != NULL) {
		CHECK(record->argc == 6);
		if (record->argc == 6) {
			CHECK(strcmp(record->argv[0], "/bin/echo") == 0);
			CHECK(strcmp(record->argv[1], "hello world") == 0);
			CHECK(strcmp(record->argv[2], "--field=%k") == 0);
			CHECK(strcmp(record->argv[3], "%%") == 0);
			CHECK(strcmp(record->argv[4], "%c") == 0);
			CHECK(strcmp(record->argv[5], "%f") == 0);
		}
	}

	/* --- search integration: updates on every character --- */
	engine = launcher_search_create(8);
	CHECK(engine != NULL);
	CHECK(launcher_applications_register_into_engine(index, engine));
	CHECK(launcher_search_start(engine));

	CHECK(run_query(engine, "b", results, 8) > 0);
	CHECK(run_query(engine, "br", results, 8) > 0);
	count = run_query(engine, "browser", results, 8);
	CHECK(count >= 1);
	CHECK(count >= 1 &&
	      strcmp(results[0].title, "Firefox Web Browser") == 0); /* alias */

	count = run_query(engine, "fire", results, 8);
	CHECK(count >= 1 &&
	      strcmp(results[0].title, "Firefox Web Browser") == 0);

	/* alias by target name */
	count = run_query(engine, "tool", results, 8);
	CHECK(count >= 1 && strcmp(results[0].title, "Helper") == 0);

	/* unavailable (bad TryExec) apps are not searchable */
	count = run_query(engine, "BadTryApp", results, 8);
	CHECK(count == 0);

	/* duplicate lower-precedence names never appear */
	count = run_query(engine, "Firefox Duplicate", results, 8);
	{
		size_t i;
		bool saw_duplicate = false;

		for (i = 0; i < count; i++) {
			if (strstr(results[i].title, "Duplicate") != NULL) {
				saw_duplicate = true;
			}
		}
		CHECK(!saw_duplicate);
	}

	/* --- safe launching --- */
	record = launcher_applications_find(index, "helper.desktop");
	CHECK(record != NULL);
	CHECK(record != NULL && launcher_application_launch(record, NULL, NULL));
	CHECK(record != NULL &&
	      launcher_application_launch_action(record, "ping", NULL, NULL));
	CHECK(record != NULL &&
	      !launcher_application_launch_action(record, "no-such", NULL, NULL));

	record = launcher_applications_find(index, "quoted.desktop");
	CHECK(record != NULL &&
	      launcher_application_launch(record, "/tmp/some-file.txt", NULL));

	record = launcher_applications_find(index, "badtry.desktop");
	CHECK(record != NULL && !launcher_application_launch(record, NULL, NULL));

	record = launcher_applications_find(index, "term.desktop");
	CHECK(record != NULL);
	if (record != NULL) {
		launcher_application_launch_options options;
		const char *terminal[] = {"/bin/echo"};

		CHECK(!launcher_application_launch(record, NULL, NULL));
		memset(&options, 0, sizeof(options));
		options.terminal_argv = terminal;
		options.terminal_argv_count = 1;
		CHECK(launcher_application_launch(record, NULL, &options));
	}

	/* --- refresh: rediscover + clear + register picks up new apps --- */
	write_desktop(data1, NULL, "newapp.desktop",
		      "[Desktop Entry]\nType=Application\nName=NewAppUnique\n"
		      "Exec=/bin/true\n");
	count = run_query(engine, "NewAppUnique", results, 8);
	CHECK(count == 0); /* not yet registered */
	CHECK(launcher_applications_discover(index, &stats));
	CHECK(launcher_search_clear_candidates(engine));
	CHECK(launcher_applications_register_into_engine(index, engine));
	count = run_query(engine, "NewAppUnique", results, 8);
	CHECK(count >= 1 &&
	      strcmp(results[0].title, "NewAppUnique") == 0);

	launcher_search_destroy(engine);
	launcher_applications_destroy(index);
	remove_tree(data1);
	remove_tree(data2);
	free(data1);
	free(data2);

	if (failures != 0) {
		fprintf(stderr, "test_applications: %d check(s) failed\n", failures);
		return 1;
	}
	printf("test_applications: all checks passed\n");
	return 0;
}
