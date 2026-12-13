#ifndef LAUNCHER_CONFIG_H
#define LAUNCHER_CONFIG_H

/*
 * Central compile-time configuration for LAUNCHER (see LAUNCHER_PLAN.md).
 *
 * Only constants established by the plan belong here. Add further
 * constants when the milestone that needs them is implemented; do not
 * invent values ahead of the code that uses them.
 */

/* Project version (plan title block: version 0.1). */
#define LAUNCHER_VERSION_MAJOR 0
#define LAUNCHER_VERSION_MINOR 1
#define LAUNCHER_VERSION_PATCH 0
#define LAUNCHER_VERSION_STRING "0.1.0"

/*
 * Number of results shown by the UI (plan §6.4: initially around 6-8).
 * The search core may keep a larger top-K pool later; that value is not
 * defined until the search engine exists.
 */
#define LAUNCHER_DEFAULT_VISIBLE_RESULTS 8

#endif /* LAUNCHER_CONFIG_H */
