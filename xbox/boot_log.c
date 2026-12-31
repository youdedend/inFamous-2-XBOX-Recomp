/* AppContainer-safe boot diagnostics.  The shell owns durable storage; this
 * translation unit only formats and forwards one complete line. */
#include "ps3emu/boot_log.h"
#include "if2_boot_log.h"

#include <stdarg.h>
#include <stdio.h>

#ifdef PS3RECOMP_UWP
void ds_boot_log_c(const char* fmt, ...)
{
    char line[4096];
    va_list args;
    if (!fmt) return;
    va_start(args, fmt);
    vsnprintf(line, sizeof line, fmt, args);
    va_end(args);
    line[sizeof line - 1] = '\0';
    if2_boot_log_write(line);
}
#endif
