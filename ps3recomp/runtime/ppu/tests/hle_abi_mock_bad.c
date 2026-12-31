/*
 * ps3recomp - prototypes gen_hle_nids.py must REFUSE (test_hle_abi.cpp runs
 * the generator on this file and expects exit status 1 naming both): a float
 * next to an aggregate passed by value, and a float in a varargs function.
 * Neither can be marshalled by the ELFv1 thunk, and falling back to the
 * integer adapter would hand the handler garbage without a word.
 * Never compiled.
 */
#include "ps3emu/ps3types.h"

typedef struct CellMockVec { float x, y; } CellMockVec;

s32 cellMockBadStruct(CellMockVec v, float f)
{
    (void)v; (void)f;
    return 0;
}

s32 cellMockBadVarargs(float f, ...)
{
    (void)f;
    return 0;
}
