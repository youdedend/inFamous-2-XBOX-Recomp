// Public CI-only guest-free dry run.  The empty registration table is linked
// from ppu_recomp_stub.c; no PS3 guest code is executed in this mode.
#include "dryrun_guest.h"
#include "ppu_recomp.h"

#include <cstdlib>
#include <cstring>

extern "C" int if2_dryrun_guest_main(void) {
#if !defined(IF2_UWP_DRYRUN) || IF2_UWP_DRYRUN != 1
    return 4; // The target was not built with the explicit guest-free guard.
#else
    const char* mode = std::getenv("IF2_UWP_DRYRUN");
    if (!mode || std::strcmp(mode, "1") != 0) return 3;
    // A non-empty table means this is a real-lift build, not a public dry run.
    if (function_table_count != 0) return 5;
    // Success means only that the shell, environment, and diagnostics path
    // completed.  It is not a claim that a PS3 guest was executed.
    return 0;
#endif
}

extern "C" uint64_t if2_guest_lifted_function_count(void) {
    return function_table_count;
}
