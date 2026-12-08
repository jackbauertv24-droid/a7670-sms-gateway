// Crash-safe rewrite of a line file on a filesystem that cannot replace a file in
// one step (SPIFFS: rename() fails when the target exists).
//
// The new contents go to "<path>.tmp", are checked (every write, flush, fsync and
// close) and only then is the original removed and the copy renamed into place.
// The one window where `path` is missing is covered by fr_recover(): if `path` is
// missing but the copy exists, the copy is complete (it was finished before the
// original was removed), so it becomes `path`. If both exist, the original is
// still whole and the copy is discarded.
#pragma once
#include <stdbool.h>
#include <stdio.h>

// Returns true for lines to drop.
typedef bool (*fr_drop_fn)(const char *line, void *ctx);

// Rewrites `path` without the dropped lines. Returns how many lines were dropped
// (0: nothing to do, file unchanged), or -1 if the copy could not be written (the
// original is then untouched). Lines longer than `line_cap` - 1 are kept as-is.
int fr_filter(const char *path, fr_drop_fn drop, void *ctx, size_t line_cap);

// Finishes an interrupted rewrite (see above). Call before using `path`.
// Returns true if it moved a finished copy into place.
bool fr_recover(const char *path);

// fopen(path, mode) after fr_recover(path).
FILE *fr_open(const char *path, const char *mode);
