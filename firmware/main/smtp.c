#include "smtp.h"

#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_crt_bundle.h"
#include "fwdfmt.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"
#include "mbedtls/ctr_drbg.h"
#include "mbedtls/entropy.h"
#include "mbedtls/net_sockets.h"
#include "mbedtls/ssl.h"
#if defined(MBEDTLS_PSA_CRYPTO_C)
#include "psa/crypto.h"
#endif

typedef struct {
  int fd;
  bool tls;
  mbedtls_ssl_context ssl;
  mbedtls_ssl_config conf;
  mbedtls_entropy_context entropy;
  mbedtls_ctr_drbg_context drbg;
  char rx[1024];
  size_t rxlen;
  char *err;
  size_t ecap;
} conn_t;

static int bio_send(void *ctx, const unsigned char *buf, size_t len) {
  int fd = *(int *)ctx;
  int n = send(fd, buf, len, 0);
  if (n < 0) return (errno == EAGAIN || errno == EWOULDBLOCK) ? MBEDTLS_ERR_SSL_WANT_WRITE : MBEDTLS_ERR_NET_SEND_FAILED;
  return n;
}

static int bio_recv(void *ctx, unsigned char *buf, size_t len) {
  int fd = *(int *)ctx;
  int n = recv(fd, buf, len, 0);
  if (n < 0) return (errno == EAGAIN || errno == EWOULDBLOCK) ? MBEDTLS_ERR_SSL_TIMEOUT : MBEDTLS_ERR_NET_RECV_FAILED;
  if (n == 0) return MBEDTLS_ERR_NET_CONN_RESET;
  return n;
}

static bool c_write(conn_t *c, const char *s, size_t len) {
  size_t off = 0;
  while (off < len) {
    int n;
    if (c->tls) {
      n = mbedtls_ssl_write(&c->ssl, (const unsigned char *)s + off, len - off);
      if (n == MBEDTLS_ERR_SSL_WANT_WRITE || n == MBEDTLS_ERR_SSL_WANT_READ) continue;
    } else {
      n = send(c->fd, s + off, len - off, 0);
    }
    if (n <= 0) {
      snprintf(c->err, c->ecap, "connection lost while sending");
      return false;
    }
    off += (size_t)n;
  }
  return true;
}

// Reads one line (without CRLF) into out. False on error/timeout.
static bool c_line(conn_t *c, char *out, size_t cap) {
  for (;;) {
    char *nl = memchr(c->rx, '\n', c->rxlen);
    if (nl) {
      size_t l = (size_t)(nl - c->rx);
      size_t cl = l;
      if (cl && c->rx[cl - 1] == '\r') cl--;
      if (cl >= cap) cl = cap - 1;
      memcpy(out, c->rx, cl);
      out[cl] = 0;
      memmove(c->rx, nl + 1, c->rxlen - l - 1);
      c->rxlen -= l + 1;
      return true;
    }
    if (c->rxlen >= sizeof(c->rx) - 1) c->rxlen = 0;  // overlong line: drop it
    int n;
    if (c->tls) {
      n = mbedtls_ssl_read(&c->ssl, (unsigned char *)c->rx + c->rxlen, sizeof(c->rx) - 1 - c->rxlen);
      if (n == MBEDTLS_ERR_SSL_WANT_READ || n == MBEDTLS_ERR_SSL_WANT_WRITE) continue;
#ifdef MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET
      if (n == MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET) continue;
#endif
    } else {
      n = recv(c->fd, c->rx + c->rxlen, sizeof(c->rx) - 1 - c->rxlen, 0);
    }
    if (n <= 0) {
      snprintf(c->err, c->ecap, "no answer from the mail server");
      return false;
    }
    c->rxlen += (size_t)n;
  }
}

// Reads a (multi-line) reply; returns its code, or -1. The last line goes to
// `last`; with `seen`, reports whether any line contained it (e.g. STARTTLS).
static int c_reply(conn_t *c, char *last, size_t cap, const char *want, bool *seen) {
  char line[512];
  for (int i = 0; i < 50; i++) {
    if (!c_line(c, line, sizeof(line))) return -1;
    if (want && seen && strstr(line, want)) *seen = true;
    if (strlen(line) >= 4 && line[3] == '-') continue;
    snprintf(last, cap, "%s", line);
    return atoi(line);
  }
  return -1;
}

static int c_cmd(conn_t *c, const char *cmd, int expect, const char *what) {
  char reply[256];
  if (cmd) {
    char buf[600];
    int n = snprintf(buf, sizeof(buf), "%s\r\n", cmd);
    if (n < 0 || n >= (int)sizeof(buf) || !c_write(c, buf, (size_t)n)) return -1;
  }
  int code = c_reply(c, reply, sizeof(reply), NULL, NULL);
  if (code < 0) return -1;
  if (code / 100 != expect / 100 || (expect % 100 && code != expect)) {
    snprintf(c->err, c->ecap, "%s refused: %.150s", what, reply);
    return -1;
  }
  return code;
}

static bool start_tls(conn_t *c, const char *host) {
#if defined(MBEDTLS_PSA_CRYPTO_C)
  psa_crypto_init();  // needed for TLS 1.3; safe to call again
#endif
  mbedtls_ssl_init(&c->ssl);
  mbedtls_ssl_config_init(&c->conf);
  mbedtls_entropy_init(&c->entropy);
  mbedtls_ctr_drbg_init(&c->drbg);
  c->tls = true;  // contexts initialised: freed in conn_close
  int r = mbedtls_ctr_drbg_seed(&c->drbg, mbedtls_entropy_func, &c->entropy, NULL, 0);
  if (!r) r = mbedtls_ssl_config_defaults(&c->conf, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM,
                                          MBEDTLS_SSL_PRESET_DEFAULT);
  if (!r) {
    mbedtls_ssl_conf_authmode(&c->conf, MBEDTLS_SSL_VERIFY_REQUIRED);
    mbedtls_ssl_conf_rng(&c->conf, mbedtls_ctr_drbg_random, &c->drbg);
    r = esp_crt_bundle_attach(&c->conf);
  }
  if (!r) r = mbedtls_ssl_setup(&c->ssl, &c->conf);
  if (!r) r = mbedtls_ssl_set_hostname(&c->ssl, host);
  if (r) {
    snprintf(c->err, c->ecap, "TLS set-up failed (-0x%04x)", (unsigned)-r);
    return false;
  }
  mbedtls_ssl_set_bio(&c->ssl, &c->fd, bio_send, bio_recv, NULL);
  while ((r = mbedtls_ssl_handshake(&c->ssl)) != 0) {
    if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) continue;
    uint32_t flags = mbedtls_ssl_get_verify_result(&c->ssl);
    if (flags && flags != (uint32_t)-1)
      snprintf(c->err, c->ecap, "the mail server's certificate was not accepted (flags 0x%lx)", (unsigned long)flags);
    else
      snprintf(c->err, c->ecap, "TLS handshake failed (-0x%04x); check server and port", (unsigned)-r);
    return false;
  }
  c->rxlen = 0;
  return true;
}

static void conn_close(conn_t *c) {
  if (c->tls) {
    mbedtls_ssl_close_notify(&c->ssl);
    mbedtls_ssl_free(&c->ssl);
    mbedtls_ssl_config_free(&c->conf);
    mbedtls_ctr_drbg_free(&c->drbg);
    mbedtls_entropy_free(&c->entropy);
  }
  if (c->fd >= 0) close(c->fd);
}

static bool tcp_connect(conn_t *c, const char *host, int port) {
  struct addrinfo hints = {.ai_family = AF_INET, .ai_socktype = SOCK_STREAM}, *res = NULL;
  char ps[8];
  snprintf(ps, sizeof(ps), "%d", port);
  if (getaddrinfo(host, ps, &hints, &res) != 0 || !res) {
    snprintf(c->err, c->ecap, "mail server %s not found", host);
    return false;
  }
  c->fd = socket(res->ai_family, res->ai_socktype, 0);
  if (c->fd < 0) {
    freeaddrinfo(res);
    snprintf(c->err, c->ecap, "no socket available");
    return false;
  }
  struct timeval tv = {.tv_sec = 20};
  setsockopt(c->fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  setsockopt(c->fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
  int r = connect(c->fd, res->ai_addr, res->ai_addrlen);
  freeaddrinfo(res);
  if (r != 0) {
    snprintf(c->err, c->ecap, "cannot connect to %s port %d", host, port);
    return false;
  }
  return true;
}

typedef struct {
  conn_t *c;
  int ok, failed;
} rcpt_ctx_t;

static void rcpt_cb(const char *addr, void *vctx) {
  rcpt_ctx_t *r = vctx;
  if (r->failed) return;
  char cmd[200];
  snprintf(cmd, sizeof(cmd), "RCPT TO:<%s>", addr);
  if (c_cmd(r->c, cmd, 250, "recipient") < 0) r->failed = 1;
  else r->ok++;
}

int smtp_send(const char *host, int port, const char *user, const char *pass, const char *from, const char *to,
              const char *msg, char *err, size_t ecap) {
  conn_t *c = calloc(1, sizeof(conn_t));
  if (!c) {
    snprintf(err, ecap, "out of memory");
    return -1;
  }
  c->fd = -1;
  c->err = err;
  c->ecap = ecap;
  err[0] = 0;
  int rc = -1;
  char ehlo[] = "EHLO sms-gateway";
  if (!tcp_connect(c, host, port)) goto out;
  if (port == 465 && !start_tls(c, host)) goto out;
  if (c_cmd(c, NULL, 220, "greeting") < 0) goto out;
  if (port != 465) {
    char reply[256];
    bool has_tls = false;
    if (!c_write(c, "EHLO sms-gateway\r\n", 18)) goto out;
    if (c_reply(c, reply, sizeof(reply), "STARTTLS", &has_tls) / 100 != 2) {
      snprintf(err, ecap, "EHLO refused: %.150s", reply);
      goto out;
    }
    if (!has_tls) {
      snprintf(err, ecap, "the server offers no STARTTLS on port %d; use port 465", port);
      goto out;
    }
    if (c_cmd(c, "STARTTLS", 220, "STARTTLS") < 0 || !start_tls(c, host)) goto out;
  }
  if (c_cmd(c, ehlo, 250, "EHLO") < 0) goto out;
  if (user[0]) {
    // AUTH PLAIN: base64("\0user\0password")
    size_t ul = strlen(user), pl = strlen(pass);
    unsigned char *raw = malloc(ul + pl + 2);
    sbuf_t b;
    sb_init(&b);
    if (raw) {
      raw[0] = 0;
      memcpy(raw + 1, user, ul);
      raw[ul + 1] = 0;
      memcpy(raw + ul + 2, pass, pl);
      sb_add(&b, "AUTH PLAIN ");
      sb_b64(&b, raw, ul + pl + 2, 0);
      memset(raw, 0, ul + pl + 2);
      free(raw);
    }
    char *cmd = sb_take(&b);
    int a = cmd ? c_cmd(c, cmd, 235, "login") : -1;
    if (cmd) {
      memset(cmd, 0, strlen(cmd));
      free(cmd);
    }
    if (a < 0) goto out;
  }
  char cmd[200];
  snprintf(cmd, sizeof(cmd), "MAIL FROM:<%s>", from);
  if (c_cmd(c, cmd, 250, "sender") < 0) goto out;
  rcpt_ctx_t r = {c, 0, 0};
  fwd_list_each(to, rcpt_cb, &r);
  if (r.failed) goto out;
  if (!r.ok) {
    snprintf(err, ecap, "no recipient address");
    goto out;
  }
  if (c_cmd(c, "DATA", 354, "DATA") < 0) goto out;
  if (!c_write(c, msg, strlen(msg)) || c_cmd(c, ".", 250, "message") < 0) goto out;
  c_cmd(c, "QUIT", 221, "QUIT");
  rc = 0;
out:
  conn_close(c);
  free(c);
  return rc;
}
