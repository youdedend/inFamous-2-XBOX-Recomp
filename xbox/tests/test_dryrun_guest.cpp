#include "dryrun_guest.h"

#include <cstdio>
#include <cstdlib>

static int expect(const char* label, int actual, int expected)
{
    if (actual == expected) return 0;
    std::fprintf(stderr, "dryrun_guest: %s returned %d, expected %d\n",
                 label, actual, expected);
    return 1;
}

int main()
{
    int failures = 0;
#if !defined(IF2_UWP_DRYRUN) || IF2_UWP_DRYRUN != 1
    failures += expect("missing compile guard", if2_dryrun_guest_main(), 4);
#else
    // The host test uses the POSIX environment API; the UWP implementation
    // reads the same variable through the UCRT.
    unsetenv("IF2_UWP_DRYRUN");
    failures += expect("missing environment", if2_dryrun_guest_main(), 3);
    setenv("IF2_UWP_DRYRUN", "0", 1);
    failures += expect("disabled environment", if2_dryrun_guest_main(), 3);
    setenv("IF2_UWP_DRYRUN", "1", 1);
    failures += expect("enabled dry-run", if2_dryrun_guest_main(), 0);
#endif
    if (if2_guest_lifted_function_count() != 0) {
        std::fputs("dryrun_guest: synthetic table is not empty\n", stderr);
        ++failures;
    }
    if (failures) return 1;
    std::puts("dryrun_guest: PASS (guard, environment, empty lift count)");
    return 0;
}
