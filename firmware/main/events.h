// Device events: notable things that happened (login result, uplink change,
// restart). Kept in a short RAM list for the admin page and, if enabled,
// forwarded like SMS.
//
// Two kinds, so phones are not flooded:
//  - alerts (event_alert): something the owner should know about now (SIM
//    problem, network lost, low battery, crash); forwarded at once.
//  - routine events (event_post): link changes, updates, restarts; by default
//    only counted into a summary that goes out with the daily status message.
#pragma once
#include <stdbool.h>
#include <stddef.h>

#include "cJSON.h"

void events_init(void);
void event_post(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void event_alert(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
// Alert whose `detail` (e.g. a device name, the summary) is appended only to the
// forwarded message, never to the device log, the admin list or reports.
void event_alert_detail(const char *detail, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
cJSON *events_json(void);
// The oldest event with an id above `after` (ids grow by one per event). Returns
// its id, or 0 if there is none; copies its text, forward-only detail, time and kind.
int events_next_after(int after, char *text, int tcap, char *detail, int dcap, long long *t, bool *alert);
// The routine events since the last call, grouped with counts, one per line
// ("6x Internet now via 4g (was wifi), last 09:14"); empty if none. Resets them.
void events_digest(char *out, size_t cap);
