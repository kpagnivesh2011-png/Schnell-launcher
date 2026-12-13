#include "ignore.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "launcher/memory.h"

/* ---------------- segment glob matching ---------------- */

static bool class_matches(const char *pat, size_t plen, size_t *io_index,
			  char c, bool *out_valid)
{
	size_t i = *io_index + 1; /* skip '[' */
	bool negate = false;
	bool matched = false;
	bool first = true;

	*out_valid = true;
	if (i < plen && (pat[i] == '^' || pat[i] == '!')) {
		negate = true;
		i++;
	}
	if (i < plen && pat[i] == ']') {
		if (c == ']') {
			matched = true;
		}
		i++;
		first = false;
	}
	while (i < plen && (pat[i] != ']' || first)) {
		char lo = pat[i];

		if (lo == '\\' && i + 1 < plen) {
			i++;
			lo = pat[i];
		}
		if (i + 2 < plen && pat[i + 1] == '-' && pat[i + 2] != ']') {
			char hi = pat[i + 2];

			if (hi == '\\' && i + 3 < plen) {
				hi = pat[i + 3];
				i += 4;
			} else {
				i += 3;
			}
			if (lo <= c && c <= hi) {
				matched = true;
			}
		} else {
			if (lo == c) {
				matched = true;
			}
			i++;
		}
		first = false;
	}
	if (i >= plen) {
		*out_valid = false; /* unterminated: treat '[' literally */
		return false;
	}
	*io_index = i + 1; /* past ']' */
	return matched != negate;
}

/* Wildcard match of one path component (no '/' in text). */
static bool segment_matches(const char *pat, size_t plen, const char *str,
			    size_t slen)
{
	size_t pi = 0;
	size_t si = 0;
	size_t star_pi = 0;
	size_t star_si = 0;
	bool has_star = false;

	while (si < slen) {
		if (pi < plen) {
			char pc = pat[pi];

			if (pc == '*') {
				while (pi < plen && pat[pi] == '*') {
					pi++;
				}
				if (pi == plen) {
					return true;
				}
				has_star = true;
				star_pi = pi;
				star_si = si;
				continue;
			}
			if (pc == '?') {
				pi++;
				si++;
				continue;
			}
			if (pc == '[') {
				size_t class_index = pi;
				bool valid = true;
				bool hit = class_matches(pat, plen, &class_index,
							 str[si], &valid);

				if (valid && hit) {
					pi = class_index;
					si++;
					continue;
				}
				if (valid) {
					/* class did not match this char: backtrack */
					goto backtrack;
				}
				/* invalid class: fall through, '[' literal */
			} else if (pc == '\\' && pi + 1 < plen) {
				pi++;
				if (pat[pi] == str[si]) {
					pi++;
					si++;
					continue;
				}
				goto backtrack;
			} else if (pc == str[si]) {
				pi++;
				si++;
				continue;
			}
		}
	backtrack:
		if (!has_star) {
			return false;
		}
		pi = star_pi;
		si = ++star_si;
	}
	while (pi < plen && pat[pi] == '*') {
		pi++;
	}
	return pi == plen;
}

/* Anchored whole-path match with ** as a whole component. */
static bool path_matches_from(const char *pat, size_t plen, const char *path,
			      size_t slen)
{
	size_t pat_seg_len = 0;
	const char *pat_rest;
	size_t pat_rest_len;

	while (pat_seg_len < plen && pat[pat_seg_len] != '/') {
		pat_seg_len++;
	}
	pat_rest = pat + pat_seg_len;
	pat_rest_len = plen - pat_seg_len;
	if (pat_rest_len > 0) { /* skip the '/' */
		pat_rest++;
		pat_rest_len--;
	}

	if (pat_seg_len == 2 && pat[0] == '*' && pat[1] == '*') {
		const char *suffix = path;
		size_t suffix_len = slen;

		if (pat_rest_len == 0) {
			return true; /* trailing ** matches the rest */
		}
		for (;;) {
			if (path_matches_from(pat_rest, pat_rest_len, suffix,
					      suffix_len)) {
				return true;
			}
			if (suffix_len == 0) {
				return false;
			}
			/* advance past the next component */
			while (suffix_len > 0 && *suffix != '/') {
				suffix++;
				suffix_len--;
			}
			if (suffix_len > 0) {
				suffix++;
				suffix_len--;
			}
		}
	}
	if (plen == 0) {
		return slen == 0;
	}
	{
		size_t path_seg_len = 0;

		while (path_seg_len < slen && path[path_seg_len] != '/') {
			path_seg_len++;
		}
		if (slen == 0) {
			return false;
		}
		if (!segment_matches(pat, pat_seg_len, path, path_seg_len)) {
			return false;
		}
		if (pat_rest_len == 0) {
			return path_seg_len == slen;
		}
		if (path_seg_len == slen) {
			return false;
		}
		return path_matches_from(pat_rest, pat_rest_len,
					 path + path_seg_len + 1,
					 slen - path_seg_len - 1);
	}
}

static bool pattern_matches(const char *pattern, bool anchored,
			    const char *relative_path, const char *entry_name,
			    bool is_dir)
{
	(void)is_dir; /* dir-only handled by callers via rule flags */
	if (anchored) {
		return path_matches_from(pattern, strlen(pattern),
					 relative_path, strlen(relative_path));
	}
	return segment_matches(pattern, strlen(pattern), entry_name,
			       strlen(entry_name));
}

/* Split a raw pattern into core + flags without allocating. */
static void split_pattern(const char *raw, const char **core_out,
			  bool *dir_only_out, bool *anchored_out)
{
	size_t len = strlen(raw);
	bool dir_only = false;
	const char *core = raw;

	while (len > 0 && core[len - 1] == '/') {
		dir_only = true;
		len--;
	}
	/* anchored: any slash left (leading slash counts, stripped below) */
	*anchored_out = false;
	for (size_t i = 0; i < len; i++) {
		if (core[i] == '/') {
			*anchored_out = true;
			break;
		}
	}
	if (len > 0 && core[0] == '/') {
		core++;
		len--;
	}
	*core_out = core;
	*dir_only_out = dir_only;
}

/* ---------------- parsing ---------------- */

launcher_ignore_file *launcher_ignore_parse_file(const char *base_path,
						 const char *full_path)
{
	FILE *fp;
	launcher_ignore_file *file;
	char *line = NULL;
	size_t line_cap = 0;
	ssize_t got;

	fp = fopen(full_path, "r");
	if (fp == NULL) {
		return NULL;
	}
	file = calloc(1, sizeof(*file));
	if (file == NULL) {
		fclose(fp);
		return NULL;
	}
	file->base_path = launcher_strdup(base_path);
	if (file->base_path == NULL ||
	    !launcher_array_init(&file->rules, sizeof(launcher_ignore_rule))) {
		launcher_ignore_file_free(file);
		fclose(fp);
		return NULL;
	}

	while ((got = getline(&line, &line_cap, fp)) >= 0) {
		size_t len = (size_t)got;
		char *p = line;
		bool negate = false;
		bool dir_only = false;
		launcher_ignore_rule rule;

		while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
			line[--len] = '\0';
		}
		while (len > 0 && line[len - 1] == ' ' &&
		       (len == 1 || line[len - 2] != '\\')) {
			line[--len] = '\0';
		}
		if (len == 0 || p[0] == '#') {
			continue;
		}
		if (p[0] == '\\' && len > 1 && (p[1] == '#' || p[1] == '!')) {
			p++;
			len--;
		} else if (p[0] == '!') {
			negate = true;
			p++;
			len--;
		}
		while (len > 0 && p[len - 1] == '/') {
			dir_only = true;
			p[--len] = '\0';
		}
		if (len == 0) {
			continue;
		}
		rule.negate = negate;
		rule.dir_only = dir_only;
		rule.anchored = strchr(p, '/') != NULL;
		if (p[0] == '/') {
			p++;
			len--;
			rule.anchored = true;
		}
		if (len == 0) {
			continue;
		}
		rule.pattern = launcher_strdup(p);
		if (rule.pattern == NULL ||
		    !launcher_array_push(&file->rules, &rule)) {
			free(rule.pattern);
			free(line);
			fclose(fp);
			launcher_ignore_file_free(file);
			return NULL;
		}
	}
	free(line);
	fclose(fp);
	return file;
}

void launcher_ignore_file_free(launcher_ignore_file *file)
{
	size_t i;

	if (file == NULL) {
		return;
	}
	if (file->rules.elem_size != 0) {
		launcher_ignore_rule *rules = file->rules.data;

		for (i = 0; i < file->rules.len; i++) {
			free(rules[i].pattern);
		}
		launcher_array_deinit(&file->rules);
	}
	free(file->base_path);
	free(file);
}

/* ---------------- matching ---------------- */

bool launcher_ignore_stack_decides(launcher_ignore_file **files, size_t count,
				   const char *path, const char *entry_name,
				   bool is_dir, bool *out_ignored)
{
	bool decided = false;
	bool ignored = false;
	size_t i;

	for (i = 0; i < count; i++) {
		launcher_ignore_file *file = files[i];
		size_t base_len = strlen(file->base_path);
		const char *relative;
		size_t r;

		if (strncmp(path, file->base_path, base_len) != 0 ||
		    path[base_len] != '/') {
			continue; /* only rules below their directory apply */
		}
		relative = path + base_len + 1;
		for (r = 0; r < file->rules.len; r++) {
			launcher_ignore_rule *rule =
				&((launcher_ignore_rule *)file->rules.data)[r];

			if (rule->dir_only && !is_dir) {
				continue;
			}
			if (pattern_matches(rule->pattern, rule->anchored,
					    relative, entry_name, is_dir)) {
				decided = true;
				ignored = !rule->negate;
			}
		}
	}
	if (decided) {
		*out_ignored = ignored;
	}
	return decided;
}

bool launcher_ignore_configured_matches(const char *pattern,
					const char *root_relative_path,
					const char *entry_name, bool is_dir)
{
	const char *core;
	bool dir_only;
	bool anchored;
	size_t core_len;

	if (pattern == NULL || pattern[0] == '\0') {
		return false;
	}
	split_pattern(pattern, &core, &dir_only, &anchored);
	core_len = strlen(core);
	if (core_len == 0 || (dir_only && !is_dir)) {
		return false;
	}
	if (anchored) {
		return path_matches_from(core, core_len, root_relative_path,
					 strlen(root_relative_path));
	}
	return segment_matches(core, core_len, entry_name, strlen(entry_name));
}
