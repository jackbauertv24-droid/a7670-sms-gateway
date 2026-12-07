#include "fwdfmt.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void sb_init(sbuf_t *b) { memset(b, 0, sizeof(*b)); }

void sb_free(sbuf_t *b) {
  free(b->p);
  sb_init(b);
}

static bool grow(sbuf_t *b, size_t extra) {
  if (b->oom) return false;
  if (b->len + extra + 1 <= b->cap) return true;
  size_t cap = b->cap ? b->cap : 256;
  while (cap < b->len + extra + 1) cap *= 2;
  char *p = realloc(b->p, cap);
  if (!p) {
    b->oom = true;
    return false;
  }
  b->p = p;
  b->cap = cap;
  return true;
}

void sb_addn(sbuf_t *b, const char *s, size_t n) {
  if (!grow(b, n)) return;
  memcpy(b->p + b->len, s, n);
  b->len += n;
  b->p[b->len] = 0;
}

void sb_add(sbuf_t *b, const char *s) { sb_addn(b, s, strlen(s)); }

void sb_printf(sbuf_t *b, const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(NULL, 0, fmt, ap);
  va_end(ap);
  if (n < 0 || !grow(b, (size_t)n)) return;
  va_start(ap, fmt);
  vsnprintf(b->p + b->len, (size_t)n + 1, fmt, ap);
  va_end(ap);
  b->len += (size_t)n;
}

void sb_json_str(sbuf_t *b, const char *s) {
  sb_add(b, "\"");
  for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
    switch (*p) {
      case '"': sb_add(b, "\\\""); break;
      case '\\': sb_add(b, "\\\\"); break;
      case '\n': sb_add(b, "\\n"); break;
      case '\r': sb_add(b, "\\r"); break;
      case '\t': sb_add(b, "\\t"); break;
      default:
        if (*p < 0x20) sb_printf(b, "\\u%04x", *p);
        else sb_addn(b, (const char *)p, 1);
    }
  }
  sb_add(b, "\"");
}

void sb_html(sbuf_t *b, const char *s) {
  for (; *s; s++) {
    if (*s == '&') sb_add(b, "&amp;");
    else if (*s == '<') sb_add(b, "&lt;");
    else if (*s == '>') sb_add(b, "&gt;");
    else sb_addn(b, s, 1);
  }
}

void sb_b64(sbuf_t *b, const unsigned char *d, size_t n, int wrap) {
  static const char T[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  int col = 0;
  for (size_t i = 0; i < n; i += 3) {
    unsigned v = (unsigned)d[i] << 16 | (i + 1 < n ? (unsigned)d[i + 1] << 8 : 0) | (i + 2 < n ? d[i + 2] : 0);
    char q[4] = {T[v >> 18 & 63], T[v >> 12 & 63], i + 1 < n ? T[v >> 6 & 63] : '=', i + 2 < n ? T[v & 63] : '='};
    if (wrap > 0 && col + 4 > wrap) {
      sb_add(b, "\r\n");
      col = 0;
    }
    sb_addn(b, q, 4);
    col += 4;
  }
}

char *sb_take(sbuf_t *b) {
  if (b->oom) {
    sb_free(b);
    return NULL;
  }
  if (!b->p) grow(b, 0);
  char *p = b->p;
  if (p) p[b->len] = 0;
  sb_init(b);
  return p;
}

static bool is_sms(const fwd_item_t *m) { return !strcmp(m->kind, "sms"); }

char *fwd_plain(const fwd_item_t *m) {
  sbuf_t b;
  sb_init(&b);
  if (is_sms(m)) {
    if (m->code) sb_printf(&b, "Login code: %s\n", m->code);
    sb_printf(&b, "From: %s\n", m->from);
    if (m->when[0]) sb_printf(&b, "Received: %s\n", m->when);
    sb_add(&b, "\n");
    sb_add(&b, m->text);
    sb_printf(&b, "\n\n-- %s", m->device);
  } else {
    sb_printf(&b, "[%s] %s", m->device, m->text);
    if (m->when[0]) sb_printf(&b, "\n%s", m->when);
  }
  return sb_take(&b);
}

// First line of the text, at most `max` bytes, cut on a UTF-8 boundary.
static void add_snippet(sbuf_t *b, const char *t, size_t max, bool ascii) {
  size_t n = strcspn(t, "\r\n");
  bool cut = n > max;
  if (cut) {
    n = max;
    while (n > 0 && ((unsigned char)t[n] & 0xC0) == 0x80) n--;
  }
  for (size_t i = 0; i < n; i++) {
    unsigned char c = (unsigned char)t[i];
    if (ascii && (c < 0x20 || c > 0x7E)) {
      if ((c & 0xC0) != 0x80) sb_add(b, "?");
    } else {
      sb_addn(b, t + i, 1);
    }
  }
  if (cut) sb_add(b, "...");
}

char *fwd_title(const fwd_item_t *m, bool ascii) {
  sbuf_t b;
  sb_init(&b);
  if (is_sms(m)) {
    sb_add(&b, "SMS from ");
    add_snippet(&b, m->from, 40, ascii);
    if (m->code) sb_printf(&b, ": code %s", m->code);
    else {
      sb_add(&b, ": ");
      add_snippet(&b, m->text, 50, ascii);
    }
  } else {
    sb_add(&b, "[");
    add_snippet(&b, m->device, 32, ascii);
    sb_add(&b, "] ");
    add_snippet(&b, m->text, 80, ascii);
  }
  return sb_take(&b);
}

char *fwd_telegram_json(const char *chat_id, const fwd_item_t *m, bool html) {
  sbuf_t t;
  sb_init(&t);
  if (!html) {
    char *p = fwd_plain(m);
    if (p) sb_add(&t, p);
    else t.oom = true;
    free(p);
  } else if (is_sms(m)) {
    if (m->code) {
      sb_add(&t, "Code: <code>");
      sb_html(&t, m->code);
      sb_add(&t, "</code>\n");
    }
    sb_add(&t, "<b>");
    sb_html(&t, m->from);
    sb_add(&t, "</b>");
    if (m->when[0]) {
      sb_add(&t, " \xC2\xB7 ");
      sb_html(&t, m->when);
    }
    sb_add(&t, "\n\n");
    sb_html(&t, m->text);
    sb_add(&t, "\n\n<i>");
    sb_html(&t, m->device);
    sb_add(&t, "</i>");
  } else {
    sb_add(&t, "<b>");
    sb_html(&t, m->device);
    sb_add(&t, "</b>: ");
    sb_html(&t, m->text);
    if (m->when[0]) {
      sb_add(&t, "\n<i>");
      sb_html(&t, m->when);
      sb_add(&t, "</i>");
    }
  }
  char *text = sb_take(&t);
  if (!text) return NULL;
  sbuf_t b;
  sb_init(&b);
  sb_add(&b, "{\"chat_id\":");
  sb_json_str(&b, chat_id);
  sb_add(&b, ",\"text\":");
  sb_json_str(&b, text);
  if (html) sb_add(&b, ",\"parse_mode\":\"HTML\"");
  sb_add(&b, ",\"disable_web_page_preview\":true}");
  free(text);
  return sb_take(&b);
}

char *fwd_webhook_json(const fwd_item_t *m) {
  sbuf_t b;
  sb_init(&b);
  sb_add(&b, "{\"type\":");
  sb_json_str(&b, m->kind);
  sb_add(&b, ",\"device\":");
  sb_json_str(&b, m->device);
  if (is_sms(m)) {
    sb_printf(&b, ",\"id\":%u,\"from\":", m->id);
    sb_json_str(&b, m->from);
    sb_add(&b, ",\"text\":");
    sb_json_str(&b, m->text);
    sb_add(&b, ",\"sent\":");
    sb_json_str(&b, m->sent);
    sb_printf(&b, ",\"parts\":%d,\"code\":", m->parts);
    if (m->code) sb_json_str(&b, m->code);
    else sb_add(&b, "null");
  } else {
    sb_add(&b, ",\"text\":");
    sb_json_str(&b, m->text);
  }
  sb_printf(&b, ",\"time\":%lld,\"local_time\":", m->unix_time);
  sb_json_str(&b, m->when);
  sb_add(&b, "}");
  return sb_take(&b);
}

// RFC 2047 encoded words of at most 45 bytes each (75 characters encoded), split
// on UTF-8 boundaries and folded onto continuation lines.
static void add_encoded(sbuf_t *b, const char *s) {
  size_t n = strlen(s), off = 0;
  do {
    size_t len = n - off > 45 ? 45 : n - off;
    while (off + len < n && len > 0 && ((unsigned char)s[off + len] & 0xC0) == 0x80) len--;
    if (off) sb_add(b, "\r\n ");
    sb_add(b, "=?UTF-8?B?");
    sb_b64(b, (const unsigned char *)s + off, len, 0);
    sb_add(b, "?=");
    off += len;
  } while (off < n);
}

char *fwd_email(const char *from, const char *to, const fwd_item_t *m, const char *date, const char *msgid) {
  char *subject = fwd_title(m, false);
  char *body = fwd_plain(m);
  sbuf_t b;
  sb_init(&b);
  if (!subject || !body) b.oom = true;
  // Display name is the board; addresses are as configured.
  sb_add(&b, "From: ");
  add_encoded(&b, m->device);
  sb_printf(&b, " <%s>\r\n", from);
  sb_printf(&b, "To: %s\r\n", to);
  sb_add(&b, "Subject: ");
  if (subject) add_encoded(&b, subject);
  sb_add(&b, "\r\n");
  sb_printf(&b, "Date: %s\r\n", date);
  const char *at = strchr(from, '@');
  sb_printf(&b, "Message-ID: <%s@%s>\r\n", msgid, at ? at + 1 : "sms-gateway.local");
  sb_add(&b, "MIME-Version: 1.0\r\nContent-Type: text/plain; charset=UTF-8\r\nContent-Transfer-Encoding: base64\r\n\r\n");
  if (body) sb_b64(&b, (const unsigned char *)body, strlen(body), 76);
  sb_add(&b, "\r\n");
  free(subject);
  free(body);
  return sb_take(&b);
}

int fwd_list_each(const char *list, void (*cb)(const char *entry, void *ctx), void *ctx) {
  int n = 0;
  const char *p = list ? list : "";
  while (*p) {
    size_t len = strcspn(p, ",;");
    const char *s = p, *e = p + len;
    while (s < e && isspace((unsigned char)*s)) s++;
    while (e > s && isspace((unsigned char)e[-1])) e--;
    if (e > s) {
      char entry[128];
      size_t l = (size_t)(e - s) < sizeof(entry) - 1 ? (size_t)(e - s) : sizeof(entry) - 1;
      memcpy(entry, s, l);
      entry[l] = 0;
      if (cb) cb(entry, ctx);
      n++;
    }
    p += len;
    if (*p) p++;
  }
  return n;
}

typedef struct {
  const char *s;
  bool hit;
} match_ctx_t;

static bool contains_ci(const char *hay, const char *needle) {
  size_t nl = strlen(needle);
  for (; *hay; hay++) {
    size_t i = 0;
    while (i < nl && hay[i] && tolower((unsigned char)hay[i]) == tolower((unsigned char)needle[i])) i++;
    if (i == nl) return true;
  }
  return nl == 0;
}

static void match_cb(const char *entry, void *ctx) {
  match_ctx_t *c = ctx;
  if (!c->hit && contains_ci(c->s, entry)) c->hit = true;
}

bool fwd_list_match(const char *list, const char *s) {
  match_ctx_t c = {s ? s : "", false};
  fwd_list_each(list, match_cb, &c);
  return c.hit;
}

int fwd_backoff_s(int failures) {
  if (failures <= 0) return 0;
  int s = 30;
  for (int i = 1; i < failures && s < 1800; i++) s *= 2;
  return s > 1800 ? 1800 : s;
}
