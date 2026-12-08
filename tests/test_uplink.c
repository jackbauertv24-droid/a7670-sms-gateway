// Host tests for core/uplink.c: link choice, DNS servers per link, outage alerts.
//
// The DNS part simulates lwIP's single global DNS list and tries every sequence
// of up to 6 link events (Wi-Fi joins with a DHCP client that does or does not
// replace servers already set, 4G up, links lost, routing rounds). After every
// routing round, the servers in use must belong to the link in use. The same
// search run with v0.3.4's logic must find the failure that cut the board off.
#include <stdio.h>
#include <string.h>

#include "uplink.h"

static int failures;
#define CHECK(label, cond)        \
  do {                            \
    if (!(cond)) {                \
      printf("FAIL %s\n", label); \
      failures++;                 \
    }                             \
  } while (0)

static const uint32_t ROUTER = UL_IP(192, 168, 0, 1);
static const uint32_t C1 = UL_IP(172, 20, 161, 2), C2 = UL_IP(172, 20, 164, 2);  // 3's DNS, 4G only

enum { WJ_REPLACE, WJ_KEEP, PPP_UP, PPP_UP_NODNS, WIFI_LOST, LTE_LOST, ROUND, NEV };
static const char *const EVN[] = {"wifi-join(dhcp replaces)", "wifi-join(dhcp keeps)", "4g-up", "4g-up(no dns)",
                                  "wifi-lost", "4g-lost", "round"};

typedef struct {
  uint32_t global[2];
  bool wifi, lte;
  ul_dns_t d;
} sim_t;

static bool legacy;  // v0.3.4: the global list was recorded as is

static void joined_wifi(sim_t *s) {
  if (legacy) memcpy(s->d.wifi, s->global, sizeof(s->d.wifi));
  else ul_dns_wifi_joined(&s->d, s->global, ROUTER);
}

static void lte_up(sim_t *s) {
  if (legacy) memcpy(s->d.lte, s->global, sizeof(s->d.lte));
  else ul_dns_lte_up(&s->d, s->global);
}

// Applies one event; returns false if a routing round leaves the wrong servers.
static bool apply(sim_t *s, int ev) {
  switch (ev) {
    case WJ_REPLACE:
      s->global[0] = ROUTER, s->global[1] = 0;
      s->wifi = true;
      joined_wifi(s);
      return true;
    case WJ_KEEP:
      if (!s->global[0]) s->global[0] = ROUTER, s->global[1] = 0;
      s->wifi = true;
      joined_wifi(s);
      return true;
    case PPP_UP:
      s->global[0] = C1, s->global[1] = C2;
      s->lte = true;
      lte_up(s);
      return true;
    case PPP_UP_NODNS:
      s->lte = true;
      lte_up(s);
      return true;
    case WIFI_LOST:
      s->wifi = false;
      return true;
    case LTE_LOST:
      s->lte = false;
      return true;
    default: {
      ul_link_t l = ul_select(s->wifi, true, s->lte, true);
      const uint32_t *w = ul_dns_for(&s->d, l);
      if (w && w[0] != s->global[0]) {
        s->global[0] = w[0];
        if (w[1]) s->global[1] = w[1];
      }
      uint32_t g = s->global[0];
      if (l == UL_WIFI) return g && g != C1 && g != C2;  // 3's servers do not answer over Wi-Fi
      if (l == UL_LTE) return g && g != ROUTER;          // nor the home router over 4G
      return true;
    }
  }
}

// Every sequence of `len` events; returns how many fail, prints the first.
static int search(int len, bool print_first) {
  int seq[8], bad = 0;
  long total = 1;
  for (int i = 0; i < len; i++) total *= NEV;
  for (long n = 0; n < total; n++) {
    long x = n;
    for (int i = 0; i < len; i++) seq[i] = (int)(x % NEV), x /= NEV;
    sim_t s = {0};
    for (int i = 0; i < len; i++)
      if (!apply(&s, seq[i])) {
        if (!bad && print_first) {
          printf("  wrong DNS after:");
          for (int k = 0; k <= i; k++) printf(" %s", EVN[seq[k]]);
          printf("\n");
        }
        bad++;
        break;
      }
  }
  return bad;
}

#define MIN (60LL * 1000000)

int main(void) {
  // Link choice.
  CHECK("select wifi", ul_select(true, true, true, true) == UL_WIFI);
  CHECK("select 4g when wifi has no internet", ul_select(true, false, true, true) == UL_LTE);
  CHECK("select wifi when neither has internet", ul_select(true, false, true, false) == UL_WIFI);
  CHECK("select 4g only", ul_select(false, false, true, false) == UL_LTE);
  CHECK("select none", ul_select(false, false, false, false) == UL_NONE);

  // DNS: the two orders seen on the board.
  ul_dns_t d = {0};
  uint32_t g[2] = {C1, C2};
  ul_dns_lte_up(&d, g);  // 4G first, DHCP then keeps 3's servers (the v0.3.4 boot)
  ul_dns_wifi_joined(&d, g, ROUTER);
  CHECK("4g first: wifi uses the router", d.wifi[0] == ROUTER && d.wifi[1] == UL_WIFI_PUBLIC_DNS);
  CHECK("4g first: 4g keeps 3's", d.lte[0] == C1 && d.lte[1] == C2);
  ul_dns_t e = {0};
  uint32_t r[2] = {ROUTER, 0};
  ul_dns_wifi_joined(&e, r, ROUTER);
  ul_dns_lte_up(&e, g);
  CHECK("wifi first", e.wifi[0] == ROUTER && e.lte[0] == C1);
  CHECK("none: no change", ul_dns_for(&e, UL_NONE) == NULL);

  // Every ordering, current logic: no failure. v0.3.4 logic: must fail.
  for (int len = 1; len <= 6; len++) {
    int bad = search(len, true);
    if (bad) printf("  %d of the %d-event sequences fail\n", bad, len);
    CHECK("dns: every event order keeps the right servers", bad == 0);
  }
  legacy = true;
  int old_bad = search(4, false);
  legacy = false;
  CHECK("dns: the search finds the v0.3.4 fault", old_bad > 0);

  // Outage alerts.
  ul_watch_t w = {0};
  int got = 0;
  for (int64_t t = 0; t < 60 * MIN; t += 2000000) {  // 4G for 45 s every 5 min (the flapping)
    bool on4g = (t % (5 * MIN)) >= 4 * MIN + 15000000;
    got |= ul_watch_step(&w, t, on4g ? UL_LTE : UL_WIFI, true);
  }
  CHECK("flapping: no alerts", got == 0);

  ul_watch_t w2 = {0};
  int alerts = 0, on4g_at = -1;
  for (int64_t t = 0; t <= 30 * MIN; t += 2000000) {
    ul_link_t l = t < 5 * MIN ? UL_WIFI : t < 17 * MIN ? UL_LTE : UL_WIFI;
    int a = ul_watch_step(&w2, t, l, true);
    if (a & UL_ALERT_ON_4G) alerts++, on4g_at = (int)(t / MIN);
    if (a & UL_ALERT_BACK_WIFI) CHECK("back on wifi after 12 min", w2.back_min == 12);
    if (a & UL_ALERT_BACK_WIFI) alerts++;
  }
  CHECK("4g for 12 min: one alert at 15 min, one when back", alerts == 2 && on4g_at == 15);

  ul_watch_t w3 = {0};
  got = 0;
  for (int64_t t = 0; t <= 30 * MIN; t += 2000000) {  // 4G 12 min, then 4G lost, then Wi-Fi
    ul_link_t l = t < 12 * MIN ? UL_LTE : t < 13 * MIN ? UL_NONE : UL_WIFI;
    got |= ul_watch_step(&w3, t, l, l != UL_NONE);
  }
  CHECK("4g then lost: no 'back on wifi'", !(got & UL_ALERT_BACK_WIFI));

  ul_watch_t w4 = {0};
  got = 0;
  for (int64_t t = 0; t <= 20 * MIN; t += 2000000)  // 4G up but no internet
    got |= ul_watch_step(&w4, t, UL_LTE, false);
  CHECK("4g without internet: no 'on 4g' alert", !(got & UL_ALERT_ON_4G));

  ul_watch_t w5 = {0};
  got = ul_watch_step(&w5, 6000000, UL_WIFI, true);  // normal start
  for (int64_t t = 8000000; t <= 20 * MIN; t += 2000000) {
    bool on = !(t >= 5 * MIN && t < 6 * MIN);  // 1 min without internet
    got |= ul_watch_step(&w5, t, UL_WIFI, on);
  }
  CHECK("start and a 1 min outage: no alert", got == 0);
  int a = 0;
  for (int64_t t = 21 * MIN; t <= 30 * MIN; t += 2000000) {
    bool on = !(t >= 22 * MIN && t < 25 * MIN);  // 3 min without internet
    a |= ul_watch_step(&w5, t, UL_WIFI, on);
  }
  CHECK("3 min outage: alert when back", (a & UL_ALERT_WAS_OFFLINE) && w5.offline_min == 3);

  if (failures) {
    printf("%d failure(s)\n", failures);
    return 1;
  }
  printf("uplink: all passed\n");
  return 0;
}
