// Minimal SMTP client: TLS from the start (port 465) or STARTTLS (587/25),
// AUTH PLAIN, server certificate checked against the built-in CA bundle.
#pragma once
#include <stddef.h>

// Sends `msg` (complete RFC 5322 message, CRLF line ends, no line starting
// with '.') from `from` to every address in the comma/semicolon list `to`.
// Returns 0 on success, or -1 with the reason (server reply included) in err.
int smtp_send(const char *host, int port, const char *user, const char *pass, const char *from, const char *to,
              const char *msg, char *err, size_t ecap);
