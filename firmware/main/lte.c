#include "lte.h"

#include <stdio.h>
#include <string.h>

#include "devlog.h"
#include "esp_event.h"
#include "esp_netif_ppp.h"
#include "esp_timer.h"
#include "events.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "iot_usbh_cdc.h"
#include "freertos/semphr.h"
#include "iot_usbh_modem.h"
#include "modem_at.h"
#include "settings.h"

// Espressif lists the A7670E (VID 1E0E, PID 9011, modem interface 5) as tested.
static const usb_modem_id_t MODEMS[] = {
    {.match_id = {USB_DEVICE_ID_MATCH_VID_PID, 0x1E0E, 0x9011}, 5, -1, "SIMCOM A7670E"},
    {.match_id = {0}},
};

static volatile bool up;
static volatile bool enabled;
static volatile bool installed;  // usbh_modem_get_netif() is only valid after install
static char ip[16];
static int64_t up_since_us;
static unsigned up_count, lost_count;
static char apn[64];

static void on_ip(void *arg, esp_event_base_t base, int32_t id, void *data) {
  if (id == IP_EVENT_PPP_GOT_IP) {
    ip_event_got_ip_t *e = (ip_event_got_ip_t *)data;
    snprintf(ip, sizeof(ip), IPSTR, IP2STR(&e->ip_info.ip));
    up = true;
    up_since_us = esp_timer_get_time();
    up_count++;
    event_post("4G data connected (%s)", ip);
  } else if (id == IP_EVENT_PPP_LOST_IP) {
    if (up) event_post("4G data disconnected");
    up = false;
    ip[0] = 0;
    lost_count++;
  }
}

// The library does not dial again when the data session ends while the modem
// stays on USB (seen when the operator refreshed the SIM), so watch for that
// for good. A modem restart makes it start over; SMS wait at the operator for
// those seconds. Longer and longer waits, so a SIM without data is left alone.
static void keep_up(int tries, bool alerted) {
  static const int WAIT_S[] = {120, 600, 1800, 7200, 21600};
  const int last = sizeof(WAIT_S) / sizeof(WAIT_S[0]) - 1;
  int64_t since = up ? 0 : esp_timer_get_time();  // down since, or the last try
  for (;;) {
    vTaskDelay(pdMS_TO_TICKS(10000));
    int64_t now = esp_timer_get_time();
    if (up) {
      since = 0;
      if (alerted) event_alert("4G backup is available again");
      alerted = false;
      if (now - up_since_us > 3600LL * 1000000) tries = 0;  // a session that keeps dropping keeps its long waits
      continue;
    }
    if (!since) since = now;
    if (now - since < WAIT_S[tries > last ? last : tries] * 1000000LL) continue;
    if (!modem_registered()) continue;  // no network (modem_at.c handles that), or the modem is busy
    if (tries >= 2 && !alerted) {
      alerted = true;
      event_alert("4G backup not available: 4G data stopped and did not come back. SMS still work; forwarding needs "
                  "Wi-Fi until this is fixed. The board keeps trying.");
    }
    tries++;
    devlog("lte: 4G data down for %lld s although the modem is registered (try %d)", (now - since) / 1000000, tries);
    modem_restart("4G data stopped");
    since = esp_timer_get_time();
  }
}

static void lte_task(void *arg) {
  usbh_cdc_driver_config_t dc = {
      .task_stack_size = 4096,
      .task_priority = configMAX_PRIORITIES - 1,
      .task_coreid = 0,
      .skip_init_usb_host_driver = false,
  };
  esp_err_t e = usbh_cdc_driver_install(&dc);
  if (e != ESP_OK) {
    devlog("lte: USB host driver install failed: %s", esp_err_to_name(e));
    vTaskDelete(NULL);
  }
  usbh_modem_config_t mc = {
      .modem_id_list = MODEMS,
      .at_tx_buffer_size = 512,
      .at_rx_buffer_size = 1024,
  };
  if (apn[0]) {
    mc.pdp.enable = true;
    mc.pdp.cid = 1;
    mc.pdp.type = "IP";
    mc.pdp.apn = apn;
  }
  e = usbh_modem_install(&mc);
  installed = (e == ESP_OK);
  devlog("lte: usb modem driver installed (%s), APN %s", esp_err_to_name(e), apn[0] ? apn : "(modem default)");
  // The USB modem library gives up for good if its first dial-up fails, which
  // happens when the modem is still in a data session from before the ESP32
  // restarted (the modem keeps running). A modem restart makes the library start
  // over, so: once per start, if 4G data is not up after a minute although the
  // modem is registered, restart the modem; then report if it is still down.
  vTaskDelay(pdMS_TO_TICKS(60000));
  bool tried = false, alerted = false;
  if (!up && modem_registered()) {
    tried = true;
    devlog("lte: 4G data not up after 60 s although the modem is registered");
    modem_restart("4G data did not start");
    for (int i = 0; i < 120 && !up; i++) vTaskDelay(pdMS_TO_TICKS(1000));
    devlog("lte: after the modem restart, 4G data is %s", up ? "up" : "still down");
  }
  if (!up) {
    alerted = true;
    event_alert("4G backup not available: 4G data did not start%s. SMS still work; forwarding needs Wi-Fi until "
               "this is fixed.", modem_registered() ? "" : " (modem not registered)");
  }
  keep_up(tried ? 1 : 0, alerted);
}

static void stop_task(void *arg) {
  usbh_modem_ppp_auto_connect(false);
  usbh_modem_ppp_stop();
  xSemaphoreGive((SemaphoreHandle_t)arg);
  vTaskDelete(NULL);
}

void lte_shutdown(void) {
  if (!installed || !up) return;
  devlog("lte: closing the 4G data session before the restart");
  SemaphoreHandle_t done = xSemaphoreCreateBinary();
  if (!done) return;
  if (xTaskCreate(stop_task, "lte_stop", 4096, done, 5, NULL) != pdPASS) return;
  bool ok = xSemaphoreTake(done, pdMS_TO_TICKS(6000)) == pdTRUE;
  devlog("lte: 4G data session %s", ok ? "closed" : "did not close within 6 s");
  // The semaphore is left alone if the task may still use it.
}

void lte_start(void) {
  enabled = cfg_bool("lte_en");
  if (!enabled) {
    devlog("lte: disabled in settings");
    return;
  }
  cfg_get("apn", apn, sizeof(apn));
  esp_event_handler_register(IP_EVENT, IP_EVENT_PPP_GOT_IP, on_ip, NULL);
  esp_event_handler_register(IP_EVENT, IP_EVENT_PPP_LOST_IP, on_ip, NULL);
  xTaskCreatePinnedToCore(lte_task, "lte", 8192, NULL, 5, NULL, 0);  // modem_restart uses a 2 KB line buffer
}

bool lte_up(void) { return up; }

esp_netif_t *lte_netif(void) { return installed ? usbh_modem_get_netif() : NULL; }

void lte_status_json(cJSON *root) {
  cJSON *o = cJSON_AddObjectToObject(root, "lte");
  cJSON_AddBoolToObject(o, "enabled", enabled);
  cJSON_AddBoolToObject(o, "up", up);
  cJSON_AddStringToObject(o, "ip", ip);
  cJSON_AddNumberToObject(o, "up_s", up ? (double)((esp_timer_get_time() - up_since_us) / 1000000) : 0);
  cJSON_AddNumberToObject(o, "connects", up_count);
  cJSON_AddNumberToObject(o, "drops", lost_count);
}
