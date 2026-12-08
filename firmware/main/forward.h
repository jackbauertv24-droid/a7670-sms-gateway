// Forwarding: every SMS saved on the board (and, if enabled, board events) is
// sent to each enabled channel: Telegram, email, webhook, ntfy.
//
// Nothing is lost: each channel keeps, in flash, the id of the last SMS it has
// delivered, so whatever arrived while the network or the service was down is
// sent afterwards, in order. Failures are retried with growing pauses (30 s up
// to 30 min); an SMS that still fails after 8 tries is skipped with an event.
#pragma once
#include <stdbool.h>
#include <stddef.h>

#include "cJSON.h"

void forward_start(void);
void forward_status_json(cJSON *root);
void forward_summary(char *out, size_t cap);
// Sends a test message on one channel ("tg", "em", "wh", "nt", "bk") at once, with
// the saved settings. Returns true if it was delivered; `msg` says what happened.
bool forward_test(const char *ch, char *msg, size_t cap);
// Lists the chats that wrote to the Telegram bot recently (to find the chat id).
// Returns an array of {id, name, type}, or NULL with the reason in err.
cJSON *forward_tg_chats(char *err, size_t ecap);
// Wakes the forwarding task (new SMS saved).
void forward_kick(void);
