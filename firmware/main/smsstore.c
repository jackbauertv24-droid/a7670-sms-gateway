#include "smsstore.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "devlog.h"
#include "events.h"
#include "filerepl.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include "forward.h"
#include "logupload.h"
#include "settings.h"
#include "textutil.h"

#define FILE_CUR "/data/sms.jsonl"
#define FILE_OLD "/data/sms.old.jsonl"
#define FILE_OLD2 "/data/sms.old2.jsonl"
#define ROTATE_BYTES (512 * 1024)
#define SENT_FILE "/data/sms_sent.jsonl"
#define SENT_OLD "/data/sms_sent.old.jsonl"

// Inbox files, oldest first: up to three generations of 512 KB (thousands of
// messages). Only when all are full is the oldest generation removed.
static const char *const INBOX[] = {FILE_OLD2, FILE_OLD, FILE_CUR};
#define N_INBOX 3

static int count_lines(const char *path) {
  int n = 0;
  FILE *f = fr_open(path, "r");
  if (!f) return 0;
  char line[256];
  while (fgets(line, sizeof(line), f))
    if (strchr(line, '\n')) n++;
  fclose(f);
  return n;
}

// Finishes any rewrite a power cut interrupted (see filerepl.h), before any file
// is appended to or rotated.
static void recover_all(void) {
  static const char *const all[] = {FILE_OLD2, FILE_OLD, FILE_CUR, SENT_OLD, SENT_FILE};
  for (int i = 0; i < 5; i++)
    if (fr_recover(all[i])) devlog("sms store: finished an interrupted delete in %s", all[i]);
}

static SemaphoreHandle_t mtx;
static uint32_t last_id;
static int count;

// Recent arrivals in RAM for the login-code waiter.
typedef struct {
  int64_t at_us;
  char from[48];
  char text[400];
} recent_t;
static recent_t recent[12];
static int recent_next;

void smsstore_init(void) {
  mtx = xSemaphoreCreateMutex();
  nvs_handle_t h;
  if (nvs_open("sms", NVS_READONLY, &h) == ESP_OK) {
    nvs_get_u32(h, "last_id", &last_id);
    nvs_close(h);
  }
  recover_all();
  for (int i = 0; i < N_INBOX; i++) count += count_lines(INBOX[i]);
  devlog("sms store: last id %lu, %d on the board", (unsigned long)last_id, count);
}

bool sms_match_code(const char *from, const char *text, char *code, size_t cap) {
  char snd[48], kw[48];
  cfg_get("otp_sender", snd, sizeof(snd));
  cfg_get("otp_kw", kw, sizeof(kw));
  if (snd[0] && !str_contains_ci(from, snd)) return false;
  if (kw[0] && !str_contains_ci(text, kw)) return false;
  return otp_extract(text, cfg_int("otp_min"), cfg_int("otp_max"), code, cap) == 1;
}

uint32_t smsstore_add(const char *from, const char *sent, const char *text, int parts) {
  char code[16];
  bool otp = sms_match_code(from, text, code, sizeof(code));
  xSemaphoreTake(mtx, portMAX_DELAY);
  struct stat sb;
  int dropped = 0;
  if (stat(FILE_CUR, &sb) == 0 && sb.st_size > ROTATE_BYTES) {
    recover_all();
    dropped = count_lines(FILE_OLD2);
    unlink(FILE_OLD2);
    rename(FILE_OLD, FILE_OLD2);
    rename(FILE_CUR, FILE_OLD);
    count -= dropped;
    if (count < 0) count = 0;
  }
  uint32_t id = last_id + 1;
  cJSON *o = cJSON_CreateObject();
  cJSON_AddNumberToObject(o, "id", id);
  cJSON_AddNumberToObject(o, "rx", (double)time(NULL));
  cJSON_AddStringToObject(o, "from", from);
  cJSON_AddStringToObject(o, "sent", sent);
  cJSON_AddStringToObject(o, "text", text);
  cJSON_AddNumberToObject(o, "parts", parts);
  cJSON_AddBoolToObject(o, "otp", otp);
  char *line = cJSON_PrintUnformatted(o);
  cJSON_Delete(o);
  bool ok = false;
  FILE *f = fr_open(FILE_CUR, "a");
  if (f && line) {
    ok = fputs(line, f) >= 0 && fputc('\n', f) != EOF;
    ok = ok && fflush(f) == 0 && fsync(fileno(f)) == 0;
  }
  if (f) ok = (fclose(f) == 0) && ok;
  free(line);
  if (ok) {
    nvs_handle_t h;
    if (nvs_open("sms", NVS_READWRITE, &h) == ESP_OK) {
      ok = nvs_set_u32(h, "last_id", id) == ESP_OK && nvs_commit(h) == ESP_OK;
      nvs_close(h);
    } else {
      ok = false;
    }
  }
  if (ok) {
    last_id = id;
    count++;
    recent_t *r = &recent[recent_next++ % 12];
    r->at_us = esp_timer_get_time();
    snprintf(r->from, sizeof(r->from), "%s", from);
    snprintf(r->text, sizeof(r->text), "%s", text);
  }
  xSemaphoreGive(mtx);
  if (dropped) event_post("SMS store full: removed the oldest %d messages from the board", dropped);
  if (ok) devlog("sms store: saved #%lu (%d part(s)%s)", (unsigned long)id, parts, otp ? ", login code" : "");
  if (ok) {
    forward_kick();
    logupload_soon();  // the log says that an SMS arrived; never its text
  }
  else devlog("sms store: WRITE FAILED, message stays on the SIM");
  return ok ? id : 0;
}

uint32_t smsstore_last_id(void) { return last_id; }
int smsstore_count(void) { return count; }

static bool parse_line(const char *line, sms_rec_t *rec) {
  cJSON *o = cJSON_Parse(line);
  if (!o) return false;
  memset(rec, 0, sizeof(*rec));
  rec->id = (uint32_t)cJSON_GetNumberValue(cJSON_GetObjectItem(o, "id"));
  rec->rx = (int64_t)cJSON_GetNumberValue(cJSON_GetObjectItem(o, "rx"));
  const char *s;
  if ((s = cJSON_GetStringValue(cJSON_GetObjectItem(o, "from")))) snprintf(rec->from, sizeof(rec->from), "%s", s);
  if ((s = cJSON_GetStringValue(cJSON_GetObjectItem(o, "sent")))) snprintf(rec->sent, sizeof(rec->sent), "%s", s);
  s = cJSON_GetStringValue(cJSON_GetObjectItem(o, "text"));
  rec->text = strdup(s ? s : "");
  if (!rec->text) {
    cJSON_Delete(o);
    return false;
  }
  rec->parts = (int)cJSON_GetNumberValue(cJSON_GetObjectItem(o, "parts"));
  rec->otp = cJSON_IsTrue(cJSON_GetObjectItem(o, "otp"));
  cJSON_Delete(o);
  return true;
}

// Reads every line of the inbox files and calls cb; stops if cb returns false.
// Files go oldest first, or newest first (lines within a file stay in order).
// Returns false if a file could not be read in full (out of memory, flash error);
// a file that does not exist is fine.
static bool scan_dir(bool (*cb)(const char *line, void *ctx), void *ctx, bool newest_first) {
  size_t cap = 24 * 1024;
  char *line = malloc(cap);
  if (!line) return false;
  bool ok = true;
  for (int k = 0; k < N_INBOX; k++) {
    errno = 0;
    FILE *f = fr_open(INBOX[newest_first ? N_INBOX - 1 - k : k], "r");
    if (!f) {
      if (errno != ENOENT) ok = false;
      continue;
    }
    bool go = true;
    while (go && fgets(line, cap, f)) go = cb(line, ctx);
    if (go && ferror(f)) ok = false;
    fclose(f);
    if (!go) break;
  }
  free(line);
  return ok;
}

static void scan(bool (*cb)(const char *line, void *ctx), void *ctx) { scan_dir(cb, ctx, false); }

typedef struct {
  uint32_t id;
  sms_rec_t *rec;
  bool found, unreadable;
} find_ctx_t;

static bool find_cb(const char *line, void *vctx) {
  find_ctx_t *c = vctx;
  const char *p = strstr(line, "\"id\":");
  if (!p || (uint32_t)strtoul(p + 5, NULL, 10) != c->id) return true;
  c->found = parse_line(line, c->rec);
  if (!c->found) c->unreadable = true;  // a cut-off line, or out of memory while parsing
  return !c->found;
}

sms_get_t smsstore_get(uint32_t id, sms_rec_t *rec) {
  find_ctx_t c = {id, rec, false, false};
  xSemaphoreTake(mtx, portMAX_DELAY);
  bool ok = scan_dir(find_cb, &c, true);  // recent messages are asked for most
  xSemaphoreGive(mtx);
  if (c.found) return SMS_GET_OK;
  return ok && !c.unreadable ? SMS_GET_MISSING : SMS_GET_ERROR;
}

typedef struct {
  cJSON *arr;
  int limit;
} list_ctx_t;

static bool list_cb(const char *line, void *vctx) {
  list_ctx_t *c = vctx;
  cJSON *o = cJSON_Parse(line);
  if (!o) return true;
  cJSON_InsertItemInArray(c->arr, 0, o);  // newest first
  while (cJSON_GetArraySize(c->arr) > c->limit) cJSON_DeleteItemFromArray(c->arr, c->limit);
  return true;
}

cJSON *smsstore_list_json(int limit) {
  list_ctx_t c = {cJSON_CreateArray(), limit};
  xSemaphoreTake(mtx, portMAX_DELAY);
  scan(list_cb, &c);
  xSemaphoreGive(mtx);
  return c.arr;
}

bool sms_wait_code(int64_t since_us, int timeout_s, char *code, size_t cap) {
  int64_t until = esp_timer_get_time() + (int64_t)timeout_s * 1000000;
  devlog("otp: waiting up to %d s for a login-code SMS", timeout_s);
  while (esp_timer_get_time() < until) {
    bool got = false;
    xSemaphoreTake(mtx, portMAX_DELAY);
    int64_t best = 0;
    for (int i = 0; i < 12; i++) {
      recent_t *r = &recent[i];
      if (r->at_us > since_us && (!best || r->at_us < best) && sms_match_code(r->from, r->text, code, cap)) {
        best = r->at_us;
        got = true;
      }
    }
    xSemaphoreGive(mtx);
    if (got) {
      // Re-extract from the chosen message (the loop may have overwritten `code`).
      xSemaphoreTake(mtx, portMAX_DELAY);
      for (int i = 0; i < 12; i++)
        if (recent[i].at_us == best) sms_match_code(recent[i].from, recent[i].text, code, cap);
      xSemaphoreGive(mtx);
      devlog("otp: code received (%u digits)", (unsigned)strlen(code));
      return true;
    }
    vTaskDelay(pdMS_TO_TICKS(1000));
  }
  devlog("otp: no matching SMS within %d s", timeout_s);
  return false;
}

// ---------- SMS manager ----------

static uint32_t sent_last, seen_id;
static bool sent_loaded;

static uint32_t nvs_u32(const char *k) {
  uint32_t v = 0;
  nvs_handle_t h;
  if (nvs_open("sms", NVS_READONLY, &h) == ESP_OK) {
    nvs_get_u32(h, k, &v);
    nvs_close(h);
  }
  return v;
}

static void nvs_put_u32(const char *k, uint32_t v) {
  nvs_handle_t h;
  if (nvs_open("sms", NVS_READWRITE, &h) == ESP_OK) {
    nvs_set_u32(h, k, v);
    nvs_commit(h);
    nvs_close(h);
  }
}

uint32_t smsstore_add_sent(const char *to, const char *text, int parts, bool ok, const char *error) {
  xSemaphoreTake(mtx, portMAX_DELAY);
  if (!sent_loaded) {
    sent_last = nvs_u32("sent_id");
    sent_loaded = true;
  }
  struct stat sb;
  if (stat(SENT_FILE, &sb) == 0 && sb.st_size > ROTATE_BYTES) {
    recover_all();
    unlink(SENT_OLD);
    rename(SENT_FILE, SENT_OLD);
  }
  uint32_t id = sent_last + 1;
  cJSON *o = cJSON_CreateObject();
  cJSON_AddNumberToObject(o, "id", id);
  cJSON_AddNumberToObject(o, "rx", (double)time(NULL));
  cJSON_AddStringToObject(o, "to", to);
  cJSON_AddStringToObject(o, "text", text);
  cJSON_AddNumberToObject(o, "parts", parts);
  cJSON_AddBoolToObject(o, "ok", ok);
  if (error && error[0]) cJSON_AddStringToObject(o, "error", error);
  char *line = cJSON_PrintUnformatted(o);
  cJSON_Delete(o);
  FILE *f = fr_open(SENT_FILE, "a");
  bool w = f && line && fputs(line, f) >= 0 && fputc('\n', f) != EOF;
  if (f) w = (fclose(f) == 0) && w;
  free(line);
  if (w) {
    sent_last = id;
    nvs_put_u32("sent_id", id);
  }
  xSemaphoreGive(mtx);
  return w ? id : 0;
}

cJSON *smsstore_list_sent_json(int limit) {
  cJSON *arr = cJSON_CreateArray();
  xSemaphoreTake(mtx, portMAX_DELAY);
  static const char *const files[] = {SENT_OLD, SENT_FILE};
  for (int i = 0; i < 2; i++) {
    FILE *f = fr_open(files[i], "r");
    if (!f) continue;
    char *line = malloc(16 * 1024);
    while (line && fgets(line, 16 * 1024, f)) {
      cJSON *o = cJSON_Parse(line);
      if (!o) continue;
      cJSON_InsertItemInArray(arr, 0, o);
      while (cJSON_GetArraySize(arr) > limit) cJSON_DeleteItemFromArray(arr, limit);
    }
    free(line);
    fclose(f);
  }
  xSemaphoreGive(mtx);
  return arr;
}

typedef struct {
  const uint32_t *ids;
  int n;
} drop_ctx_t;

static bool drop_listed(const char *line, void *vctx) {
  const drop_ctx_t *c = vctx;
  const char *p = strstr(line, "\"id\":");
  uint32_t id = p ? (uint32_t)strtoul(p + 5, NULL, 10) : 0;
  for (int i = 0; i < c->n; i++)
    if (c->ids[i] == id) return true;
  return false;
}

// Rewrites `path` without the listed ids, crash-safely. Returns the removed count.
static int rewrite_without(const char *path, const uint32_t *ids, int n) {
  drop_ctx_t c = {ids, n};
  int r = fr_filter(path, drop_listed, &c, 24 * 1024);
  if (r < 0) devlog("sms store: could not rewrite %s (flash full or failing?); nothing deleted there", path);
  return r < 0 ? 0 : r;
}

int smsstore_delete(const char *box, const uint32_t *ids, int n) {
  int removed = 0;
  xSemaphoreTake(mtx, portMAX_DELAY);
  if (!strcmp(box, "out")) {
    removed = rewrite_without(SENT_OLD, ids, n) + rewrite_without(SENT_FILE, ids, n);
  } else {
    for (int i = 0; i < N_INBOX; i++) removed += rewrite_without(INBOX[i], ids, n);
    count -= removed;
    if (count < 0) count = 0;
  }
  xSemaphoreGive(mtx);
  devlog("sms store: deleted %d message(s) from %s", removed, box);
  return removed;
}

uint32_t smsstore_seen(void) {
  if (!seen_id) seen_id = nvs_u32("seen");
  return seen_id;
}

void smsstore_set_seen(uint32_t id) {
  if (id <= smsstore_seen()) return;
  seen_id = id;
  nvs_put_u32("seen", id);
}
