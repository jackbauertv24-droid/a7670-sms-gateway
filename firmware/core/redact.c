#include "redact.h"

#include <string.h>

void redact_long_numbers(char *s) {
  size_t i = 0;
  while (s[i]) {
    if (s[i] == '0' && (s[i + 1] == 'x' || s[i + 1] == 'X')) {
      // Hex value such as a crash address: not a phone number.
      i += 2;
      while ((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f') || (s[i] >= 'A' && s[i] <= 'F')) i++;
      continue;
    }
    if (s[i] >= '0' && s[i] <= '9') {
      size_t start = i;
      while (s[i] >= '0' && s[i] <= '9') i++;
      size_t len = i - start;
      if (len >= 7) {
        for (size_t k = start; k < i - 3; k++) s[k] = '*';
      }
    } else {
      i++;
    }
  }
}

static int hexd(char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }

void redact_macs(char *s) {
  // aa:bb:cc:dd:ee:ff (or with '-') -> **:**:**:**:ee:ff
  size_t len = strlen(s);
  for (size_t i = 0; i + 17 <= len; i++) {
    char sep = s[i + 2];
    if (sep != ':' && sep != '-') continue;
    size_t k = 0;
    for (; k < 6; k++) {
      const char *p = s + i + k * 3;
      if (!hexd(p[0]) || !hexd(p[1])) break;
      if (k < 5 && p[2] != sep) break;
    }
    if (k != 6 || (i + 17 < len && hexd(s[i + 17])) || (i > 0 && hexd(s[i - 1]))) continue;
    for (size_t j = 0; j < 12; j++)
      if (s[i + j] != sep) s[i + j] = '*';
    i += 16;
  }
}

void redact_word(char *s, const char *word) {
  size_t wl = strlen(word);
  if (wl < 3) return;  // too short to replace without mangling unrelated text
  for (char *p = strstr(s, word); p; p = strstr(p + wl, word)) memset(p, '*', wl);
}

// Cell location in registration reports, wherever they appear (the USB modem
// library logs raw "+CEREG: 5,0834,099EE63D,7" lines): on a line that has one
// of these prefixes, fields made only of hex digits (optionally 0x...) and at
// least 4 long are masked. Short fields (status, access technology) stay.
// A field also ends at a space or "[", where another log line got appended.
void redact_cell_info(char *s) {
  static const char *const tags[] = {"+CEREG:", "+CREG:", "+CGREG:", "+CPSI:"};
  for (size_t t = 0; t < sizeof(tags) / sizeof(tags[0]); t++) {
    for (char *p = strstr(s, tags[t]); p; p = strstr(p, tags[t])) {
      p += strlen(tags[t]);
      char *end = p + strcspn(p, "\r\n");
      while (p < end) {
        while (p < end && (*p == ' ' || *p == ',' || *p == '"')) p++;
        char *f = p;
        while (p < end && *p != ',' && *p != '"' && *p != ' ' && *p != '[') p++;
        if (p == f) {  // a lone separator such as the "[" of a log line merged onto this one
          p++;
          continue;
        }
        char *h = f;
        if (p - f > 2 && h[0] == '0' && (h[1] == 'x' || h[1] == 'X')) h += 2;
        int hex = p > h;
        for (char *c = h; c < p && hex; c++) hex = hexd(*c) || *c == '*';
        if (hex && p - f >= 4)
          for (char *c = f; c < p; c++) *c = '*';
      }
    }
  }
}

static int local_ch(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '_' ||
         c == '%' || c == '+' || c == '-';
}

void redact_emails(char *s) {
  for (char *at = strchr(s, '@'); at; at = strchr(at + 1, '@')) {
    char *b = at;
    while (b > s && local_ch(b[-1])) b--;
    char *d = at + 1;
    int dot = 0;
    while ((*d >= 'a' && *d <= 'z') || (*d >= 'A' && *d <= 'Z') || (*d >= '0' && *d <= '9') || *d == '.' || *d == '-') {
      if (*d == '.' && d > at + 1) dot = 1;
      d++;
    }
    if (at - b < 2 || !dot) continue;
    for (char *c = b + 1; c < at; c++) *c = '*';  // keep the first character and the domain
  }
}
