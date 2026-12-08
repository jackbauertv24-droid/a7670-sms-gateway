// Connection watchdog: a board that has a network link but cannot actually reach
// the internet for 30 minutes restarts itself (at most once every 6 hours), so a
// fault like a broken DNS setting does not need someone at the board. If that
// happens within 24 hours of an update, it goes back to the previous firmware
// instead, and that build is skipped from then on.
#pragma once
#include <stddef.h>

void health_start(void);
// Real traffic succeeded (update check, log upload, forwarded message).
void health_ok(const char *what);
// Records that this build has just been installed (first start after an update).
void health_new_build(void);
// One line for reports.
void health_summary(char *out, size_t cap);
