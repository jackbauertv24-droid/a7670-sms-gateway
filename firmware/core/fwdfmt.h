// Message bodies for the forwarding channels (Telegram, email, webhook, ntfy)
// and the small text helpers they need. Pure C, unit-tested on the host
// (tests/test_fwdfmt.c); the network code lives in main/forward.c.
#pragma once
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

// Growable string. On out-of-memory `oom` is set and later appends do nothing.
typedef struct {
  char *p;
  size_t len, cap;
  bool oom;
} sbuf_t;

void sb_init(sbuf_t *b);
void sb_free(sbuf_t *b);
void sb_add(sbuf_t *b, const char *s);
void sb_addn(sbuf_t *b, const char *s, size_t n);
void sb_printf(sbuf_t *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
// Appends s as a JSON string literal, quotes included.
void sb_json_str(sbuf_t *b, const char *s);
// Appends s with & < > escaped (Telegram HTML).
void sb_html(sbuf_t *b, const char *s);
// Appends the base64 of data; wrap > 0 inserts CRLF every `wrap` characters.
void sb_b64(sbuf_t *b, const unsigned char *data, size_t n, int wrap);
// Takes the string (caller frees); NULL if out of memory. The buffer is reset.
char *sb_take(sbuf_t *b);

// One thing to forward: an SMS (kind "sms"), a board event ("event") or a
// test message ("test"). Strings may be empty but not NULL, except `code`.
typedef struct {
  const char *kind;
  unsigned id;           // SMS id on the board (0 for events)
  const char *from;      // SMS sender
  const char *text;      // SMS text or event text
  const char *when;      // local time, e.g. "2026-12-08 00:03"
  long long unix_time;   // 0 if the clock was not set
  const char *sent;      // service-centre time stamp of the SMS
  int parts;
  const char *code;      // login code found in the SMS, or NULL
  const char *device;    // board name
} fwd_item_t;

// Plain text (ntfy body, email body).
char *fwd_plain(const fwd_item_t *m);
// Short one-line title (email subject, ntfy title): ASCII-safe for ntfy if ascii is true.
char *fwd_title(const fwd_item_t *m, bool ascii);
// Telegram sendMessage JSON body (HTML parse mode, or plain text if html is false).
char *fwd_telegram_json(const char *chat_id, const fwd_item_t *m, bool html);
// Webhook JSON body.
char *fwd_webhook_json(const fwd_item_t *m);
// Complete RFC 5322 message (headers + base64 UTF-8 body), CRLF line ends.
// `date` is an RFC 5322 date ("Tue, 08 Dec 2026 00:03:00 +0800"); `msgid` a unique token.
char *fwd_email(const char *from, const char *to, const fwd_item_t *m, const char *date, const char *msgid);

// True if `s` contains (case-insensitively) one of the comma/semicolon
// separated, space-trimmed entries of `list`. An empty list matches nothing.
bool fwd_list_match(const char *list, const char *s);

// Splits the comma/semicolon list into trimmed entries; calls cb for each
// non-empty one. Returns the number of entries.
int fwd_list_each(const char *list, void (*cb)(const char *entry, void *ctx), void *ctx);

// Exponential back-off for retries: 30 s, 60 s, ... capped at 1800 s.
int fwd_backoff_s(int failures);

#ifdef __cplusplus
}
#endif
