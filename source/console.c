// This file is under the terms of the unlicense (https://github.com/DavidBuchanan314/ftpd/blob/master/LICENSE)

#define ENABLE_LOGGING 1
#include "console.h"
#include <arpa/inet.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* this is a lot easier when you have a real console */

int should_log = 0;

/* The log is opened with the device name spelled out. __appInit turns logging
 * on before libnx has set the default device ("/" the way main() sees it),
 * so a bare "/config/..." path fails there; "sdmc:/..." always resolves once
 * fsdevMountSdmc() has run. */
#define LOG_PATH "sdmc:/config/sys-ftpd/logs/ftpd.log"

void console_init(void)
{
}

void console_set_status(const char* fmt, ...)
{
}

/* Append one formatted line to the diagnostic log.
 *
 * The log file is opened and closed per line on purpose: it may be deleted or
 * rotated while the sysmodule runs, and holding it open keeps the SD card
 * allocation pinned. The previous version redirected newlib's stdout/stderr
 * to the log, which left those globals dangling after fclose and crashed the
 * whole sysmodule with a data abort the first time fopen failed (for example
 * when the SD card was busy or the handle table was full). Use a local FILE*
 * and skip the write when it could not be opened. */
static void print_to_log(const char* fmt, va_list ap)
{
    if (!should_log)
        return;

    FILE* log_file = fopen(LOG_PATH, "a");
    if (log_file == NULL)
        return;

    vfprintf(log_file, fmt, ap);
    fclose(log_file);
}

void console_print(const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    print_to_log(fmt, ap);
    va_end(ap);
}

void debug_print(const char* fmt, ...)
{
#ifdef ENABLE_LOGGING
    va_list ap;
    va_start(ap, fmt);
    print_to_log(fmt, ap);
    va_end(ap);
#else
    (void)fmt;
#endif
}

void console_render(void)
{
}
