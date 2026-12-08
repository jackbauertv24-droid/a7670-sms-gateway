#include "events.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "devlog.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#define MAX_EVENTS 40
#define MAX_GROUPS 12

typedef struct {
  int id;
  time_t t;
  bool alert;
  char text[200];
  char *detail;  // forwarded only (PSRAM); kept out of the log, the event list and reports
} ev_t;

// Routine events since the last summary, grouped by their text without numbers.
typedef struct {
  char key[48];
  char last[120];
  int n;
  time_t last_t;
} group_t;

static ev_t evs[MAX_EVENTS];
static int next_id = 1;
static SemaphoreHandle_t mtx;
static group_t *groups;  // PSRAM
static int other;        // routine events that did not fit in a group

void events_init(void) {
  mtx = xSemaphoreCreateMutex();
  groups = heap_caps_calloc(MAX_GROUPS, sizeof(group_t), MALLOC_CAP_SPIRAM);
}

static void group_key(const char *text, char *key, size_t cap) {
  size_t k = 0;
  for (const char *p = text; *p && *p != '(' && k + 1 < cap; p++)
    if (!isdigit((unsigned char)*p) && *p != '.') key[k++] = *p;
  while (k && key[k - 1] == ' ') k--;
  key[k] = 0;
}

static void count_routine(const char *text, time_t t) {
  if (!groups) return;
  char key[48];
  group_key(text, key, sizeof(key));
  group_t *g = NULL;
  for (int i = 0; i < MAX_GROUPS && !g; i++)
    if (groups[i].n && !strcmp(groups[i].key, key)) g = &groups[i];
  for (int i = 0; i < MAX_GROUPS && !g; i++)
    if (!groups[i].n) {
      g = &groups[i];
      snprintf(g->key, sizeof(g->key), "%s", key);
    }
  if (!g) {
    other++;
    return;
  }
  g->n++;
  g->last_t = t;
  snprintf(g->last, sizeof(g->last), "%s", text);
}

static void post(bool alert, const char *detail, const char *text) {
  devlog("EVENT %s%s", alert ? "(alert) " : "", text);
  char *d = NULL;
  if (detail && detail[0]) {
    d = heap_caps_malloc(strlen(detail) + 1, MALLOC_CAP_SPIRAM);
    if (d) strcpy(d, detail);
  }
  xSemaphoreTake(mtx, portMAX_DELAY);
  ev_t *slot = &evs[0];
  for (int i = 0; i < MAX_EVENTS; i++)
    if (evs[i].id < slot->id) slot = &evs[i];
  free(slot->detail);
  slot->id = next_id++;
  slot->t = time(NULL);
  slot->alert = alert;
  slot->detail = d;
  snprintf(slot->text, sizeof(slot->text), "%s", text);
  if (!alert) count_routine(text, slot->t);
  xSemaphoreGive(mtx);
}

#define FORMAT(text, fmt)              \
  char text[200];                      \
  va_list ap;                          \
  va_start(ap, fmt);                   \
  vsnprintf(text, sizeof(text), fmt, ap); \
  va_end(ap)

void event_post(const char *fmt, ...) {
  FORMAT(text, fmt);
  post(false, NULL, text);
}

void event_alert(const char *fmt, ...) {
  FORMAT(text, fmt);
  post(true, NULL, text);
}

void event_alert_detail(const char *detail, const char *fmt, ...) {
  FORMAT(text, fmt);
  post(true, detail, text);
}

cJSON *events_json(void) {
  cJSON *arr = cJSON_CreateArray();
  xSemaphoreTake(mtx, portMAX_DELAY);
  for (int id = next_id - 1; id > 0 && id >= next_id - MAX_EVENTS; id--)
    for (int i = 0; i < MAX_EVENTS; i++)
      if (evs[i].id == id) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddNumberToObject(o, "t", (double)evs[i].t);
        cJSON_AddStringToObject(o, "text", evs[i].text);
        cJSON_AddBoolToObject(o, "alert", evs[i].alert);
        cJSON_AddItemToArray(arr, o);
      }
  xSemaphoreGive(mtx);
  return arr;
}

int events_next_after(int after, char *text, int tcap, char *detail, int dcap, long long *t, bool *alert) {
  int best = 0;
  xSemaphoreTake(mtx, portMAX_DELAY);
  for (int i = 0; i < MAX_EVENTS; i++)
    if (evs[i].id > after && (!best || evs[i].id < best)) {
      best = evs[i].id;
      snprintf(text, tcap, "%s", evs[i].text);
      snprintf(detail, dcap, "%s", evs[i].detail ? evs[i].detail : "");
      *t = (long long)evs[i].t;
      *alert = evs[i].alert;
    }
  xSemaphoreGive(mtx);
  return best;
}

void events_digest(char *out, size_t cap) {
  size_t l = 0;
  out[0] = 0;
  xSemaphoreTake(mtx, portMAX_DELAY);
  for (int i = 0; groups && i < MAX_GROUPS; i++) {
    group_t *g = &groups[i];
    if (!g->n) continue;
    char ts[8] = "?";
    struct tm tm;
    localtime_r(&g->last_t, &tm);
    if (g->last_t > 1600000000) strftime(ts, sizeof(ts), "%H:%M", &tm);
    if (l < cap) {
      if (g->n == 1) l += snprintf(out + l, cap - l, "\n- %s (%s)", g->last, ts);
      else l += snprintf(out + l, cap - l, "\n- %dx %s, last %s", g->n, g->last, ts);
    }
    g->n = 0;
  }
  if (other && l < cap) snprintf(out + l, cap - l, "\n- %d more (see the admin page)", other);
  other = 0;
  xSemaphoreGive(mtx);
}
