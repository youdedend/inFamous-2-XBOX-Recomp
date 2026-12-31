#include <stdio.h>
#include <string.h>

#include "../if2_boot_log.h"
#include "ps3emu/boot_log.h"

static char captured[8192];
static int calls;

void if2_boot_log_write(const char* text)
{
    ++calls;
    strncpy(captured, text ? text : "<null>", sizeof captured - 1);
    captured[sizeof captured - 1] = 0;
}

int main(void)
{
    ds_boot_log_c("[boot] value=%d text=%s", 42, "ok");
    if (calls != 1 || strcmp(captured, "[boot] value=42 text=ok") != 0) {
        fprintf(stderr, "boot log formatting failed: %s\n", captured);
        return 1;
    }
    ds_boot_log_c(NULL);
    if (calls != 1) {
        fputs("boot log accepted a null format\n", stderr);
        return 1;
    }
    puts("boot_log: PASS");
    return 0;
}
