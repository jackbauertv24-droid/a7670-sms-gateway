// Uplink decisions, pure C so they can be tested on a PC: which link carries
// traffic, which DNS servers go with it, and which outages are worth an alert.
//
// IPv4 addresses are uint32_t as lwIP stores them (network byte order in memory;
// UL_IP builds them on a little-endian CPU such as the ESP32-S3).
#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define UL_IP(a, b, c, d) ((uint32_t)(a) | (uint32_t)(b) << 8 | (uint32_t)(c) << 16 | (uint32_t)(d) << 24)
#define UL_WIFI_PUBLIC_DNS UL_IP(1, 1, 1, 1)
#define UL_LTE_PUBLIC_DNS UL_IP(8, 8, 8, 8)

typedef enum { UL_NONE, UL_WIFI, UL_LTE } ul_link_t;

// Wi-Fi with internet, else 4G with internet, else whichever link is up.
ul_link_t ul_select(bool sta_has_ip, bool wifi_online, bool lte_up, bool lte_online);

// lwIP has one global DNS list, and whichever link connects last overwrites it,
// but the DHCP client does not always replace servers already set. So each
// link's servers are recorded when it gets its address (from the global list
// at that moment) and corrected if they are missing or the other link's.
typedef struct {
  uint32_t wifi[2], lte[2];  // main, backup; 0 = unknown
} ul_dns_t;

// Wi-Fi got its address; `cur` = the global list now, `gw` = the Wi-Fi router.
void ul_dns_wifi_joined(ul_dns_t *d, const uint32_t cur[2], uint32_t gw);
// 4G got its address; `cur` = the global list now.
void ul_dns_lte_up(ul_dns_t *d, const uint32_t cur[2]);
// The servers for the link in use, or NULL to leave the global list alone.
const uint32_t *ul_dns_for(const ul_dns_t *d, ul_link_t link);

// Alerts only for trouble that lasts. Zero-initialise; call every round.
enum {
  UL_ALERT_ON_4G = 1,       // on the 4G backup (with internet) for 10 min
  UL_ALERT_BACK_WIFI = 2,   // back on Wi-Fi after that alert; minutes in back_min
  UL_ALERT_WAS_OFFLINE = 4  // internet back after 2+ min without; minutes in offline_min
};
typedef struct {
  ul_link_t link;
  bool was_online, on4g_posted;
  int64_t offline_since_us, on4g_since_us;  // offline since start = 0
  int back_min, offline_min;
} ul_watch_t;
int ul_watch_step(ul_watch_t *w, int64_t now_us, ul_link_t link, bool online);

#ifdef __cplusplus
}
#endif
