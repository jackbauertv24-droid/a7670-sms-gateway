// Host tests for core/fwdfmt.c: forwarding message bodies and helpers.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fwdfmt.h"

static int failures;
#define CHECK(label, cond)        \
  do {                            \
    if (!(cond)) {                \
      printf("FAIL %s\n", label); \
      failures++;                 \
    }                             \
  } while (0)
#define HAS(label, s, sub)                                              \
  do {                                                                  \
    if (!(s) || !strstr((s), (sub))) {                                  \
      printf("FAIL %s: [%s] lacks [%s]\n", label, (s) ? (s) : "(null)", sub); \
      failures++;                                                       \
    }                                                                   \
  } while (0)

static char *b64dec(const char *in) {  // test helper, ignores CR/LF
  static const char T[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  char *out = calloc(strlen(in) + 1, 1);
  unsigned v = 0;
  int bits = 0;
  size_t o = 0;
  for (const char *p = in; *p && *p != '='; p++) {
    const char *k = strchr(T, *p);
    if (!k || !*p) continue;
    v = v << 6 | (unsigned)(k - T);
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      out[o++] = (char)(v >> bits & 0xFF);
    }
  }
  return out;
}

int main(void) {
  fwd_item_t sms = {.kind = "sms", .id = 7, .from = "+85291234567", .text = "Your code is 123456.\nDo not share <it> & \"stay\" safe",
                    .when = "2026-12-08 00:03", .unix_time = 1796659380, .sent = "26/12/08,00:03:01+32", .parts = 2,
                    .code = "123456", .device = "SMSGateway-76A5"};
  fwd_item_t ev = {.kind = "event", .from = "", .text = "Mobile network lost", .when = "2026-12-08 01:00", .sent = "",
                   .device = "SMSGateway-76A5"};

  char *p = fwd_plain(&sms);
  HAS("plain code", p, "Login code: 123456\n");
  HAS("plain from", p, "From: +85291234567\n");
  HAS("plain text", p, "\n\nYour code is 123456.\nDo not share <it>");
  HAS("plain device", p, "-- SMSGateway-76A5");
  free(p);
  p = fwd_plain(&ev);
  CHECK("plain event", p && !strcmp(p, "[SMSGateway-76A5] Mobile network lost\n2026-12-08 01:00"));
  free(p);

  p = fwd_title(&sms, true);
  CHECK("title code", p && !strcmp(p, "SMS from +85291234567: code 123456"));
  free(p);
  fwd_item_t plain = sms;
  plain.code = NULL;
  plain.text = "\xE4\xBD\xA0\xE5\xA5\xBD world";
  p = fwd_title(&plain, true);
  CHECK("title ascii", p && !strcmp(p, "SMS from +85291234567: ?? world"));
  free(p);
  p = fwd_title(&plain, false);
  CHECK("title utf8", p && !strcmp(p, "SMS from +85291234567: \xE4\xBD\xA0\xE5\xA5\xBD world"));
  free(p);
  char longt[200];
  memset(longt, 'a', sizeof(longt) - 1);
  longt[199] = 0;
  plain.text = longt;
  p = fwd_title(&plain, true);
  CHECK("title cut", p && strlen(p) == strlen("SMS from +85291234567: ") + 50 + 3 && strstr(p, "aaa..."));
  free(p);

  p = fwd_telegram_json("-100123", &sms, true);
  HAS("tg chat", p, "{\"chat_id\":\"-100123\",\"text\":\"Code: <code>123456</code>\\n<b>+85291234567</b>");
  HAS("tg escaped", p, "Do not share &lt;it&gt; &amp; \\\"stay\\\" safe");
  HAS("tg html", p, "\"parse_mode\":\"HTML\"");
  free(p);
  p = fwd_telegram_json("42", &sms, false);
  HAS("tg plain", p, "Do not share <it> & \\\"stay\\\" safe");
  CHECK("tg plain no parse mode", p && !strstr(p, "parse_mode"));
  free(p);

  p = fwd_webhook_json(&sms);
  HAS("wh sms", p, "{\"type\":\"sms\",\"device\":\"SMSGateway-76A5\",\"id\":7,\"from\":\"+85291234567\"");
  HAS("wh code", p, "\"parts\":2,\"code\":\"123456\",\"time\":1796659380");
  free(p);
  p = fwd_webhook_json(&ev);
  CHECK("wh event", p && !strcmp(p, "{\"type\":\"event\",\"device\":\"SMSGateway-76A5\",\"text\":\"Mobile network lost\",\"time\":0,\"local_time\":\"2026-12-08 01:00\"}"));
  free(p);

  p = fwd_email("me@example.com", "a@x.org, b@y.org", &sms, "Tue, 08 Dec 2026 00:03:00 +0800", "abc123");
  HAS("mail from", p, " <me@example.com>\r\n");
  HAS("mail to", p, "To: a@x.org, b@y.org\r\n");
  HAS("mail id", p, "Message-ID: <abc123@example.com>\r\n");
  HAS("mail mime", p, "Content-Transfer-Encoding: base64\r\n\r\n");
  CHECK("mail no bare LF", p && !strstr(p, "\n\n") && !strstr(p, "\n.") );
  if (p) {
    char *body = b64dec(strstr(p, "\r\n\r\n") + 4);
    HAS("mail body", body, "Login code: 123456\nFrom: +85291234567");
    free(body);
    const char *subj = strstr(p, "Subject: =?UTF-8?B?");
    CHECK("mail subject", subj != NULL);
    for (const char *l = p; l && *l;) {  // no header line over 78 characters
      const char *e = strstr(l, "\r\n");
      size_t len = e ? (size_t)(e - l) : strlen(l);
      if (len > 78 && strncmp(l, "To:", 3)) {
        printf("FAIL mail line length %zu\n", len);
        failures++;
      }
      l = e ? e + 2 : NULL;
    }
  }
  free(p);

  CHECK("list hit", fwd_list_match("HSBC, 852 ;Bank", "+85291234567"));
  CHECK("list ci", fwd_list_match("hsbc", "HSBC-OTP"));
  CHECK("list miss", !fwd_list_match("HSBC,Bank", "+85291234567"));
  CHECK("list empty", !fwd_list_match("", "x") && !fwd_list_match(" , ;", "x"));
  CHECK("list count", fwd_list_each(" a@b.c , d@e.f;;", NULL, NULL) == 2);

  CHECK("backoff", fwd_backoff_s(0) == 0 && fwd_backoff_s(1) == 30 && fwd_backoff_s(2) == 60 &&
                       fwd_backoff_s(7) == 1800 && fwd_backoff_s(40) == 1800);

  sbuf_t b;
  sb_init(&b);
  sb_b64(&b, (const unsigned char *)"Man", 3, 0);
  sb_b64(&b, (const unsigned char *)"Ma", 2, 0);
  sb_b64(&b, (const unsigned char *)"M", 1, 0);
  p = sb_take(&b);
  CHECK("b64", p && !strcmp(p, "TWFuTWE=TQ=="));
  free(p);
  sb_init(&b);
  sb_json_str(&b, "a\x01");
  p = sb_take(&b);
  CHECK("json ctrl", p && !strcmp(p, "\"a\\u0001\""));
  free(p);
  sb_init(&b);
  p = sb_take(&b);
  CHECK("empty take", p && !strcmp(p, ""));
  free(p);

  if (failures) {
    printf("%d failure(s)\n", failures);
    return 1;
  }
  printf("fwdfmt: all passed\n");
  return 0;
}
