/*
 * ps3recomp - RSX guest vertex fetch (see rsx_vertex_fetch.h)
 */
#include "rsx_vertex_fetch.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#if defined(__SSE4_1__) || defined(__AVX__)
#include <smmintrin.h>
#define RSX_VF_SSE41 1
#else
#define RSX_VF_SSE41 0
#endif
/* The AVX2 loop of rsx_vhash64x: compiled with a target attribute, run only
 * when the CPU and OS have AVX2 (rsx_vh_avx2_ok). */
#if RSX_VF_SSE41 && (defined(__clang__) || defined(__GNUC__)) && (defined(__x86_64__) || defined(_M_X64))
#define RSX_VH_AVX2 1
#include <immintrin.h>
#if defined(_MSC_VER)
#include <intrin.h>
#else
#include <cpuid.h>
#endif
#else
#define RSX_VH_AVX2 0
#endif
/* A condition that is data, not control flow: ask for a select, not a branch. */
#if defined(__has_builtin)
#if __has_builtin(__builtin_unpredictable)
#define RSX_VF_UNPREDICTABLE(c) __builtin_unpredictable((long)(c))
#endif
#endif
#ifndef RSX_VF_UNPREDICTABLE
#define RSX_VF_UNPREDICTABLE(c) (c)
#endif

float rsx_rd_bef(const u8* p)
{
    u32 w; memcpy(&w, p, 4);
    w = ((w >> 24) & 0xFFu) | ((w >> 8) & 0xFF00u) |
        ((w << 8) & 0xFF0000u) | ((w << 24) & 0xFF000000u);
    float f; memcpy(&f, &w, 4); return f;
}

float rsx_rd_half_be(const u8* p)
{
    u16 h = (u16)((p[0] << 8) | p[1]);
    u32 sgn = (h >> 15) & 1u, exp = (h >> 10) & 0x1Fu, man = h & 0x3FFu, f;
    if (exp == 0)        f = sgn << 31;
    else if (exp == 31)  f = (sgn << 31) | 0x7F800000u | (man << 13);
    else                 f = (sgn << 31) | ((exp - 15u + 127u) << 23) | (man << 13);
    float o; memcpy(&o, &f, 4); return o;
}

/* VP_NOFREQ: instancing kill-switch (shared by the per-attribute and the
 * planned fetch, so both always agree). */
static int rsx_vf_nofreq(void)
{
    static int nofreq = -1;
    if (nofreq < 0) nofreq = getenv("VP_NOFREQ") ? 1 : 0;
    return nofreq;
}

void rsx_fetch_attrib(const rsx_state* st, int idx, u32 vi, float out[4])
{
    /* A disabled attribute array feeds the CONSTANT vertex attribute register
     * (NV4097_SET_VERTEX_DATA4F_M), not zero -- same rule as glColor4f with
     * the colour array off. Defaulting these to black multiplied Rubber
     * Ducky's duck texture away in the fragment program. Components the array
     * does not supply (size < 4) keep the register's value too. */
    out[0] = st->vertex_data4f[idx][0];
    out[1] = st->vertex_data4f[idx][1];
    out[2] = st->vertex_data4f[idx][2];
    out[3] = st->vertex_data4f[idx][3];

    const rsx_vertex_attrib* a = &st->vertex_attribs[idx];
    if (!a->enabled || a->stride == 0 || !vm_base) return;

    /* Vertex frequency divisor (instancing). freq 0/1 = per-vertex. For
     * freq > 1 the element index is either vertex/freq (DIVIDE: per-instance
     * data advances once per freq verts) or vertex%freq (MODULO: a mesh
     * repeats every freq verts). NV4097_SET_FREQUENCY_DIVIDER_OPERATION's
     * per-attribute bit selects MODULO. DeferredShading's cube rings need
     * this: the shared cube mesh is MODULO, the per-instance transform in
     * attrib9 is DIVIDE -- without it attrib9 advanced every vertex and the
     * instanced cubes drew with garbage transforms (only the baseplate,
     * which isn't instanced, survived). */
    u32 ei = vi;
    if (a->frequency > 1) {
        if (!rsx_vf_nofreq())
            ei = (st->frequency_divider_op & (1u << idx))
                     ? (vi % a->frequency)      /* MODULO: repeat mesh */
                     : (vi / a->frequency);     /* DIVIDE: per-instance */
    }

    /* Bit 31 of the vertex-array OFFSET selects the context DMA: 0 = LOCAL
     * (VRAM), 1 = MAIN (IO-mapped system memory). Resolve LOCAL as local --
     * routing it through cellGcmResolveOffset lets the IO table win for any
     * offset whose page the IO region also covers. One title's vertex arrays
     * sit at offsets like 0x4480, shadowed by its 1MB IO window at 0x11100000:
     * the array was uploaded to VRAM 0xC0004480 but resolved to main
     * 0x11104480, which is empty -- so every INDEXED mesh fetched zeros and
     * collapsed to the origin, while non-indexed geometry whose arrays lie
     * outside the shadowed pages drew fine. */
    u32 off = (a->offset & 0x7FFFFFFFu) + ei * a->stride;
    const u8* p = vm_base + ((a->offset & 0x80000000u)
        ? cellGcmResolveLocated(0, off)   /* MAIN:  IO offset table          */
        : cellGcmResolveLocated(1, off)); /* LOCAL: VRAM, never the IO table */

    u32 n = a->size ? a->size : 4; if (n > 4) n = 4;
    switch (a->type) {
    case 2: /* CELL_GCM_VERTEX_F: float32 BE */
        for (u32 k = 0; k < n; k++) out[k] = rsx_rd_bef(p + k * 4);
        break;
    case 3: /* SF: half float BE */
        for (u32 k = 0; k < n; k++) out[k] = rsx_rd_half_be(p + k * 2);
        break;
    case 4: /* UB: u8 normalized [0,1] */
        for (u32 k = 0; k < n; k++) out[k] = p[k] / 255.0f;
        break;
    case 1: /* S1: s16 normalized [-1,1] */
        for (u32 k = 0; k < n; k++) {
            s16 s = (s16)((p[k*2] << 8) | p[k*2+1]);
            out[k] = (float)s / 32767.0f;
        }
        break;
    case 5: /* S32K: s16 integer */
        for (u32 k = 0; k < n; k++)
            out[k] = (float)(s16)((p[k*2] << 8) | p[k*2+1]);
        break;
    case 7: /* UB256: u8 unnormalized */
        for (u32 k = 0; k < n; k++) out[k] = (float)p[k];
        break;
    case 6: /* CMP: one BE u32, X 11 / Y 11 / Z 10 bits from the bottom, each
             * signed normalized; w = 1 (RPCS3 vertex_base_type::cmp). It fell
             * into the float32 default: every packed normal read as garbage. */
        { const u32 raw = ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | (u32)p[3];
          const s32 x = ((s32)(raw << 21)) >> 21;
          const s32 y = ((s32)(raw << 10)) >> 21;
          const s32 z = ((s32)raw) >> 22;
          out[0] = x / 1023.0f; out[1] = y / 1023.0f; out[2] = z / 511.0f; out[3] = 1.0f; }
        break;
    default:
        { static int t = -1; if (t < 0) t = getenv("VTX_TYPEDBG") ? 1 : 0;
          if (t) { static u32 seen = 0;
              if (!(seen & (1u << (a->type & 31)))) { seen |= 1u << (a->type & 31);
                  fprintf(stderr, "[VTXTYPE] UNHANDLED type=%u attr=%d size=%u stride=%u\n",
                          a->type, idx, a->size, a->stride); } } }
        for (u32 k = 0; k < n; k++) out[k] = rsx_rd_bef(p + k * 4);
        break;
    }
}

/* ======================================================================
 * Per-draw fetch plan
 * ==================================================================== */

#define RSX_VF_PAGE_SHIFT 20u      /* cellGcmResolveOffset's page: offset >> 20 */
#define RSX_VF_MAX_PAGE_CHECKS 512u

/* Is element ei -> resolve(loc, off + ei*stride) linear over [elo, ehi]?
 * Mirrors rsx_fetch_attrib's u32 arithmetic exactly: an offset that wraps
 * 2^32 is left to the slow path rather than reasoned about. */
static int rsx_vf_linear(const rsx_vf_slot* s, u32 elo, u32 ehi, u32* ea0)
{
    const u64 lo = (u64)s->off + (u64)elo * s->stride;
    const u64 hi = (u64)s->off + (u64)ehi * s->stride;
    if ((u64)ehi * s->stride > 0xFFFFFFFFull || hi > 0xFFFFFFFFull) return 0;
    const u32 olo = (u32)lo, ohi = (u32)hi;
    const int loc = s->loc ? 1 : 0;
    const u32 e = cellGcmResolveLocated(loc, olo);
    const u32 p0 = olo >> RSX_VF_PAGE_SHIFT, p1 = ohi >> RSX_VF_PAGE_SHIFT;
    if (p1 - p0 > RSX_VF_MAX_PAGE_CHECKS) return 0;
    for (u32 pg = p0 + 1; pg <= p1; pg++) {
        const u32 o = pg << RSX_VF_PAGE_SHIFT;
        if (cellGcmResolveLocated(loc, o) != (u32)(e + (o - olo))) return 0;
    }
    *ea0 = e;
    return 1;
}

void rsx_vfetch_plan_init(rsx_vfetch_plan* p, const rsx_state* st, u32 mask,
                          u32 vlo, u32 vhi)
{
    p->st = st;
    p->mask = mask & 0xFFFFu;
    p->nslots = 0;
    p->vlo = vlo; p->vhi = vhi;
    p->hashable = 1;
    if (vhi < vlo) vhi = vlo;
    for (u32 i = 0; i < 16; i++) {
        if (!(p->mask & (1u << i))) continue;
        rsx_vf_slot* s = &p->s[p->nslots++];
        memset(s, 0, sizeof *s);
        s->idx = (u8)i;
        memcpy(s->k, st->vertex_data4f[i], sizeof s->k);
        const rsx_vertex_attrib* a = &st->vertex_attribs[i];
        if (!a->enabled || a->stride == 0 || !vm_base) { s->mode = RSX_VF_CONST; continue; }
        s->stride = a->stride;
        s->freq = a->frequency;
        s->off = a->offset & 0x7FFFFFFFu;
        s->loc = (a->offset & 0x80000000u) ? 0 : 1;
        if (a->frequency > 1 && !rsx_vf_nofreq())
            s->fmode = (st->frequency_divider_op & (1u << i)) ? 2 : 1;
        u32 n = a->size ? a->size : 4; if (n > 4) n = 4;
        s->n = (u8)n;
        s->type = (u8)a->type;
        switch (a->type) {
        case 2:          s->bytes = (u8)(4 * n); break;
        case 3: case 1:
        case 5:          s->bytes = (u8)(2 * n); break;
        case 4: case 7:  s->bytes = (u8)n;       break;
        case 6:          s->bytes = 4;           break;
        default:         s->mode = RSX_VF_SLOW;  break;   /* keeps VTX_TYPEDBG */
        }
        if (a->type > 7 || s->mode == RSX_VF_SLOW) { s->mode = RSX_VF_SLOW; p->hashable = 0; continue; }
        u32 elo, ehi;
        if (s->fmode == 0)      { elo = vlo; ehi = vhi; }
        else if (s->fmode == 1) { elo = vlo / s->freq; ehi = vhi / s->freq; }
        else {
            const u32 f = s->freq;
            if (vhi - vlo >= f - 1u) { elo = 0; ehi = f - 1u; }
            else {
                const u32 r0 = vlo % f, r1 = vhi % f;
                if (r0 <= r1) { elo = r0; ehi = r1; } else { elo = 0; ehi = f - 1u; }
            }
        }
        u32 ea0;
        if (!rsx_vf_linear(s, elo, ehi, &ea0)) { s->mode = RSX_VF_SLOW; p->hashable = 0; continue; }
        s->mode = RSX_VF_FAST;
        s->elo = elo; s->ehi = ehi; s->ea0 = ea0;
    }
}

#if RSX_VF_SSE41
static inline u64 rsx_vf_ld_upto8(const u8* p, u32 nb)
{
    u64 w = 0; u32 a; u16 b;
    switch (nb) {
    case 8: memcpy(&w, p, 8); break;
    case 6: memcpy(&a, p, 4); memcpy(&b, p + 4, 2); w = (u64)a | ((u64)b << 32); break;
    case 4: memcpy(&a, p, 4); w = a; break;
    case 3: memcpy(&b, p, 2); w = (u64)b | ((u64)p[2] << 16); break;
    case 2: memcpy(&b, p, 2); w = b; break;
    case 1: w = p[0]; break;
    default: break;
    }
    return w;
}

/* Lanes [0, n) from v, the rest from k (components the array lacks keep the
 * constant register). */
static inline __m128 rsx_vf_keep(__m128 v, const float* k, u32 n)
{
    if (n >= 4) return v;
    static const u32 m[4][4] = {
        {0, 0, 0, 0}, {~0u, 0, 0, 0}, {~0u, ~0u, 0, 0}, {~0u, ~0u, ~0u, 0} };
    return _mm_blendv_ps(_mm_loadu_ps(k), v, _mm_castsi128_ps(_mm_loadu_si128((const __m128i*)m[n])));
}

/* One FAST element -> one float4 at d. Same arithmetic as rsx_fetch_attrib:
 * IEEE division by the same constants (lane-wise divps rounds exactly like
 * scalar divss), bit copies for floats and halves. */
static inline void rsx_vf_conv(const rsx_vf_slot* s, const u8* p, float* d)
{
    const __m128i bswap32 = _mm_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12);
    const __m128i bswap16 = _mm_setr_epi8(1, 0, 3, 2, 5, 4, 7, 6, 9, 8, 11, 10, 13, 12, 15, 14);
    __m128 v;
    switch (s->type) {
    case 2: {   /* float32 BE */
        __m128i x;
        u32 w;
        switch (s->n) {
        case 4:  x = _mm_loadu_si128((const __m128i*)p); break;
        case 3:  memcpy(&w, p + 8, 4);
                 x = _mm_insert_epi32(_mm_loadl_epi64((const __m128i*)p), (int)w, 2); break;
        case 2:  x = _mm_loadl_epi64((const __m128i*)p); break;
        default: memcpy(&w, p, 4); x = _mm_cvtsi32_si128((int)w); break;
        }
        v = rsx_vf_keep(_mm_castsi128_ps(_mm_shuffle_epi8(x, bswap32)), s->k, s->n);
        break; }
    case 3: {   /* half BE: rsx_rd_half_be, four lanes at once */
        const __m128i h = _mm_cvtepu16_epi32(_mm_shuffle_epi8(
            _mm_cvtsi64_si128((long long)rsx_vf_ld_upto8(p, s->bytes)), bswap16));
        const __m128i sgn = _mm_slli_epi32(_mm_and_si128(h, _mm_set1_epi32(0x8000)), 16);
        const __m128i em  = _mm_and_si128(h, _mm_set1_epi32(0x7FFF));
        const __m128i ex  = _mm_srli_epi32(em, 10);
        const __m128i nrm = _mm_or_si128(sgn, _mm_add_epi32(_mm_slli_epi32(em, 13), _mm_set1_epi32(112 << 23)));
        const __m128i inf = _mm_or_si128(sgn, _mm_or_si128(_mm_set1_epi32(0x7F800000),
                                _mm_slli_epi32(_mm_and_si128(h, _mm_set1_epi32(0x3FF)), 13)));
        __m128i r = _mm_blendv_epi8(nrm, inf, _mm_cmpeq_epi32(ex, _mm_set1_epi32(31)));
        r = _mm_blendv_epi8(r, sgn, _mm_cmpeq_epi32(ex, _mm_setzero_si128()));
        v = rsx_vf_keep(_mm_castsi128_ps(r), s->k, s->n);
        break; }
    case 4:     /* UB: u8 / 255 */
    case 7: {   /* UB256: u8 */
        const __m128i x = _mm_cvtepu8_epi32(_mm_cvtsi32_si128((int)(u32)rsx_vf_ld_upto8(p, s->bytes)));
        v = _mm_cvtepi32_ps(x);
        if (s->type == 4) v = _mm_div_ps(v, _mm_set1_ps(255.0f));
        v = rsx_vf_keep(v, s->k, s->n);
        break; }
    case 1:     /* S1: s16 / 32767 */
    case 5: {   /* S32K: s16 */
        const __m128i x = _mm_cvtepi16_epi32(_mm_shuffle_epi8(
            _mm_cvtsi64_si128((long long)rsx_vf_ld_upto8(p, s->bytes)), bswap16));
        v = _mm_cvtepi32_ps(x);
        if (s->type == 1) v = _mm_div_ps(v, _mm_set1_ps(32767.0f));
        v = rsx_vf_keep(v, s->k, s->n);
        break; }
    case 6: {   /* CMP 11:11:10, w = 1 regardless of size */
        u32 raw; memcpy(&raw, p, 4);
        raw = (raw >> 24) | ((raw >> 8) & 0xFF00u) | ((raw << 8) & 0xFF0000u) | (raw << 24);
        const s32 x = ((s32)(raw << 21)) >> 21;
        const s32 y = ((s32)(raw << 10)) >> 21;
        const s32 z = ((s32)raw) >> 22;
        v = _mm_div_ps(_mm_cvtepi32_ps(_mm_setr_epi32(x, y, z, 1)),
                       _mm_setr_ps(1023.0f, 1023.0f, 511.0f, 1.0f));
        break; }
    default:
        v = _mm_loadu_ps(s->k);   /* unreachable: plan marks other types SLOW */
        break;
    }
    _mm_storeu_ps(d, v);
}
#else
static inline void rsx_vf_conv(const rsx_vf_slot* s, const u8* p, float* d)
{
    /* Portable fallback: the per-attribute code, element address given. */
    float t[4]; memcpy(t, s->k, sizeof t);
    const u32 n = s->n;
    switch (s->type) {
    case 2: for (u32 k = 0; k < n; k++) t[k] = rsx_rd_bef(p + k * 4); break;
    case 3: for (u32 k = 0; k < n; k++) t[k] = rsx_rd_half_be(p + k * 2); break;
    case 4: for (u32 k = 0; k < n; k++) t[k] = p[k] / 255.0f; break;
    case 1: for (u32 k = 0; k < n; k++) { s16 v = (s16)((p[k*2] << 8) | p[k*2+1]); t[k] = (float)v / 32767.0f; } break;
    case 5: for (u32 k = 0; k < n; k++) t[k] = (float)(s16)((p[k*2] << 8) | p[k*2+1]); break;
    case 7: for (u32 k = 0; k < n; k++) t[k] = (float)p[k]; break;
    case 6: { const u32 raw = ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | (u32)p[3];
              const s32 x = ((s32)(raw << 21)) >> 21, y = ((s32)(raw << 10)) >> 21, z = ((s32)raw) >> 22;
              t[0] = x / 1023.0f; t[1] = y / 1023.0f; t[2] = z / 511.0f; t[3] = 1.0f; } break;
    default: break;
    }
    memcpy(d, t, sizeof t);
}
#endif

static void rsx_vf_check(const rsx_vfetch_plan* p, u32 vi, const float* got)
{
    static int left = 16;
    for (u32 si = 0; si < p->nslots && left > 0; si++) {
        float ref[4];
        rsx_fetch_attrib(p->st, p->s[si].idx, vi, ref);
        if (memcmp(ref, got + si * 4, sizeof ref)) {
            left--;
            fprintf(stderr, "[VFETCH] MISMATCH vi=%u attr=%u mode=%u type=%u n=%u: got (%g %g %g %g) want (%g %g %g %g)\n",
                    vi, p->s[si].idx, p->s[si].mode, p->s[si].type, p->s[si].n,
                    got[si * 4], got[si * 4 + 1], got[si * 4 + 2], got[si * 4 + 3],
                    ref[0], ref[1], ref[2], ref[3]);
        }
    }
}

void rsx_vfetch_convert(const rsx_vfetch_plan* p, const u32* vis, u32 first,
                        u32 n, void* out, u32 out_stride)
{
    static int check = -1;
    if (check < 0) { const char* e = getenv("VFETCH_CHECK"); check = (e && *e && *e != '0') ? 1 : 0; }
    u8* o = (u8*)out;
    const u32 ns = p->nslots;
    for (u32 j = 0; j < n; j++, o += out_stride) {
        const u32 vi = vis ? vis[j] : first + j;
        float tmp[64];
        /* VFETCH_CHECK reads the vertex back; never read write-combined memory */
        float* d = check ? tmp : (float*)o;
        for (u32 si = 0; si < ns; si++, d += 4) {
            const rsx_vf_slot* s = &p->s[si];
            if (s->mode == RSX_VF_FAST) {
                u32 ei = vi;
                if (s->fmode == 1) ei = vi / s->freq;
                else if (s->fmode == 2) ei = vi % s->freq;
                if (ei - s->elo <= s->ehi - s->elo) {
                    rsx_vf_conv(s, vm_base + (u32)(s->ea0 + (ei - s->elo) * s->stride), d);
                    continue;
                }
            } else if (s->mode == RSX_VF_CONST) {
                memcpy(d, s->k, 16);
                continue;
            }
            float t[4];
            rsx_fetch_attrib(p->st, s->idx, vi, t);
            memcpy(d, t, 16);
        }
        if (check) {
            rsx_vf_check(p, vi, tmp);
            memcpy(o, tmp, (size_t)ns * 16u);
        }
    }
}

/* ---- hashing ---------------------------------------------------------- */

#define RSX_P1 0x9E3779B185EBCA87ull
#define RSX_P2 0xC2B2AE3D27D4EB4Full
#define RSX_P3 0x165667B19E3779F9ull
#define RSX_P4 0x85EBCA77C2B2AE63ull
#define RSX_P5 0x27D4EB2F165667C5ull
static inline u64 rsx_rotl64(u64 x, int r) { return (x << r) | (x >> (64 - r)); }
static inline u64 rsx_xxr(u64 acc, u64 in) { acc += in * RSX_P2; acc = rsx_rotl64(acc, 31); return acc * RSX_P1; }
static inline u64 rsx_xxm(u64 acc, u64 v) { v = rsx_xxr(0, v); acc ^= v; return acc * RSX_P1 + RSX_P4; }

/* XXH64 (same rounds and finaliser; inputs read as host-endian words). */
u64 rsx_vhash64(const u8* p, size_t len, u64 seed)
{
    const u8* const end = p + len;
    u64 h;
    if (len >= 32) {
        const u8* const lim = end - 32;
        u64 v1 = seed + RSX_P1 + RSX_P2, v2 = seed + RSX_P2, v3 = seed, v4 = seed - RSX_P1;
        do {
            u64 w[4]; memcpy(w, p, 32);
            v1 = rsx_xxr(v1, w[0]); v2 = rsx_xxr(v2, w[1]);
            v3 = rsx_xxr(v3, w[2]); v4 = rsx_xxr(v4, w[3]);
            p += 32;
        } while (p <= lim);
        h = rsx_rotl64(v1, 1) + rsx_rotl64(v2, 7) + rsx_rotl64(v3, 12) + rsx_rotl64(v4, 18);
        h = rsx_xxm(h, v1); h = rsx_xxm(h, v2); h = rsx_xxm(h, v3); h = rsx_xxm(h, v4);
    } else {
        h = seed + RSX_P5;
    }
    h += (u64)len;
    while (p + 8 <= end) { u64 k; memcpy(&k, p, 8); h ^= rsx_xxr(0, k); h = rsx_rotl64(h, 27) * RSX_P1 + RSX_P4; p += 8; }
    if (p + 4 <= end) { u32 k; memcpy(&k, p, 4); h ^= (u64)k * RSX_P1; h = rsx_rotl64(h, 23) * RSX_P2 + RSX_P3; p += 4; }
    while (p < end) { h ^= (*p) * RSX_P5; h = rsx_rotl64(h, 11) * RSX_P1; p++; }
    h ^= h >> 33; h *= RSX_P2; h ^= h >> 29; h *= RSX_P3; h ^= h >> 32;
    return h;
}

/* ---- long-span content hash (the vertex cache's) ---------------------------
 * The vertex cache hashes every guest byte a cached range reads, on every hit
 * (rsx_vf_hash_sig). rsx_vhash64 does 15-30 GB/s on a current core -- four
 * scalar lanes, two 64-bit multiplies per 8 bytes. With SSE4.1, spans of
 * RSX_VH_LONG bytes and up go through XXH3's long-input loop instead, with
 * this file's own 192-byte key: eight 64-bit accumulators; per 8 input bytes
 * one 32x32->64 product of the key-mixed word plus the raw word added to the
 * neighbouring accumulator; a scramble after every 1 KB block; the last 64
 * bytes always accumulated; a 64x64->128 multiply-fold merge. The AVX2 loop
 * (chosen at run time; VHASH_AVX2=0 keeps SSE) does the same integer
 * arithmetic lane for lane, so a span hashes the same whichever loop runs.
 * Only the vertex cache compares these values, against values from here. */
#define RSX_VH_LONG 256u
#if RSX_VF_SSE41 || defined(RSX_VH_SCALAR_REF)
#define RSX_P32_1 0x9E3779B1u
#define RSX_P32_2 0x85EBCA77u
#define RSX_P32_3 0xC2B2AE3Du
static const u8 rsx_vh_key[192] = {   /* splitmix64 output, seed 0x7B5A3E9C1D2F4861 */
    0x41, 0x75, 0x94, 0xCD, 0xAB, 0x61, 0x0E, 0x9D, 0x7C, 0x6F, 0xB2, 0x42, 0x2F, 0xE3, 0xD9, 0xE6,
    0x68, 0x09, 0xBC, 0xAB, 0xEC, 0x84, 0xCA, 0x97, 0xFE, 0x38, 0x1D, 0x4B, 0x1F, 0xB5, 0xAE, 0xED,
    0xFA, 0x0F, 0x63, 0x7C, 0x1C, 0x4D, 0x8B, 0xDD, 0x91, 0x60, 0x05, 0x9E, 0x46, 0x03, 0xE4, 0xAE,
    0x6B, 0x9E, 0xEB, 0xA7, 0x69, 0xF5, 0xB7, 0xEB, 0xEF, 0x1D, 0x02, 0xA9, 0x38, 0xD9, 0x65, 0x15,
    0x42, 0xB7, 0xFC, 0x92, 0xCC, 0x57, 0xD2, 0xFF, 0xC5, 0x6F, 0x04, 0xB9, 0x51, 0xC9, 0x4D, 0xD6,
    0x52, 0x39, 0x7D, 0x47, 0x32, 0x61, 0x80, 0x2B, 0x07, 0xC6, 0x75, 0x59, 0x71, 0x07, 0xAC, 0x17,
    0xBA, 0x73, 0x1B, 0x74, 0x41, 0xFA, 0x8D, 0x14, 0x5A, 0xD7, 0xCF, 0x11, 0xC0, 0xBE, 0x9E, 0x54,
    0xCC, 0xD7, 0x85, 0x67, 0xE4, 0x5A, 0xBE, 0xE6, 0x28, 0xB6, 0xB5, 0x6C, 0xFD, 0x69, 0x79, 0x3B,
    0x02, 0x97, 0x1A, 0x7D, 0xA6, 0xA6, 0x86, 0x04, 0x28, 0xFA, 0x42, 0x51, 0x78, 0x30, 0x48, 0x56,
    0x16, 0x6A, 0x08, 0x6D, 0xCA, 0xB2, 0xEB, 0x4B, 0x2C, 0x88, 0x72, 0xD4, 0x95, 0x1E, 0xA5, 0x96,
    0x6A, 0x58, 0x24, 0x5E, 0x6A, 0xB2, 0x21, 0xF5, 0x40, 0x48, 0xA6, 0xC7, 0x61, 0x07, 0xEA, 0x05,
    0x27, 0xDC, 0x68, 0x9B, 0x6C, 0x0B, 0xDF, 0x82, 0xF7, 0x76, 0x59, 0x55, 0xBD, 0x68, 0x5B, 0x12,
};
static const u64 rsx_vh_init[8] = { RSX_P32_3, RSX_P1, RSX_P2, RSX_P3, RSX_P4, RSX_P32_2, RSX_P5, RSX_P32_1 };
#define RSX_VH_SCRAMBLE_KEY (rsx_vh_key + 192 - 64)
#define RSX_VH_LAST_KEY     (rsx_vh_key + 192 - 64 - 7)
#define RSX_VH_MERGE_KEY    (rsx_vh_key + 11)

static inline u64 rsx_vh_rd64(const u8* p) { u64 v; memcpy(&v, p, 8); return v; }

static u64 rsx_vh_fold128(u64 a, u64 b)   /* low ^ high half of the 128-bit product */
{
#if defined(__SIZEOF_INT128__)
    const unsigned __int128 m = (unsigned __int128)a * b;
    return (u64)m ^ (u64)(m >> 64);
#else
    const u64 al = (u32)a, ah = a >> 32, bl = (u32)b, bh = b >> 32;
    const u64 ll = al * bl, lh = al * bh, hl = ah * bl, hh = ah * bh;
    const u64 mid = (ll >> 32) + (u32)lh + (u32)hl;
    return (((mid << 32) | (u32)ll)) ^ (hh + (lh >> 32) + (hl >> 32) + (mid >> 32));
#endif
}

/* The accumulators merged with the length, then combined with the seed
 * through a bijection in either argument. */
static u64 rsx_vh_finish(const u64* acc, size_t len, u64 seed)
{
    u64 r = (u64)len * RSX_P1;
    for (int i = 0; i < 4; i++)
        r += rsx_vh_fold128(acc[2 * i] ^ rsx_vh_rd64(RSX_VH_MERGE_KEY + 16 * i),
                            acc[2 * i + 1] ^ rsx_vh_rd64(RSX_VH_MERGE_KEY + 16 * i + 8));
    r ^= r >> 37; r *= 0x165667919E3779F9ull; r ^= r >> 32;
    u64 h = r ^ (seed * RSX_P2);
    h = rsx_rotl64(h, 31) * RSX_P1;
    h ^= h >> 29; h *= RSX_P3; h ^= h >> 32;
    return h;
}
#endif

#if defined(RSX_VH_SCALAR_REF)
/* acc[8] for p[0, len), len >= 64: blocks of 16 stripes (64 bytes, key
 * advancing 8 bytes per stripe) each followed by a scramble, then the
 * remaining whole stripes but the last, then the last 64 bytes. What the
 * vector loops compute, in plain C (tests only). */
static inline void rsx_vh_stripe_scalar(u64* acc, const u8* in, const u8* key)
{
    for (int i = 0; i < 8; i++) {
        const u64 dv = rsx_vh_rd64(in + 8 * i), dk = dv ^ rsx_vh_rd64(key + 8 * i);
        acc[i ^ 1] += dv;
        acc[i] += (u64)(u32)dk * (dk >> 32);
    }
}
static void rsx_vh_long_scalar(const u8* p, size_t len, u64* acc)
{
    memcpy(acc, rsx_vh_init, sizeof rsx_vh_init);
    const size_t nb = (len - 1u) / 1024u;
    for (size_t b = 0; b < nb; b++) {
        for (u32 s = 0; s < 16u; s++) rsx_vh_stripe_scalar(acc, p + 1024u * b + 64u * s, rsx_vh_key + 8u * s);
        for (int i = 0; i < 8; i++) {
            u64 a = acc[i];
            a ^= a >> 47; a ^= rsx_vh_rd64(RSX_VH_SCRAMBLE_KEY + 8 * i); a *= RSX_P32_1;
            acc[i] = a;
        }
    }
    const size_t ns = ((len - 1u) - 1024u * nb) / 64u;
    for (size_t s = 0; s < ns; s++) rsx_vh_stripe_scalar(acc, p + 1024u * nb + 64u * s, rsx_vh_key + 8u * s);
    rsx_vh_stripe_scalar(acc, p + len - 64u, RSX_VH_LAST_KEY);
}
#endif

#if RSX_VF_SSE41
static inline void rsx_vh_stripe_sse(__m128i* a, const u8* in, const u8* key)
{
    for (int i = 0; i < 4; i++) {
        const __m128i d  = _mm_loadu_si128((const __m128i*)(in + 16 * i));
        const __m128i dk = _mm_xor_si128(d, _mm_loadu_si128((const __m128i*)(key + 16 * i)));
        const __m128i pr = _mm_mul_epu32(dk, _mm_shuffle_epi32(dk, _MM_SHUFFLE(0, 3, 0, 1)));
        a[i] = _mm_add_epi64(a[i], _mm_add_epi64(pr, _mm_shuffle_epi32(d, _MM_SHUFFLE(1, 0, 3, 2))));
    }
}
static inline void rsx_vh_scramble_sse(__m128i* a)
{
    const __m128i k32 = _mm_set1_epi32((int)RSX_P32_1);
    for (int i = 0; i < 4; i++) {
        __m128i x = _mm_xor_si128(a[i], _mm_srli_epi64(a[i], 47));
        x = _mm_xor_si128(x, _mm_loadu_si128((const __m128i*)(RSX_VH_SCRAMBLE_KEY + 16 * i)));
        const __m128i lo = _mm_mul_epu32(x, k32);
        const __m128i hi = _mm_mul_epu32(_mm_shuffle_epi32(x, _MM_SHUFFLE(0, 3, 0, 1)), k32);
        a[i] = _mm_add_epi64(lo, _mm_slli_epi64(hi, 32));
    }
}
static void rsx_vh_long_sse(const u8* p, size_t len, u64* acc)
{
    __m128i a[4];
    for (int i = 0; i < 4; i++) a[i] = _mm_loadu_si128((const __m128i*)(rsx_vh_init + 2 * i));
    const size_t nb = (len - 1u) / 1024u;
    for (size_t b = 0; b < nb; b++) {
        const u8* blk = p + 1024u * b;
        for (u32 s = 0; s < 16u; s++) rsx_vh_stripe_sse(a, blk + 64u * s, rsx_vh_key + 8u * s);
        rsx_vh_scramble_sse(a);
    }
    const size_t ns = ((len - 1u) - 1024u * nb) / 64u;
    for (size_t s = 0; s < ns; s++) rsx_vh_stripe_sse(a, p + 1024u * nb + 64u * s, rsx_vh_key + 8u * s);
    rsx_vh_stripe_sse(a, p + len - 64u, RSX_VH_LAST_KEY);
    for (int i = 0; i < 4; i++) _mm_storeu_si128((__m128i*)(acc + 2 * i), a[i]);
}
#endif

#if RSX_VH_AVX2
#if defined(_MSC_VER)
static void rsx_vh_cpuid(int leaf, int r[4]) { __cpuidex(r, leaf, 0); }
#else
static void rsx_vh_cpuid(int leaf, int r[4])
{
    unsigned a, b, c, d; __cpuid_count((unsigned)leaf, 0u, a, b, c, d);
    r[0] = (int)a; r[1] = (int)b; r[2] = (int)c; r[3] = (int)d;
}
#endif
/* AVX2 in the CPU and YMM state saved by the OS (the test spu_drain.c makes). */
static int rsx_vh_avx2_ok(void)
{
    int r0[4], r1[4], r7[4] = {0, 0, 0, 0};
    rsx_vh_cpuid(0, r0);
    rsx_vh_cpuid(1, r1);
    if (r0[0] >= 7) rsx_vh_cpuid(7, r7);
    if (!((unsigned)r1[2] >> 27 & 1) || !((unsigned)r1[2] >> 28 & 1) || !((unsigned)r7[1] >> 5 & 1)) return 0;
    unsigned lo, hi;
    __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));   /* _xgetbv needs -mxsave */
    (void)hi;
    return (lo & 6u) == 6u;
}
__attribute__((target("avx2")))
static inline void rsx_vh_stripe_avx2(__m256i* a, const u8* in, const u8* key)
{
    for (int i = 0; i < 2; i++) {
        const __m256i d  = _mm256_loadu_si256((const __m256i*)(in + 32 * i));
        const __m256i dk = _mm256_xor_si256(d, _mm256_loadu_si256((const __m256i*)(key + 32 * i)));
        const __m256i pr = _mm256_mul_epu32(dk, _mm256_shuffle_epi32(dk, _MM_SHUFFLE(0, 3, 0, 1)));
        a[i] = _mm256_add_epi64(a[i], _mm256_add_epi64(pr, _mm256_shuffle_epi32(d, _MM_SHUFFLE(1, 0, 3, 2))));
    }
}
__attribute__((target("avx2")))
static inline void rsx_vh_scramble_avx2(__m256i* a)
{
    const __m256i k32 = _mm256_set1_epi32((int)RSX_P32_1);
    for (int i = 0; i < 2; i++) {
        __m256i x = _mm256_xor_si256(a[i], _mm256_srli_epi64(a[i], 47));
        x = _mm256_xor_si256(x, _mm256_loadu_si256((const __m256i*)(RSX_VH_SCRAMBLE_KEY + 32 * i)));
        const __m256i lo = _mm256_mul_epu32(x, k32);
        const __m256i hi = _mm256_mul_epu32(_mm256_shuffle_epi32(x, _MM_SHUFFLE(0, 3, 0, 1)), k32);
        a[i] = _mm256_add_epi64(lo, _mm256_slli_epi64(hi, 32));
    }
}
__attribute__((target("avx2")))
static void rsx_vh_long_avx2(const u8* p, size_t len, u64* acc)
{
    __m256i a[2];
    for (int i = 0; i < 2; i++) a[i] = _mm256_loadu_si256((const __m256i*)(rsx_vh_init + 4 * i));
    const size_t nb = (len - 1u) / 1024u;
    for (size_t b = 0; b < nb; b++) {
        const u8* blk = p + 1024u * b;
        for (u32 s = 0; s < 16u; s++) rsx_vh_stripe_avx2(a, blk + 64u * s, rsx_vh_key + 8u * s);
        rsx_vh_scramble_avx2(a);
    }
    const size_t ns = ((len - 1u) - 1024u * nb) / 64u;
    for (size_t s = 0; s < ns; s++) rsx_vh_stripe_avx2(a, p + 1024u * nb + 64u * s, rsx_vh_key + 8u * s);
    rsx_vh_stripe_avx2(a, p + len - 64u, RSX_VH_LAST_KEY);
    for (int i = 0; i < 2; i++) _mm256_storeu_si256((__m256i*)(acc + 4 * i), a[i]);
    _mm256_zeroupper();
}
#endif

/* rsx_vhash64 below RSX_VH_LONG bytes, and everywhere without SSE4.1 (the
 * plain C long loop is slower than XXH64); else the vector loop. */
u64 rsx_vhash64x(const u8* p, size_t len, u64 seed)
{
#if RSX_VF_SSE41
    if (len >= RSX_VH_LONG) {
        typedef void (*long_fn)(const u8*, size_t, u64*);
        static long_fn fn;
        if (!fn) {
            long_fn f = rsx_vh_long_sse;
#if RSX_VH_AVX2
            const char* e = getenv("VHASH_AVX2");
            if (!(e && *e == '0') && rsx_vh_avx2_ok()) f = rsx_vh_long_avx2;
#endif
            fn = f;
        }
        u64 acc[8];
        fn(p, len, acc);
        return rsx_vh_finish(acc, len, seed);
    }
#endif
    return rsx_vhash64(p, len, seed);
}

static inline u64 rsx_mix64(u64 h, u64 v) { return (h ^ (v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2))) * RSX_P1; }

u64 rsx_vfetch_plan_sig(const rsx_vfetch_plan* p, int with_mapping)
{
    u64 h = rsx_mix64(0x5EEDull, p->mask | ((u64)p->nslots << 16) | ((u64)rsx_vf_nofreq() << 24));
    for (u32 si = 0; si < p->nslots; si++) {
        const rsx_vf_slot* s = &p->s[si];
        u64 k0, k1; memcpy(&k0, s->k, 8); memcpy(&k1, s->k + 2, 8);
        h = rsx_mix64(h, (u64)s->mode | ((u64)s->type << 8) | ((u64)s->n << 16) | ((u64)s->fmode << 24) |
                         ((u64)s->idx << 32) | ((u64)s->loc << 40));
        h = rsx_mix64(h, k0); h = rsx_mix64(h, k1);
        if (s->mode == RSX_VF_CONST) continue;
        h = rsx_mix64(h, (u64)s->stride | ((u64)s->freq << 32));
        h = rsx_mix64(h, (u64)s->off);
        if (with_mapping && s->mode == RSX_VF_FAST)
            h = rsx_mix64(h, (u64)s->ea0 | ((u64)s->elo << 32));
    }
    return h;
}

/* rsx_vfetch_hash with the plan's rsx_vfetch_plan_sig(p, 1) already in hand
 * (rsx_vcache_get computes it for its key anyway). */
static int rsx_vf_hash_sig(const rsx_vfetch_plan* p, u64 sig, u64* out)
{
    if (!p->hashable || !vm_base) return 0;
    /* Spans [ea, ea + len) of every FAST slot; interleaved attributes of one
     * array overlap, so merge them and hash each byte once. */
    u64 lo[16], hi[16]; u32 n = 0;
    for (u32 si = 0; si < p->nslots; si++) {
        const rsx_vf_slot* s = &p->s[si];
        if (s->mode != RSX_VF_FAST) continue;
        const u64 a = s->ea0;
        const u64 b = a + (u64)(s->ehi - s->elo) * s->stride + s->bytes;
        if (b > 0x100000000ull) return 0;   /* would wrap the 32-bit EA */
        u32 k = n++;
        while (k > 0 && lo[k - 1] > a) { lo[k] = lo[k - 1]; hi[k] = hi[k - 1]; k--; }
        lo[k] = a; hi[k] = b;
    }
    u64 h = sig;
    u64 cur_lo = 0, cur_hi = 0; int have = 0;
    for (u32 i = 0; i < n; i++) {
        if (have && lo[i] <= cur_hi) { if (hi[i] > cur_hi) cur_hi = hi[i]; continue; }
        if (have) h = rsx_vhash64x(vm_base + cur_lo, (size_t)(cur_hi - cur_lo), h);
        cur_lo = lo[i]; cur_hi = hi[i]; have = 1;
    }
    if (have) h = rsx_vhash64x(vm_base + cur_lo, (size_t)(cur_hi - cur_lo), h);
    *out = h;
    return 1;
}

int rsx_vfetch_hash(const rsx_vfetch_plan* p, u64* out)
{
    if (!p->hashable || !vm_base) return 0;
    return rsx_vf_hash_sig(p, rsx_vfetch_plan_sig(p, 1), out);
}

/* ---- primitive expansion ------------------------------------------------ */

u32 rsx_vexpand_count(u32 prim, u32 count)
{
    switch (prim) {
    case RSX_PRIMITIVE_TRIANGLES:      return count;
    case RSX_PRIMITIVE_QUADS:          return (count / 4u) * 6u;
    case RSX_PRIMITIVE_TRIANGLE_STRIP:
    case RSX_PRIMITIVE_TRIANGLE_FAN:   return count >= 3 ? (count - 2u) * 3u : 0;
    default:                           return 0;
    }
}

u32 rsx_vexpand_used(u32 prim, u32 count)
{
    switch (prim) {
    case RSX_PRIMITIVE_TRIANGLES:      return count;
    case RSX_PRIMITIVE_QUADS:          return (count / 4u) * 4u;
    case RSX_PRIMITIVE_TRIANGLE_STRIP:
    case RSX_PRIMITIVE_TRIANGLE_FAN:   return count >= 3 ? count : 0;
    default:                           return 0;
    }
}

u32 rsx_vexpand(u32 prim, u32 count, u32* order)
{
    u32 o = 0;
    switch (prim) {
    case RSX_PRIMITIVE_TRIANGLES:
        for (u32 i = 0; i < count; i++) order[o++] = i;
        break;
    case RSX_PRIMITIVE_QUADS:
        for (u32 q = 0; q < count / 4u; q++) {
            const u32 b = q * 4u;   /* quad -> (v0,v1,v2) (v0,v2,v3) */
            order[o++] = b; order[o++] = b + 1; order[o++] = b + 2;
            order[o++] = b; order[o++] = b + 2; order[o++] = b + 3;
        }
        break;
    case RSX_PRIMITIVE_TRIANGLE_STRIP:
    case RSX_PRIMITIVE_TRIANGLE_FAN: {
        const int fan = prim == RSX_PRIMITIVE_TRIANGLE_FAN;
        if (count < 3) break;
        for (u32 t = 0; t < count - 2u; t++) {
            u32 i1 = t + 1, i2 = t + 2;
            if (!fan && (t & 1)) { u32 x = i1; i1 = i2; i2 = x; }   /* strip winding */
            order[o++] = fan ? 0 : t; order[o++] = i1; order[o++] = i2;
        }
        break; }
    default:
        break;
    }
    return o;
}

/* ---- unique-vertex assignment ------------------------------------------- */

void rsx_vdedupe_reset(rsx_vdedupe* d)
{
    if (++d->gen == 0) {          /* wrapped: no stale entry may look current */
        for (u32 i = 0; i < (1u << RSX_VDEDUPE_BITS); i++) d->t[i].g = 0;
        d->gen = 1;
    }
}

u32 rsx_vdedupe_run(rsx_vdedupe* d, const u32* vis, u32 n, u32* next_elem,
                    u32* ib, u32* newv)
{
    if (d->gen == 0) rsx_vdedupe_reset(d);
    const u32 gen = d->gen;
    u32 e = *next_elem, nn = 0;
    /* Branch-free: whether an index was seen is data, not control flow (a
     * record's first touch of each vertex is a miss, interleaved with the
     * hits of its neighbours, so a branch on it mispredicts constantly). A
     * hit stores back the values its entry already holds; newv[nn] is scratch
     * until a miss keeps it (nn <= j < n). */
    for (u32 j = 0; j < n; j++) {
        const u32 vi = vis[j];
        rsx_vdedupe_ent* t = &d->t[(vi * 2654435761u) >> (32 - RSX_VDEDUPE_BITS)];
        const u32 te = t->e, tg = t->g, tv = t->vi;
        const u32 miss = (u32)((tg ^ gen) | (tv ^ vi)) != 0u;   /* 1: not in the table */
        const u32 el = RSX_VF_UNPREDICTABLE(miss) ? e : te;
        t->g = gen; t->vi = vi; t->e = el;
        ib[j] = el;
        newv[nn] = vi;
        nn += miss;
        e += miss;
    }
    *next_elem = e;
    return nn;
}

/* ---- cross-batch converted-vertex cache ---------------------------------- */

/* rsx_vfetch_convert, or its specialised twin when VEMIT_FAST is on (same
 * bytes either way; defined with the fast path below). */
static void rsx_ve_convert(const rsx_vfetch_plan* p, const u32* vis, u32 first, u32 n, void* out, u32 out_stride);

int rsx_vcache_init(rsx_vcache* c, u64 base, u64 bytes, u32 nent)
{
    memset(c, 0, sizeof *c);
    const u64 ns = bytes / RSX_VCACHE_SLAB;
    if (ns < 2 || ns > 0xFFFFu || !nent || (nent & (nent - 1))) return 0;
    c->slab_gen  = (u32*)calloc((size_t)ns, sizeof(u32));
    c->slab_last = (u32*)calloc((size_t)ns, sizeof(u32));
    c->slab_used = (u32*)calloc((size_t)ns, sizeof(u32));
    c->ent = (rsx_vcache_ent*)calloc(nent, sizeof(rsx_vcache_ent));
    c->seen = (u64*)calloc(RSX_VCACHE_SEEN, sizeof(u64));
    c->slab_live = (u32*)calloc((size_t)ns, sizeof(u32));
    if (!c->slab_gen || !c->slab_last || !c->slab_used || !c->ent || !c->seen || !c->slab_live) {
        free(c->slab_gen); free(c->slab_last); free(c->slab_used); free(c->ent); free(c->seen);
        free(c->slab_live);
        memset(c, 0, sizeof *c);
        return 0;
    }
    c->base = base;
    c->nslab = (u32)ns;
    c->nent = nent;
    c->min_age = RSX_VCACHE_MIN_AGE;
    c->admit2 = 1;
    c->evac_on = 1;
    c->evac = ~0u;
    c->nofree_batch = ~0u;
    for (u32 i = 0; i < c->nslab; i++) c->slab_gen[i] = 1;   /* gen 0 = never live */
    return 1;
}

static int rsx_vc_live(const rsx_vcache* c, const rsx_vcache_ent* e)
{
    return e->slab_gen && e->slab < c->nslab && c->slab_gen[e->slab] == e->slab_gen;
}

/* ---- VCACHE_STATS (diagnostic) ------------------------------------------- */

int rsx_vcache_diag_on(rsx_vcache* c)
{
    if (c->dg || !c->nent) return c->dg != NULL;
    rsx_vcache_diag* d = (rsx_vcache_diag*)calloc(1, sizeof *d);
    if (!d) return 0;
    d->ent = (rsx_vcache_dg*)calloc(c->nent, sizeof *d->ent);
    d->key = (rsx_vcache_key*)calloc(RSX_VCD_KEYS, sizeof *d->key);
    if (!d->ent || !d->key) { free(d->ent); free(d->key); free(d); return 0; }
    c->dg = d;
    return 1;
}

void rsx_vcache_diag_clear(rsx_vcache* c)
{
    if (c->dg) memset(c->dg->ent, 0, (size_t)c->nent * sizeof *c->dg->ent);
}

/* A sighting of range key k (its bytes): the key's sightings so far (1: the
 * set had never seen it; 0: no room in the set). */
static u32 rsx_vcd_seen(rsx_vcache_diag* d, u64 k, u32 batch, u32 bytes)
{
    if (!k) k = 1;
    u32 i = (u32)(k ^ (k >> 32)) & (RSX_VCD_KEYS - 1u);
    for (u32 n = 0; n < 64u; n++, i = (i + 1u) & (RSX_VCD_KEYS - 1u)) {
        rsx_vcache_key* q = &d->key[i];
        if (q->k == k) return ++q->n;
        if (!q->k) { q->k = k; q->first = batch; q->n = 1; q->bytes = bytes; d->nkey++; return 1; }
    }
    d->key_full++;
    return 0;
}

/* An admission into table entry v (e: the entry that had the key, live: its
 * copy was live, nseen: the key's sightings), before v is overwritten. */
static void rsx_vcd_admit(rsx_vcache* c, const rsx_vcache_ent* v, const rsx_vcache_ent* e,
                          int live, u32 nseen, u32 batch)
{
    rsx_vcache_diag* d = c->dg;
    if (!e) { if (nseen == 1) d->adm_first++; else if (c->admit2 && nseen == 2) d->adm_second++; else d->adm_forgot++; }
    else if (live) d->adm_changed++;
    else d->adm_dead++;
    if (v != e && rsx_vc_live(c, v)) d->forget++;
    rsx_vcache_dg* s = &d->ent[v - c->ent];
    if (s->adm) { if (s->hits) d->die1++; else d->die0++; }
    s->born = batch; s->last = batch; s->hits = 0; s->adm = 1;
}


static int rsx_vcd_cmp_u32(const void* a, const void* b)
{
    const u32 x = *(const u32*)a, y = *(const u32*)b;
    return x < y ? -1 : x > y;
}

void rsx_vcache_census_run(const rsx_vcache* c, u32 batch, u32 since, rsx_vcache_census* o)
{
    memset(o, 0, sizeof *o);
    const rsx_vcache_diag* d = c->dg;
    if (!d || !c->nslab) return;
    const u32 age = c->min_age < 2u ? 2u : c->min_age;
    u64* live_b = (u64*)calloc(c->nslab, sizeof(u64));
    u64* hot_b = (u64*)calloc(c->nslab, sizeof(u64));
    u32* hot_n = (u32*)calloc(c->nslab, sizeof(u32));
    u32* pkb = (u32*)calloc(c->nslab, sizeof(u32));
    if (!live_b || !hot_b || !hot_n || !pkb) { free(live_b); free(hot_b); free(hot_n); free(pkb); return; }
    for (u32 i = 0; i < c->nent; i++) {
        const rsx_vcache_ent* q = &c->ent[i];
        if (!rsx_vc_live(c, q)) continue;
        const u64 b = (u64)(q->hi - q->lo + 1u) * q->stride;
        o->live++;
        live_b[q->slab] += b;
        if (d->ent[i].last + age > batch) { o->hot++; o->hot_b += b; hot_b[q->slab] += b; hot_n[q->slab]++; }
        else { o->cold_b += b; if (!d->ent[i].hits) o->cold0_b += b; }
    }
    for (u32 i = 0; c->seen && i < RSX_VCACHE_SEEN; i++) o->seen += c->seen[i] != 0;
    u32 np = 0;
    for (u32 s = 0; s < c->nslab; s++) {
        if (!c->slab_used[s]) continue;
        o->used++;
        o->used_b += c->slab_used[s];
        if (c->slab_used[s] > live_b[s]) o->orphan_b += c->slab_used[s] - live_b[s];
        if (c->slab_last[s] + age <= batch) { o->recyclable++; continue; }
        o->pinned++;
        const u32 k = hot_n[s];
        o->pin_by[k == 0 ? 0 : k == 1 ? 1 : k <= 4 ? 2 : 3]++;
        pkb[np++] = (u32)(hot_b[s] >> 10);
    }
    if (c->evac != ~0u && c->evac < c->nslab) o->evac_kb = c->slab_live[c->evac] >> 10;
    if (np) {
        qsort(pkb, np, sizeof(u32), rsx_vcd_cmp_u32);
        o->hot_kb_p50 = pkb[np / 2];
        o->hot_kb_p90 = pkb[(np * 9u) / 10u];
    }
    for (u32 i = 0; i < RSX_VCD_KEYS; i++) {
        const rsx_vcache_key* q = &d->key[i];
        if (!q->k) continue;
        o->keys++;
        if (q->first >= since) continue;
        if (q->n == 1) { o->once++; o->once_b += q->bytes; } else o->multi_b += q->bytes;
    }
    free(live_b); free(hot_b); free(hot_n); free(pkb);
}

/* Arena offset where `bytes` (stride-aligned) fit after slab s's used part
 * (used = 0: an empty slab), ~0 when they do not. */
static u64 rsx_vc_fit(const rsx_vcache* c, u32 s, u32 used, u64 bytes, u32 stride)
{
    const u64 sb = c->base + (u64)s * RSX_VCACHE_SLAB;
    const u64 g = ((sb + used + stride - 1u) / stride) * stride;
    return g + bytes <= sb + RSX_VCACHE_SLAB ? g : ~0ull;
}

/* evac: as the allocator opens a slab, or finds none to open. A slab being
 * emptied whose stamp has aged (no draw read it for min_age batches) is done;
 * with none being emptied and fewer than nslab / 8 (at least 2) slabs free or
 * recyclable, the one whose live copies hold the fewest bytes among those a
 * draw used within min_age batches (not the current slab) is chosen. */
static void rsx_vc_evac_pick(rsx_vcache* c, u32 batch)
{
    if (!c->evac_on) return;
    const u32 age = c->min_age < 2u ? 2u : c->min_age;
    if (c->evac != ~0u) {
        if (c->slab_last[c->evac] + age > batch) return;   /* still read within min_age */
        c->evac = ~0u;
    }
    u32 nfree = 0, best = ~0u, best_live = ~0u;
    for (u32 s = 0; s < c->nslab; s++) {
        if (!c->slab_used[s] || c->slab_last[s] + age <= batch) { nfree++; continue; }
        if (s != c->cur && c->slab_live[s] < best_live) { best = s; best_live = c->slab_live[s]; }
    }
    const u32 low = c->nslab / 8u > 2u ? c->nslab / 8u : 2u;
    if (nfree < low && best != ~0u) { c->evac = best; c->evacs++; }
}

/* evac: a live copy named by table entry q leaves its slab's live bytes. */
static void rsx_vc_live_sub(rsx_vcache* c, const rsx_vcache_ent* q)
{
    if (!c->evac_on || !rsx_vc_live(c, q)) return;
    const u32 b = (q->hi - q->lo + 1u) * q->stride;
    c->slab_live[q->slab] = c->slab_live[q->slab] > b ? c->slab_live[q->slab] - b : 0u;
}

/* The next slab after cur that may be recycled: never used, or unreferenced
 * for min_age batches (>= 2: render_frame has waited for everything older
 * than the previous batch). ~0u when there is none. Stamps only move forward
 * within a batch, so a scan that finds none holds for the rest of it. The
 * slab evac is emptying comes first once it has aged: opened later, a draw
 * of a copy it still holds would stamp it again. */
static u32 rsx_vc_next_free(rsx_vcache* c, u32 batch)
{
    if (c->nofree_batch == batch) return ~0u;
    const u32 age = c->min_age < 2u ? 2u : c->min_age;
    if (c->evac != ~0u && c->evac != c->cur && c->slab_last[c->evac] + age <= batch) return c->evac;
    for (u32 k = 1; k < c->nslab; k++) {
        const u32 s = (c->cur + k) % c->nslab;
        if (!c->slab_used[s] || c->slab_last[s] + age <= batch) return s;
    }
    c->nofree_batch = batch;
    rsx_vc_evac_pick(c, batch);   /* none left: empty one */
    return ~0u;
}

/* Would rsx_vc_alloc succeed? (No side effects except the no-free memo and
 * evac's choice of a slab to empty.) */
static int rsx_vc_can_alloc(rsx_vcache* c, u64 bytes, u32 stride, u32 batch)
{
    if (bytes > RSX_VCACHE_SLAB) return 0;
    if (rsx_vc_fit(c, c->cur, c->slab_used[c->cur], bytes, stride) != ~0ull) return 1;
    const u32 nx = rsx_vc_next_free(c, batch);
    return nx != ~0u && rsx_vc_fit(c, nx, 0, bytes, stride) != ~0ull;
}

/* Arena offset of `bytes` (stride-aligned) in the current slab, else in the
 * next recyclable slab; ~0 when there is none. */
static u64 rsx_vc_alloc(rsx_vcache* c, u64 bytes, u32 stride, u32 batch, u32* slab)
{
    if (bytes > RSX_VCACHE_SLAB) return ~0ull;
    u64 g = rsx_vc_fit(c, c->cur, c->slab_used[c->cur], bytes, stride);
    if (g == ~0ull) {
        const u32 nx = rsx_vc_next_free(c, batch);
        if (nx == ~0u || rsx_vc_fit(c, nx, 0, bytes, stride) == ~0ull) return ~0ull;
        if (c->slab_used[nx]) c->recycled++;
        if (++c->slab_gen[nx] == 0) c->slab_gen[nx] = 1;   /* its entries die */
        c->slab_used[nx] = 0;
        c->slab_live[nx] = 0;
        if (nx == c->evac) c->evac = ~0u;                  /* emptied */
        c->cur = nx;
        g = rsx_vc_fit(c, nx, 0, bytes, stride);
        rsx_vc_evac_pick(c, batch);
    }
    c->slab_used[c->cur] = (u32)(g + bytes - (c->base + (u64)c->cur * RSX_VCACHE_SLAB));
    c->slab_last[c->cur] = batch;
    *slab = c->cur;
    return g;
}

/* ---- VCACHE_VERIFY (diagnostic) ----------------------------------------- */

int rsx_vcache_verify_on(rsx_vcache* c)
{
    if (c->ver || !c->nslab) return c->ver != NULL;
    rsx_vcache_ver* v = (rsx_vcache_ver*)calloc(1, sizeof *v);
    if (!v) return 0;
    v->ref = (u32*)calloc((size_t)c->nslab * (RSX_VCACHE_SLAB / 16u), sizeof(u32));
    if (!v->ref) { free(v); return 0; }
    c->ver = v;
    return 1;
}

void rsx_vcache_verify_clear(rsx_vcache* c)
{
    if (c->ver) memset(c->ver->ref, 0, (size_t)c->nslab * (RSX_VCACHE_SLAB / 16u) * sizeof(u32));
}

/* A conversion into [go, go + bytes) of the region in batch `batch`: none of
 * its bytes may be one a draw of this batch or of the previous one read
 * (stamp 1 + B with B >= batch - 1). */
static void rsx_vcv_write(rsx_vcache* c, u64 go, u64 bytes, u32 batch)
{
    rsx_vcache_ver* v = c->ver;
    const u64 a = (go - c->base) / 16u, b = (go - c->base + bytes + 15u) / 16u;
    u64 bad = 0;
    u32 worst = 0;
    for (u64 i = a; i < b; i++) {
        const u32 r = v->ref[i];
        if (r && r >= batch) { bad++; if (r > worst) worst = r; }
    }
    v->writes++;
    if (!bad) return;
    v->unsafe_writes++;
    v->unsafe_gran += bad;
    if (v->nlog < 8u) {
        v->nlog++;
        fprintf(stderr, "[VCVERIFY] UNSAFE write batch %u: arena 0x%llx +%llu over %llu granules a draw of batch %u"
                        " read%c", batch, (unsigned long long)go, (unsigned long long)bytes,
                (unsigned long long)bad, worst - 1u, 10);
    }
}

/* A draw the cache serves from the copy at arena offset g: the copy's bytes
 * are stamped with the batch (first, so a comparison skipped for want of
 * memory still guards them), then the reference conversion of the plan's
 * range is compared against the copy. */
static void rsx_vcv_serve(rsx_vcache* c, const rsx_vfetch_plan* p, const u8* arena, u64 g,
                          u32 n, u32 stride, u32 batch)
{
    rsx_vcache_ver* v = c->ver;
    const u64 bytes = (u64)n * stride;
    const u64 r0 = (g - c->base) / 16u, r1 = (g - c->base + bytes + 15u) / 16u;
    for (u64 i = r0; i < r1; i++) v->ref[i] = batch + 1u;
    if (bytes > v->tmp_cap) {
        u8* t = (u8*)realloc(v->tmp, (size_t)bytes);
        if (!t) return;
        v->tmp = t; v->tmp_cap = bytes;
    }
    rsx_ve_convert(p, NULL, p->vlo, n, v->tmp, stride);   /* as the stream path would */
    const u32 vb = p->nslots * 16u <= stride ? p->nslots * 16u : stride;   /* bytes the layout reads */
    if (vb != stride) v->odd_stride++;
    u64 diff = 0;
    for (u32 j = 0; j < n; j++) {
        const u8* x = arena + g + (u64)j * stride;
        const u8* y = v->tmp + (u64)j * stride;
        for (u32 k = 0; k < vb; k += 16u) {
#if RSX_VF_SSE41
            const __m128i a = _mm_stream_load_si128((__m128i*)(void*)(x + k));   /* write-combined */
            const __m128i b = _mm_loadu_si128((const __m128i*)(const void*)(y + k));
            u32 eq = (u32)_mm_movemask_epi8(_mm_cmpeq_epi8(a, b));
            for (; eq != 0xFFFFu; eq |= eq + 1u) diff++;   /* one per differing byte */
#else
            for (u32 q = 0; q < 16u; q++) diff += x[k + q] != y[k + q];
#endif
        }
    }
    v->draws++;
    v->bytes += (u64)n * vb;
    if (diff) {
        v->diff_draws++;
        v->diff_bytes += diff;
        if (v->nlog < 8u) {
            v->nlog++;
            fprintf(stderr, "[VCVERIFY] DIFF batch %u: range %u..%u stride %u at arena 0x%llx, %llu bytes differ%c",
                    batch, p->vlo, p->vhi, stride, (unsigned long long)g, (unsigned long long)diff, 10);
        }
    }
}

/* First probe slot of range [vlo, vhi] at `stride` under plan signature sig
 * (rsx_vfetch_plan_sig(p, 1)). */
static u32 rsx_vc_slot(const rsx_vcache* c, u64 sig, u32 vlo, u32 vhi, u32 stride)
{
    const u64 kh = rsx_mix64(rsx_mix64(sig, vlo | ((u64)vhi << 32)), stride);
    return (u32)(kh ^ (kh >> 29)) & (c->nent - 1u);
}

/* admit2: of the 8 probe entries from `slot` (all live), the least recently
 * used one that no draw used for min_age batches; NULL when every one was used
 * since. Replacing an entry never writes the arena (its copy is left to its
 * slab's recycling). */
static rsx_vcache_ent* rsx_vc_lru(rsx_vcache* c, u32 slot, u32 batch)
{
    const u32 age = c->min_age < 2u ? 2u : c->min_age;
    rsx_vcache_ent* best = NULL;
    for (u32 i = 0; i < 8; i++) {
        rsx_vcache_ent* q = &c->ent[(slot + i) & (c->nent - 1u)];
        if (q->last + age <= batch && (!best || q->last < best->last)) best = q;
    }
    return best;
}

static unsigned long long g_vc_hits_rep, g_vc_hits_all, g_vc_rep_bytes, g_vc_all_bytes;   /* VEMIT_STATS: hits already used this batch */
static unsigned long long g_vc_skipped, g_vc_skip_bytes, g_vc_syncs;                        /* VEMIT_STATS: hashes skipped */
static u32 g_vc_epoch = 1;
void rsx_vemit_sync(void) { g_vc_epoch++; g_vc_syncs++; }
static int rsx_vc_skip_on(void)
{
    static int v = -1;
    if (v < 0) { const char* e = getenv("VC_SKIPHASH"); v = !(e && *e == '0'); }
    return v;
}
/* An entry for exactly this key (signature, range, stride) is in the table: the range was converted before
 * (rsx_vc_get still checks its content). VC_PEEK=0: off (A/B). */
static int rsx_vc_peek(const rsx_vcache* c, u64 sig, u32 vlo, u32 vhi, u32 stride)
{
    const u32 m = c->nent - 1u, slot = rsx_vc_slot(c, sig, vlo, vhi, stride);
    for (u32 i = 0; i < 8; i++) {
        const rsx_vcache_ent* q = &c->ent[(slot + i) & m];
        if (q->slab_gen && q->sig == sig && q->lo == vlo && q->hi == vhi && q->stride == stride) return 1;
    }
    return 0;
}
static int rsx_vc_peek_on(void)
{
    static int v = -1;
    if (v < 0) { const char* e = getenv("VC_PEEK"); v = !(e && *e == '0'); }
    return v;
}

/* rsx_vcache_get; sigp: rsx_vfetch_plan_sig(p, 1) when the caller already has
 * it (VEMIT_FAST), else NULL. */
static int rsx_vc_get(rsx_vcache* c, const rsx_vfetch_plan* p, u32 stride,
                      u8* arena, u32 batch, u64* g, int* hit, const u64* sigp)
{
    *hit = 0;
    if (!c->nent || !p->hashable || stride < 16u || (stride & 15u) || p->vhi < p->vlo) return 0;
    const u32 n = p->vhi - p->vlo + 1u;
    const u64 bytes = (u64)n * stride;
    if (bytes > RSX_VCACHE_SLAB) return 0;
    const u64 sig = sigp ? *sigp : rsx_vfetch_plan_sig(p, 1);
    const u32 m = c->nent - 1u, slot = rsx_vc_slot(c, sig, p->vlo, p->vhi, stride);
    rsx_vcache_ent* e = NULL;
    rsx_vcache_ent* victim = NULL;
    for (u32 i = 0; i < 8; i++) {
        rsx_vcache_ent* q = &c->ent[(slot + i) & m];
        if (q->slab_gen && q->sig == sig && q->lo == p->vlo && q->hi == p->vhi && q->stride == stride) { e = q; break; }
        if (!victim && !rsx_vc_live(c, q)) victim = q;
    }
    rsx_vcache_diag* const dg = c->dg;   /* VCACHE_STATS */
    const u32 nseen = dg ? rsx_vcd_seen(dg, rsx_mix64(rsx_mix64(sig, p->vlo | ((u64)p->vhi << 32)), stride),
                                        batch, (u32)bytes) : 0;
    const int first = nseen == 1;
    if (e && e->bypass) { e->bypass--; e->last = batch; c->bypassed++; return 0; }
    /* admit2: a key the table does not hold and the filter has not seen is
     * held back -- its key goes into the filter and the draw to the stream
     * path; nothing is hashed, allocated or converted. Seen (a second
     * sighting), it goes on to be admitted. */
    if (!e && c->admit2) {
        const u64 k = rsx_mix64(rsx_mix64(sig, p->vlo | ((u64)p->vhi << 32)), stride) | 1u;
        u64* f = &c->seen[(u32)(k >> 32) & (RSX_VCACHE_SEEN - 1u)];
        if (*f != k) { *f = k; c->held++; return 0; }
    }
    const int live = e && rsx_vc_live(c, e);
    /* the same range, hashed (or converted) earlier in this batch with no sync point since: the guest memory
     * it reads has not changed as far as the command stream is concerned -- serve it as the hit it was */
    if (live && e->vbat == batch && e->vep == g_vc_epoch && e->slab != c->evac && rsx_vc_skip_on()) {
        c->slab_last[e->slab] = batch;
        e->dyn = 0; e->last = batch;
        *g = e->g; *hit = 1; c->hits++;
        g_vc_skipped++; g_vc_skip_bytes += bytes;
        if (dg) { rsx_vcache_dg* s = &dg->ent[e - c->ent]; s->last = batch; s->hits++; }
        if (c->ver) rsx_vcv_serve(c, p, arena, e->g, n, stride, batch);   /* VCACHE_VERIFY */
        return 1;
    }
    /* admit2: a new key whose probe window holds only ranges the frames still
     * use is refused before anything is hashed or allocated (nothing below
     * changes the table before the victim is taken) */
    rsx_vcache_ent* lru = NULL;
    if (!e && !victim && c->admit2) {
        lru = rsx_vc_lru(c, slot, batch);
        if (!lru) { c->refused++; return 0; }
    }
    /* Anything but a hit needs room; when there is none, give up before
     * paying for the content hash (the overflow of a working set larger
     * than the region lands here every draw). */
    if (!live && !rsx_vc_can_alloc(c, bytes, stride, batch)) {
        c->nofit++;
        if (dg) { if (first) dg->nofit_first++; else dg->nofit_seen++; }
        return 0;
    }
    u64 h;
    if (!rsx_vf_hash_sig(p, sig, &h)) return 0;
    if (live && e->h == h && e->slab == c->evac) {
        /* evac: the copy is in the slab being emptied -- convert the range
         * again into the current slab (as a miss would) and serve that, or
         * take the stream path; the old copy is not read, the slab not
         * stamped. */
        u32 slab;
        const u64 go = rsx_vc_alloc(c, bytes, stride, batch, &slab);
        if (go == ~0ull) {
            c->nofit++;
            if (dg) dg->nofit_seen++;
            return 0;
        }
        if (c->ver) rsx_vcv_write(c, go, bytes, batch);   /* VCACHE_VERIFY */
        rsx_ve_convert(p, NULL, p->vlo, n, arena + go, stride);
        rsx_vc_live_sub(c, e);
        e->g = go; e->slab = (u16)slab; e->slab_gen = c->slab_gen[slab]; e->dyn = 0; e->last = batch;
        e->vbat = batch; e->vep = g_vc_epoch;
        c->slab_live[slab] += (u32)bytes;
        *g = go; c->moved++;
        if (dg) { rsx_vcache_dg* s = &dg->ent[e - c->ent]; s->last = batch; s->hits++; }
        if (c->ver) rsx_vcv_serve(c, p, arena, go, n, stride, batch);   /* VCACHE_VERIFY */
        return 1;
    }
    if (live && e->h == h) {
        g_vc_hits_all++; g_vc_all_bytes += bytes;
        if (e->last == batch) { g_vc_hits_rep++; g_vc_rep_bytes += bytes; }
        c->slab_last[e->slab] = batch;
        e->dyn = 0; e->last = batch;
        e->vbat = batch; e->vep = g_vc_epoch;
        *g = e->g; *hit = 1; c->hits++;
        if (dg) { rsx_vcache_dg* s = &dg->ent[e - c->ent]; s->last = batch; s->hits++; }
        if (c->ver) rsx_vcv_serve(c, p, arena, e->g, n, stride, batch);   /* VCACHE_VERIFY */
        return 1;
    }
    u8 dyn = 0;
    if (e) {
        if (live) {                       /* same range, new content */
            dyn = (u8)(e->dyn + 1u);
            if (dyn >= 2u) { e->dyn = 0; e->bypass = 64; c->bypassed++; return 0; }
        } else dyn = e->dyn;              /* its slab was recycled */
        victim = e;
    }
    if (!victim) victim = lru;            /* admit2: never a range the frames still use */
    if (!victim) victim = &c->ent[slot];  /* forgetting a live entry is harmless */
    u32 slab;
    const u64 go = rsx_vc_alloc(c, bytes, stride, batch, &slab);
    if (go == ~0ull) {
        c->nofit++;
        if (dg) { if (first) dg->nofit_first++; else dg->nofit_seen++; }
        return 0;
    }
    if (c->ver) rsx_vcv_write(c, go, bytes, batch);   /* VCACHE_VERIFY */
    rsx_ve_convert(p, NULL, p->vlo, n, arena + go, stride);
    if (dg) rsx_vcd_admit(c, victim, e, live, nseen, batch);
    rsx_vc_live_sub(c, victim);                        /* evac: its old copy */
    if (c->evac_on) c->slab_live[slab] += (u32)bytes;
    victim->sig = sig; victim->h = h; victim->g = go;
    victim->lo = p->vlo; victim->hi = p->vhi; victim->stride = stride;
    victim->slab = (u16)slab; victim->slab_gen = c->slab_gen[slab];
    victim->dyn = dyn; victim->bypass = 0; victim->last = batch;
    victim->vbat = batch; victim->vep = g_vc_epoch;
    *g = go; c->misses++;
    if (c->ver) rsx_vcv_serve(c, p, arena, go, n, stride, batch);   /* VCACHE_VERIFY */
    return 1;
}

int rsx_vcache_get(rsx_vcache* c, const rsx_vfetch_plan* p, u32 stride,
                   u8* arena, u32 batch, u64* g, int* hit)
{
    return rsx_vc_get(c, p, stride, arena, batch, g, hit, NULL);
}

/* ---- one draw entry ------------------------------------------------------ */

static u32* rsx_vemit_scratch(size_t n)
{
    static u32* b; static size_t cap;
    if (n > cap) {
        u32* nb = (u32*)realloc(b, n * sizeof(u32));
        if (!nb) return NULL;
        b = nb; cap = n;
    }
    return b;
}

/* ---- rsx_vemit_run's per-index loops --------------------------------------
 * Every DRAW_INDEX_ARRAY entry (up to 256 indices) runs these, so they are
 * written for throughput; each produces exactly what the plain loop in its
 * comment does. */

/* gvi[k] = big-endian u16 q[k], k < n; returns min/max of gvi. */
static void rsx_ve_idx16(const u8* q, u32 n, u32* gvi, u32* lo_out, u32* hi_out)
{
    u32 k = 0, lo = 0xFFFFFFFFu, hi = 0;
#if RSX_VF_SSE41
    if (n >= 8) {
        const __m128i sl = _mm_setr_epi8(1, 0, -1, -1, 3, 2, -1, -1, 5, 4, -1, -1, 7, 6, -1, -1);
        const __m128i sh = _mm_setr_epi8(9, 8, -1, -1, 11, 10, -1, -1, 13, 12, -1, -1, 15, 14, -1, -1);
        __m128i vlo = _mm_set1_epi32(-1), vhi = _mm_setzero_si128();
        for (; k + 8 <= n; k += 8) {
            const __m128i x = _mm_loadu_si128((const __m128i*)(q + 2u * k));
            const __m128i a = _mm_shuffle_epi8(x, sl), b = _mm_shuffle_epi8(x, sh);
            _mm_storeu_si128((__m128i*)(gvi + k), a);
            _mm_storeu_si128((__m128i*)(gvi + k + 4), b);
            vlo = _mm_min_epu32(vlo, _mm_min_epu32(a, b));
            vhi = _mm_max_epu32(vhi, _mm_max_epu32(a, b));
        }
        vlo = _mm_min_epu32(vlo, _mm_shuffle_epi32(vlo, _MM_SHUFFLE(1, 0, 3, 2)));
        vlo = _mm_min_epu32(vlo, _mm_shuffle_epi32(vlo, _MM_SHUFFLE(2, 3, 0, 1)));
        vhi = _mm_max_epu32(vhi, _mm_shuffle_epi32(vhi, _MM_SHUFFLE(1, 0, 3, 2)));
        vhi = _mm_max_epu32(vhi, _mm_shuffle_epi32(vhi, _MM_SHUFFLE(2, 3, 0, 1)));
        lo = (u32)_mm_cvtsi128_si32(vlo); hi = (u32)_mm_cvtsi128_si32(vhi);
    }
#endif
    for (; k < n; k++) {
        const u32 v = ((u32)q[2u * k] << 8) | q[2u * k + 1u];
        gvi[k] = v;
        if (v < lo) lo = v;
        if (v > hi) hi = v;
    }
    *lo_out = lo; *hi_out = hi;
}

/* gvi[k] = big-endian u32 q[k], k < n; returns min/max of gvi. */
static void rsx_ve_idx32(const u8* q, u32 n, u32* gvi, u32* lo_out, u32* hi_out)
{
    u32 k = 0, lo = 0xFFFFFFFFu, hi = 0;
#if RSX_VF_SSE41
    if (n >= 4) {
        const __m128i sw = _mm_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12);
        __m128i vlo = _mm_set1_epi32(-1), vhi = _mm_setzero_si128();
        for (; k + 4 <= n; k += 4) {
            const __m128i a = _mm_shuffle_epi8(_mm_loadu_si128((const __m128i*)(q + 4u * k)), sw);
            _mm_storeu_si128((__m128i*)(gvi + k), a);
            vlo = _mm_min_epu32(vlo, a);
            vhi = _mm_max_epu32(vhi, a);
        }
        vlo = _mm_min_epu32(vlo, _mm_shuffle_epi32(vlo, _MM_SHUFFLE(1, 0, 3, 2)));
        vlo = _mm_min_epu32(vlo, _mm_shuffle_epi32(vlo, _MM_SHUFFLE(2, 3, 0, 1)));
        vhi = _mm_max_epu32(vhi, _mm_shuffle_epi32(vhi, _MM_SHUFFLE(1, 0, 3, 2)));
        vhi = _mm_max_epu32(vhi, _mm_shuffle_epi32(vhi, _MM_SHUFFLE(2, 3, 0, 1)));
        lo = (u32)_mm_cvtsi128_si32(vlo); hi = (u32)_mm_cvtsi128_si32(vhi);
    }
#endif
    for (; k < n; k++) {
        const u32 v = ((u32)q[4u * k] << 24) | ((u32)q[4u * k + 1u] << 16) |
                      ((u32)q[4u * k + 2u] << 8) | q[4u * k + 3u];
        gvi[k] = v;
        if (v < lo) lo = v;
        if (v > hi) hi = v;
    }
    *lo_out = lo; *hi_out = hi;
}

/* ib[j] = vis[j] + add (mod 2^32), j < n. ib may be write-combined memory:
 * only written, in order. */
static void rsx_ve_emit_ib(u32* ib, const u32* vis, u32 n, u32 add)
{
    u32 j = 0;
#if RSX_VF_SSE41
    const __m128i va = _mm_set1_epi32((int)add);
    for (; j + 4 <= n; j += 4)
        _mm_storeu_si128((__m128i*)(ib + j),
                         _mm_add_epi32(_mm_loadu_si128((const __m128i*)(vis + j)), va));
#endif
    for (; j < n; j++) ib[j] = vis[j] + add;
}

/* Distinct values among gvi[0..n), all in [lo, lo + span), span <= 4096 --
 * the popcount of the old 4096-bit set. A stamp per value instead of a bit:
 * the old bitmap's read-modify-write of one word chained every index that
 * fell into the same 64-vertex block through the store buffer. */
#define RSX_VC_SPAN_CAP 65536u   /* VC_SPAN's ceiling (rsx_vc_span_max) */
static u32 rsx_ve_distinct(const u32* gvi, u32 n, u32 lo)
{
    static u32 stamp[RSX_VC_SPAN_CAP];
    static u32 gen;
    if (++gen == 0) { memset(stamp, 0, sizeof stamp); gen = 1; }
    const u32 g = gen;
    u32 uniq = 0;
    for (u32 k = 0; k < n; k++) {
        u32* s = &stamp[(gvi[k] - lo) & (RSX_VC_SPAN_CAP - 1u)];
        uniq += *s != g;
        *s = g;
    }
    return uniq;
}

/* VC_SPAN=<n> (default 4096, at most RSX_VC_SPAN_CAP): the widest index span an entry may have and still
 * go to the converted-vertex cache (a wider one is deduped and converted into the stream every batch). */
/* VC_SPARSE=<r> (default 16; 0: the old rule, span <= n + n/4 + 16): an entry whose index span is at most r times
 * its distinct vertices (+16) goes to the converted-vertex cache, unused vertices of the span converted too.
 * inFamous 2 draws its meshes as 256-index chunks whose spans reach ~1700 vertices: deduped and converted into
 * the stream every frame under the old rule, cached once under a wider one. */
static u32 rsx_vc_sparse(void)
{
    static int v = -1;
    if (v < 0) { const char* e = getenv("VC_SPARSE"); v = e && *e ? atoi(e) : 16; if (v < 0) v = 0; if (v > 64) v = 64; }
    return (u32)v;
}
static int rsx_vc_cand(u32 span, u32 used)
{
    const u32 r = rsx_vc_sparse();
    return span <= 16u || (r ? (u64)span <= (u64)used * r + 16u : (u64)span <= (u64)used + used / 4u + 16u);
}
static int rsx_vc_dense(u32 span, u32 uniq)
{
    const u32 r = rsx_vc_sparse();
    return r ? (u64)span <= (u64)uniq * r + 16u : span <= uniq + uniq / 4u + 16u;
}
static u32 rsx_vc_span_max(void)
{
    static u32 v = 0;
    if (!v) {
        const char* e = getenv("VC_SPAN");
        u32 x = e && *e ? (u32)strtoul(e, NULL, 0) : 4096u;
        if (x < 16u) x = 16u;
        if (x > RSX_VC_SPAN_CAP) x = RSX_VC_SPAN_CAP;
        v = x;
    }
    return v;
}
/* The reference rsx_vemit_run (VEMIT_FAST=0); rsx_vemit_run_fast below
 * produces exactly what this does. */
static u32 rsx_vemit_run_ref(rsx_vemit* e)
{
    const rsx_state* st = e->st;
    const u32 used = rsx_vexpand_used(e->prim, e->count), nout = rsx_vexpand_count(e->prim, e->count);
    const u32 stride = e->stride;
    e->converted = 0; e->cached = 0;
    if (!used || !nout || !vm_base || stride < 16u) return 0;
    u32* buf = rsx_vemit_scratch((size_t)used + 3u * (size_t)nout);
    if (!buf) return 0;
    u32* gvi = buf; u32* vis = gvi + used + nout; u32* newv = vis + nout;
    u32 lo, hi;
    if (e->indexed) {
        /* the old read_guest_index: SET_INDEX_ARRAY_DMA [3:0] location
         * (0 local, 1 main), [7:4] type (1 = u16, else u32), big-endian;
         * the base resolved once, entries at base + k * size */
        const int local = ((st->index_array_dma & 0xF) == 0);
        const u8* ip = vm_base + cellGcmResolveLocated(local, st->index_array_offset);
        if (((st->index_array_dma >> 4) & 0xF) == 1)
            rsx_ve_idx16(ip + (u64)e->first * 2u, used, gvi, &lo, &hi);
        else
            rsx_ve_idx32(ip + (u64)e->first * 4u, used, gvi, &lo, &hi);
    } else {
        lo = 0xFFFFFFFFu; hi = 0;
        for (u32 k = 0; k < used; k++) {
            const u32 v = e->first + k;
            gvi[k] = v;
            if (v < lo) lo = v;
            if (v > hi) hi = v;
        }
    }
    /* vis[j] = gvi[order[j]] for rsx_vexpand's order, built directly: the
     * triangle list itself is gvi. */
    switch (e->prim) {
    case RSX_PRIMITIVE_TRIANGLES:
        vis = gvi;                                   /* order[j] = j, nout == used */
        break;
    case RSX_PRIMITIVE_QUADS:
        for (u32 q = 0, o = 0; q < e->count / 4u; q++, o += 6u) {
            const u32* v = gvi + q * 4u;             /* (v0,v1,v2) (v0,v2,v3) */
            vis[o] = v[0]; vis[o + 1] = v[1]; vis[o + 2] = v[2];
            vis[o + 3] = v[0]; vis[o + 4] = v[2]; vis[o + 5] = v[3];
        }
        break;
    default: {                                       /* STRIP / FAN (count >= 3) */
        const int fan = e->prim == RSX_PRIMITIVE_TRIANGLE_FAN;
        for (u32 t = 0, o = 0; t < e->count - 2u; t++, o += 3u) {
            u32 i1 = t + 1, i2 = t + 2;
            if (!fan && (t & 1)) { u32 x = i1; i1 = i2; i2 = x; }   /* strip winding */
            vis[o] = gvi[fan ? 0 : t]; vis[o + 1] = gvi[i1]; vis[o + 2] = gvi[i2];
        }
        break; }
    }

    rsx_vfetch_plan plan;
    rsx_vfetch_plan_init(&plan, st, e->mask, lo, hi);

    /* The cache converts, stores and hashes the whole planned range, so it
     * only pays when the range is mostly vertices this entry reads: span <=
     * 1.25 x distinct + 16. Sparse ranges -- and index orders whose
     * consecutive entries keep reaching far back, which would cache the same
     * vertices in many overlapping ranges -- take the per-record dedupe.
     * distinct <= used, so a span past used + used/4 + 16 cannot pass, and
     * one of at most 16 always does: neither needs the count. */
    int dense = 0;
    if (e->vc && e->vc->nent && (u64)(hi - lo) < rsx_vc_span_max()) {
        const u32 span = hi - lo + 1u;
        if (span <= 16u) dense = 1;
        else if (rsx_vc_cand(span, used)) {
            const u32 uniq = rsx_ve_distinct(gvi, used, lo);
            dense = rsx_vc_dense(span, uniq);
        }
    }
    if (dense) {
        u64 g; int hit;
        if (rsx_vcache_get(e->vc, &plan, stride, e->arena, e->batch, &g, &hit)) {
            const u32 e0 = (u32)(g / stride);
            rsx_ve_emit_ib(e->ib, vis, nout, e0 - lo);   /* e0 + (vis[j] - lo) */
            if (!hit) e->converted = hi - lo + 1u;
            e->cached = 1;
            return nout;
        }
    }

    /* Stream half: each distinct vertex converted once per record (dd). The
     * table must not outlive the attribute setup it was filled under. */
    const u64 sig = rsx_vfetch_plan_sig(&plan, 0) ^ ((u64)stride << 48);
    if (sig != *e->dd_sig) { rsx_vdedupe_reset(e->dd); *e->dd_sig = sig; }
    const u64 g0 = ((e->half0 + e->vb_used + stride - 1u) / stride) * stride;
    if (g0 + (u64)used * stride > e->half0 + e->half_bytes) return 0;
    u32 next = (u32)(g0 / stride);
    const u32 nn = rsx_vdedupe_run(e->dd, vis, nout, &next, e->ib, newv);
    /* The check above counts distinct indices, but the table is direct-mapped:
     * an index evicted by a colliding one is converted again when it recurs
     * (QUADS reuse v0/v2, strips and fans every vertex), so nn can reach nout.
     * Re-check the real count; the table entries just made point at elements
     * that will not be written, so drop them. ib entries already written are
     * harmless: the caller does not advance vp_ib_used on 0. */
    if (g0 + (u64)nn * stride > e->half0 + e->half_bytes) { rsx_vdedupe_reset(e->dd); return 0; }
    if (nn) {
        rsx_vfetch_convert(&plan, newv, 0, nn, e->arena + g0, stride);
        e->vb_used = (u32)(g0 + (u64)nn * stride - e->half0);
    }
    e->converted = nn;
    return nout;
}

/* ======================================================================
 * rsx_vemit_run, fast path (VEMIT_FAST; VEMIT_FAST=0 runs rsx_vemit_run_ref)
 *
 * The same control flow and the same results as the reference -- every ib
 * entry, arena byte, vb_used, dedupe-table byte and vertex-cache field --
 * with cheaper pieces. In the game the RSX thread reaches each entry with the
 * guest index / vertex lines and the path's own tables (dedupe table, cache
 * entries) out of L1/L2 (the FIFO walk, the record capture and the texture
 * hashing in between evict them), so most of the per-entry time was waiting:
 *   - prefetch, all of it hints (no value depends on one; a prefetch never
 *     faults, so a span may run past committed guest memory):
 *       rsx_vemit_prefetch  the backend announces the entry before it builds
 *                           the record: the index span (non-indexed: the
 *                           head of each array) is in flight meanwhile;
 *       next chunk          a full 256-index entry is usually followed by the
 *                           next 256 of the same stream: requested as soon as
 *                           this entry's indices are read;
 *       plan                the head of each vertex span, as it is resolved;
 *       cache probe         the first probe lines, before the distinct count;
 *       dedupe              each index's table entry, 16 indices ahead;
 *       conversion          each gathered vertex, 8 vertices ahead.
 *     VPREFETCH=0 turns all of them off.
 *   - rsx_ve_plan_init: rsx_vfetch_plan_init over the mask's set bits, the
 *     element size from a table instead of a switch.
 *   - rsx_ve_plan_sigs: both plan signatures as two interleaved chains, and
 *     only when the entry can use them (the cache key when it is a cache
 *     candidate, the dedupe key otherwise / afterwards).
 *   - rsx_ve_distinct_fast: a byte mark per value and a SAD sum.
 *   - rsx_ve_dedupe_fast: the (vi, g) pair probed and stored as one 8-byte
 *     word -- the same table bytes.
 *   - rsx_vk_convert: rsx_vfetch_convert with each slot's type and size fixed
 *     per call (one dispatch per slot instead of a nested switch), the element
 *     address folded to base + ei * stride (the same u32 arithmetic) and the
 *     same instructions per element (bswap/shuffle, the half-float integer
 *     path, the same divps by the same constants) -- bit-identical under any
 *     MXCSR mode.
 * ==================================================================== */

static int rsx_ve_fast_on(void)
{
    static int v = -1;
    if (v < 0) { const char* e = getenv("VEMIT_FAST"); v = !(e && *e == '0'); }
    return v;
}
static int rsx_ve_pf_on(void)
{
    static int v = -1;
    if (v < 0) { const char* e = getenv("VPREFETCH"); v = !(e && *e == '0'); }
    return v;
}
#if RSX_VF_SSE41
static int rsx_ve_check_on(void)   /* VFETCH_CHECK, read as rsx_vfetch_convert does */
{
    static int v = -1;
    if (v < 0) { const char* e = getenv("VFETCH_CHECK"); v = (e && *e && *e != '0') ? 1 : 0; }
    return v;
}
#endif

#if defined(__clang__) || defined(__GNUC__)
#define RSX_VE_INLINE static inline __attribute__((always_inline))
#define RSX_VE_PREFETCH(a) __builtin_prefetch((const void*)(a), 0, 3)
static inline u32 rsx_ve_ctz(u32 m) { return (u32)__builtin_ctz(m); }
#else
#define RSX_VE_INLINE static __forceinline
#define RSX_VE_PREFETCH(a) ((void)(a))
static inline u32 rsx_ve_ctz(u32 m) { u32 i = 0; while (!(m & 1u)) { m >>= 1; i++; } return i; }
#endif

#define RSX_VE_PF_LINES 16u   /* lines of an index span / a hinted array head (1 KB)   */
#define RSX_VE_PF_HEAD  8u    /* lines at the head of each vertex span, at plan time:
                               * the loops below prefetch ahead on their own, and a
                               * long burst only queues behind the miss buffers      */
#define RSX_VE_PFD_IDX  16u   /* dedupe: table entry requested this many indices ahead */
#define RSX_VE_PFD_VTX  8u    /* conversion: vertex requested this many vertices ahead */

/* Prefetch the cache lines of host [p, p + len), at most maxl of them. */
static inline void rsx_ve_pf(const u8* p, u64 len, u32 maxl)
{
    uintptr_t a = (uintptr_t)p & ~(uintptr_t)63u;
    const uintptr_t end = (uintptr_t)p + (uintptr_t)len;
    for (u32 k = 0; a < end && k < maxl; a += 64u, k++) RSX_VE_PREFETCH(a);
}

void rsx_vemit_prefetch(const rsx_state* st, u32 prim, u32 first, u32 count, int indexed)
{
    if (!st || !vm_base || !rsx_ve_fast_on() || !rsx_ve_pf_on()) return;
    const u32 used = rsx_vexpand_used(prim, count);
    if (!used) return;
    if (indexed) {
        /* the span rsx_vemit_run reads: the base resolved once, entries at
         * base + k * size */
        const int local = ((st->index_array_dma & 0xF) == 0);
        const u64 sz = (((st->index_array_dma >> 4) & 0xF) == 1) ? 2u : 4u;
        const u8* ip = vm_base + cellGcmResolveLocated(local, st->index_array_offset);
        rsx_ve_pf(ip + (u64)first * sz, (u64)used * sz, RSX_VE_PF_LINES);
        return;
    }
    /* the head of vertices first .. first + used - 1 of every enabled
     * per-vertex array; an interleaved array starting inside the span just
     * requested is skipped */
    uintptr_t lo = 0, hi = 0;
    for (u32 i = 0; i < 16; i++) {
        const rsx_vertex_attrib* a = &st->vertex_attribs[i];
        if (!a->enabled || !a->stride || a->frequency > 1) continue;
        const u32 off = (a->offset & 0x7FFFFFFFu) + first * a->stride;
        const u8* h = vm_base + cellGcmResolveLocated((a->offset & 0x80000000u) ? 0 : 1, off);
        if ((uintptr_t)h >= lo && (uintptr_t)h < hi) continue;
        const u64 len = (u64)(used - 1u) * a->stride + 16u;
        rsx_ve_pf(h, len, RSX_VE_PF_LINES);
        lo = (uintptr_t)h; hi = (uintptr_t)h + (uintptr_t)len;
    }
}

/* rsx_vfetch_plan_init, slot for slot (the same fields, the same zeroes),
 * iterating the mask's set bits; with pf, the head of each FAST slot's
 * element span is requested as soon as it is resolved (once per interleaved
 * buffer). */
static void rsx_ve_plan_init(rsx_vfetch_plan* p, const rsx_state* st, u32 mask, u32 vlo, u32 vhi, int pf)
{
    /* bytes per component of types 1..7 (6, CMP, is one 4-byte word); types
     * 0 and > 7 are SLOW with bytes 0, as in the reference's switch */
    static const u8 cb[8] = { 0, 2, 4, 2, 1, 2, 0, 1 };
    p->st = st;
    p->mask = mask & 0xFFFFu;
    p->nslots = 0;
    p->vlo = vlo; p->vhi = vhi;
    p->hashable = 1;
    if (vhi < vlo) vhi = vlo;
    const int nofreq = rsx_vf_nofreq();
    uintptr_t pf_lo = 0, pf_hi = 0;
    for (u32 m = p->mask; m; m &= m - 1u) {
        const u32 i = rsx_ve_ctz(m);
        rsx_vf_slot* s = &p->s[p->nslots++];
        memset(s, 0, sizeof *s);
        s->idx = (u8)i;
        memcpy(s->k, st->vertex_data4f[i], sizeof s->k);
        const rsx_vertex_attrib* a = &st->vertex_attribs[i];
        if (!a->enabled || a->stride == 0 || !vm_base) { s->mode = RSX_VF_CONST; continue; }
        s->stride = a->stride;
        s->freq = a->frequency;
        s->off = a->offset & 0x7FFFFFFFu;
        s->loc = (a->offset & 0x80000000u) ? 0 : 1;
        if (a->frequency > 1 && !nofreq)
            s->fmode = (st->frequency_divider_op & (1u << i)) ? 2 : 1;
        u32 n = a->size ? a->size : 4; if (n > 4) n = 4;
        s->n = (u8)n;
        s->type = (u8)a->type;
        if (a->type == 0 || a->type > 7) { s->mode = RSX_VF_SLOW; p->hashable = 0; continue; }
        s->bytes = (u8)(a->type == 6 ? 4u : cb[a->type] * n);
        u32 elo, ehi;
        if (s->fmode == 0)      { elo = vlo; ehi = vhi; }
        else if (s->fmode == 1) { elo = vlo / s->freq; ehi = vhi / s->freq; }
        else {
            const u32 f = s->freq;
            if (vhi - vlo >= f - 1u) { elo = 0; ehi = f - 1u; }
            else {
                const u32 r0 = vlo % f, r1 = vhi % f;
                if (r0 <= r1) { elo = r0; ehi = r1; } else { elo = 0; ehi = f - 1u; }
            }
        }
        u32 ea0;
        if (!rsx_vf_linear(s, elo, ehi, &ea0)) { s->mode = RSX_VF_SLOW; p->hashable = 0; continue; }
        s->mode = RSX_VF_FAST;
        s->elo = elo; s->ehi = ehi; s->ea0 = ea0;
        if (pf) {
            const u8* h = vm_base + ea0;
            if ((uintptr_t)h < pf_lo || (uintptr_t)h >= pf_hi) {
                const u64 len = (u64)(ehi - elo) * s->stride + s->bytes;
                rsx_ve_pf(h, len, RSX_VE_PF_HEAD);
                pf_lo = (uintptr_t)h; pf_hi = (uintptr_t)h + (uintptr_t)len;
            }
        }
    }
}

/* rsx_vfetch_plan_sig(p, 0) and rsx_vfetch_plan_sig(p, 1), mix for mix, as two
 * interleaved chains (the multiplies of one hide the other's latency). */
static void rsx_ve_plan_sigs(const rsx_vfetch_plan* p, u64* sig0, u64* sig1)
{
    u64 h0 = rsx_mix64(0x5EEDull, p->mask | ((u64)p->nslots << 16) | ((u64)rsx_vf_nofreq() << 24));
    u64 h1 = h0;
    for (u32 si = 0; si < p->nslots; si++) {
        const rsx_vf_slot* s = &p->s[si];
        u64 k0, k1; memcpy(&k0, s->k, 8); memcpy(&k1, s->k + 2, 8);
        const u64 w = (u64)s->mode | ((u64)s->type << 8) | ((u64)s->n << 16) | ((u64)s->fmode << 24) |
                      ((u64)s->idx << 32) | ((u64)s->loc << 40);
        h0 = rsx_mix64(h0, w);  h1 = rsx_mix64(h1, w);
        h0 = rsx_mix64(h0, k0); h1 = rsx_mix64(h1, k0);
        h0 = rsx_mix64(h0, k1); h1 = rsx_mix64(h1, k1);
        if (s->mode == RSX_VF_CONST) continue;
        const u64 sf = (u64)s->stride | ((u64)s->freq << 32);
        h0 = rsx_mix64(h0, sf); h1 = rsx_mix64(h1, sf);
        h0 = rsx_mix64(h0, (u64)s->off); h1 = rsx_mix64(h1, (u64)s->off);
        if (s->mode == RSX_VF_FAST)
            h1 = rsx_mix64(h1, (u64)s->ea0 | ((u64)s->elo << 32));
    }
    *sig0 = h0; *sig1 = h1;
}

/* rsx_ve_distinct for span = hi - lo + 1 <= 4096 (every gvi in [lo, hi]):
 * mark each value's byte, sum the marks 16 at a time, clear them again (the
 * array is all zero between calls). */
static u32 rsx_ve_distinct_fast(const u32* gvi, u32 n, u32 lo, u32 span)
{
    static u64 markw[(RSX_VC_SPAN_CAP + 16u) / 8u];      /* 8-byte aligned; SSE below loads unaligned */
    u8* const mark = (u8*)markw;
    for (u32 k = 0; k < n; k++) mark[gvi[k] - lo] = 1;
    const u32 nb = (span + 15u) & ~15u;
    u32 uniq = 0;
#if RSX_VF_SSE41
    __m128i acc = _mm_setzero_si128();
    for (u32 o = 0; o < nb; o += 16u) {
        const __m128i v = _mm_loadu_si128((const __m128i*)(mark + o));
        acc = _mm_add_epi64(acc, _mm_sad_epu8(v, _mm_setzero_si128()));
        _mm_storeu_si128((__m128i*)(mark + o), _mm_setzero_si128());
    }
    uniq = (u32)_mm_cvtsi128_si32(acc) + (u32)_mm_extract_epi32(acc, 2);
#else
    for (u32 o = 0; o < nb; o++) { uniq += mark[o]; mark[o] = 0; }
#endif
    return uniq;
}

/* rsx_vdedupe_run with the entry's (vi, g) pair compared and stored as one
 * little-endian 8-byte word (vi at +0, g at +4): the same table bytes, the
 * same ib / newv / counts. The table (64 KB) is mostly out of L1/L2 when an
 * entry starts, so each index's entry is requested RSX_VE_PFD_IDX ahead. */
#define RSX_VE_DD_SLOT(vi) (((u32)(vi) * 2654435761u) >> (32 - RSX_VDEDUPE_BITS))
/* direct: the slot is the index itself (mod the table) -- for a stream-range draw, whose indices are a compact
 * 0..~1023 range: sequential lines, no collisions (any slot function gives the same picture: a collision only
 * repeats a vertex) */
static u32 rsx_ve_dedupe_fast(rsx_vdedupe* d, const u32* vis, u32 n, u32* next_elem, u32* ib, u32* newv, int pf, int direct)
{
    const u32 dm = direct ? 1u : 0u;
    if (d->gen == 0) rsx_vdedupe_reset(d);
    const u64 g64 = (u64)d->gen << 32;
    u32 e = *next_elem, nn = 0;
#define RSX_VE_DD_STEP(j)                                               \
    do {                                                                \
        const u32 vi = vis[j];                                          \
        rsx_vdedupe_ent* t = &d->t[dm ? (vi & ((1u << RSX_VDEDUPE_BITS) - 1u)) : RSX_VE_DD_SLOT(vi)]; \
        const u64 key = (u64)vi | g64;                                  \
        u64 cur; memcpy(&cur, t, 8);                                    \
        const u32 te = t->e;                                            \
        const u32 miss = cur != key;                                    \
        const u32 el = RSX_VF_UNPREDICTABLE(miss) ? e : te;             \
        memcpy(t, &key, 8);                                             \
        t->e = el;                                                      \
        ib[j] = el;                                                     \
        newv[nn] = vi;                                                  \
        nn += miss;                                                     \
        e += miss;                                                      \
    } while (0)
    u32 j = 0;
    if (pf && !dm && n > RSX_VE_PFD_IDX) {
        for (u32 k = 0; k < RSX_VE_PFD_IDX; k++) RSX_VE_PREFETCH(&d->t[RSX_VE_DD_SLOT(vis[k])]);
        for (; j < n - RSX_VE_PFD_IDX; j++) {
            RSX_VE_PREFETCH(&d->t[RSX_VE_DD_SLOT(vis[j + RSX_VE_PFD_IDX])]);
            RSX_VE_DD_STEP(j);
        }
    }
    for (; j < n; j++) RSX_VE_DD_STEP(j);
#undef RSX_VE_DD_STEP
    *next_elem = e;
    return nn;
}

/* ---- specialised conversion ----------------------------------------------- */
#if RSX_VF_SSE41
enum {
    RSX_VK_CONST = 0, RSX_VK_GEN,
    RSX_VK_F32 = 2,                 /* + n - 1 */
    RSX_VK_F16 = 6, RSX_VK_UBN = 10, RSX_VK_UB = 14, RSX_VK_S1 = 18, RSX_VK_S32K = 22,
    RSX_VK_CMP = 26
};
typedef struct rsx_vk {
    u32 kind;
    u32 base;        /* ea0 - elo * stride: element ei at vm_base + (u32)(base + ei * stride) */
    u32 stride, elo, span;
    const rsx_vf_slot* s;
} rsx_vk;

/* rsx_vf_conv with type / n / bytes constant at each call site: the same
 * operations on the same values. */
RSX_VE_INLINE void rsx_vk_conv(const u32 type, const u32 n, const u32 bytes, const float* k, const u8* p, float* d)
{
    const __m128i bswap32 = _mm_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12);
    const __m128i bswap16 = _mm_setr_epi8(1, 0, 3, 2, 5, 4, 7, 6, 9, 8, 11, 10, 13, 12, 15, 14);
    __m128 v;
    switch (type) {
    case 2: {
        __m128i x; u32 w;
        switch (n) {
        case 4:  x = _mm_loadu_si128((const __m128i*)p); break;
        case 3:  memcpy(&w, p + 8, 4);
                 x = _mm_insert_epi32(_mm_loadl_epi64((const __m128i*)p), (int)w, 2); break;
        case 2:  x = _mm_loadl_epi64((const __m128i*)p); break;
        default: memcpy(&w, p, 4); x = _mm_cvtsi32_si128((int)w); break;
        }
        v = rsx_vf_keep(_mm_castsi128_ps(_mm_shuffle_epi8(x, bswap32)), k, n);
        break; }
    case 3: {
        const __m128i h = _mm_cvtepu16_epi32(_mm_shuffle_epi8(
            _mm_cvtsi64_si128((long long)rsx_vf_ld_upto8(p, bytes)), bswap16));
        const __m128i sgn = _mm_slli_epi32(_mm_and_si128(h, _mm_set1_epi32(0x8000)), 16);
        const __m128i em  = _mm_and_si128(h, _mm_set1_epi32(0x7FFF));
        const __m128i ex  = _mm_srli_epi32(em, 10);
        const __m128i nrm = _mm_or_si128(sgn, _mm_add_epi32(_mm_slli_epi32(em, 13), _mm_set1_epi32(112 << 23)));
        const __m128i inf = _mm_or_si128(sgn, _mm_or_si128(_mm_set1_epi32(0x7F800000),
                                _mm_slli_epi32(_mm_and_si128(h, _mm_set1_epi32(0x3FF)), 13)));
        __m128i r = _mm_blendv_epi8(nrm, inf, _mm_cmpeq_epi32(ex, _mm_set1_epi32(31)));
        r = _mm_blendv_epi8(r, sgn, _mm_cmpeq_epi32(ex, _mm_setzero_si128()));
        v = rsx_vf_keep(_mm_castsi128_ps(r), k, n);
        break; }
    case 4:
    case 7: {
        const __m128i x = _mm_cvtepu8_epi32(_mm_cvtsi32_si128((int)(u32)rsx_vf_ld_upto8(p, bytes)));
        v = _mm_cvtepi32_ps(x);
        if (type == 4) v = _mm_div_ps(v, _mm_set1_ps(255.0f));
        v = rsx_vf_keep(v, k, n);
        break; }
    case 1:
    case 5: {
        const __m128i x = _mm_cvtepi16_epi32(_mm_shuffle_epi8(
            _mm_cvtsi64_si128((long long)rsx_vf_ld_upto8(p, bytes)), bswap16));
        v = _mm_cvtepi32_ps(x);
        if (type == 1) v = _mm_div_ps(v, _mm_set1_ps(32767.0f));
        v = rsx_vf_keep(v, k, n);
        break; }
    default: {   /* 6: CMP 11:11:10, w = 1 regardless of size */
        u32 raw; memcpy(&raw, p, 4);
        raw = (raw >> 24) | ((raw >> 8) & 0xFF00u) | ((raw << 8) & 0xFF0000u) | (raw << 24);
        const s32 x = ((s32)(raw << 21)) >> 21;
        const s32 y = ((s32)(raw << 10)) >> 21;
        const s32 z = ((s32)raw) >> 22;
        v = _mm_div_ps(_mm_cvtepi32_ps(_mm_setr_epi32(x, y, z, 1)),
                       _mm_setr_ps(1023.0f, 1023.0f, 511.0f, 1.0f));
        break; }
    }
    _mm_storeu_ps(d, v);
}

/* The reference's per-slot code, for the slots and elements the specialised
 * cases do not take (frequency divisor, SLOW, outside the planned range). */
static void rsx_vk_gen(const rsx_vfetch_plan* p, const rsx_vf_slot* s, u32 vi, float* d)
{
    if (s->mode == RSX_VF_FAST) {
        u32 ei = vi;
        if (s->fmode == 1) ei = vi / s->freq;
        else if (s->fmode == 2) ei = vi % s->freq;
        if (ei - s->elo <= s->ehi - s->elo) {
            rsx_vf_conv(s, vm_base + (u32)(s->ea0 + (ei - s->elo) * s->stride), d);
            return;
        }
    } else if (s->mode == RSX_VF_CONST) {
        memcpy(d, s->k, 16);
        return;
    }
    float t[4];
    rsx_fetch_attrib(p->st, s->idx, vi, t);
    memcpy(d, t, 16);
}

static void rsx_vk_convert(const rsx_vfetch_plan* p, const u32* vis, u32 first, u32 n, void* out, u32 out_stride)
{
    rsx_vk vk[16];
    const u32 ns = p->nslots;
    for (u32 si = 0; si < ns; si++) {
        const rsx_vf_slot* s = &p->s[si];
        rsx_vk* q = &vk[si];
        q->s = s;
        q->base = s->ea0 - s->elo * s->stride;
        q->stride = s->stride; q->elo = s->elo; q->span = s->ehi - s->elo;
        if (s->mode == RSX_VF_CONST)                     q->kind = RSX_VK_CONST;
        else if (s->mode != RSX_VF_FAST || s->fmode)     q->kind = RSX_VK_GEN;
        else switch (s->type) {
            case 2:  q->kind = RSX_VK_F32  + s->n - 1u; break;
            case 3:  q->kind = RSX_VK_F16  + s->n - 1u; break;
            case 4:  q->kind = RSX_VK_UBN  + s->n - 1u; break;
            case 7:  q->kind = RSX_VK_UB   + s->n - 1u; break;
            case 1:  q->kind = RSX_VK_S1   + s->n - 1u; break;
            case 5:  q->kind = RSX_VK_S32K + s->n - 1u; break;
            case 6:  q->kind = RSX_VK_CMP;              break;
            default: q->kind = RSX_VK_GEN;              break;
        }
    }
    /* Gathered vertices (vis: the record's new vertices in first-use order)
     * are requested RSX_VE_PFD_VTX vertices ahead: per guest buffer
     * (interleaved attributes share one) the lines of [base + vi * stride,
     * + ext) -- its first and last byte. A sequential range (vis NULL) is
     * left to the hardware prefetcher. */
    u32 hb[4], hs[4], he[4], nh = 0;
    if (vis && rsx_ve_pf_on()) {
        for (u32 si = 0; si < ns; si++) {
            const rsx_vk* q = &vk[si];
            if (q->kind == RSX_VK_CONST || q->kind == RSX_VK_GEN) continue;
            const u32 b = q->base, st = q->stride, nb = q->s->bytes;
            u32 h = 0;
            for (; h < nh; h++) {
                if (hs[h] != st) continue;
                if ((u32)(b - hb[h]) < st) { const u32 x = (b - hb[h]) + nb; if (x > he[h]) he[h] = x; break; }
                if ((u32)(hb[h] - b) < st) { const u32 x = (hb[h] - b) + he[h]; he[h] = x > nb ? x : nb; hb[h] = b; break; }
            }
            if (h == nh && nh < 4) { hb[nh] = b; hs[nh] = st; he[nh] = nb; nh++; }
        }
        for (u32 h = 0; h < nh; h++) he[h] = he[h] ? he[h] - 1u : 0u;   /* offset of the last byte */
        for (u32 j = 0; j < n && j < RSX_VE_PFD_VTX; j++)
            for (u32 h = 0; h < nh; h++) {
                const u8* a = vm_base + (u32)(hb[h] + vis[j] * hs[h]);
                RSX_VE_PREFETCH(a); RSX_VE_PREFETCH(a + he[h]);
            }
    }
    u8* o = (u8*)out;
    for (u32 j = 0; j < n; j++, o += out_stride) {
        const u32 vi = vis ? vis[j] : first + j;
        if (nh && j + RSX_VE_PFD_VTX < n) {
            const u32 vn = vis[j + RSX_VE_PFD_VTX];
            for (u32 h = 0; h < nh; h++) {
                const u8* a = vm_base + (u32)(hb[h] + vn * hs[h]);
                RSX_VE_PREFETCH(a); RSX_VE_PREFETCH(a + he[h]);
            }
        }
        float* d = (float*)o;
        for (u32 si = 0; si < ns; si++, d += 4) {
            const rsx_vk* q = &vk[si];
#define RSX_VK_CASE(K, T, N, B)                                                         \
            case K:                                                                     \
                if (vi - q->elo <= q->span)                                             \
                    rsx_vk_conv(T, N, B, q->s->k, vm_base + (u32)(q->base + vi * q->stride), d); \
                else rsx_vk_gen(p, q->s, vi, d);                                        \
                break;
            switch (q->kind) {
            case RSX_VK_CONST: _mm_storeu_ps(d, _mm_loadu_ps(q->s->k)); break;
            RSX_VK_CASE(RSX_VK_F32 + 0, 2, 1, 4)  RSX_VK_CASE(RSX_VK_F32 + 1, 2, 2, 8)
            RSX_VK_CASE(RSX_VK_F32 + 2, 2, 3, 12) RSX_VK_CASE(RSX_VK_F32 + 3, 2, 4, 16)
            RSX_VK_CASE(RSX_VK_F16 + 0, 3, 1, 2)  RSX_VK_CASE(RSX_VK_F16 + 1, 3, 2, 4)
            RSX_VK_CASE(RSX_VK_F16 + 2, 3, 3, 6)  RSX_VK_CASE(RSX_VK_F16 + 3, 3, 4, 8)
            RSX_VK_CASE(RSX_VK_UBN + 0, 4, 1, 1)  RSX_VK_CASE(RSX_VK_UBN + 1, 4, 2, 2)
            RSX_VK_CASE(RSX_VK_UBN + 2, 4, 3, 3)  RSX_VK_CASE(RSX_VK_UBN + 3, 4, 4, 4)
            RSX_VK_CASE(RSX_VK_UB + 0, 7, 1, 1)   RSX_VK_CASE(RSX_VK_UB + 1, 7, 2, 2)
            RSX_VK_CASE(RSX_VK_UB + 2, 7, 3, 3)   RSX_VK_CASE(RSX_VK_UB + 3, 7, 4, 4)
            RSX_VK_CASE(RSX_VK_S1 + 0, 1, 1, 2)   RSX_VK_CASE(RSX_VK_S1 + 1, 1, 2, 4)
            RSX_VK_CASE(RSX_VK_S1 + 2, 1, 3, 6)   RSX_VK_CASE(RSX_VK_S1 + 3, 1, 4, 8)
            RSX_VK_CASE(RSX_VK_S32K + 0, 5, 1, 2) RSX_VK_CASE(RSX_VK_S32K + 1, 5, 2, 4)
            RSX_VK_CASE(RSX_VK_S32K + 2, 5, 3, 6) RSX_VK_CASE(RSX_VK_S32K + 3, 5, 4, 8)
            RSX_VK_CASE(RSX_VK_CMP, 6, 4, 4)
            default: rsx_vk_gen(p, q->s, vi, d); break;
            }
#undef RSX_VK_CASE
        }
    }
}
#endif /* RSX_VF_SSE41 */

/* rsx_vfetch_convert, or (VEMIT_FAST) rsx_vk_convert: the same bytes.
 * VFETCH_CHECK keeps the reference and its read-back check. */
static void rsx_ve_convert(const rsx_vfetch_plan* p, const u32* vis, u32 first, u32 n, void* out, u32 out_stride)
{
#if RSX_VF_SSE41
    if (rsx_ve_fast_on() && !rsx_ve_check_on()) {
        rsx_vk_convert(p, vis, first, n, out, out_stride);
        return;
    }
#endif
    rsx_vfetch_convert(p, vis, first, n, out, out_stride);
}

/* VEMIT_STATS=1: entries / indices / converted vertices per path, every ~2 s (stderr). */
static int rsx_vs_on = -1;
static struct { unsigned long long ent[8], idx[8], conv[8], spanmax[8], cyc[8]; unsigned long long t0; int last; unsigned long long sub[5];
                unsigned long long rent[3], ridx[3], rcyc[3], rcat[3][8], rmask[4]; u32 rmaskv[4];
                unsigned long long st_t[5], st_conv; unsigned long long rsub[3][5], rconv[3];
                unsigned long long cullc[6]; u64 cullk[6]; unsigned long long hp[3], same[2]; } rsx_vs;
/* the stream-only range (rsx_vemit_set_stream_range) */
static u32 s_strm_lo, s_strm_hi;
/* VEMIT_STATS ring census: a draw is "ring" when an enabled attribute lies in the stream-only range (a title's
 * per-frame vertex ring): 0 none, 1 every array attribute in it, 2 mixed */
static int rsx_vs_ringcls(const rsx_state* st, u32 mask, u32* rm)
{
    int nr = 0, no = 0;
    *rm = 0;
    for (u32 i = 0; i < 16; i++) {
        if (!(mask >> i & 1u)) continue;
        const rsx_vertex_attrib* a = &st->vertex_attribs[i];
        if (!a->enabled || !a->stride) continue;
        const u32 off = a->offset & 0x7FFFFFFFu;
        if (!(a->offset & 0x80000000u) && off >= s_strm_lo && off < s_strm_hi) { nr++; *rm |= 1u << i; } else no++;
    }
    return nr ? (no ? 2 : 1) : 0;
}
static const char* const rsx_vs_name[8] = { "hit", "cache-conv", "wide", "sparse", "cand-notdense", "nohash", "vcget0", "other" };
static void rsx_vs_add(int c, u32 nout, u32 conv, u32 span)
{
    if (rsx_vs_on < 0) { const char* x = getenv("VEMIT_STATS"); rsx_vs_on = x && *x == '1'; }
    if (!rsx_vs_on) return;
    rsx_vs.last = c; rsx_vs.ent[c]++; rsx_vs.idx[c] += nout; rsx_vs.conv[c] += conv; if (span > rsx_vs.spanmax[c]) rsx_vs.spanmax[c] = span;
    const unsigned long long now = (unsigned long long)clock() * 1000ull / CLOCKS_PER_SEC;
    if (!rsx_vs.t0) rsx_vs.t0 = now;
    if (now - rsx_vs.t0 >= 2000) {
        fprintf(stderr, "[VSTATS] per 2s:");
        for (int i = 0; i < 8; i++)
            if (rsx_vs.ent[i]) fprintf(stderr, " %s e%llu i%llu c%llu smax%llu Mcyc%llu;", rsx_vs_name[i], rsx_vs.ent[i], rsx_vs.idx[i], rsx_vs.conv[i], rsx_vs.spanmax[i], rsx_vs.cyc[i] / 1000000ull);
        fprintf(stderr, " | hashed hits used again in their batch %llu of %llu (%llu of %llu MB) | hash skipped %llu (%llu MB), syncs %llu",
                g_vc_hits_rep, g_vc_hits_all, g_vc_rep_bytes >> 20, g_vc_all_bytes >> 20, g_vc_skipped, g_vc_skip_bytes >> 20, g_vc_syncs);
        g_vc_hits_rep = g_vc_hits_all = g_vc_rep_bytes = g_vc_all_bytes = g_vc_skipped = g_vc_skip_bytes = g_vc_syncs = 0;
        fprintf(stderr, " | hit Mcyc: idx %llu plan %llu (init %llu sigs %llu density %llu) get %llu emit %llu%c", rsx_vs.sub[0] / 1000000ull,
                rsx_vs.sub[1] / 1000000ull, rsx_vs.hp[0] / 1000000ull, rsx_vs.hp[1] / 1000000ull, rsx_vs.hp[2] / 1000000ull,
                rsx_vs.sub[2] / 1000000ull, rsx_vs.sub[3] / 1000000ull, 10);
        static const char* const rn[3] = { "noring", "ringonly", "ringmixed" };
        fprintf(stderr, "[VSTATS-RING]");
        for (int r = 0; r < 3; r++) {
            fprintf(stderr, " %s e%llu i%llu Mcyc%llu conv%llu [stream Mcyc idx %llu plan %llu dedupe %llu conv %llu] (", rn[r], rsx_vs.rent[r], rsx_vs.ridx[r], rsx_vs.rcyc[r] / 1000000ull,
                    rsx_vs.rconv[r], rsx_vs.rsub[r][0] / 1000000ull, rsx_vs.rsub[r][1] / 1000000ull, rsx_vs.rsub[r][2] / 1000000ull, rsx_vs.rsub[r][3] / 1000000ull);
            for (int i = 0; i < 8; i++) if (rsx_vs.rcat[r][i]) fprintf(stderr, "%s %llu ", rsx_vs_name[i], rsx_vs.rcat[r][i]);
            fprintf(stderr, ");");
        }
        fprintf(stderr, " ring cull (enable face front):");
        for (int k = 0; k < 6; k++) if (rsx_vs.cullc[k]) fprintf(stderr, " %u/%04X/%04X x%llu", (u32)(rsx_vs.cullk[k] >> 32),
                                                                   (u32)(rsx_vs.cullk[k] >> 16) & 0xFFFFu, (u32)rsx_vs.cullk[k] & 0xFFFFu, rsx_vs.cullc[k]);
        fprintf(stderr, " ring masks:");
        for (int k = 0; k < 4; k++) if (rsx_vs.rmask[k]) fprintf(stderr, " %04X x%llu", rsx_vs.rmaskv[k], rsx_vs.rmask[k]);
        fprintf(stderr, "%c", 10);
        memset(&rsx_vs, 0, sizeof rsx_vs); rsx_vs.t0 = now;
    }
}
void rsx_vemit_set_stream_range(u32 lo, u32 hi) { s_strm_lo = lo; s_strm_hi = hi; }
static int rsx_ve_in_stream(const rsx_state* st, u32 mask)
{
    for (u32 m = mask & 0xFFFFu; m; m &= m - 1u) {
        const rsx_vertex_attrib* a = &st->vertex_attribs[rsx_ve_ctz(m)];
        const u32 off = a->offset & 0x7FFFFFFFu;
        if (a->enabled && a->stride && !(a->offset & 0x80000000u) && off >= s_strm_lo && off < s_strm_hi) return 1;
    }
    return 0;
}
static u32 rsx_vemit_run_fast(rsx_vemit* e)
{
    const rsx_state* st = e->st;
    const u32 used = rsx_vexpand_used(e->prim, e->count), nout = rsx_vexpand_count(e->prim, e->count);
    const u32 stride = e->stride;
    e->converted = 0; e->cached = 0;
    if (!used || !nout || !vm_base || stride < 16u) return 0;
    u32* buf = rsx_vemit_scratch((size_t)used + 3u * (size_t)nout);
    if (!buf) return 0;
    u32* gvi = buf; u32* vis = gvi + used + nout; u32* newv = vis + nout;
    const int pf = rsx_ve_pf_on();
    u32 lo, hi;
    if (e->indexed) {
        const int local = ((st->index_array_dma & 0xF) == 0);
        const u8* ip = vm_base + cellGcmResolveLocated(local, st->index_array_offset);
        const u32 isz = (((st->index_array_dma >> 4) & 0xF) == 1) ? 2u : 4u;
        if (isz == 2u)
            rsx_ve_idx16(ip + (u64)e->first * 2u, used, gvi, &lo, &hi);
        else
            rsx_ve_idx32(ip + (u64)e->first * 4u, used, gvi, &lo, &hi);
        /* a full entry (256 indices, the most one DRAW_INDEX_ARRAY word
         * carries) is usually followed by the next 256 of the same stream */
        if (pf && e->count == 256u)
            rsx_ve_pf(ip + ((u64)e->first + 256u) * isz, 256u * isz, RSX_VE_PF_LINES);
    } else {
        lo = 0xFFFFFFFFu; hi = 0;
        for (u32 k = 0; k < used; k++) {
            const u32 v = e->first + k;
            gvi[k] = v;
            if (v < lo) lo = v;
            if (v > hi) hi = v;
        }
    }
    switch (e->prim) {
    case RSX_PRIMITIVE_TRIANGLES:
        vis = gvi;
        break;
    case RSX_PRIMITIVE_QUADS:
        for (u32 q = 0, o = 0; q < e->count / 4u; q++, o += 6u) {
            const u32* v = gvi + q * 4u;
            vis[o] = v[0]; vis[o + 1] = v[1]; vis[o + 2] = v[2];
            vis[o + 3] = v[0]; vis[o + 4] = v[2]; vis[o + 5] = v[3];
        }
        break;
    default: {
        const int fan = e->prim == RSX_PRIMITIVE_TRIANGLE_FAN;
        for (u32 t = 0, o = 0; t < e->count - 2u; t++, o += 3u) {
            u32 i1 = t + 1, i2 = t + 2;
            if (!fan && (t & 1)) { u32 x = i1; i1 = i2; i2 = x; }
            vis[o] = gvi[fan ? 0 : t]; vis[o + 1] = gvi[i1]; vis[o + 2] = gvi[i2];
        }
        break; }
    }

    const unsigned long long vt1 = rsx_vs_on > 0 ? __rdtsc() : 0;
    rsx_vfetch_plan plan;
    rsx_ve_plan_init(&plan, st, e->mask, lo, hi, pf);
    const unsigned long long vtp = rsx_vs_on > 0 ? __rdtsc() : 0;
    unsigned long long vts = 0;

    /* The reference's density test, with the cache key (and the dedupe key,
     * in the same pass) computed first for an entry that can reach the cache
     * -- the conditions rsx_vcache_get checks before it hashes the plan -- so
     * that its first probe lines are on their way during the distinct count.
     * The signatures are pure functions of the plan: computing them earlier
     * changes nothing. */
    u64 sig0 = 0, sig1 = 0;
    int have0 = 0, have1 = 0;
    int dense = 0, vs_cat = 7;
    const int strm = s_strm_hi && rsx_ve_in_stream(st, e->mask);
    if (strm) vs_cat = 6;
    if (!strm && e->vc && e->vc->nent && (u64)(hi - lo) >= rsx_vc_span_max()) vs_cat = 2;
    if (!strm && e->vc && e->vc->nent && (u64)(hi - lo) < rsx_vc_span_max()) {
        const u32 span = hi - lo + 1u;
        const int cand = rsx_vc_cand(span, used);
        vs_cat = !cand ? 3 : (!plan.hashable || (stride & 15u)) ? 5 : 4;
        if (cand && plan.hashable && !(stride & 15u)) {
            rsx_ve_plan_sigs(&plan, &sig0, &sig1); have0 = have1 = 1;
            if (rsx_vs_on > 0) vts = __rdtsc();
            if (pf) {
                const rsx_vcache_ent* q = &e->vc->ent[rsx_vc_slot(e->vc, sig1, lo, hi, stride)];
                RSX_VE_PREFETCH(q); RSX_VE_PREFETCH((const u8*)q + 64);
            }
        }
        if (span <= 16u) dense = 1;
        /* a range the cache already holds: take it (cheaper than the stream path whatever the density, and the
         * same picture) without counting the distinct indices */
        else if (have1 && rsx_vc_peek_on() && rsx_vc_peek(e->vc, sig1, lo, hi, stride)) dense = 1;
        else if (cand) {
            const u32 uniq = rsx_ve_distinct_fast(gvi, used, lo, span);
            dense = rsx_vc_dense(span, uniq);
        }
    }
    if (dense) {
        u64 g; int hit;
        const unsigned long long vt2 = rsx_vs_on > 0 ? __rdtsc() : 0;
        if (rsx_vc_get(e->vc, &plan, stride, e->arena, e->batch, &g, &hit, have1 ? &sig1 : NULL)) {
            const unsigned long long vt3 = rsx_vs_on > 0 ? __rdtsc() : 0;
            const u32 e0 = (u32)(g / stride);
            rsx_ve_emit_ib(e->ib, vis, nout, e0 - lo);
            if (rsx_vs_on > 0 && hit) {
                rsx_vs.sub[0] += vt1 - rsx_vs.sub[4]; rsx_vs.sub[1] += vt2 - vt1;
                rsx_vs.hp[0] += vtp - vt1; if (vts) { rsx_vs.hp[1] += vts - vtp; rsx_vs.hp[2] += vt2 - vts; }
                rsx_vs.sub[2] += vt3 - vt2; rsx_vs.sub[3] += __rdtsc() - vt3;
            }
            if (!hit) e->converted = hi - lo + 1u;
            e->cached = 1;
            rsx_vs_add(hit ? 0 : 1, nout, e->converted, hi - lo + 1u);
            return nout;
        }
        vs_cat = 6;
    }

    const unsigned long long st1 = rsx_vs_on > 0 ? __rdtsc() : 0;
    if (!have0) sig0 = rsx_vfetch_plan_sig(&plan, 0);
    const u64 sig = sig0 ^ ((u64)stride << 48);
    if (sig != *e->dd_sig) { rsx_vdedupe_reset(e->dd); *e->dd_sig = sig; }
    const u64 g0 = ((e->half0 + e->vb_used + stride - 1u) / stride) * stride;
    if (g0 + (u64)used * stride > e->half0 + e->half_bytes) return 0;
    u32 next = (u32)(g0 / stride);
    const u32 nn = rsx_ve_dedupe_fast(e->dd, vis, nout, &next, e->ib, newv, pf, strm);
    if (g0 + (u64)nn * stride > e->half0 + e->half_bytes) { rsx_vdedupe_reset(e->dd); return 0; }
    const unsigned long long st2 = rsx_vs_on > 0 ? __rdtsc() : 0;
    if (nn) {
        rsx_ve_convert(&plan, newv, 0, nn, e->arena + g0, stride);
        e->vb_used = (u32)(g0 + (u64)nn * stride - e->half0);
    }
    if (rsx_vs_on > 0) {   /* stream path: idx, plan(+density/get), sig+dedupe, convert */
        const unsigned long long st3 = __rdtsc();
        rsx_vs.st_t[0] += vt1 - rsx_vs.sub[4]; rsx_vs.st_t[1] += st1 - vt1; rsx_vs.st_t[2] += st2 - st1; rsx_vs.st_t[3] += st3 - st2;
        rsx_vs.st_conv += nn;
    }
    e->converted = nn;
    rsx_vs_add(vs_cat, nout, nn, hi - lo + 1u);
    return nout;
}

u32 rsx_vemit_run(rsx_vemit* e)
{
    {   /* EG2_SKIP_RING=1 (diagnostic, wrong picture): draws reading the stream-only range are dropped -- the
         * upper bound of what taking their vertex work off this thread can give */
        static int skip = -1;
        if (skip < 0) { const char* x = getenv("EG2_SKIP_RING"); skip = x && *x == '1'; }
        if (skip) { u32 rm; if (rsx_vs_ringcls(e->st, e->mask, &rm)) return 0; }
    }
    if (rsx_vs_on > 0 && rsx_ve_fast_on()) {   /* VEMIT_STATS: cycles per path */
        rsx_vs.last = 7;
        const unsigned long long a = __rdtsc();
        rsx_vs.sub[4] = a;
        const u32 n = rsx_vemit_run_fast(e);
        const unsigned long long d = __rdtsc() - a;
        rsx_vs.cyc[rsx_vs.last] += d;
        u32 rm;
        const int rc = rsx_vs_ringcls(e->st, e->mask, &rm);
        {   static int left = -1;
            if (left < 0) { const char* x = getenv("VEMIT_RINGDUMP"); left = x ? atoi(x) : 0; }
            if (rc == 2 && left > 0) {
                left--;
                fprintf(stderr, "[RINGDUMP] mask %04X stride %u prim %u count %u:", e->mask, e->stride, e->prim, e->count);
                for (u32 i = 0; i < 16; i++) if (e->mask >> i & 1u) {
                    const rsx_vertex_attrib* va = &e->st->vertex_attribs[i];
                    fprintf(stderr, " a%u(en%d t%u n%u s%u f%u off%08X)", i, va->enabled, va->type, va->size, va->stride, va->frequency, va->offset);
                }
                fprintf(stderr, "%c", 10);
            }
        }
        rsx_vs.rent[rc]++; rsx_vs.ridx[rc] += n; rsx_vs.rcyc[rc] += d; rsx_vs.rcat[rc][rsx_vs.last]++;
        for (int k = 0; k < 4; k++) rsx_vs.rsub[rc][k] += rsx_vs.st_t[k];
        rsx_vs.rconv[rc] += rsx_vs.st_conv;
        memset(rsx_vs.st_t, 0, sizeof rsx_vs.st_t); rsx_vs.st_conv = 0;
        if (rc) {   /* the RSX cull state of ring draws (EG3 gate) */
            const u64 ck = (u64)(u32)(e->st->cull_face_enable != 0) << 32 | (u64)(e->st->cull_face & 0xFFFFu) << 16 | (e->st->front_face & 0xFFFFu);
            int k = 0;
            while (k < 6 && rsx_vs.cullc[k] && rsx_vs.cullk[k] != ck) k++;
            if (k < 6) { rsx_vs.cullk[k] = ck; rsx_vs.cullc[k]++; }
        }
        if (rc) {   /* the attribute sets that come from the ring (4 most common, first come) */
            int k = 0;
            while (k < 4 && rsx_vs.rmask[k] && rsx_vs.rmaskv[k] != (rm | (rc == 2 ? 0x10000u : 0u))) k++;
            if (k < 4) { rsx_vs.rmaskv[k] = rm | (rc == 2 ? 0x10000u : 0u); rsx_vs.rmask[k]++; }
        }
        return n;
    }
    return rsx_ve_fast_on() ? rsx_vemit_run_fast(e) : rsx_vemit_run_ref(e);
}
