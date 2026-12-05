/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "discmux.h"

#include <stdarg.h>

int dm_lang_en;
volatile long dm_cancel;
int dm_skip_errors;
dm_progress_fn dm_progress_hook;
static dm_log_fn log_hook;

void fmt_duration(char *buf, size_t sz, uint64_t s)
{
    snprintf(buf, sz, "%u:%02u:%02u",
             (unsigned)(s / 3600), (unsigned)(s / 60 % 60), (unsigned)(s % 60));
}

const char *lang_or_dash(const char *lang)
{
    return (lang && lang[0] && lang[0] != ' ') ? lang : "-";
}

void dm_set_hooks(dm_log_fn log, dm_progress_fn progress)
{
    log_hook = log;
    dm_progress_hook = progress;
}

void dm_log(const char *fmt, ...)
{
    char msg[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    if (log_hook) log_hook(msg);
    else fputs(msg, stderr);
}
