// Device log. Captures every ESP-IDF log line (all components) plus our own
// lines into a RAM ring that the admin page shows and reports include, while
// still printing to the USB serial console.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

void devlog_init(void);
void devlog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
// Copies the ring (oldest first) into a new malloc'd, NUL-terminated buffer.
char *devlog_dump(size_t *len);
// Copies what was logged after *pos (a running byte count, start with 0) and
// moves *pos to the end. *lost is set when older lines were already overwritten.
char *devlog_dump_since(uint64_t *pos, size_t *out_len, bool *lost);
