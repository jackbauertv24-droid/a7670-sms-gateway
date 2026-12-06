// Uploads masked diagnostics to a private GitHub repository, so the board can
// be diagnosed without anyone fetching a report by hand. A full report right
// after start (it carries the last crash, if any), then only the log lines
// that are new, every few minutes on Wi-Fi and less often on 4G. Phone
// numbers, IMEI, SIM ids, MAC addresses and Wi-Fi names are masked; SMS text
// is never logged.
#pragma once
#include <stddef.h>

#include "cJSON.h"

void logupload_start(void);
// Asks for a full report upload now.
void logupload_request(void);
// Asks for an upload of the new log lines now (not a full report).
void logupload_soon(void);
void logupload_status_json(cJSON *root);
void logupload_summary(char *out, size_t cap);
