/* Public CI-only dry-run stub. The real generated lift supplies these declarations.
 * No guest code is registered in this table. */
#include "ppu_recomp.h"

/* Empty function table: the CI build links but runs no lifted code. */
const func_entry function_table[] = {
    /* sentinel terminator (not counted) */
    { 0, NULL, NULL }
};
const uint64_t function_table_count = 0;
