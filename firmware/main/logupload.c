#include "logupload.h"

#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include "build_info.h"
#include "devlog.h"
#include "health.h"
#include "esp_core_dump.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_mac.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mbedtls/base64.h"
#include "netmgr.h"
#include "esp_system.h"
#include "report.h"
#include "settings.h"

#define MAX_TEXT (200 * 1024)  // a full report is about 100 KB

static volatile bool want_full = true;  // the first upload after start is a full report
static volatile bool asked;             // "upload now" or a settings change: do not wait
static uint64_t log_pos;                // device log position already uploaded
static int64_t last_try_us, last_ok_us;
static time_t last_ok_t;
static unsigned uploads, failures;
static char state[16] = "idle", result[160] = "not uploaded yet", last_path[96];
static char board_id[12], boot_tag[12];
static char token_expiry[40];  // as GitHub reports it with every answer; empty: none
static bool needs_settings;  // token or repository refused: wait for a settings change or the full interval

static void set_result(const char *st, const char *fmt, ...) {
  snprintf(state, sizeof(state), "%s", st);
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(result, sizeof(result), fmt, ap);
  va_end(ap);
}

static void *ps_malloc(size_t n) {
  void *p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  return p ? p : malloc(n);
}

// logs/<board>/<date>/<time>-b<build>-<kind>.txt; boards without a clock use
// a per-start random tag so files never collide.
static void make_path(char *out, size_t cap, bool full) {
  time_t now = time(NULL);
  if (now > 1600000000) {
    struct tm tm;
    localtime_r(&now, &tm);
    char d[12], t[8];
    strftime(d, sizeof(d), "%Y-%m-%d", &tm);
    strftime(t, sizeof(t), "%H%M%S", &tm);
    snprintf(out, cap, "logs/%s/%s/%s-b%d-%s.txt", board_id, d, t, FW_BUILD, full ? "full" : "log");
  } else {
    snprintf(out, cap, "logs/%s/no-clock/%s-%lld-b%d-%s.txt", board_id, boot_tag, esp_timer_get_time() / 1000000,
             FW_BUILD, full ? "full" : "log");
  }
}

static esp_err_t on_http(esp_http_client_event_t *e) {
  if (e->event_id == HTTP_EVENT_ON_HEADER && e->header_key && e->header_value &&
      !strcasecmp(e->header_key, "github-authentication-token-expiration"))
    snprintf(token_expiry, sizeof(token_expiry), "%s", e->header_value);
  return ESP_OK;
}

// PUT /repos/<repo>/contents/<path>; returns the HTTP status (201 = created).
static int put_file(const char *repo, const char *token, const char *path, const char *text, char *err, size_t ecap) {
  size_t tl = strlen(text);
  size_t b64cap = 4 * ((tl + 2) / 3) + 1;
  unsigned char *b64 = ps_malloc(b64cap);
  size_t b64len = 0;
  if (!b64 || mbedtls_base64_encode(b64, b64cap, &b64len, (const unsigned char *)text, tl) != 0) {
    free(b64);
    snprintf(err, ecap, "out of memory");
    return -1;
  }
  size_t bodycap = b64len + 256;
  char *body = ps_malloc(bodycap);
  if (!body) {
    free(b64);
    snprintf(err, ecap, "out of memory");
    return -1;
  }
  int bl = snprintf(body, bodycap, "{\"message\":\"log b%d\",\"content\":\"%s\"}", FW_BUILD, (char *)b64);
  free(b64);

  char url[256], auth[240];
  snprintf(url, sizeof(url), "https://api.github.com/repos/%s/contents/%s", repo, path);
  snprintf(auth, sizeof(auth), "Bearer %s", token);
  esp_http_client_config_t cfg = {
      .url = url,
      .method = HTTP_METHOD_PUT,
      .event_handler = on_http,
      .timeout_ms = 30000,
      .crt_bundle_attach = esp_crt_bundle_attach,
      .buffer_size = 2048,
      .buffer_size_tx = 2048,
  };
  esp_http_client_handle_t c = esp_http_client_init(&cfg);
  if (!c) {
    free(body);
    snprintf(err, ecap, "http client failed");
    return -1;
  }
  esp_http_client_set_header(c, "Authorization", auth);
  esp_http_client_set_header(c, "Accept", "application/vnd.github+json");
  esp_http_client_set_header(c, "User-Agent", "a7670-sms-gateway");
  esp_http_client_set_header(c, "Content-Type", "application/json");
  int status = -1;
  esp_err_t e = esp_http_client_open(c, bl);
  for (int off = 0; e == ESP_OK && off < bl;) {
    int n = esp_http_client_write(c, body + off, bl - off > 8192 ? 8192 : bl - off);
    if (n <= 0) e = ESP_FAIL;
    else off += n;
  }
  free(body);
  if (e == ESP_OK) {
    esp_http_client_fetch_headers(c);
    status = esp_http_client_get_status_code(c);
    char resp[200];
    int n = esp_http_client_read(c, resp, sizeof(resp) - 1);
    resp[n > 0 ? n : 0] = 0;
    if (status != 201) {
      // GitHub's error text ("Bad credentials", "Not Found", ...); never the token.
      char *m = strstr(resp, "\"message\":\"");
      if (m) {
        m += 11;
        char *q = strchr(m, '"');
        if (q) *q = 0;
        snprintf(err, ecap, "GitHub HTTP %d: %.100s", status, m);
      } else {
        snprintf(err, ecap, "GitHub HTTP %d", status);
      }
    }
  } else {
    snprintf(err, ecap, "connection failed: %s", esp_err_to_name(e));
  }
  esp_http_client_close(c);
  esp_http_client_cleanup(c);
  return status;
}

static void upload(void) {
  char repo[110], token[220];
  cfg_get("lg_repo", repo, sizeof(repo));
  cfg_get("lg_token", token, sizeof(token));
  if (!repo[0] || !token[0]) {
    set_result("off", "set the log repository and token under Settings > Logs");
    return;
  }
  bool full = want_full;
  uint64_t pos = log_pos;
  char *text;
  if (full) {
    text = report_build();
    // The full report already holds the whole log ring.
    size_t dl;
    char *skip = devlog_dump_since(&pos, &dl, NULL);
    free(skip);
  } else {
    bool lost = false;
    size_t nl = 0;
    char *newlog = devlog_dump_since(&pos, &nl, &lost);
    if (newlog && nl == 0) {
      free(newlog);
      set_result("idle", "nothing new to upload");
      return;
    }
    text = report_build_brief(newlog ? newlog : "", lost);
    free(newlog);
  }
  if (!text) {
    set_result("error", "out of memory building the report");
    failures++;
    return;
  }
  if (strlen(text) > MAX_TEXT) text[MAX_TEXT] = 0;
  char path[96], err[160] = "";
  make_path(path, sizeof(path), full);
  set_result("uploading", "%s", path);
  int st = put_file(repo, token, path, text, err, sizeof(err));
  free(text);
  memset(token, 0, sizeof(token));
  if (st == 201) {
    log_pos = pos;
    if (full) {
      want_full = false;
      esp_core_dump_image_erase();  // its crash is now on record; do not report it again
    }
    uploads++;
    last_ok_us = esp_timer_get_time();
    last_ok_t = time(NULL);
    snprintf(last_path, sizeof(last_path), "%s", path);
    set_result("idle", "uploaded %s", path);
    health_ok("log upload");
    devlog("logupload: uploaded %s (%s)", path, full ? "full report" : "new log lines");
  } else {
    failures++;
    set_result("error", "%s", err);
    devlog("logupload: %s", err);
  }
}

static int interval_s(void) {
  int m = netmgr_uplink_is_lte() ? cfg_int("lg_4g_min") : cfg_int("lg_wifi_min");
  return m * 60;
}

static void task(void *arg) {
  // Let the network and the clock settle; a full report without a clock is
  // still better than none after two minutes.
  for (int i = 0; i < 120 && !(netmgr_online() && time(NULL) > 1600000000); i++) vTaskDelay(pdMS_TO_TICKS(1000));
  // After a crash, give the update check a head start: if the uploader is what
  // crashes, a fixed firmware must still be able to arrive.
  esp_reset_reason_t rr = esp_reset_reason();
  if (rr == ESP_RST_PANIC || rr == ESP_RST_INT_WDT || rr == ESP_RST_TASK_WDT || rr == ESP_RST_WDT) {
    devlog("logupload: last start ended in a crash; first upload in 3 minutes, after the update check");
    vTaskDelay(pdMS_TO_TICKS(180000));
  }
  for (;;) {
    int64_t now = esp_timer_get_time();
    bool due = asked || last_try_us == 0 || now - last_try_us > (int64_t)interval_s() * 1000000;
    // After a failure, try again sooner (but not more than every 2 minutes),
    // unless GitHub refused the token or repository.
    bool retry = !strcmp(state, "error") && now - last_try_us > 120 * 1000000LL;
    if ((due || (retry && !needs_settings)) && netmgr_online()) {
      asked = false;
      last_try_us = now;
      upload();
      needs_settings = !strcmp(state, "error") &&
                       (strstr(result, "HTTP 401") || strstr(result, "HTTP 403") || strstr(result, "HTTP 404"));
    }
    vTaskDelay(pdMS_TO_TICKS(5000));
  }
}

void logupload_start(void) {
  uint8_t mac[6];
  esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
  snprintf(board_id, sizeof(board_id), "board-%02X%02X", mac[4], mac[5]);
  snprintf(boot_tag, sizeof(boot_tag), "%08lx", (unsigned long)esp_random());
  // Building a report reads flash (storage use, SMS counters, crash record), so
  // this stack must be in internal RAM: a PSRAM stack crashes on flash access.
  xTaskCreatePinnedToCore(task, "logup", 10240, NULL, 2, NULL, 1);
}

void logupload_soon(void) { asked = true; }

void logupload_request(void) {
  needs_settings = false;
  want_full = true;
  asked = true;
}

void logupload_status_json(cJSON *root) {
  cJSON *o = cJSON_AddObjectToObject(root, "logs");
  char repo[110];
  cfg_get("lg_repo", repo, sizeof(repo));
  cJSON_AddBoolToObject(o, "configured", repo[0] != 0);
  cJSON_AddStringToObject(o, "state", state);
  cJSON_AddStringToObject(o, "result", result);
  cJSON_AddNumberToObject(o, "uploads", uploads);
  cJSON_AddNumberToObject(o, "failures", failures);
  cJSON_AddNumberToObject(o, "last_ok", (double)last_ok_t);
  cJSON_AddNumberToObject(o, "last_ok_ago_s", last_ok_us ? (double)((esp_timer_get_time() - last_ok_us) / 1000000) : -1);
}

void logupload_summary(char *out, size_t cap) {
  snprintf(out, cap, "logs: state %s, %s; %u uploads, %u failures; last %s; token expires %s\n", state, result, uploads, failures,
           last_path[0] ? last_path : "-", token_expiry[0] ? token_expiry : "(not reported)");
}
