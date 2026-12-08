#include "simseen.h"

#include <stdio.h>
#include <string.h>

static uint32_t fnv(uint32_t h, const char *s) {
  for (; *s; s++) h = (h ^ (uint8_t)*s) * 16777619u;
  return (h ^ 0xff) * 16777619u;  // field separator, so "ab"+"c" differs from "a"+"bc"
}

uint32_t simseen_fp(const char *sender, const char *timestamp, const char *text, int ref, int part) {
  char nums[32];
  snprintf(nums, sizeof(nums), "%d/%d", ref, part);
  uint32_t h = 2166136261u;
  h = fnv(h, sender ? sender : "");
  h = fnv(h, timestamp ? timestamp : "");
  h = fnv(h, text ? text : "");
  h = fnv(h, nums);
  return h ? h : 1;  // 0 marks an empty slot
}

bool simseen_has(const simseen_t *s, uint32_t fp) {
  for (int i = 0; i < s->used; i++)
    if (s->fp[i] == fp) return true;
  return false;
}

void simseen_add(simseen_t *s, uint32_t fp) {
  if (!fp || simseen_has(s, fp)) return;
  s->fp[s->next] = fp;
  s->next = (uint16_t)((s->next + 1) % SIMSEEN_N);
  if (s->used < SIMSEEN_N) s->used++;
}

void simseen_check(simseen_t *s, unsigned blob_len) {
  if (blob_len != sizeof(*s) || s->next >= SIMSEEN_N || s->used > SIMSEEN_N ||
      (s->used < SIMSEEN_N && s->next != s->used))
    memset(s, 0, sizeof(*s));
}
