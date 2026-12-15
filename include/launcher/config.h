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

/*
 * Recent-activity store bounds: recent_items is pruned to
 * this many entries on every record; the empty-query list
 * shows at most LAUNCHER_DEFAULT_VISIBLE_RESULTS (the normal
 * results cap), most recent first.
 */
#define LAUNCHER_RECENT_MAX_STORED 50

/*
 * Ranking weights (plan §6.2/§3.7). These are internal starting
 * weights, not user settings: §6.2 says to build a test corpus and
 * adjust from real use. Exact/prefix tiers and the web-last rule are
 * lexicographic (see launcher/search.h), so no weight below can let
 * a weak match outrank a stronger tier. The usage boost is capped
 * well below one relevance point for the same reason (§3.7).
 */
#define LAUNCHER_RANK_PREFIX_BONUS 5.0
/* A name field that starts with the whole query (offset 0) beats a
 * mid-field token-prefix match ("PPSSPP" for "pp" over
 * "sh_...PP....out"). Smaller than the token-exact bonus and never
 * stacked with it (the better of the two applies): an exact token
 * at a field start is one alignment signal, not two. */
#define LAUNCHER_RANK_STARTS_WITH_BONUS 2.0
/* A whole token in a name field (title/basename) equal to the query
 * ("Code" in "T3 Code", "Terminal" in Foot's generic name) beats a
 * mere token prefix ("terminals", "modules"). */
#define LAUNCHER_RANK_TOKEN_EXACT_BONUS 3.0
#define LAUNCHER_RANK_NAME_BONUS 2.0 /* title/basename beat path-only */
#define LAUNCHER_RANK_TYPE_BONUS_APPLICATION 1.0
#define LAUNCHER_RANK_TYPE_BONUS_FILE 0.5
#define LAUNCHER_RANK_TYPE_BONUS_DIRECTORY 0.6
#define LAUNCHER_RANK_TYPE_BONUS_CALCULATOR 1.5
#define LAUNCHER_RANK_TYPE_BONUS_WEB 0.0 /* web is grouped last anyway */
#define LAUNCHER_RANK_TYPE_BONUS_DICTIONARY \
	1.5 /* explicit "dict " prefix is forced first anyway */
#define LAUNCHER_RANK_MAX_USAGE_BOOST 0.25
#define LAUNCHER_RANK_RECENCY_HALF_LIFE_SECONDS 604800 /* 7 days */

/* Finite score substituted for an exact-field fzy score (+infinity)
 * when composing relevance, so bonuses stay additive. */
#define LAUNCHER_RANK_EXACT_QUALITY 20.0
#define LAUNCHER_RANK_QUALITY_CAP 20.0

#endif /* LAUNCHER_CONFIG_H */
