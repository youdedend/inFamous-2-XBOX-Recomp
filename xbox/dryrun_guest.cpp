// Round 1 guest entry stub.  It deliberately has no ps3recomp or game src/
// dependency: Round 2 replaces this translation unit with the real runtime.
#include "dryrun_guest.h"

#include <cstdlib>
#include <cstring>

extern "C" int if2_dryrun_guest_main(void) {
#if !defined(IF2_UWP_DRYRUN) || IF2_UWP_DRYRUN != 1
    return 4; // The target was not built with the explicit guest-free guard.
#else
    const char* mode = std::getenv("IF2_UWP_DRYRUN");
    if (!mode || std::strcmp(mode, "1") != 0) return 3;
    // A successful stub means only that the shell, environment, and diagnostics
    // path completed.  It is not a claim that a PS3 guest was executed.
    return 0;
#endif
}

extern "C" uint64_t if2_guest_lifted_function_count(void) { return 0; }
