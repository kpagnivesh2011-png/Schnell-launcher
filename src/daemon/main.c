/*
 * launcherd entry point.
 *
 * Skeleton only (plan Milestone 0): reports the project version and
 * exits. Indexing, IPC and search arrive in later milestones; nothing
 * launcher-specific is implemented here yet.
 */

#include <stdio.h>
#include <string.h>

#include "launcher/config.h"

int main(int argc, char *argv[])
{
	if (argc == 2 && strcmp(argv[1], "--version") == 0) {
		printf("launcherd %s\n", LAUNCHER_VERSION_STRING);
		return 0;
	}
	if (argc == 2 && strcmp(argv[1], "--help") == 0) {
		printf("Usage: launcherd [--version|--help]\n");
		printf("launcherd %s (skeleton)\n", LAUNCHER_VERSION_STRING);
		return 0;
	}
	if (argc != 1) {
		fprintf(stderr, "Usage: launcherd [--version|--help]\n");
		return 2;
	}

	printf("launcherd %s\n", LAUNCHER_VERSION_STRING);
	return 0;
}
