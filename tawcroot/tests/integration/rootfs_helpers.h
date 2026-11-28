/* Filesystem and process helpers shared by the cleat test files
 * (integration, handler, hosted): fake rootfs trees, fixture copies,
 * marker files, running tawcroot. No test() blocks. */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>

/* `rm -rf <path>` in-process; also removes dirs left read-only. */
void rh_rmrf(const char *path);

bool rh_mkdir_p(const char *path, mode_t mode);

/* Copy `src` to `dst`, chmod to mode. Truncates `dst` if it exists;
 * says which path failed on stderr. */
bool rh_copy_file(const char *src, const char *dst, mode_t mode);

bool rh_write_text(const char *path, const char *contents);

/* mkdir -p <root>/{bin,etc,run} and copy each fixture in `bins`
 * (NULL-terminated host paths) to <root>/bin/<basename>. */
bool rh_build_rootfs(const char *root, const char *const *bins);

/* Run `bin args...` (args NULL-terminated) and return its exit status
 * (-1 if it could not run). */
int rh_run(const char *bin, const char *const *args);

/* Build a tmpdir-unique marker path: "<TMPDIR>/<tag>-<pid>-<time_ns>".
 * Caller passes `out` of size `cap` (PATH_MAX is plenty). The path
 * itself is not created — callers test for it after the guest runs.
 *
 * Returns true on success; false if `cap` is too small. */
bool rh_make_marker_path(char *out, size_t cap, const char *tag);

/* Poll for `path` to exist. Total budget = 50ms × ticks. Returns true
 * if seen within budget, false on timeout. Used by --exec-child orphan
 * tests and the new fork tests, which can't observe the marker-bearing
 * process via waitpid (it's either orphaned or in a foreign process
 * tree). */
bool rh_poll_for_path(const char *path, int ticks);

/* Count directory entries (excluding "." and ".."). -1 when the dir
 * cannot be opened. */
int rh_count_dir_entries(const char *path);

/* Unlink every entry in `dir` whose name ends with `suffix`. Returns
 * true if at least one entry was removed. */
bool rh_unlink_by_suffix(const char *dir, const char *suffix);
