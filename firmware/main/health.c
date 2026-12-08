#include "health.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#include "build_info.h"
#include "devlog.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "events.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lte.h"
#include "netmgr.h"
#include "nvs.h"
#include "settings.h"

#define MIN_US (60LL * 1000000)
#define PROBE_AFTER_US (20 * MIN_US)  // own check once nothing else has succeeded for this long
#define PROBE_EVERY_US (5 * MIN_US)
#define RESTART_AFTER_US (30 * MIN_US)
#define RESTART_GAP_S (6 * 3600)
#define ROLLBACK_WINDOW_S (24 * 3600)

static volatile int64_t last_ok_us;  // 0 = none since start (counts from start)
static char last_what[24] = "none yet";
static int64_t last_probe_us;
static unsigned probes, probe_fails;

static int32_t nv_get(const char *ns, const char *k) {
  nvs_handle_t h;
  int32_t v = 0;
  if (nvs_open(ns, NVS_READONLY, &h) == ESP_OK) {
    nvs_get_i32(h, k, &v);
    nvs_close(h);
  }
  return v;
}

static void nv_set(const char *ns, const char *k, int32_t v) {
  nvs_handle_t h;
  if (nvs_open(ns, NVS_READWRITE, &h) == ESP_OK) {
    nvs_set_i32(h, k, v);
    nvs_commit(h);
    nvs_close(h);
  }
}

static bool clock_ok(void) { return time(NULL) > 1600000000; }

void health_ok(const char *what) {
  last_ok_us = esp_timer_get_time();
  snprintf(last_what, sizeof(last_what), "%s", what);
}

void health_new_build(void) {
  nv_set("health", "upd_b", FW_BUILD);
  nv_set("health", "upd_t", clock_ok() ? (int32_t)time(NULL) : 0);  // 0: set once the clock is known
}

static bool get_ok(const char *url) {
  esp_http_client_config_t c = {.url = url, .timeout_ms = 15000, .crt_bundle_attach = esp_crt_bundle_attach,
                                .max_redirection_count = 5, .buffer_size = 2048, .buffer_size_tx = 1024};
  esp_http_client_handle_t h = esp_http_client_init(&c);
  if (!h) return false;
  esp_err_t e = esp_http_client_perform(h);
  int status = e == ESP_OK ? esp_http_client_get_status_code(h) : -1;
  esp_http_client_cleanup(h);
  devlog("health: own internet check %.40s: %s", url, status == 200 ? "ok" : e != ESP_OK ? esp_err_to_name(e) : "HTTP error");
  return status == 200;
}

// The release manifest (where updates come from), and if GitHub is down an
// unrelated server, so a GitHub outage is not taken for a broken board. Neither
// name is looked up elsewhere, so a stale DNS cache cannot make it pass.
static bool probe(void) {
  char url[260];
  cfg_get("ota_url", url, sizeof(url));
  return get_ok(url) || get_ok("https://www.cloudflare.com/cdn-cgi/trace");
}

static bool recently_installed(void) {
  if (nv_get("health", "upd_b") != FW_BUILD) return false;
  int32_t t = nv_get("health", "upd_t");
  if (!t || !clock_ok()) return true;  // installed, time unknown: this start is the first day
  return time(NULL) - t < ROLLBACK_WINDOW_S;
}

static void act(int64_t idle_us) {
  int mins = (int)(idle_us / MIN_US);
  const esp_partition_t *prev = esp_ota_get_next_update_partition(NULL);
  if (recently_installed() && esp_ota_check_rollback_is_possible() && prev &&
      esp_ota_set_boot_partition(prev) == ESP_OK) {
    // The previous firmware sees "try" != its own build at start: it reports the
    // failed update and skips this build (the same path as a boot that failed).
    nv_set("ota", "try", FW_BUILD);
    nv_set("ota", "bad", FW_BUILD);
    devlog("health: no internet for %d min since updating to %s; going back to the previous firmware", mins,
           FW_VERSION);
    event_alert("No internet for %d min since updating to %s; going back to the previous firmware", mins, FW_VERSION);
  } else {
    devlog("health: a link is up but nothing reached the internet for %d min; restarting", mins);
    event_alert("Could not reach the internet for %d min although connected; restarting the board", mins);
  }
  if (clock_ok()) nv_set("health", "wd_t", (int32_t)time(NULL));
  vTaskDelay(pdMS_TO_TICKS(3000));  // let the log reach the RTC buffer
  lte_shutdown();
  esp_restart();
}

static void task(void *arg) {
  for (;;) {
    vTaskDelay(pdMS_TO_TICKS(30000));
    int64_t now = esp_timer_get_time();
    if (clock_ok() && nv_get("health", "upd_b") == FW_BUILD && !nv_get("health", "upd_t"))
      nv_set("health", "upd_t", (int32_t)time(NULL));
    // Only while some link is up: with none, a restart cannot help.
    if (!netmgr_online() && !lte_up()) continue;
    int64_t idle = now - last_ok_us;
    if (idle < PROBE_AFTER_US) continue;
    if (now - last_probe_us >= PROBE_EVERY_US) {
      last_probe_us = now;
      probes++;
      if (probe()) {
        health_ok("own check");
        continue;
      }
      probe_fails++;
    }
    if (idle < RESTART_AFTER_US) continue;
    int32_t wd = nv_get("health", "wd_t");
    bool gap_ok = clock_ok() ? (!wd || time(NULL) - wd >= RESTART_GAP_S) : now >= RESTART_GAP_S * 1000000LL;
    if (!gap_ok) continue;
    act(idle);
  }
}

void health_start(void) {
  // Reads settings and NVS (flash): internal-RAM stack; TLS needs the room.
  xTaskCreatePinnedToCore(task, "health", 8192, NULL, 2, NULL, 1);
}

void health_summary(char *out, size_t cap) {
  int64_t idle = (esp_timer_get_time() - last_ok_us) / 1000000;
  snprintf(out, cap, "health: last internet success %lld s ago (%s); own checks %u, failed %u\n", idle, last_what,
           probes, probe_fails);
}
