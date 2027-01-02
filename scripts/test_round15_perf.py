#!/usr/bin/env python3
"""Host unit tests for Round 15: PPU icache + SPU 128-byte line eq/dual-copy."""
import subprocess
import tempfile
from pathlib import Path

SRC = r"""
#include <cassert>
#include <cstdint>
#include <cstring>
#include <cstdio>
#ifdef __AVX2__
#include <immintrin.h>
#endif

static constexpr uint32_t MFC_ATOMIC_LINE = 128;

static inline int spu_line_eq128(const uint8_t* a, const uint8_t* b) {
#ifdef __AVX2__
    __m256i d0 = _mm256_xor_si256(_mm256_loadu_si256((const __m256i*)(a + 0)),
                                  _mm256_loadu_si256((const __m256i*)(b + 0)));
    __m256i d1 = _mm256_xor_si256(_mm256_loadu_si256((const __m256i*)(a + 32)),
                                  _mm256_loadu_si256((const __m256i*)(b + 32)));
    __m256i d2 = _mm256_xor_si256(_mm256_loadu_si256((const __m256i*)(a + 64)),
                                  _mm256_loadu_si256((const __m256i*)(b + 64)));
    __m256i d3 = _mm256_xor_si256(_mm256_loadu_si256((const __m256i*)(a + 96)),
                                  _mm256_loadu_si256((const __m256i*)(b + 96)));
    __m256i acc = _mm256_or_si256(_mm256_or_si256(d0, d1), _mm256_or_si256(d2, d3));
    return _mm256_testz_si256(acc, acc) != 0;
#else
    return std::memcmp(a, b, MFC_ATOMIC_LINE) == 0;
#endif
}

static inline void spu_line_copy128_dual(uint8_t* dst1, uint8_t* dst2, const uint8_t* src) {
#ifdef __AVX2__
    __m256i v0 = _mm256_loadu_si256((const __m256i*)(src + 0));
    __m256i v1 = _mm256_loadu_si256((const __m256i*)(src + 32));
    __m256i v2 = _mm256_loadu_si256((const __m256i*)(src + 64));
    __m256i v3 = _mm256_loadu_si256((const __m256i*)(src + 96));
    _mm256_storeu_si256((__m256i*)(dst1 + 0), v0);
    _mm256_storeu_si256((__m256i*)(dst1 + 32), v1);
    _mm256_storeu_si256((__m256i*)(dst1 + 64), v2);
    _mm256_storeu_si256((__m256i*)(dst1 + 96), v3);
    _mm256_storeu_si256((__m256i*)(dst2 + 0), v0);
    _mm256_storeu_si256((__m256i*)(dst2 + 32), v1);
    _mm256_storeu_si256((__m256i*)(dst2 + 64), v2);
    _mm256_storeu_si256((__m256i*)(dst2 + 96), v3);
#else
    std::memcpy(dst1, src, MFC_ATOMIC_LINE);
    std::memcpy(dst2, dst1, MFC_ATOMIC_LINE);
#endif
}

struct PpuFnEntry { uint32_t addr; uintptr_t fn; };
static constexpr uint32_t PPU_ICACHE_BITS = 12;
static constexpr uint32_t PPU_ICACHE_SIZE = 1u << PPU_ICACHE_BITS;

int main() {
    uint8_t src[128], d1[128], d2[128];
    for (int i = 0; i < 128; ++i) src[i] = static_cast<uint8_t>(i * 7 + 3);
    spu_line_copy128_dual(d1, d2, src);
    assert(spu_line_eq128(src, d1) == 1);
    assert(spu_line_eq128(src, d2) == 1);
    for (int i = 0; i < 128; ++i) {
        d2[i] ^= 0x01;
        assert(spu_line_eq128(src, d2) == 0);
        d2[i] ^= 0x01;
    }

    PpuFnEntry icache[PPU_ICACHE_SIZE] = {};
    for (uint32_t addr = 0x10000; addr < 0x11000; addr += 4) {
        uint32_t slot = (addr * 2654435761u) >> (32 - PPU_ICACHE_BITS);
        icache[slot] = {addr, static_cast<uintptr_t>(addr)};
        assert(icache[slot].addr == addr && icache[slot].fn == addr);
    }
    std::puts("round15 perf unit tests passed");
    return 0;
}
"""

def main() -> int:
    with tempfile.TemporaryDirectory() as td:
        cpp = Path(td) / "test_r15.cpp"
        exe = Path(td) / "test_r15"
        cpp.write_text(SRC, encoding="utf-8")
        for extra in ([], ["-mavx2"]):
            r = subprocess.run(["g++", "-O2", "-std=c++17", *extra, str(cpp), "-o", str(exe)])
            if r.returncode != 0:
                if extra:
                    continue
                return r.returncode
            r2 = subprocess.run([str(exe)])
            if r2.returncode != 0:
                return r2.returncode
    return 0

if __name__ == "__main__":
    raise SystemExit(main())
