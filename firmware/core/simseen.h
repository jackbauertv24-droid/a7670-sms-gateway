// Remembers which SIM messages are already saved on the board, so a message that
// stays on the SIM (removal switched off, or AT+CMGD failed) is not saved and
// forwarded again on every check.
//
// A message is identified by a fingerprint of what the network delivered: sender,
// service-centre time stamp (to the second), text, and for a multipart message its
// reference and part number. The last SIMSEEN_N fingerprints are kept (more than
// any SIM holds), saved in flash by the caller as a blob.
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define SIMSEEN_N 256

typedef struct {
  uint32_t fp[SIMSEEN_N];
  uint16_t next;  // where the next fingerprint goes (oldest is overwritten)
  uint16_t used;
} simseen_t;

// ref < 0 for a single message; ref -2 with the raw PDU as text for undecodable ones.
uint32_t simseen_fp(const char *sender, const char *timestamp, const char *text, int ref, int part);
bool simseen_has(const simseen_t *s, uint32_t fp);
void simseen_add(simseen_t *s, uint32_t fp);  // no-op if already there
// Checks a blob loaded from flash; resets it if it is not a valid simseen_t.
void simseen_check(simseen_t *s, unsigned blob_len);
