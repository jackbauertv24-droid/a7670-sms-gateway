#include "filerepl.h"

#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

// Host tests replace the file calls to count steps, fail them or cut the power.
#ifdef FR_TEST_SHIM
#include "fr_shim.h"
#else
#define FR_FPUTS fputs
#define FR_FFLUSH fflush
#define FR_FSYNC fsync
#define FR_FCLOSE fclose
#define FR_UNLINK unlink
#define FR_RENAME rename
#endif

static void tmp_name(const char *path, char *out, size_t cap) { snprintf(out, cap, "%s.tmp", path); }

static bool exists(const char *p) {
  struct stat sb;
  return stat(p, &sb) == 0;
}

bool fr_recover(const char *path) {
  char tmp[96];
  tmp_name(path, tmp, sizeof(tmp));
  if (!exists(tmp)) return false;
  if (exists(path)) {  // the original is whole: the copy was unfinished or not yet swapped in
    FR_UNLINK(tmp);
    return false;
  }
  return FR_RENAME(tmp, path) == 0;
}

FILE *fr_open(const char *path, const char *mode) {
  fr_recover(path);
  return fopen(path, mode);
}

int fr_filter(const char *path, fr_drop_fn drop, void *ctx, size_t line_cap) {
  fr_recover(path);
  FILE *in = fopen(path, "r");
  if (!in) return 0;
  char tmp[96];
  tmp_name(path, tmp, sizeof(tmp));
  char *line = malloc(line_cap);
  FILE *out = line ? fopen(tmp, "w") : NULL;
  if (!out) {
    free(line);
    fclose(in);
    return -1;
  }
  int dropped = 0;
  bool ok = true, whole = true;  // `whole`: the current line started at a line start
  while (ok && fgets(line, (int)line_cap, in)) {
    bool ends = strchr(line, '\n') != NULL;
    if (whole && ends && drop(line, ctx)) dropped++;
    else ok = FR_FPUTS(line, out) >= 0;
    whole = ends;
  }
  ok = ok && !ferror(in) && !ferror(out);
  fclose(in);
  free(line);
  ok = ok && FR_FFLUSH(out) == 0 && FR_FSYNC(fileno(out)) == 0;
  ok = (FR_FCLOSE(out) == 0) && ok;
  if (!ok || !dropped) {
    FR_UNLINK(tmp);
    return ok ? 0 : -1;
  }
  // The copy is complete and on flash. SPIFFS cannot rename over a file, so the
  // original goes first; a power cut here is repaired by fr_recover().
  if (FR_UNLINK(path) != 0) {
    FR_UNLINK(tmp);
    return -1;
  }
  for (int i = 0; i < 3; i++)
    if (FR_RENAME(tmp, path) == 0) return dropped;
  return dropped;  // the copy stays as <path>.tmp; fr_open()/fr_recover() finish it
}
