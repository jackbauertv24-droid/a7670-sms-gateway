#include "barkfmt.h"

#include <stdlib.h>
#include <string.h>

char *bark_json(const fwd_item_t *m) {
  char *title = fwd_title(m, false);
  sbuf_t b;
  sb_init(&b);
  if (!title) b.oom = true;
  bool sms = !strcmp(m->kind, "sms");
  sb_add(&b, "{\"title\":");
  sb_json_str(&b, title ? title : "");
  sb_add(&b, ",\"body\":");
  if (sms) {
    sbuf_t t;
    sb_init(&t);
    if (m->code) sb_printf(&t, "Code %s\n", m->code);
    sb_add(&t, m->text);
    if (m->when[0]) sb_printf(&t, "\n%s", m->when);
    char *body = sb_take(&t);
    if (!body) b.oom = true;
    sb_json_str(&b, body ? body : "");
    free(body);
  } else {
    sb_json_str(&b, m->text);
  }
  sb_add(&b, ",\"group\":");
  sb_json_str(&b, sms ? "SMS" : m->device);
  if (sms && m->code) {
    sb_add(&b, ",\"copy\":");
    sb_json_str(&b, m->code);
    sb_add(&b, ",\"autoCopy\":\"1\",\"level\":\"timeSensitive\"");
  }
  sb_add(&b, "}");
  free(title);
  return sb_take(&b);
}

char *bark_encrypt_cbc(const char *plain, const char iv[16], bark_block_fn enc, void *ctx) {
  size_t n = strlen(plain);
  size_t padded = (n / 16 + 1) * 16;  // PKCS7 always adds 1..16 bytes
  unsigned char *buf = malloc(padded);
  if (!buf) return NULL;
  memcpy(buf, plain, n);
  memset(buf + n, (int)(padded - n), padded - n);
  unsigned char chain[16];
  memcpy(chain, iv, 16);
  for (size_t off = 0; off < padded; off += 16) {
    for (int i = 0; i < 16; i++) buf[off + i] ^= chain[i];
    enc(ctx, buf + off);
    memcpy(chain, buf + off, 16);
  }
  sbuf_t b;
  sb_init(&b);
  sb_b64(&b, buf, padded, 0);
  memset(buf, 0, padded);
  free(buf);
  return sb_take(&b);
}

static void add_urlenc(sbuf_t *b, const char *s, size_t n) {
  static const char H[] = "0123456789ABCDEF";
  for (size_t i = 0; i < n; i++) {
    unsigned char c = (unsigned char)s[i];
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' ||
        c == '.' || c == '~') {
      sb_addn(b, (const char *)&s[i], 1);
    } else {
      char e[3] = {'%', H[c >> 4], H[c & 15]};
      sb_addn(b, e, 3);
    }
  }
}

char *bark_form(const char *ciphertext_b64, const char iv[16]) {
  sbuf_t b;
  sb_init(&b);
  sb_add(&b, "ciphertext=");
  add_urlenc(&b, ciphertext_b64, strlen(ciphertext_b64));
  sb_add(&b, "&iv=");
  add_urlenc(&b, iv, 16);
  return sb_take(&b);
}
