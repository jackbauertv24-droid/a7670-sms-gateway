// "Last moments" log: the newest device-log lines are saved to flash every
// 15 s, so after a power loss (which wipes the RAM log) the first report
// shows what the board and modem were doing right before it.
#pragma once
#include <stddef.h>

// Call once after the storage is mounted: keeps the previous start's file.
void lastlog_start(void);
// The last `max` bytes the previous start saved (malloc'd), or NULL.
char *lastlog_previous_tail(size_t max);
