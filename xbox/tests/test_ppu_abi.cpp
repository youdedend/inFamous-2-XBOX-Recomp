#include <cstddef>
#include <cstdio>

// Rename only the synthetic type while including it, then include the runtime
// type under its real name.  This lets one TU compare the two contracts without
// redefining ppu_context.
#define ppu_context if2_ci_ppu_context
#include "../ppu_recomp.h"
#undef ppu_context
#undef PPU_CONTEXT_HAS_SC_RA
#include "ppu_context.h"

#define IF2_CHECK_LAYOUT(field) \
    static_assert(offsetof(if2_ci_ppu_context, field) == offsetof(ppu_context, field), \
                  "CI/runtime field offset mismatch: " #field)

static_assert(sizeof(if2_ci_ppu_context) == sizeof(ppu_context),
              "CI/runtime context size mismatch");
static_assert(alignof(if2_ci_ppu_context) == alignof(ppu_context),
              "CI/runtime context alignment mismatch");
IF2_CHECK_LAYOUT(gpr);
IF2_CHECK_LAYOUT(fpr);
IF2_CHECK_LAYOUT(vr);
IF2_CHECK_LAYOUT(cr);
IF2_CHECK_LAYOUT(lr);
IF2_CHECK_LAYOUT(ctr);
IF2_CHECK_LAYOUT(xer);
IF2_CHECK_LAYOUT(fpscr);
IF2_CHECK_LAYOUT(vscr);
IF2_CHECK_LAYOUT(cia);
IF2_CHECK_LAYOUT(thread_id);
IF2_CHECK_LAYOUT(reserve_addr);
IF2_CHECK_LAYOUT(reserve_value);
IF2_CHECK_LAYOUT(reserve_valid);
IF2_CHECK_LAYOUT(sc_ra);

int main()
{
    if2_ci_ppu_context ci{};
    ppu_context runtime{};
    ci.sc_ra = 0x12345678u;
    runtime.sc_ra = ci.sc_ra;
    if (runtime.sc_ra != 0x12345678u) {
        std::fputs("ppu_abi: sc_ra round-trip failed\n", stderr);
        return 1;
    }
    std::puts("ppu_abi: PASS (lifter/runtime layout and sc_ra)");
    return 0;
}
