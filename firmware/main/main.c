// a7670-sms-gateway: stores every SMS the SIM receives and (from milestone 3)
// forwards it on many channels; signed updates from the public repository.
// Waveshare ESP32-S3-A7670E-4G, ESP-IDF.
#include <stdio.h>
#include <string.h>

#include "battery.h"
#include "build_info.h"
#include "devlog.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_ota_ops.h"
#include "esp_spiffs.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "events.h"
#include "health.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "led.h"
#include "lte.h"
#include "modem_at.h"
#include "netmgr.h"
#include "nvs_flash.h"
#include "lastlog.h"
#include "forward.h"
#include "logupload.h"
#include "ota.h"
#include "report.h"
#include "settings.h"
#include "smsstore.h"
#include "web.h"

// Failed memory requests: recorded without allocating (this runs inside the
// failing allocation), shown in reports.
static volatile uint32_t fail_count, fail_size, fail_caps;
static const char *volatile fail_task;
static void on_alloc_failed(size_t size, uint32_t caps, const char *fn) {
  fail_count++;
  fail_size = size;
  fail_caps = caps;
  fail_task = pcTaskGetName(NULL);
}
void alloc_failures(char *out, size_t cap) {
  snprintf(out, cap, "failed memory requests: %lu", (unsigned long)fail_count);
  if (fail_count)
    snprintf(out + strlen(out), cap - strlen(out), ", last: %lu bytes, caps 0x%lx, task %s", (unsigned long)fail_size,
             (unsigned long)fail_caps, fail_task ? fail_task : "?");
}

#define TRIAL_MIN_S (10 * 60)  // a new build must run this long, and
#define TRIAL_MAX_S (45 * 60)  // have read the release manifest within this time

// Decides whether to keep a new build. Until it is confirmed, any restart
// (crash, watchdog, power loss) makes the bootloader go back to the previous
// one. Nobody may be near the board, so a build that cannot fetch updates, for
// whatever reason, must not stay. Returns true once there is nothing to decide.
static bool confirm_build(void) {
  const esp_partition_t *run = esp_ota_get_running_partition();
  esp_ota_img_states_t st;
  bool pending = run && esp_ota_get_state_partition(run, &st) == ESP_OK && st == ESP_OTA_IMG_PENDING_VERIFY;
  int64_t up_s = esp_timer_get_time() / 1000000;
  // Not a new build (e.g. the one gone back to, or a manual upload): running for
  // a minute is enough; a second trial could bounce between the two slots.
  if (pending && ota_on_trial()) {
    if (!ota_check_worked()) {
      if (up_s >= TRIAL_MAX_S && esp_ota_check_rollback_is_possible()) {
        event_alert("%s could not check for updates for %d min; going back to the previous firmware", FW_VERSION,
                    (int)(up_s / 60));
        vTaskDelay(pdMS_TO_TICKS(3000));  // let the log reach the RTC buffer
        lte_shutdown();
        esp_ota_mark_app_invalid_rollback_and_reboot();  // returns only if it failed
        devlog("ota: going back failed; keeping this firmware");
      } else {
        // On 4G the next regular check may be an hour away.
        static int64_t asked_s;
        if (up_s - asked_s >= 300) {
          asked_s = up_s;
          ota_request(false);
        }
        return false;
      }
    } else if (up_s < TRIAL_MIN_S) {
      return false;
    }
  }
  if (pending) {
    esp_err_t e = esp_ota_mark_app_valid_cancel_rollback();
    if (e != ESP_OK) {
      devlog("ota: confirming failed: %s", esp_err_to_name(e));
      return false;
    }
    devlog("ota: this firmware is confirmed after %lld s", up_s);
  }
  if (ota_on_trial()) ota_confirmed();
  return true;
}

void app_main(void) {
  heap_caps_register_failed_alloc_callback(on_alloc_failed);
  devlog_init();
  devlog("=== a7670-sms-gateway %s build %d commit %s built %s ===", FW_VERSION, FW_BUILD, FW_COMMIT, FW_BUILT);

  esp_err_t e = nvs_flash_init();
  if (e == ESP_ERR_NVS_NO_FREE_PAGES || e == ESP_ERR_NVS_NEW_VERSION_FOUND) {
    nvs_flash_erase();
    nvs_flash_init();
  }
  ESP_ERROR_CHECK(esp_netif_init());
  ESP_ERROR_CHECK(esp_event_loop_create_default());
  esp_vfs_spiffs_conf_t fs = {.base_path = "/data", .partition_label = "storage", .max_files = 6,
                              .format_if_mount_failed = true};
  e = esp_vfs_spiffs_register(&fs);
  devlog("storage: %s", esp_err_to_name(e));

  cfg_init();
  uint8_t mac[6];
  esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
  char ssid[33];
  snprintf(ssid, sizeof(ssid), "SMSGateway-%02X%02X", mac[4], mac[5]);
  cfg_set_runtime_default("ap_ssid", ssid);

  events_init();
  lastlog_start();
  smsstore_init();
  battery_init();
  led_start();
  netmgr_start();
  web_start();
  modem_uart_start();
  lte_start();
  ota_start();
  logupload_start();
  forward_start();
  health_start();
  // A crash, watchdog or brownout restart is worth an alert; planned ones are routine.
  esp_reset_reason_t rr = esp_reset_reason();
  bool bad = rr == ESP_RST_PANIC || rr == ESP_RST_INT_WDT || rr == ESP_RST_TASK_WDT || rr == ESP_RST_WDT ||
             rr == ESP_RST_BROWNOUT;
  (bad ? event_alert : event_post)("Started %s (build %d) after %s%s", FW_VERSION, FW_BUILD, report_reset_reason(),
                                   cfg_bool("setup_done") ? "" : ", first-run setup pending");

  vTaskDelay(pdMS_TO_TICKS(60000));
  bool decided = false;
  // Memory guard: internal RAM running out silently broke Wi-Fi, 4G and the
  // camera in the predecessor project, so say so as soon as it gets tight.
  bool warned = false, modem_warned = false;
  bool battery_low = false;
  unsigned ticks = 0;
  for (;;) {
    if (!decided) decided = confirm_build();
    int64_t busy = modem_busy_ms();
    if (busy > 60000 && !modem_warned) {
      modem_warned = true;
      devlog("WARNING: one modem command has been running for %lld ms", busy);
      logupload_request();  // get the evidence out while it is happening
    }
    if (busy == 0) modem_warned = false;
    if (++ticks % 10 == 1) {  // every 5 minutes: battery trend in the log
      char b[120];
      battery_summary(b, sizeof(b));
      b[strcspn(b, "\n")] = 0;
      devlog("%s", b);
    }
    // Low battery: once below 3.45 V, again only after it has been above 3.7 V.
    float v = battery_volts();
    if (v > 0 && v < 3.45f && !battery_low) {
      battery_low = true;
      event_alert("Battery low (%.2f V): connect the charger or the board will switch off", v);
    } else if (v > 3.7f) {
      battery_low = false;
    }
    size_t low = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL);
    if (!warned && low < 20 * 1024) {
      warned = true;
      event_alert("Warning: internal RAM went down to %u KB free; please send a report", (unsigned)(low / 1024));
    }
    vTaskDelay(pdMS_TO_TICKS(30000));
  }
}
