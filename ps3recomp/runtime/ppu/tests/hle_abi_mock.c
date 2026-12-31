/*
 * ps3recomp - mock HLE handlers for test_hle_abi.cpp.
 *
 * gen_hle_nids.py scans this file exactly as it scans libs/**: every
 * definition below whose prototype has a float/double parameter or result (or
 * more than eight parameters) must come out as an ELFv1 thunk registered with
 * ps3_hle_register_abi, every other one as a plain ps3_hle_register. Each
 * handler records what it received so the test can check the marshalling.
 * The shapes copy the real ones they stand for (named in each comment).
 */
#include "ps3emu/ps3types.h"
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus   /* run_test_hle_abi.py may build everything as C++ */
extern "C" {
#endif

typedef u32 CellMockPortId;                       /* scalar typedef (cellVoice) */
typedef enum { MOCK_E0 = 0, MOCK_E1 = 7 } CellMockEnum;
typedef struct CellMockFont { u32 x; } CellMockFont;
typedef void (*CellMockCallback)(u32 a);

/* What the last mock call received. */
u64    g_mock_i[12];
double g_mock_f[16];
int    g_mock_calls;
char   g_mock_last[48];

static void mock_note(const char* name)
{
    g_mock_calls++;
    strncpy(g_mock_last, name, sizeof g_mock_last - 1);
    g_mock_last[sizeof g_mock_last - 1] = 0;
}

/* cellVideoOutSetGamma(u32 videoOut, float gamma): r3, f1 (r4 skipped). */
s32 cellMockSetGamma(u32 videoOut, float gamma)
{
    mock_note("cellMockSetGamma");
    g_mock_i[0] = videoOut; g_mock_f[0] = gamma;
    return -5;   /* negative: r3 must be sign-extended */
}

/* cellFontRenderCharGlyphImage: r3 r4 r5 f1 f2 r8 r9. */
s32 cellMockGlyph(CellMockFont* font, u32 code, void* surface, float x, float y,
                  void* metrics, void* image)
{
    mock_note("cellMockGlyph");
    g_mock_i[0] = (u64)(uintptr_t)font; g_mock_i[1] = code;
    g_mock_i[2] = (u64)(uintptr_t)surface;
    g_mock_f[0] = x; g_mock_f[1] = y;
    g_mock_i[3] = (u64)(uintptr_t)metrics; g_mock_i[4] = (u64)(uintptr_t)image;
    return 0;
}

/* The ELFv1 supplement's Figure 3-18 order, with our scalar types:
 * c -> r3, ff -> f1, d -> r5, gg -> f2, e -> r7. */
s32 cellMockMixed(s32 c, double ff, s32 d, float gg, s32 e)
{
    mock_note("cellMockMixed");
    g_mock_i[0] = (u64)(s64)c; g_mock_f[0] = ff; g_mock_i[1] = (u64)(s64)d;
    g_mock_f[1] = gg; g_mock_i[2] = (u64)(s64)e;
    return 0;
}

/* cellRescAdjustAspectRatio(float, float): f1, f2. */
s32 cellMockTwoFloats(float h, float v)
{
    mock_note("cellMockTwoFloats");
    g_mock_f[0] = h; g_mock_f[1] = v;
    return 0;
}

/* cellVoiceSetVolume(CellVoicePortId, float): typedef'd scalar, then f1. */
s32 cellMockTypedef(CellMockPortId port, float volume)
{
    mock_note("cellMockTypedef");
    g_mock_i[0] = port; g_mock_f[0] = volume;
    return 0;
}

/* An enum and a function-pointer typedef next to a float. */
s32 cellMockEnumCb(CellMockEnum e, CellMockCallback cb, float f)
{
    mock_note("cellMockEnumCb");
    g_mock_i[0] = (u64)e; g_mock_i[1] = (u64)(uintptr_t)cb; g_mock_f[0] = f;
    return 0;
}

/* Results in f1. */
float cellMockRetFloat(float a, float b)
{
    mock_note("cellMockRetFloat");
    g_mock_f[0] = a; g_mock_f[1] = b;
    return a * b;
}

double cellMockRetDouble(u32 n, double a)
{
    mock_note("cellMockRetDouble");
    g_mock_i[0] = n; g_mock_f[0] = a;
    return a * 2.0 + n;
}

/* A void result: r3 must be left alone. */
void cellMockVoidFloat(float v)
{
    mock_note("cellMockVoidFloat");
    g_mock_f[0] = v;
}

/* Fourteen floats: f1..f13, then the 14th from its save-area doubleword. */
s32 cellMockFourteen(float a0, float a1, float a2, float a3, float a4, float a5,
                     float a6, float a7, float a8, float a9, float a10, float a11,
                     float a12, double a13)
{
    mock_note("cellMockFourteen");
    g_mock_f[0] = a0; g_mock_f[1] = a1; g_mock_f[2] = a2; g_mock_f[3] = a3;
    g_mock_f[4] = a4; g_mock_f[5] = a5; g_mock_f[6] = a6; g_mock_f[7] = a7;
    g_mock_f[8] = a8; g_mock_f[9] = a9; g_mock_f[10] = a10; g_mock_f[11] = a11;
    g_mock_f[12] = a12; g_mock_f[13] = a13;
    return 0;
}

/* Nine integers and a float past slot 8: the 9th integer comes from the
 * save area (r1+0x70), the float still from f1. */
s32 cellMockNinePlusFloat(u32 a0, u32 a1, u32 a2, u32 a3, u32 a4, u32 a5,
                          u32 a6, u32 a7, u32 a8, float f)
{
    mock_note("cellMockNinePlusFloat");
    g_mock_i[0] = a0; g_mock_i[1] = a1; g_mock_i[2] = a2; g_mock_i[3] = a3;
    g_mock_i[4] = a4; g_mock_i[5] = a5; g_mock_i[6] = a6; g_mock_i[7] = a7;
    g_mock_i[8] = a8; g_mock_f[0] = f;
    return 0;
}

/* cellGcmSetZcull: twelve integer parameters, no float -- 9th..12th from the
 * save area. */
s32 cellMockTwelve(u8 index, u32 a1, u32 a2, u32 a3, u32 a4, u32 a5, u32 a6,
                   u32 a7, u32 a8, u32 a9, u32 a10, u32 a11)
{
    mock_note("cellMockTwelve");
    g_mock_i[0] = index; g_mock_i[1] = a1; g_mock_i[2] = a2; g_mock_i[3] = a3;
    g_mock_i[4] = a4; g_mock_i[5] = a5; g_mock_i[6] = a6; g_mock_i[7] = a7;
    g_mock_i[8] = a8; g_mock_i[9] = a9; g_mock_i[10] = a10; g_mock_i[11] = a11;
    return 0;
}

/* A raw function-pointer parameter (its own commas inside the parentheses)
 * before a float: three parameters, r3 / f1 / r5 -- not five. */
s32 cellMockFnPtrFloat(void (*cb)(u32 a, u32 b), float f, u32 n)
{
    mock_note("cellMockFnPtrFloat");
    g_mock_i[0] = (u64)(uintptr_t)cb; g_mock_f[0] = f; g_mock_i[1] = n;
    return 0;
}

/* Integer-only, eight or fewer: stays on the integer adapter. */
s32 cellMockIntOnly(u32 a, u32 b)
{
    mock_note("cellMockIntOnly");
    g_mock_i[0] = a; g_mock_i[1] = b;
    return 0;
}

/* A float POINTER is an integer argument (the guest address). */
s32 cellMockFloatPtr(u32 a, float* out)
{
    mock_note("cellMockFloatPtr");
    g_mock_i[0] = a; g_mock_i[1] = (u64)(uintptr_t)out;
    return 0;
}

#ifdef __cplusplus
}
#endif
