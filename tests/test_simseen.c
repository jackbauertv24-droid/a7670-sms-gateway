// Host tests for core/simseen.c: SIM messages that stay on the SIM are saved once.
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "simseen.h"

static int fails;
#define CHECK(c, what)                         \
  do {                                         \
    bool ok_ = (c);                            \
    printf("%s %s\n", ok_ ? "ok  " : "FAIL", what); \
    if (!ok_) fails++;                         \
  } while (0)

// A SIM listing and the board's poll, as in modem_at.c: save unless already saved;
// with `remove` off nothing leaves the SIM. Returns how many were saved.
typedef struct {
  const char *from, *ts, *text;
} msg_t;
static int poll(simseen_t *s, const msg_t *sim, int n, bool use_seen) {
  int saved = 0;
  for (int i = 0; i < n; i++) {
    uint32_t fp = simseen_fp(sim[i].from, sim[i].ts, sim[i].text, -1, 0);
    if (use_seen && simseen_has(s, fp)) continue;
    saved++;
    simseen_add(s, fp);
  }
  return saved;
}

int main(void) {
  static simseen_t s;
  const msg_t sim[] = {
      {"+85291234567", "2026-12-08 10:00:01 +08:00", "Your code is 123456"},
      {"HSBC", "2026-12-08 10:00:01 +08:00", "Your code is 123456"},  // same text, other sender
      {"+85291234567", "2026-12-08 10:00:02 +08:00", "Your code is 123456"},  // same text, a second later
      {"+85291234567", "2026-12-08 10:05:00 +08:00", "hello"},
  };

  CHECK(poll(&s, sim, 4, true) == 4, "first check saves all 4 (they differ in sender or time)");
  int again = 0;
  for (int k = 0; k < 10; k++) again += poll(&s, sim, 4, true);
  CHECK(again == 0, "10 more checks with the messages still on the SIM save nothing");

  static simseen_t old;
  int old_saved = 0;
  for (int k = 0; k < 11; k++) old_saved += poll(&old, sim, 4, false);
  printf("     (v0.3.7 behaviour for comparison: %d saves of 4 messages in 11 checks)\n", old_saved);
  CHECK(old_saved == 44, "mutation check: without the fingerprints the same test saves duplicates");

  // Field boundaries matter.
  CHECK(simseen_fp("ab", "c", "x", -1, 0) != simseen_fp("a", "bc", "x", -1, 0), "fields do not run together");
  CHECK(simseen_fp("a", "t", "x", 7, 1) != simseen_fp("a", "t", "x", 7, 2), "multipart parts differ by number");
  CHECK(simseen_fp("a", "t", "x", 7, 1) != simseen_fp("a", "t", "x", 8, 1), "multipart parts differ by reference");
  CHECK(simseen_fp("", "", "", -1, 0) != 0, "never 0 (empty slot)");

  // Ring: keeps the newest SIMSEEN_N.
  static simseen_t r;
  for (uint32_t i = 1; i <= SIMSEEN_N + 10; i++) simseen_add(&r, i);
  CHECK(r.used == SIMSEEN_N, "ring holds SIMSEEN_N");
  CHECK(!simseen_has(&r, 5) && simseen_has(&r, 11) && simseen_has(&r, SIMSEEN_N + 10), "oldest dropped, newest kept");
  simseen_add(&r, SIMSEEN_N + 10);
  CHECK(r.next == 10, "adding a known one changes nothing");

  // Blob from flash.
  simseen_t b = r;
  simseen_check(&b, sizeof(b));
  CHECK(b.used == SIMSEEN_N && simseen_has(&b, 11), "valid blob kept");
  simseen_check(&b, sizeof(b) - 4);
  CHECK(b.used == 0 && b.next == 0, "wrong size (other firmware) reset");
  b.used = 3;
  b.next = 9;
  simseen_check(&b, sizeof(b));
  CHECK(b.used == 0, "inconsistent blob reset");

  printf(fails ? "%d failure(s)\n" : "simseen: all passed\n", fails);
  return fails ? 1 : 0;
}
