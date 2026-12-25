#ifndef ISO_PATCH_LOG_H
#define ISO_PATCH_LOG_H

#include <wchar.h>

int run_command_capture(const wchar_t *cmdline, char *out_buf, int out_buf_size);
void log_msg(const wchar_t *fmt, ...);
void log_progress(int pct, const wchar_t *step);
void log_done(const wchar_t *path);
void log_err(const wchar_t *fmt, ...);

#endif
