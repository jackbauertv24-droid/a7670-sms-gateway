#include "uplink.h"

#include <stddef.h>

#define MIN_US (60LL * 1000000)

ul_link_t ul_select(bool sta_has_ip, bool wifi_online, bool lte_up, bool lte_online) {
  if (sta_has_ip && wifi_online) return UL_WIFI;
  if (lte_up && lte_online) return UL_LTE;
  if (sta_has_ip) return UL_WIFI;
  if (lte_up) return UL_LTE;
  return UL_NONE;
}

static bool is_one_of(uint32_t x, const uint32_t other[2]) { return x && (x == other[0] || x == other[1]); }

void ul_dns_wifi_joined(ul_dns_t *d, const uint32_t cur[2], uint32_t gw) {
  if (!cur[0] || is_one_of(cur[0], d->lte)) {
    d->wifi[0] = gw ? gw : UL_WIFI_PUBLIC_DNS;  // home routers answer DNS
    d->wifi[1] = UL_WIFI_PUBLIC_DNS;
  } else {
    d->wifi[0] = cur[0];
    d->wifi[1] = is_one_of(cur[1], d->lte) ? UL_WIFI_PUBLIC_DNS : cur[1];
  }
}

void ul_dns_lte_up(ul_dns_t *d, const uint32_t cur[2]) {
  if (!cur[0] || is_one_of(cur[0], d->wifi)) {
    d->lte[0] = UL_LTE_PUBLIC_DNS;
    d->lte[1] = 0;
  } else {
    d->lte[0] = cur[0];
    d->lte[1] = is_one_of(cur[1], d->wifi) ? 0 : cur[1];
  }
}

const uint32_t *ul_dns_for(const ul_dns_t *d, ul_link_t link) {
  const uint32_t *w = link == UL_WIFI ? d->wifi : link == UL_LTE ? d->lte : NULL;
  return w && w[0] ? w : NULL;
}

int ul_watch_step(ul_watch_t *w, int64_t now, ul_link_t link, bool online) {
  int out = 0;
  if (link != w->link) {
    if (link == UL_LTE) w->on4g_since_us = now;
    if (w->link == UL_LTE && w->on4g_posted) {
      w->on4g_posted = false;
      if (link == UL_WIFI) {
        w->back_min = (int)((now - w->on4g_since_us) / MIN_US);
        out |= UL_ALERT_BACK_WIFI;
      }
    }
    w->link = link;
  }
  if (!online && w->was_online) w->offline_since_us = now;
  if (online && !w->was_online && now - w->offline_since_us >= 2 * MIN_US) {
    w->offline_min = (int)((now - w->offline_since_us) / MIN_US);
    out |= UL_ALERT_WAS_OFFLINE;
  }
  w->was_online = online;
  if (link == UL_LTE && online && !w->on4g_posted && now - w->on4g_since_us >= 10 * MIN_US) {
    w->on4g_posted = true;
    out |= UL_ALERT_ON_4G;
  }
  return out;
}
