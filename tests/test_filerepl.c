// Host tests for core/filerepl.c (crash-safe delete of SMS lines).
// Build: gcc -DFR_TEST_SHIM -I tests -I firmware/core tests/test_filerepl.c firmware/core/filerepl.c
//
// For every step of a delete (each write, flush, fsync, close, unlink, rename) it
// cuts the power there (child process _exit()s), "reboots" (fr_recover), and checks
// the file holds either all the original lines or exactly the lines meant to stay:
// never fewer, never a mix. It also makes each step fail instead and checks that the
// original is untouched. Finally it runs the old v0.3.7 sequence (unchecked writes,
// unlink + unchecked rename, no recovery) to show the test catches its data loss.
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "filerepl.h"
#include "fr_shim.h"

int fr_step, fr_crash_at = -1, fr_fail_at = -1;

static bool tick(void) {  // true: this call should fail
  fr_step++;
  if (fr_step == fr_crash_at) _exit(77);
  return fr_step == fr_fail_at;
}
int shim_fputs(const char *s, FILE *f) { return tick() ? (errno = ENOSPC, EOF) : fputs(s, f); }
int shim_fflush(FILE *f) { return tick() ? (errno = EIO, EOF) : fflush(f); }
int shim_fsync(int fd) { return tick() ? (errno = EIO, -1) : fsync(fd); }
int shim_fclose(FILE *f) {
  bool bad = tick();
  int r = fclose(f);
  return bad ? EOF : r;
}
int shim_unlink(const char *p) { return tick() ? (errno = EIO, -1) : unlink(p); }
int shim_rename(const char *a, const char *b) {
  if (tick()) return errno = EIO, -1;
  struct stat sb;
  if (stat(b, &sb) == 0) return errno = EEXIST, -1;  // SPIFFS
  return rename(a, b);
}

static char dir[64], path[96], tmp[110];
static const char *ORIG = "{\"id\":1,\"text\":\"a\"}\n{\"id\":2,\"text\":\"b\"}\n{\"id\":3,\"text\":\"c\"}\n"
                          "{\"id\":4,\"text\":\"d\"}\n";
static const char *KEPT = "{\"id\":1,\"text\":\"a\"}\n{\"id\":3,\"text\":\"c\"}\n";

static int fails;
#define CHECK(c, ...)                 \
  do {                                \
    if (!(c)) {                       \
      fails++;                        \
      printf("  FAIL: " __VA_ARGS__); \
      printf("\n");                   \
    }                                 \
  } while (0)

static void put(const char *p, const char *s) {
  FILE *f = fopen(p, "w");
  fputs(s, f);
  fclose(f);
}
static char *get(const char *p) {  // NULL if missing
  FILE *f = fopen(p, "r");
  if (!f) return NULL;
  static char buf[4096];
  size_t n = fread(buf, 1, sizeof(buf) - 1, f);
  buf[n] = 0;
  fclose(f);
  return buf;
}
static bool drop_2_4(const char *line, void *ctx) {
  (void)ctx;
  return strstr(line, "\"id\":2,") || strstr(line, "\"id\":4,");
}

// The v0.3.7 code, for the mutation check.
static int old_rewrite(void) {
  FILE *in = fopen(path, "r"), *out = fopen(tmp, "w");
  char line[256];
  int removed = 0;
  while (fgets(line, sizeof(line), in))
    if (drop_2_4(line, NULL)) removed++;
    else shim_fputs(line, out);
  fclose(in);
  bool ok = shim_fflush(out) == 0 && shim_fsync(fileno(out)) == 0;
  shim_fclose(out);
  if (ok && removed) {
    shim_unlink(path);
    shim_rename(tmp, path);
  } else {
    shim_unlink(tmp);
  }
  return removed;
}

// Runs one delete in a child; returns true if the child was cut off.
static bool run_child(int crash_at, int fail_at, bool old) {
  put(path, ORIG);
  unlink(tmp);
  pid_t pid = fork();
  if (pid == 0) {
    fr_step = 0;
    fr_crash_at = crash_at;
    fr_fail_at = fail_at;
    int r = old ? old_rewrite() : fr_filter(path, drop_2_4, NULL, 256);
    _exit(r < 0 ? 10 : r);
  }
  int st;
  waitpid(pid, &st, 0);
  return WIFEXITED(st) && WEXITSTATUS(st) == 77;
}

static int count_steps(void) {
  put(path, ORIG);
  fr_step = 0;
  fr_crash_at = fr_fail_at = -1;
  int r = fr_filter(path, drop_2_4, NULL, 256);
  CHECK(r == 2, "normal delete removes 2, got %d", r);
  const char *g = get(path);
  CHECK(g && !strcmp(g, KEPT), "normal delete leaves ids 1 and 3");
  CHECK(!get(tmp), "no copy left behind");
  return fr_step;
}

static int power_cuts(bool old) {
  int bad = 0, steps = count_steps();
  for (int k = 1; k <= steps; k++) {
    bool cut = run_child(k, -1, old);
    if (!cut) continue;
    if (!old) fr_recover(path);  // the next start-up
    const char *g = get(path);
    bool good = g && (!strcmp(g, ORIG) || !strcmp(g, KEPT));
    if (!good) {
      bad++;
      if (!old) CHECK(false, "power cut at step %d of %d: file %s", k, steps, g ? "has a mix" : "is gone");
      else printf("  (old code) power cut at step %d of %d: file %s\n", k, steps, g ? "has a mix" : "is GONE");
    }
    if (!old) CHECK(!get(tmp), "power cut at step %d: copy cleaned up at start-up", k);
  }
  return bad;
}

static void failures(void) {
  int steps = count_steps();
  for (int k = 1; k <= steps; k++) {
    run_child(-1, k, false);
    fr_recover(path);
    const char *g = get(path);
    bool good = g && (!strcmp(g, ORIG) || !strcmp(g, KEPT));
    CHECK(good, "step %d of %d failing: file %s", k, steps, g ? "has a mix" : "is gone");
  }
}

int main(void) {
  strcpy(dir, "/tmp/frtestXXXXXX");
  if (!mkdtemp(dir)) return 2;
  snprintf(path, sizeof(path), "%s/sms.jsonl", dir);
  snprintf(tmp, sizeof(tmp), "%s.tmp", path);

  printf("power cut at every step of a delete\n");
  power_cuts(false);
  printf("every step failing in turn (flash full, I/O error)\n");
  failures();

  printf("reader after a cut between removing the original and renaming the copy\n");
  put(tmp, KEPT);
  unlink(path);
  FILE *f = fr_open(path, "r");
  CHECK(f != NULL, "fr_open finds the finished copy");
  if (f) fclose(f);
  const char *g = get(path);
  CHECK(g && !strcmp(g, KEPT), "and puts it in place");

  printf("leftover unfinished copy next to a whole original\n");
  put(path, ORIG);
  put(tmp, "{\"id\":1,\"te");
  fr_recover(path);
  g = get(path);
  CHECK(g && !strcmp(g, ORIG), "original kept");
  CHECK(!get(tmp), "unfinished copy removed");

  printf("nothing to delete leaves the file alone\n");
  put(path, KEPT);
  CHECK(fr_filter(path, drop_2_4, NULL, 256) == 0, "returns 0");
  g = get(path);
  CHECK(g && !strcmp(g, KEPT), "file unchanged");

  printf("a line longer than the buffer is kept whole, not dropped in pieces\n");
  char longl[700];
  memset(longl, 'x', sizeof(longl));
  memcpy(longl, "{\"id\":2,\"text\":\"", 16);
  strcpy(longl + 600, "\"}\n");
  char both[1000];
  snprintf(both, sizeof(both), "%s{\"id\":4,\"text\":\"d\"}\n", longl);
  put(path, both);
  CHECK(fr_filter(path, drop_2_4, NULL, 256) == 1, "only the short line removed");
  g = get(path);
  CHECK(g && !strcmp(g, longl), "long line intact");

  printf("mutation check: the v0.3.7 delete must lose data in this test\n");
  int old_bad = power_cuts(true);
  CHECK(old_bad > 0, "the old code should have failed the power-cut test");

  char cmd[96];
  snprintf(cmd, sizeof(cmd), "rm -rf %s", dir);
  if (system(cmd)) {}
  printf(fails ? "%d failure(s)\n" : "filerepl: all passed\n", fails);
  return fails ? 1 : 0;
}
