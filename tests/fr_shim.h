// File-call shims for test_filerepl.c: every call is a numbered step. At step
// `fr_crash_at` the process ends at once (a power cut: unflushed stdio buffers are
// lost); at step `fr_fail_at` the call fails. rename() behaves like SPIFFS: it fails
// when the target exists.
#pragma once
#include <stdio.h>

extern int fr_step, fr_crash_at, fr_fail_at;
int shim_fputs(const char *s, FILE *f);
int shim_fflush(FILE *f);
int shim_fsync(int fd);
int shim_fclose(FILE *f);
int shim_unlink(const char *p);
int shim_rename(const char *a, const char *b);

#define FR_FPUTS shim_fputs
#define FR_FFLUSH shim_fflush
#define FR_FSYNC shim_fsync
#define FR_FCLOSE shim_fclose
#define FR_UNLINK shim_unlink
#define FR_RENAME shim_rename
