#include "lastlog.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>

#include "devlog.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define CUR "/data/boot.log"
#define PREV "/data/prevboot.log"
#define MAX_FILE (64 * 1024)

static uint64_t pos;

static void save(void) {
  size_t n = 0;
  char *s = devlog_dump_since(&pos, &n, NULL);
  if (s && n) {
    struct stat st;
    bool big = stat(CUR, &st) == 0 && st.st_size > MAX_FILE;
    FILE *f = fopen(CUR, big ? "w" : "a");
    if (f) {
      fwrite(s, 1, n, f);
      fclose(f);
    }
  }
  free(s);
}

// Writes flash, so the stack stays in internal RAM.
static void task(void *arg) {
  for (;;) {
    save();
    vTaskDelay(pdMS_TO_TICKS(15000));
  }
}

void lastlog_start(void) {
  remove(PREV);
  rename(CUR, PREV);
  xTaskCreatePinnedToCore(task, "lastlog", 4096, NULL, 1, NULL, 1);
}

char *lastlog_previous_tail(size_t max) {
  FILE *f = fopen(PREV, "r");
  if (!f) return NULL;
  fseek(f, 0, SEEK_END);
  long size = ftell(f);
  long from = size > (long)max ? size - (long)max : 0;
  fseek(f, from, SEEK_SET);
  char *b = malloc((size_t)(size - from) + 1);
  size_t got = b ? fread(b, 1, (size_t)(size - from), f) : 0;
  fclose(f);
  if (!b) return NULL;
  b[got] = 0;
  return b;
}
