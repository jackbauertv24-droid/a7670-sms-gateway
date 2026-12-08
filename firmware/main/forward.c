#include "forward.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "battery.h"
#include "devlog.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "events.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "barkfmt.h"
#include "fwdfmt.h"
#include "health.h"
#include "mbedtls/aes.h"
#include "mbedtls/md.h"
#include "modem_at.h"
#include "netmgr.h"
#include "nvs.h"
#include "settings.h"
#include "smsstore.h"
#include "smtp.h"

#define MAX_ITEM_TRIES 8

typedef struct {
  const char *key, *name, *on_key;
  int (*send)(const fwd_item_t *m, char *err, size_t ecap);
  // Empty string if the required settings are there; otherwise what is missing.
  void (*missing)(char *out, size_t cap);
  bool loaded, was_on;
  uint32_t sms_cur;  // last SMS id handled (delivered, filtered or given up)
  int ev_cur;        // last event id handled
  int fails;         // consecutive failures (back-off)
  int item_tries;    // failures of the current item
  int64_t next_us;
  unsigned sent, failed, skipped;
  time_t last_ok;
  char err[160];
} chan_t;

static SemaphoreHandle_t io;  // one delivery at a time (TLS memory), also for tests
static TaskHandle_t task_h;

// ---------- helpers ----------

static void *ps_malloc(size_t n) {
  void *p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  return p ? p : malloc(n);
}

static void device_name(char *out, size_t cap) {
  cfg_get("fw_name", out, cap);
  if (!out[0]) cfg_get("ap_ssid", out, cap);
}

static void local_time(long long t, char *out, size_t cap) {
  out[0] = 0;
  if (t < 1600000000) return;
  time_t tt = (time_t)t;
  struct tm tm;
  localtime_r(&tt, &tm);
  strftime(out, cap, "%Y-%m-%d %H:%M", &tm);
}

typedef struct {
  const char *k, *v;
} hdr_t;

// Copies the value of "key":"..." from a JSON reply (no unescaping; for messages).
static void json_field(const char *json, const char *key, char *out, size_t cap) {
  out[0] = 0;
  char pat[40];
  snprintf(pat, sizeof(pat), "\"%s\":\"", key);
  const char *p = strstr(json, pat);
  if (!p) return;
  p += strlen(pat);
  size_t n = 0;
  while (p[n] && p[n] != '"' && n < cap - 1) n++;
  memcpy(out, p, n);
  out[n] = 0;
}

// HTTP request with an optional body. Returns the status code, or -1 with the
// reason in err. The reply body (first rcap-1 bytes) goes to resp.
static int http_req(const char *url, bool post, const char *body, const hdr_t *h, int nh, char *resp, size_t rcap,
                    char *err, size_t ecap) {
  esp_http_client_config_t cfg = {
      .url = url,
      .method = post ? HTTP_METHOD_POST : HTTP_METHOD_GET,
      .timeout_ms = 20000,
      .crt_bundle_attach = esp_crt_bundle_attach,
      .buffer_size = 2048,
      .buffer_size_tx = 1024,
      .disable_auto_redirect = true,
  };
  if (resp && rcap) resp[0] = 0;
  esp_http_client_handle_t c = esp_http_client_init(&cfg);
  if (!c) {
    snprintf(err, ecap, "out of memory");
    return -1;
  }
  esp_http_client_set_header(c, "User-Agent", "a7670-sms-gateway");
  for (int i = 0; i < nh; i++) esp_http_client_set_header(c, h[i].k, h[i].v);
  int len = body ? (int)strlen(body) : 0;
  int status = -1;
  esp_err_t e = esp_http_client_open(c, len);
  for (int off = 0; e == ESP_OK && off < len;) {
    int n = esp_http_client_write(c, body + off, len - off);
    if (n <= 0) e = ESP_FAIL;
    else off += n;
  }
  if (e == ESP_OK) {
    esp_http_client_fetch_headers(c);
    status = esp_http_client_get_status_code(c);
    size_t got = 0;
    while (resp && got + 1 < rcap) {
      int n = esp_http_client_read(c, resp + got, (int)(rcap - 1 - got));
      if (n <= 0) break;
      got += (size_t)n;
    }
    if (resp && rcap) resp[got] = 0;
  } else {
    snprintf(err, ecap, "connection failed: %s", esp_err_to_name(e));
  }
  esp_http_client_close(c);
  esp_http_client_cleanup(c);
  return status;
}

// ---------- channels ----------

static int tg_post(const char *json, char *resp, size_t rcap, char *err, size_t ecap) {
  char token[110], url[180];
  cfg_get("tg_token", token, sizeof(token));
  snprintf(url, sizeof(url), "https://api.telegram.org/bot%s/sendMessage", token);
  memset(token, 0, sizeof(token));
  hdr_t h[] = {{"Content-Type", "application/json"}};
  int st = http_req(url, true, json, h, 1, resp, rcap, err, ecap);
  memset(url, 0, sizeof(url));
  return st;
}

static int tg_send(const fwd_item_t *m, char *err, size_t ecap) {
  char chat[40], resp[400];
  cfg_get("tg_chat", chat, sizeof(chat));
  for (int html = 1; html >= 0; html--) {
    char *json = fwd_telegram_json(chat, m, html);
    if (!json) {
      snprintf(err, ecap, "out of memory");
      return -1;
    }
    int st = tg_post(json, resp, sizeof(resp), err, ecap);
    free(json);
    if (st == 200) return 0;
    if (st < 0) return -1;
    char d[150];
    json_field(resp, "description", d, sizeof(d));
    snprintf(err, ecap, "Telegram HTTP %d: %s", st, d[0] ? d : "no description");
    if (!(st == 400 && strstr(d, "parse"))) return -1;  // only a formatting problem is retried as plain text
  }
  return -1;
}

static void tg_missing(char *out, size_t cap) {
  char t[110], c[40];
  cfg_get("tg_token", t, sizeof(t));
  cfg_get("tg_chat", c, sizeof(c));
  snprintf(out, cap, "%s", !t[0] ? "bot token" : !c[0] ? "chat id" : "");
}

static int em_send(const fwd_item_t *m, char *err, size_t ecap) {
  char host[70], user[110], pass[110], from[110], to[210];
  cfg_get("em_host", host, sizeof(host));
  cfg_get("em_user", user, sizeof(user));
  cfg_get("em_pass", pass, sizeof(pass));
  cfg_get("em_from", from, sizeof(from));
  cfg_get("em_to", to, sizeof(to));
  if (!from[0]) snprintf(from, sizeof(from), "%s", user);
  time_t now = time(NULL);
  struct tm tm;
  localtime_r(&now, &tm);
  char date[48], id[40];
  strftime(date, sizeof(date), "%a, %d %b %Y %H:%M:%S %z", &tm);
  snprintf(id, sizeof(id), "%lld.%08lx", (long long)now, (unsigned long)esp_random());
  char *msg = fwd_email(from, to, m, date, id);
  int rc = -1;
  if (!msg) snprintf(err, ecap, "out of memory");
  else rc = smtp_send(host, cfg_int("em_port"), user, pass, from, to, msg, err, ecap);
  free(msg);
  memset(pass, 0, sizeof(pass));
  return rc;
}

static void em_missing(char *out, size_t cap) {
  char h[70], to[210], u[110], f[110];
  cfg_get("em_host", h, sizeof(h));
  cfg_get("em_to", to, sizeof(to));
  cfg_get("em_user", u, sizeof(u));
  cfg_get("em_from", f, sizeof(f));
  snprintf(out, cap, "%s", !h[0] ? "SMTP server" : !to[0] ? "Send to" : (!u[0] && !f[0]) ? "user name or From address" : "");
}

static int wh_send(const fwd_item_t *m, char *err, size_t ecap) {
  char url[260], secret[110], sig[80] = "", resp[200];
  cfg_get("wh_url", url, sizeof(url));
  cfg_get("wh_secret", secret, sizeof(secret));
  char *body = fwd_webhook_json(m);
  if (!body) {
    snprintf(err, ecap, "out of memory");
    return -1;
  }
  hdr_t h[2] = {{"Content-Type", "application/json"}, {"X-Signature", sig}};
  int nh = 1;
  if (secret[0]) {
    unsigned char mac[32];
    if (mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), (const unsigned char *)secret, strlen(secret),
                        (const unsigned char *)body, strlen(body), mac) == 0) {
      int o = snprintf(sig, sizeof(sig), "sha256=");
      for (int i = 0; i < 32; i++) o += snprintf(sig + o, sizeof(sig) - (size_t)o, "%02x", mac[i]);
      nh = 2;
    }
    memset(secret, 0, sizeof(secret));
  }
  int st = http_req(url, true, body, h, nh, resp, sizeof(resp), err, ecap);
  free(body);
  if (st >= 200 && st < 300) return 0;
  if (st > 0) snprintf(err, ecap, "webhook HTTP %d: %.100s", st, resp);
  return -1;
}

static void wh_missing(char *out, size_t cap) {
  char u[260];
  cfg_get("wh_url", u, sizeof(u));
  snprintf(out, cap, "%s", u[0] ? "" : "URL");
}

static int nt_send(const fwd_item_t *m, char *err, size_t ecap) {
  char server[130], topic[70], token[110], url[210], auth[130], resp[200];
  cfg_get("nt_server", server, sizeof(server));
  cfg_get("nt_topic", topic, sizeof(topic));
  cfg_get("nt_token", token, sizeof(token));
  size_t sl = strlen(server);
  while (sl && server[sl - 1] == '/') server[--sl] = 0;
  snprintf(url, sizeof(url), "%s/%s", server, topic);
  char *body = fwd_plain(m);
  char *title = fwd_title(m, true);
  if (!body || !title) {
    free(body);
    free(title);
    snprintf(err, ecap, "out of memory");
    return -1;
  }
  bool sms = !strcmp(m->kind, "sms");
  hdr_t h[4] = {{"Title", title},
                {"Tags", sms ? "envelope" : !strcmp(m->kind, "test") ? "white_check_mark" : "warning"},
                {"Priority", m->code ? "4" : "3"},
                {"Authorization", auth}};
  int nh = 3;
  if (token[0]) {
    snprintf(auth, sizeof(auth), "Bearer %s", token);
    nh = 4;
  }
  int st = http_req(url, true, body, h, nh, resp, sizeof(resp), err, ecap);
  memset(auth, 0, sizeof(auth));
  memset(token, 0, sizeof(token));
  free(body);
  free(title);
  if (st >= 200 && st < 300) return 0;
  if (st > 0) {
    char e[120];
    json_field(resp, "error", e, sizeof(e));
    snprintf(err, ecap, "ntfy HTTP %d: %s", st, e[0] ? e : "no details");
  }
  return -1;
}

static void nt_missing(char *out, size_t cap) {
  char s[130], t[70];
  cfg_get("nt_server", s, sizeof(s));
  cfg_get("nt_topic", t, sizeof(t));
  snprintf(out, cap, "%s", !s[0] ? "server" : !t[0] ? "topic" : "");
}

static void bk_block(void *ctx, unsigned char block[16]) {
  unsigned char out[16];
  mbedtls_aes_crypt_ecb((mbedtls_aes_context *)ctx, MBEDTLS_AES_ENCRYPT, block, out);
  memcpy(block, out, 16);
}

// Key length the chosen encryption needs (0 = off).
static int bk_keylen(void) {
  char e[16];
  cfg_get("bk_enc", e, sizeof(e));
  return !strcmp(e, "aes256-cbc") ? 32 : !strcmp(e, "aes192-cbc") ? 24 : !strcmp(e, "aes128-cbc") ? 16 : 0;
}

static int bk_send(const fwd_item_t *m, char *err, size_t ecap) {
  char server[130], dev[80], key[40], url[230], resp[200];
  cfg_get("bk_server", server, sizeof(server));
  cfg_get("bk_key", dev, sizeof(dev));
  size_t sl = strlen(server);
  while (sl && server[sl - 1] == '/') server[--sl] = 0;
  char *json = bark_json(m);
  char *body = NULL;
  int keylen = bk_keylen();
  hdr_t h[1] = {{"Content-Type", "application/json"}};
  if (json && keylen) {
    cfg_get("bk_ekey", key, sizeof(key));
    if ((int)strlen(key) != keylen) {
      free(json);
      memset(key, 0, sizeof(key));
      snprintf(err, ecap, "the encryption key must be exactly %d characters", keylen);
      return -1;
    }
    // A fresh IV for every message, sent with it (Bark uses it instead of the saved one).
    static const char A[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";
    char iv[16];
    for (int i = 0; i < 16; i++) iv[i] = A[esp_random() % (sizeof(A) - 1)];
    mbedtls_aes_context aes;
    mbedtls_aes_init(&aes);
    char *ct = NULL;
    if (mbedtls_aes_setkey_enc(&aes, (const unsigned char *)key, (unsigned)keylen * 8) == 0)
      ct = bark_encrypt_cbc(json, iv, bk_block, &aes);
    mbedtls_aes_free(&aes);
    memset(key, 0, sizeof(key));
    if (ct) body = bark_form(ct, iv);
    free(ct);
    snprintf(url, sizeof(url), "%s/%s", server, dev);
    h[0] = (hdr_t){"Content-Type", "application/x-www-form-urlencoded"};
  } else if (json) {
    sbuf_t b;  // {"device_key":"...", <notification fields>}
    sb_init(&b);
    sb_add(&b, "{\"device_key\":");
    sb_json_str(&b, dev);
    sb_add(&b, ",");
    sb_add(&b, json + 1);
    body = sb_take(&b);
    snprintf(url, sizeof(url), "%s/push", server);
    h[0] = (hdr_t){"Content-Type", "application/json"};
  }
  free(json);
  if (!body) {
    snprintf(err, ecap, "out of memory");
    return -1;
  }
  int st = http_req(url, true, body, h, 1, resp, sizeof(resp), err, ecap);
  free(body);
  memset(url, 0, sizeof(url));
  if (st == 200) return 0;
  if (st > 0) {
    char e[120];
    json_field(resp, "message", e, sizeof(e));
    snprintf(err, ecap, "Bark HTTP %d: %s", st, e[0] ? e : "no details");
  }
  return -1;
}

static void bk_missing(char *out, size_t cap) {
  char s[130], k[80], e[40];
  cfg_get("bk_server", s, sizeof(s));
  cfg_get("bk_key", k, sizeof(k));
  cfg_get("bk_ekey", e, sizeof(e));
  snprintf(out, cap, "%s", !s[0] ? "server" : !k[0] ? "device key" : (bk_keylen() && !e[0]) ? "encryption key" : "");
}

static chan_t chans[] = {
    {.key = "tg", .name = "Telegram", .on_key = "tg_on", .send = tg_send, .missing = tg_missing},
    {.key = "em", .name = "Email", .on_key = "em_on", .send = em_send, .missing = em_missing},
    {.key = "wh", .name = "Webhook", .on_key = "wh_on", .send = wh_send, .missing = wh_missing},
    {.key = "nt", .name = "ntfy", .on_key = "nt_on", .send = nt_send, .missing = nt_missing},
    {.key = "bk", .name = "Bark", .on_key = "bk_on", .send = bk_send, .missing = bk_missing},
};
#define NCH (sizeof(chans) / sizeof(chans[0]))

// ---------- cursors in flash ----------

static bool cur_load(const char *key, uint32_t *v) {
  nvs_handle_t h;
  if (nvs_open("fwd", NVS_READONLY, &h) != ESP_OK) return false;
  bool ok = nvs_get_u32(h, key, v) == ESP_OK;
  nvs_close(h);
  return ok;
}

static void cur_save(const char *key, uint32_t v) {
  nvs_handle_t h;
  if (nvs_open("fwd", NVS_READWRITE, &h) != ESP_OK) return;
  nvs_set_u32(h, key, v);
  nvs_commit(h);
  nvs_close(h);
}

static int latest_event_id(void) {
  char t[8], d[8];
  long long tt;
  bool al;
  int id = 0, n;
  while ((n = events_next_after(id, t, sizeof(t), d, sizeof(d), &tt, &al)) > 0) id = n;
  return id;
}

static bool chan_on(const chan_t *c) { return cfg_bool("fw_on") && cfg_bool(c->on_key); }

static void sync_on(chan_t *c, bool at_boot) {
  char key[12];
  snprintf(key, sizeof(key), "%s_id", c->key);
  uint32_t last = smsstore_last_id();
  if (at_boot && cur_load(key, &c->sms_cur) && c->sms_cur <= last) {
    c->ev_cur = 0;  // events since this start
  } else {
    // Newly switched on: start from now, do not replay the whole inbox.
    c->sms_cur = last;
    c->ev_cur = latest_event_id();
    cur_save(key, last);
  }
  c->fails = c->item_tries = 0;
  c->next_us = 0;
  c->err[0] = 0;
  c->loaded = c->was_on = true;
}

// ---------- the task ----------

typedef struct {
  fwd_item_t it;
  sms_rec_t rec;
  bool has_rec;
  char code[16], when[24], device[40], text[1300], detail[1100];  // the daily message carries the summary
} work_t;

static void work_free(work_t *w) {
  if (w->has_rec) free(w->rec.text);
  w->has_rec = false;
}

static bool sms_wanted(const sms_rec_t *r) {
  char allow[210], block[210];
  cfg_get("fw_allow", allow, sizeof(allow));
  cfg_get("fw_block", block, sizeof(block));
  if (cfg_bool("fw_only_otp") && !r->otp) return false;
  if (allow[0] && !fwd_list_match(allow, r->from)) return false;
  if (block[0] && fwd_list_match(block, r->from)) return false;
  return true;
}

// Moves past the current SMS (delivered, filtered out, deleted or given up).
static void advance(chan_t *c) {
  c->sms_cur++;
  char key[12];
  snprintf(key, sizeof(key), "%s_id", c->key);
  cur_save(key, c->sms_cur);
  c->item_tries = 0;
}

// One delivery attempt for a channel; returns true if there may be more work.
static bool step(chan_t *c, work_t *w) {
  bool on = chan_on(c);
  if (!on) {
    c->was_on = false;
    return false;
  }
  if (!c->was_on) sync_on(c, !c->loaded);
  int64_t now = esp_timer_get_time();
  if (now < c->next_us) return false;
  char miss[40];
  c->missing(miss, sizeof(miss));
  if (miss[0]) {
    snprintf(c->err, sizeof(c->err), "not set up: %s missing", miss);
    return false;
  }
  memset(w, 0, sizeof(*w));
  device_name(w->device, sizeof(w->device));
  w->it.device = w->device;
  w->it.from = w->it.sent = w->it.when = "";
  bool sms = false;
  int ev_id = 0;
  uint32_t last = smsstore_last_id();
  if (c->sms_cur < last) {
    sms = true;
    sms_get_t got = smsstore_get(c->sms_cur + 1, &w->rec);
    if (got == SMS_GET_MISSING) {  // deleted from the board before it was forwarded
      advance(c);
      return true;
    }
    if (got == SMS_GET_ERROR) {  // not deleted, only unreadable right now (memory, flash): retry soon
      if (++c->item_tries < MAX_ITEM_TRIES) {
        devlog("forward: could not read SMS #%lu for %s (try %d); retrying in 10 s", (unsigned long)(c->sms_cur + 1),
               c->name, c->item_tries);
        c->next_us = now + 10LL * 1000000;
        return false;
      }
      uint32_t id = c->sms_cur + 1;
      advance(c);  // a damaged record must not hold back the messages after it
      event_alert("Gave up forwarding SMS #%lu to %s: it could not be read from the board's flash", (unsigned long)id,
                  c->name);
      return true;
    }
    w->has_rec = true;
    if (!sms_wanted(&w->rec)) {
      c->skipped++;
      work_free(w);
      advance(c);
      return true;
    }
    w->it.kind = "sms";
    w->it.id = w->rec.id;
    w->it.from = w->rec.from;
    w->it.text = w->rec.text;
    w->it.sent = w->rec.sent;
    w->it.parts = w->rec.parts;
    w->it.unix_time = w->rec.rx;
    if (sms_match_code(w->rec.from, w->rec.text, w->code, sizeof(w->code))) w->it.code = w->code;
  } else {
    long long t = 0;
    bool alert = false;
    ev_id = events_next_after(c->ev_cur, w->text, sizeof(w->text), w->detail, sizeof(w->detail), &t, &alert);
    if (!ev_id) return false;
    char mode[12];
    cfg_get("fw_routine", mode, sizeof(mode));
    // Routine events go out one by one only in "each" mode; otherwise in the daily summary.
    if (!cfg_bool("fw_alerts") || (!alert && strcmp(mode, "each"))) {
      c->ev_cur = ev_id;
      return true;
    }
    strncat(w->text, w->detail, sizeof(w->text) - strlen(w->text) - 1);
    w->it.kind = "event";
    w->it.text = w->text;
    w->it.unix_time = t;
  }
  local_time(w->it.unix_time, w->when, sizeof(w->when));
  w->it.when = w->when;

  char err[160] = "";
  xSemaphoreTake(io, portMAX_DELAY);
  int rc = c->send(&w->it, err, sizeof(err));
  xSemaphoreGive(io);
  if (rc == 0) {
    c->sent++;
    health_ok(c->name);
    c->fails = 0;
    c->last_ok = time(NULL);
    c->err[0] = 0;
    if (sms) devlog("forward: SMS #%lu sent to %s", (unsigned long)w->it.id, c->name);
    if (sms) advance(c);
    else {
      c->ev_cur = ev_id;
      c->item_tries = 0;
    }
    work_free(w);
    return true;
  }
  c->failed++;
  c->fails++;
  c->item_tries++;
  snprintf(c->err, sizeof(c->err), "%s", err[0] ? err : "failed");
  devlog("forward: %s failed (%s, try %d): %s", c->name, sms ? "SMS" : "event", c->item_tries, c->err);
  if (c->item_tries >= MAX_ITEM_TRIES) {
    char what[40];
    if (sms) snprintf(what, sizeof(what), "SMS #%lu", (unsigned long)w->it.id);
    else snprintf(what, sizeof(what), "a board event");
    if (sms) advance(c);
    else {
      c->ev_cur = ev_id;
      c->item_tries = 0;
    }
    c->fails = 0;
    work_free(w);
    // Not forwarded on this channel; the SMS stays on the board.
    event_alert("Gave up forwarding %s to %s after %d tries: %.90s", what, c->name, MAX_ITEM_TRIES, c->err);
    return true;
  }
  c->next_us = now + (int64_t)fwd_backoff_s(c->fails) * 1000000;
  work_free(w);
  return false;
}

static int last_daily = -1;

static void daily_check(void) {
  int hour = cfg_int("fw_daily");
  time_t now = time(NULL);
  if (hour < 0 || now < 1600000000) return;
  struct tm tm;
  localtime_r(&now, &tm);
  int day = (tm.tm_year + 1900) * 1000 + tm.tm_yday;
  if (last_daily < 0) {
    uint32_t v = 0;
    last_daily = cur_load("daily", &v) ? (int)v : 0;
  }
  if (tm.tm_hour != hour || day == last_daily) return;
  last_daily = day;
  cur_save("daily", (uint32_t)day);
  char modem[120], bat[100], fw[120] = "";
  modem_brief(modem, sizeof(modem));
  battery_summary(bat, sizeof(bat));
  bat[strcspn(bat, "\n")] = 0;
  for (size_t i = 0; i < NCH; i++) {
    if (!chan_on(&chans[i])) continue;
    size_t l = strlen(fw);
    snprintf(fw + l, sizeof(fw) - l, "%s%s %s", l ? ", " : "", chans[i].name, chans[i].err[0] ? "FAILING" : "ok");
  }
  int64_t up = esp_timer_get_time() / 1000000;
  // The routine-event summary is always taken, so each one covers a day.
  char *dig = ps_malloc(900), *sum = ps_malloc(960);
  if (dig && sum) {
    events_digest(dig, 900);
    char mode[12];
    cfg_get("fw_routine", mode, sizeof(mode));
    if (dig[0] && !strcmp(mode, "summary")) snprintf(sum, 960, "\nSince the last daily check:%s", dig);
    else sum[0] = 0;
  }
  event_alert_detail(dig && sum ? sum : "", "Daily check: up %lld h %lld min; %s; %s; %d SMS on the board; forwarding: %s", up / 3600, up % 3600 / 60,
             modem, bat, smsstore_count(), fw[0] ? fw : "off");
  free(dig);
  free(sum);
}

static void task(void *arg) {
  work_t *w = ps_malloc(sizeof(work_t));
  if (!w) {
    devlog("forward: out of memory, forwarding off");
    vTaskDelete(NULL);
  }
  vTaskDelay(pdMS_TO_TICKS(3000));
  for (;;) {
    daily_check();
    bool more = false;
    if (netmgr_online())
      for (size_t i = 0; i < NCH; i++) more |= step(&chans[i], w);
    else
      for (size_t i = 0; i < NCH; i++)
        if (!chan_on(&chans[i])) chans[i].was_on = false;
    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(more ? 100 : 2000));
  }
}

void forward_start(void) {
  io = xSemaphoreCreateMutex();
  // Reads SMS from flash (SPIFFS) and the settings: the stack must be in internal RAM.
  xTaskCreatePinnedToCore(task, "forward", 12288, NULL, 3, &task_h, 1);
}

void forward_kick(void) {
  if (task_h) xTaskNotifyGive(task_h);
}

// ---------- status and admin page ----------

static unsigned pending(const chan_t *c) {
  uint32_t last = smsstore_last_id();
  return c->loaded && c->was_on && last > c->sms_cur ? last - c->sms_cur : 0;
}

void forward_status_json(cJSON *root) {
  cJSON *o = cJSON_AddObjectToObject(root, "forward");
  cJSON_AddBoolToObject(o, "on", cfg_bool("fw_on"));
  cJSON *arr = cJSON_AddArrayToObject(o, "channels");
  int64_t now = esp_timer_get_time();
  for (size_t i = 0; i < NCH; i++) {
    chan_t *c = &chans[i];
    cJSON *x = cJSON_CreateObject();
    cJSON_AddStringToObject(x, "key", c->key);
    cJSON_AddStringToObject(x, "name", c->name);
    cJSON_AddBoolToObject(x, "on", chan_on(c));
    cJSON_AddStringToObject(x, "error", c->err);
    cJSON_AddNumberToObject(x, "sent", c->sent);
    cJSON_AddNumberToObject(x, "failed", c->failed);
    cJSON_AddNumberToObject(x, "skipped", c->skipped);
    cJSON_AddNumberToObject(x, "pending", pending(c));
    cJSON_AddNumberToObject(x, "last_ok", (double)c->last_ok);
    cJSON_AddNumberToObject(x, "retry_in_s", c->next_us > now ? (double)((c->next_us - now) / 1000000) : 0);
    cJSON_AddItemToArray(arr, x);
  }
}

void forward_summary(char *out, size_t cap) {
  size_t o = (size_t)snprintf(out, cap, "forward: %s", cfg_bool("fw_on") ? "on" : "off");
  for (size_t i = 0; i < NCH && o < cap; i++) {
    chan_t *c = &chans[i];
    if (!chan_on(c)) continue;
    o += (size_t)snprintf(out + o, cap - o, "; %s sent %u failed %u skipped %u pending %u%s%s", c->name, c->sent,
                          c->failed, c->skipped, pending(c), c->err[0] ? ", error: " : "", c->err);
  }
  if (o < cap) snprintf(out + o, cap - o, "\n");
}

static chan_t *find(const char *key) {
  for (size_t i = 0; i < NCH; i++)
    if (!strcmp(chans[i].key, key)) return &chans[i];
  return NULL;
}

bool forward_test(const char *ch, char *msg, size_t cap) {
  chan_t *c = find(ch ? ch : "");
  if (!c) {
    snprintf(msg, cap, "unknown channel");
    return false;
  }
  char miss[40];
  c->missing(miss, sizeof(miss));
  if (miss[0]) {
    snprintf(msg, cap, "%s: fill in %s and save first.", c->name, miss);
    return false;
  }
  if (!netmgr_online()) {
    snprintf(msg, cap, "The board has no internet right now.");
    return false;
  }
  char device[40], when[24], text[160];
  device_name(device, sizeof(device));
  local_time((long long)time(NULL), when, sizeof(when));
  snprintf(text, sizeof(text), "Test message. If you can read this, forwarding to %s works.", c->name);
  fwd_item_t it = {.kind = "test", .from = "", .text = text, .when = when, .unix_time = (long long)time(NULL),
                   .sent = "", .device = device};
  char err[160] = "";
  if (xSemaphoreTake(io, pdMS_TO_TICKS(60000)) != pdTRUE) {
    snprintf(msg, cap, "Busy forwarding; try again in a minute.");
    return false;
  }
  int rc = c->send(&it, err, sizeof(err));
  xSemaphoreGive(io);
  devlog("forward: test to %s %s%s%s", c->name, rc == 0 ? "delivered" : "failed", rc == 0 ? "" : ": ", rc == 0 ? "" : err);
  if (rc == 0) snprintf(msg, cap, "%s: test message delivered.", c->name);
  else snprintf(msg, cap, "%s: %s", c->name, err[0] ? err : "failed");
  return rc == 0;
}

cJSON *forward_tg_chats(char *err, size_t ecap) {
  char token[110], url[200];
  cfg_get("tg_token", token, sizeof(token));
  if (!token[0]) {
    snprintf(err, ecap, "Enter the bot token and save first.");
    return NULL;
  }
  snprintf(url, sizeof(url), "https://api.telegram.org/bot%s/getUpdates?limit=50", token);
  memset(token, 0, sizeof(token));
  size_t cap = 48 * 1024;
  char *resp = ps_malloc(cap);
  if (!resp) {
    snprintf(err, ecap, "out of memory");
    return NULL;
  }
  xSemaphoreTake(io, portMAX_DELAY);
  int st = http_req(url, false, NULL, NULL, 0, resp, cap, err, ecap);
  xSemaphoreGive(io);
  memset(url, 0, sizeof(url));
  cJSON *arr = NULL;
  if (st == 200) {
    cJSON *j = cJSON_Parse(resp);
    arr = cJSON_CreateArray();
    cJSON *u;
    cJSON_ArrayForEach(u, cJSON_GetObjectItem(j, "result")) {
      static const char *const kinds[] = {"message", "channel_post", "my_chat_member", "edited_message"};
      for (size_t k = 0; k < 4; k++) {
        cJSON *chat = cJSON_GetObjectItem(cJSON_GetObjectItem(u, kinds[k]), "chat");
        cJSON *id = cJSON_GetObjectItem(chat, "id");
        if (!cJSON_IsNumber(id)) continue;
        char ids[24];
        snprintf(ids, sizeof(ids), "%.0f", cJSON_GetNumberValue(id));
        bool dup = false;
        cJSON *x;
        cJSON_ArrayForEach(x, arr) dup |= !strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(x, "id")), ids);
        if (dup) continue;
        const char *title = cJSON_GetStringValue(cJSON_GetObjectItem(chat, "title"));
        const char *first = cJSON_GetStringValue(cJSON_GetObjectItem(chat, "first_name"));
        const char *user = cJSON_GetStringValue(cJSON_GetObjectItem(chat, "username"));
        char name[100];
        snprintf(name, sizeof(name), "%s%s%s%s", title ? title : first ? first : "", user ? " (@" : "", user ? user : "",
                 user ? ")" : "");
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "id", ids);
        cJSON_AddStringToObject(o, "name", name);
        const char *type = cJSON_GetStringValue(cJSON_GetObjectItem(chat, "type"));
        cJSON_AddStringToObject(o, "type", type ? type : "");
        cJSON_AddItemToArray(arr, o);
      }
    }
    cJSON_Delete(j);
  } else if (st > 0) {
    char d[150];
    json_field(resp, "description", d, sizeof(d));
    snprintf(err, ecap, "Telegram HTTP %d: %s", st, d[0] ? d : "check the bot token");
  }
  free(resp);
  return arr;
}
