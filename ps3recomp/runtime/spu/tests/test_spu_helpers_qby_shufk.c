/* Exactness of two spu_helpers.h fast paths:
 *  1. the variable-count quadword byte rotates/shifts with table controls
 *     (rotqby, rotqbybi, shlqby, shlqbybi, rotqmby, rotqmbybi) against their
 *     byte-loop references, for every count word 0..1023 and random ones (the
 *     count fields' high bits must be ignored) on random quadwords;
 *  2. spu_shufb_k (a shufb whose control the lifter expects to be a literal)
 *     against spu_shufb_ref: for every literal control the register-cached
 *     lift of inFamous 2 emits (181 distinct values) plus 24 random ones with
 *     special selectors -- the control register holding exactly the literal
 *     (the folded fast path), the literal with one byte changed and a random
 *     control (the generic path), each with runtime (opaque) and
 *     compile-time-constant operands.
 * Build with any of /arch:AVX2, -msse4.1, -mssse3, plain SSE2, -DSPU_HELPERS_NO_SIMD:
 *   clang-cl /O2 -I.. -I../../../include /arch:AVX2 test_spu_helpers_qby_shufk.c */
#include "spu_helpers.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint64_t g_s = 0x2545F4914F6CDD1Dull;
static uint32_t rnd32(void) { g_s ^= g_s << 13; g_s ^= g_s >> 7; g_s ^= g_s << 17; return (uint32_t)(g_s >> 32); }
static u128 rq(void) { u128 r; for (int i = 0; i < 4; i++) r._u32[i] = rnd32(); return r; }
static long long g_bad, g_n;
static void check(const char* op, u128 got, u128 ref, u128 a, u128 b, u128 c) {
    g_n++;
    if (!memcmp(&got, &ref, 16)) return;
    if (g_bad++ < 20)
        printf("MISMATCH %s a=%08X%08X%08X%08X b=%08X%08X%08X%08X c=%08X%08X%08X%08X got=%08X%08X%08X%08X ref=%08X%08X%08X%08X\n", op,
               a._u32[0], a._u32[1], a._u32[2], a._u32[3], b._u32[0], b._u32[1], b._u32[2], b._u32[3],
               c._u32[0], c._u32[1], c._u32[2], c._u32[3], got._u32[0], got._u32[1], got._u32[2], got._u32[3],
               ref._u32[0], ref._u32[1], ref._u32[2], ref._u32[3]);
}
/* opaque: the compiler cannot see the value (as with a register loaded from local store) */
static u128 opq(u128 v) { volatile u128 t = v; return t; }

static void qby(void) {
    for (int k = 0; k < 4096 + 1024; k++) {
        u128 a = rq(), b = rq();
        if (k < 1024) b._u32[0] = (uint32_t)k; else if (k & 1) b._u32[0] = rnd32() & 0x3FFu;
        a = opq(a); b = opq(b);
        check("rotqby",    spu_rotqby(a, b),    spu_rotqby_ref(a, b),    a, b, b);
        check("rotqbybi",  spu_rotqbybi(a, b),  spu_rotqbybi_ref(a, b),  a, b, b);
        check("shlqby",    spu_shlqby(a, b),    spu_shlqby_ref(a, b),    a, b, b);
        check("shlqbybi",  spu_shlqbybi(a, b),  spu_shlqbybi_ref(a, b),  a, b, b);
        check("rotqmby",   spu_rotqmby(a, b),   spu_rotqmby_ref(a, b),   a, b, b);
        check("rotqmbybi", spu_rotqmbybi(a, b), spu_rotqmbybi_ref(a, b), a, b, b);
    }
    /* constant counts (folded table rows) */
#define QC(n) do { u128 a = opq(rq()), b = spu_splat_u32(n); \
        check("rotqby/k", spu_rotqby(a, b), spu_rotqby_ref(a, b), a, b, b); \
        check("shlqby/k", spu_shlqby(a, b), spu_shlqby_ref(a, b), a, b, b); \
        check("rotqmby/k", spu_rotqmby(a, b), spu_rotqmby_ref(a, b), a, b, b); \
        check("rotqbybi/k", spu_rotqbybi(a, b), spu_rotqbybi_ref(a, b), a, b, b); } while (0)
    QC(0); QC(1); QC(3); QC(4); QC(7); QC(8); QC(12); QC(15); QC(16); QC(17); QC(31); QC(32); QC(0xFFFFFFF0u); QC(0xFFFFFFFFu); QC(0x7Bu); QC(0x88u);
#undef QC
}

static u128 kq(uint32_t k0, uint32_t k1, uint32_t k2, uint32_t k3) { u128 r; r._u32[0] = k0; r._u32[1] = k1; r._u32[2] = k2; r._u32[3] = k3; return r; }
#define K(k0, k1, k2, k3) do { \
        const u128 kk = kq(k0, k1, k2, k3); \
        for (int rep = 0; rep < 16; rep++) { \
            u128 a = rq(), b = rq(), c = kk; \
            if (rep == 1) b = a;                                           /* same-source (splats) */ \
            if (rep >= 8 && rep < 12) c._u8[rnd32() & 15] ^= (uint8_t)(1u << (rnd32() & 7));   /* near miss */ \
            if (rep >= 12) c = rq();                                        /* any control */ \
            const u128 ref = spu_shufb_ref(a, b, c); \
            u128 oa = opq(a), ob = opq(b), oc = opq(c); \
            check("shufb_k", spu_shufb_k(oa, ob, oc, k0, k1, k2, k3), ref, a, b, c); \
            if (rep == 1) check("shufb_k/same", spu_shufb_k(oa, oa, oc, k0, k1, k2, k3), ref, a, b, c); \
            if (rep == 0) check("shufb_k/const-c", spu_shufb_k(oa, ob, kk, k0, k1, k2, k3), ref, a, b, c); \
            if (rep == 2) check("shufb_k/const-all", spu_shufb_k(kq(0x00112233u, 0x44556677u, 0x8899AABBu, 0xCCDDEEFFu), \
                                    kq(0x0F1E2D3Cu, 0x4B5A6978u, 0x8796A5B4u, 0xC3D2E1F0u), kk, k0, k1, k2, k3), \
                                spu_shufb_ref(kq(0x00112233u, 0x44556677u, 0x8899AABBu, 0xCCDDEEFFu), \
                                    kq(0x0F1E2D3Cu, 0x4B5A6978u, 0x8796A5B4u, 0xC3D2E1F0u), kk), a, b, kk); \
        } } while (0)
static void shufk(void) {
    K(0x08090A0Bu, 0x0C0D0E0Fu, 0x10111213u, 0x14151617u);
    K(0x04050607u, 0x08090A0Bu, 0x0C0D0E0Fu, 0x10111213u);
    K(0x00010203u, 0x10111213u, 0x04050607u, 0x14151617u);
    K(0x08090A0Bu, 0x18191A1Bu, 0x0C0D0E0Fu, 0x1C1D1E1Fu);
    K(0x00010203u, 0x00010203u, 0x00010203u, 0x00010203u);
    K(0x04050607u, 0x08090A0Bu, 0x00010203u, 0x0C0D0E0Fu);
    K(0x0C0D0E0Fu, 0x10111213u, 0x14151617u, 0x18191A1Bu);
    K(0x08090A0Bu, 0x00010203u, 0x04050607u, 0x0C0D0E0Fu);
    K(0x04050607u, 0x04050607u, 0x04050607u, 0x04050607u);
    K(0x00010203u, 0x04050607u, 0x18191A1Bu, 0x1C1D1E1Fu);
    K(0x04050607u, 0x14151617u, 0x00010203u, 0x10111213u);
    K(0x0C0D0E0Fu, 0x1C1D1E1Fu, 0x08090A0Bu, 0x18191A1Bu);
    K(0x00010203u, 0x04050607u, 0x10111213u, 0x14151617u);
    K(0x04050607u, 0x00010203u, 0x0C0D0E0Fu, 0x08090A0Bu);
    K(0x00010203u, 0x08090A0Bu, 0x14151617u, 0x1C1D1E1Fu);
    K(0x08090A0Bu, 0x08090A0Bu, 0x08090A0Bu, 0x08090A0Bu);
    K(0x04050607u, 0x80808080u, 0x0C0D0E0Fu, 0x80808080u);
    K(0x08090A0Bu, 0x0C0D0E0Fu, 0x18191A1Bu, 0x1C1D1E1Fu);
    K(0x08090A0Bu, 0x0C0D0E0Fu, 0x00010203u, 0x04050607u);
    K(0x18191A1Bu, 0x18191A1Bu, 0x18191A1Bu, 0x18191A1Bu);
    K(0x14151617u, 0x14151617u, 0x14151617u, 0x14151617u);
    K(0x10111213u, 0x10111213u, 0x10111213u, 0x10111213u);
    K(0x0C0D0E0Fu, 0x0C0D0E0Fu, 0x0C0D0E0Fu, 0x0C0D0E0Fu);
    K(0x00010203u, 0x08090A0Bu, 0x10111213u, 0x18191A1Bu);
    K(0x04050607u, 0x0C0D0E0Fu, 0x14151617u, 0x1C1D1E1Fu);
    K(0x1C1D1E1Fu, 0x1C1D1E1Fu, 0x1C1D1E1Fu, 0x1C1D1E1Fu);
    K(0x00010203u, 0x10111213u, 0x80808080u, 0x80808080u);
    K(0x00010203u, 0x10111213u, 0x1F1F1F1Fu, 0x1F1F1F1Fu);
    K(0x08090A0Bu, 0x18191A1Bu, 0x08090A0Bu, 0x18191A1Bu);
    K(0x80808080u, 0x80808080u, 0x00010203u, 0x10111213u);
    K(0x80800001u, 0x80800203u, 0x80800405u, 0x80800607u);
    K(0x04050607u, 0x04050607u, 0x0C0D0E0Fu, 0x0C0D0E0Fu);
    K(0x00010203u, 0x00010203u, 0x08090A0Bu, 0x08090A0Bu);
    K(0x0C0D0E0Fu, 0x14151617u, 0x10111213u, 0x18191A1Bu);
    K(0x08090A0Bu, 0x08090A0Bu, 0x0C0D0E0Fu, 0x0C0D0E0Fu);
    K(0x04050607u, 0x0C0D0E0Fu, 0x08090A0Bu, 0x10111213u);
    K(0x80808000u, 0x80808001u, 0x80808002u, 0x80808003u);
    K(0x80000102u, 0x80040506u, 0x8008090Au, 0x800C0D0Eu);
    K(0x14151617u, 0x00010203u, 0x1C1D1E1Fu, 0x08090A0Bu);
    K(0x10111213u, 0x10111213u, 0x14151617u, 0x14151617u);
    K(0x10111213u, 0x04050607u, 0x18191A1Bu, 0x0C0D0E0Fu);
    K(0x08091010u, 0x0A0B1010u, 0x0C0D1010u, 0x0E0F1010u);
    K(0x08090A0Bu, 0x0C0D0E0Fu, 0x08090A0Bu, 0x0C0D0E0Fu);
    K(0x03070B0Fu, 0x03070B0Fu, 0x03070B0Fu, 0x03070B0Fu);
    K(0x02031010u, 0x06071010u, 0x0A0B1010u, 0x0E0F1010u);
    K(0x00011011u, 0x1F1F1F1Fu, 0x1F1F1F1Fu, 0x1F1F1F1Fu);
    K(0x00011010u, 0x04051010u, 0x08091010u, 0x0C0D1010u);
    K(0x00011010u, 0x02031010u, 0x04051010u, 0x06071010u);
    K(0x18191A1Bu, 0x1C1D1E1Fu, 0x00010203u, 0x04050607u);
    K(0x04030201u, 0x00808080u, 0x80808080u, 0x80808080u);
    K(0x8080800Cu, 0x8080800Du, 0x8080800Eu, 0x8080800Fu);
    K(0x80808008u, 0x80808009u, 0x8080800Au, 0x8080800Bu);
    K(0x80808004u, 0x80808005u, 0x80808006u, 0x80808007u);
    K(0x10101000u, 0x10101001u, 0x10101002u, 0x10101003u);
    K(0x10100202u, 0x10100606u, 0x10100A0Au, 0x10100E0Eu);
    K(0x10100010u, 0x10100110u, 0x10100210u, 0x10100310u);
    K(0x0C0D0E0Fu, 0x08090A0Bu, 0x04050607u, 0x00010203u);
    K(0x04050607u, 0x04050607u, 0x14151617u, 0x14151617u);
    K(0x00100010u, 0x01110111u, 0x02120212u, 0x03130313u);
    K(0x00010203u, 0x00010203u, 0x10111213u, 0x10111213u);
    K(0x00000000u, 0x01010101u, 0x02020202u, 0x03030303u);
    K(0x80000102u, 0x8008090Au, 0x80101112u, 0x8018191Au);
    K(0x14151617u, 0x1C1D1E1Fu, 0x00010203u, 0x08090A0Bu);
    K(0x13808080u, 0x03178080u, 0x03071B80u, 0x03070B1Fu);
    K(0x10111213u, 0x18191A1Bu, 0x04050607u, 0x0C0D0E0Fu);
    K(0x80808080u, 0x80808080u, 0x80800001u, 0x80801011u);
    K(0x80808080u, 0x80808080u, 0x03070B0Fu, 0x13171B1Fu);
    K(0x80808080u, 0x0C0D0E0Fu, 0x1C1D1E1Fu, 0x80808080u);
    K(0x80808003u, 0x80808007u, 0x8080800Bu, 0x8080800Fu);
    K(0x80808002u, 0x80808006u, 0x8080800Au, 0x8080800Eu);
    K(0x80808001u, 0x80808005u, 0x80808009u, 0x8080800Du);
    K(0x80808000u, 0x80808004u, 0x80808008u, 0x8080800Cu);
    K(0x80800280u, 0x80800001u, 0x80800102u, 0x80808080u);
    K(0x80800001u, 0x80801011u, 0x80808080u, 0x80808080u);
    K(0x1F1F0203u, 0x1F1F0607u, 0x1F1F1213u, 0x1F1F1617u);
    K(0x1F1F0001u, 0x1F1F0405u, 0x1F1F1011u, 0x1F1F1415u);
    K(0x1F1F0001u, 0x1F1F0203u, 0x1F1F1011u, 0x1F1F1213u);
    K(0x1C1D1E1Fu, 0x04050607u, 0x08090A0Bu, 0x80808080u);
    K(0x04050607u, 0x08090A0Bu, 0x14151617u, 0x18191A1Bu);
    K(0x04050607u, 0x00010203u, 0x04050607u, 0x00010203u);
    K(0x03070B0Fu, 0x13171B1Fu, 0x80808080u, 0x80808080u);
    K(0x02030405u, 0x12131415u, 0x80808080u, 0x80808080u);
    K(0x00010203u, 0x10111213u, 0x00000000u, 0x00000000u);
    K(0x00010203u, 0x04050607u, 0x08090A0Bu, 0x1C1D1E1Fu);
    K(0x00010203u, 0x04050607u, 0x08090A0Bu, 0x10111213u);
    K(0x00010203u, 0x04050607u, 0x00010203u, 0x04050607u);
    K(0x80808080u, 0x80808080u, 0x08090A0Bu, 0x18191A1Bu);
    K(0x80808080u, 0x80808080u, 0x02030405u, 0x12131415u);
    K(0x80808001u, 0x80808009u, 0x80808011u, 0x80808019u);
    K(0x08090A0Bu, 0x18191A1Bu, 0x80808080u, 0x80808080u);
    K(0x08090A0Bu, 0x10111213u, 0x14151617u, 0x18191A1Bu);
    K(0x04050607u, 0x08090A0Bu, 0x10111213u, 0x14151617u);
    K(0x00100111u, 0x04140515u, 0x08180919u, 0x0C1C0D1Du);
    K(0x00011011u, 0x04051415u, 0x08091819u, 0x0C0D1C1Du);
    K(0x00010203u, 0x0C0D0E0Fu, 0x04050607u, 0x08090A0Bu);
    K(0x80808008u, 0x8080800Au, 0x8080800Cu, 0x8080800Eu);
    K(0x80808003u, 0x8080800Bu, 0x80808013u, 0x8080801Bu);
    K(0x80808002u, 0x8080800Au, 0x80808012u, 0x8080801Au);
    K(0x80808000u, 0x80808002u, 0x80808004u, 0x80808006u);
    K(0x80800809u, 0x80800E0Fu, 0x80801415u, 0x80801A1Bu);
    K(0x80800809u, 0x80800A0Bu, 0x80800C0Du, 0x80800E0Fu);
    K(0x80800203u, 0x80800607u, 0x80800A0Bu, 0x80800E0Fu);
    K(0x80800001u, 0x80800607u, 0x80800C0Du, 0x80801213u);
    K(0x80800001u, 0x80800405u, 0x80800809u, 0x80800C0Du);
    K(0x1C1D1E1Fu, 0x00010203u, 0x14151617u, 0x08090A0Bu);
    K(0x18191A1Bu, 0x10111213u, 0x04050607u, 0x0C0D0E0Fu);
    K(0x18191A1Bu, 0x04050607u, 0x10111213u, 0x0C0D0E0Fu);
    K(0x14151617u, 0x08090A0Bu, 0x1C1D1E1Fu, 0x00010203u);
    K(0x14151617u, 0x08090A0Bu, 0x10111213u, 0x0C0D0E0Fu);
    K(0x10111213u, 0x14151617u, 0x08090A0Bu, 0x0C0D0E0Fu);
    K(0x10111213u, 0x0C0D0E0Fu, 0x18191A1Bu, 0x04050607u);
    K(0x0C0D0E0Fu, 0x10111213u, 0x04050607u, 0x18191A1Bu);
    K(0x0A0B0C0Du, 0x10111213u, 0x16171819u, 0x1C1D1E1Fu);
    K(0x090A0B0Cu, 0x0D0E0F10u, 0x11121314u, 0xC0C0C0C0u);
    K(0x08091819u, 0x0A0B1A1Bu, 0x0C0D1C1Du, 0x0E0F1E1Fu);
    K(0x08090A0Bu, 0x14151617u, 0x00010203u, 0x1C1D1E1Fu);
    K(0x08090A0Bu, 0x0C0D0E0Fu, 0x1C1D1E1Fu, 0xC0C0C0C0u);
    K(0x08090A0Bu, 0x0C0D0E0Fu, 0x14151617u, 0xC0C0C0C0u);
    K(0x08090A0Bu, 0x0C0D0E0Fu, 0x10111213u, 0x80808080u);
    K(0x08090A0Bu, 0x08090A0Bu, 0x08090A0Bu, 0x18191A1Bu);
    K(0x08090A0Bu, 0x08090A0Bu, 0x08090A0Bu, 0x14151617u);
    K(0x08090A0Bu, 0x08090A0Bu, 0x08090A0Bu, 0x10111213u);
    K(0x08090A0Bu, 0x04050607u, 0x0C0D0E0Fu, 0x00010203u);
    K(0x04050607u, 0x18191A1Bu, 0x0C0D0E0Fu, 0x10111213u);
    K(0x04050607u, 0x14151617u, 0x0C0D0E0Fu, 0x1C1D1E1Fu);
    K(0x04050607u, 0x10111213u, 0x0C0D0E0Fu, 0x18191A1Bu);
    K(0x04050607u, 0x0C0D0E0Fu, 0x04050607u, 0x08090A0Bu);
    K(0x04050607u, 0x0C0D0E0Fu, 0x00010203u, 0x08090A0Bu);
    K(0x04050607u, 0x08090A0Bu, 0x14151617u, 0x1C1D1E1Fu);
    K(0x04050607u, 0x08090A0Bu, 0x0C0D0E0Fu, 0x0C0D0E0Fu);
    K(0x02030405u, 0x08090A0Bu, 0x0E0F1011u, 0x14151617u);
    K(0x00011011u, 0x02031213u, 0x04051415u, 0x06071617u);
    K(0x00010203u, 0x1C1D1E1Fu, 0x08090A0Bu, 0x14151617u);
    K(0x00010203u, 0x14151617u, 0x08090A0Bu, 0x1C1D1E1Fu);
    K(0x00010203u, 0x10111213u, 0x08090A0Bu, 0x18191A1Bu);
    K(0x00010203u, 0x0C0D0E0Fu, 0x10111213u, 0x18191A1Bu);
    K(0x00010203u, 0x08090A0Bu, 0x04050607u, 0x0C0D0E0Fu);
    K(0x00010203u, 0x08090A0Bu, 0x00010203u, 0x0C0D0E0Fu);
    K(0x00010203u, 0x04050607u, 0x18191A1Bu, 0xC0C0C0C0u);
    K(0x00010203u, 0x04050607u, 0x10111213u, 0xC0C0C0C0u);
    K(0x00010203u, 0x04050607u, 0x10111213u, 0x0C0D0E0Fu);
    K(0x00010203u, 0x04050607u, 0x08090A0Bu, 0xC0C0C0C0u);
    K(0x00010203u, 0x04050607u, 0x08090A0Bu, 0x0C0D0E0Fu);
    K(0x00010203u, 0x00010203u, 0x00010203u, 0x10111213u);
    K(0x00001100u, 0x00000F10u, 0x00001011u, 0x00000000u);
    K(0x00000800u, 0x00000607u, 0x00000708u, 0x00000000u);
    K(0x00000500u, 0x00000304u, 0x00000405u, 0x00000000u);
    K(0x00000200u, 0x00000001u, 0x00000102u, 0x00000000u);
    K(0x80808004u, 0x05060707u, 0x80808080u, 0x80808080u);
    K(0x80808002u, 0x80808080u, 0x80808080u, 0x80808080u);
    K(0x80800001u, 0x80800203u, 0x80801415u, 0x80801617u);
    K(0x80031380u, 0x80071780u, 0x800B1B80u, 0x800F1F80u);
    K(0x18191A1Bu, 0x80808080u, 0x80808080u, 0x80808080u);
    K(0x14151617u, 0x80808080u, 0x1C1D1E1Fu, 0x80808080u);
    K(0x14151617u, 0x1C1D1E1Fu, 0x04050607u, 0x08090A0Bu);
    K(0x13808003u, 0x17808007u, 0x1B80800Bu, 0x1F80800Fu);
    K(0x10111213u, 0x18191A1Bu, 0x00010203u, 0x0C0D0E0Fu);
    K(0x10101010u, 0x10101010u, 0x10101010u, 0x00010203u);
    K(0x10010213u, 0x14050617u, 0x18090A1Bu, 0x1C0D0E1Fu);
    K(0x0C0D0E0Fu, 0x10111213u, 0x14151617u, 0x80808080u);
    K(0x0C0D0E0Fu, 0x0C0D0E0Fu, 0x1C1D1E1Fu, 0x1C1D1E1Fu);
    K(0x08090A0Bu, 0x80808080u, 0x80808080u, 0x80808080u);
    K(0x08090A0Bu, 0x18198888u, 0x0C0D0E0Fu, 0x1C1D8888u);
    K(0x08090A0Bu, 0x08090A0Bu, 0x18191A1Bu, 0x18191A1Bu);
    K(0x08090A0Bu, 0x00010203u, 0x18191A1Bu, 0x10111213u);
    K(0x04050607u, 0x0C0D0E0Fu, 0x14151617u, 0x18191A1Bu);
    K(0x04050607u, 0x08090A0Bu, 0x10111213u, 0x18191A1Bu);
    K(0x04050607u, 0x08090A0Bu, 0x0C0D0E0Fu, 0x80808080u);
    K(0x04050607u, 0x08090A0Bu, 0x04050607u, 0x08090A0Bu);
    K(0x04040404u, 0x05050505u, 0x06060606u, 0x07070707u);
    K(0x03808080u, 0x07808080u, 0x0B808080u, 0x0F808080u);
    K(0x03030303u, 0x07070707u, 0x0B0B0B0Bu, 0x0F0F0F0Fu);
    K(0x01010101u, 0x05050505u, 0x09090909u, 0x0D0D0D0Du);
    K(0x00080109u, 0x020A030Bu, 0x040C050Du, 0x060E070Fu);
    K(0x00010203u, 0x10118080u, 0x04050607u, 0x14158080u);
    K(0x00010203u, 0x10111213u, 0x14151617u, 0x18191A1Bu);
    K(0x00010203u, 0x0C0D0E0Fu, 0x14151617u, 0x1C1D1E1Fu);
    K(0x00010203u, 0x0C0D0E0Fu, 0x00010203u, 0x0C0D0E0Fu);
    K(0x00010203u, 0x08090A0Bu, 0x10111213u, 0x1C1D1E1Fu);
    K(0x00010203u, 0x04050607u, 0x10111213u, 0x80808080u);
    K(0x00000202u, 0x04040606u, 0x08080A0Au, 0x0C0C0E0Eu);
    K(0xA6031796u, 0x1A050719u, 0xA21A130Cu, 0x04EDF413u);
    K(0x94D712AAu, 0xFD93D91Du, 0x11CFE2F6u, 0x9DB7BF19u);
    K(0xF2A3EA18u, 0x050EAE12u, 0xDE8DE59Au, 0x19B59C03u);
    K(0x9901A6DDu, 0x9DFA13D7u, 0x1E0D0110u, 0xB90E191Fu);
    K(0xC7B1D905u, 0x0EB4FA9Eu, 0x0C1BF605u, 0x08A51601u);
    K(0x08870DC2u, 0x8F1D840Bu, 0xA48F1EB0u, 0x9990B31Cu);
    K(0xB308F1BDu, 0xB6A7091Du, 0x19A9D6DBu, 0x05F5E212u);
    K(0x0E100BC2u, 0xFE050B11u, 0x1004821Au, 0x020AB3B4u);
    K(0xAD84020Cu, 0x9BE4BAA3u, 0x16921BE1u, 0x0F1D11DDu);
    K(0x14B78095u, 0x1197A402u, 0x13A71412u, 0x1B0EA2E0u);
    K(0x031F1DF9u, 0x04BB1F1Eu, 0x0CC183FCu, 0xB7C91D0Cu);
    K(0x8493110Du, 0xC308BB1Fu, 0x80E7EA18u, 0x80158310u);
    K(0x19ED0303u, 0xC4B0870Du, 0x1A12ABD7u, 0xC1BD1E0Au);
    K(0x0DD51B0Fu, 0x97DE8518u, 0xC5FF1705u, 0xE61B881Eu);
    K(0xE41C0E06u, 0x0289C007u, 0xB110CD11u, 0x1EE9031Fu);
    K(0xBABAD617u, 0x000D13B8u, 0x9BB91A19u, 0xA403F307u);
    K(0x1588DF1Cu, 0x94D9B5CFu, 0x8CDFD287u, 0x0F888F90u);
    K(0xC5C31104u, 0xF9C0A182u, 0xBCF5B2BFu, 0x88A99205u);
    K(0xFF0B1ACBu, 0xC4101C0Fu, 0xB0E50F1Du, 0x001C1203u);
    K(0x041C06DEu, 0x0910D3AFu, 0x041F9909u, 0xC5CECF1Au);
    K(0xB219A897u, 0x17080917u, 0x160A1813u, 0x1E180E1Eu);
    K(0x02180989u, 0xE3EBECF2u, 0x0B1F1C1Eu, 0xA01B1C95u);
    K(0x8D08071Fu, 0x90A81110u, 0xBC170BD3u, 0x0ADCC0C3u);
    K(0xA5940EC0u, 0x14A6EAA1u, 0x0E809BE9u, 0xB41E001Cu);
}
#undef K

int main(void) {
    qby();
    printf("qby: %lld checks, %lld mismatches\n", g_n, g_bad);
    shufk();
    printf("+shufb_k: %lld checks, %lld mismatches\n", g_n, g_bad);
    printf("%s\n", g_bad ? "FAIL" : "PASS");
    return g_bad != 0;
}
