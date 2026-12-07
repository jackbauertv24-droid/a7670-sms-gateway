// Status for the admin page and the diagnostics report (masked, so it can be
// shared): numbers, MAC addresses and Wi-Fi names never leave the board.
#pragma once
#include <stdbool.h>
#include <stddef.h>

#include "cJSON.h"

cJSON *status_json(void);
char *report_build(void);
void report_memory(char *line, size_t cap);
// Masks phone numbers, IMEI-like digit runs, MAC addresses and Wi-Fi names in place.
void report_redact(char *b);
// Why the board last restarted, in words ("power on", "crash (panic)", ...).
const char *report_reset_reason(void);
char *report_build_brief(const char *newlog, bool lost);
