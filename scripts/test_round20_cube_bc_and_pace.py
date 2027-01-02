#!/usr/bin/env python3
"""Host unit tests for Round 20: BC1/BC2/BC3 -> RGBA8 cubemap decoder + UWP pace_parse guard."""
import subprocess
import tempfile
from pathlib import Path

SRC = r"""
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;

static void uwp_decode_bc_rgba8(u8* dst, u32 dst_pitch, const u8* src, u32 w, u32 h, int bc_type) {
    const u32 bw = (w + 3u) >> 2;
    const u32 bh = (h + 3u) >> 2;
    const u32 bsz = (bc_type == 1) ? 8u : 16u;
    for (u32 by = 0; by < bh; by++) {
        for (u32 bx = 0; bx < bw; bx++) {
            const u8* blk = src + ((u64)by * bw + bx) * bsz;
            const u8* cblk = (bc_type == 1) ? blk : (blk + 8);
            const u16 c0 = (u16)(cblk[0] | ((u16)cblk[1] << 8));
            const u16 c1 = (u16)(cblk[2] | ((u16)cblk[3] << 8));
            u8 pal[4][4];
            pal[0][0] = (u8)((((c0 >> 11) & 31u) * 255u + 15u) / 31u);
            pal[0][1] = (u8)((((c0 >>  5) & 63u) * 255u + 31u) / 63u);
            pal[0][2] = (u8)((((c0      ) & 31u) * 255u + 15u) / 31u);
            pal[0][3] = 255u;
            pal[1][0] = (u8)((((c1 >> 11) & 31u) * 255u + 15u) / 31u);
            pal[1][1] = (u8)((((c1 >>  5) & 63u) * 255u + 31u) / 63u);
            pal[1][2] = (u8)((((c1      ) & 31u) * 255u + 15u) / 31u);
            pal[1][3] = 255u;
            if (bc_type != 1 || c0 > c1) {
                for (int k = 0; k < 3; k++) {
                    pal[2][k] = (u8)((2u * pal[0][k] + pal[1][k] + 1u) / 3u);
                    pal[3][k] = (u8)((pal[0][k] + 2u * pal[1][k] + 1u) / 3u);
                }
                pal[2][3] = 255u;
                pal[3][3] = 255u;
            } else {
                for (int k = 0; k < 3; k++) {
                    pal[2][k] = (u8)((pal[0][k] + pal[1][k]) >> 1);
                    pal[3][k] = 0u;
                }
                pal[2][3] = 255u;
                pal[3][3] = 0u;
            }
            const u32 cidx = (u32)cblk[4] | ((u32)cblk[5] << 8) | ((u32)cblk[6] << 16) | ((u32)cblk[7] << 24);
            u8 apal[8];
            u64 aidx = 0;
            if (bc_type == 3) {
                apal[0] = blk[0]; apal[1] = blk[1];
                if (apal[0] > apal[1]) {
                    for (int k = 1; k <= 6; k++)
                        apal[k + 1] = (u8)(((7 - k) * apal[0] + k * apal[1] + 3) / 7);
                } else {
                    for (int k = 1; k <= 4; k++)
                        apal[k + 1] = (u8)(((5 - k) * apal[0] + k * apal[1] + 2) / 5);
                    apal[6] = 0u; apal[7] = 255u;
                }
                aidx = (u64)blk[2] | ((u64)blk[3] << 8) | ((u64)blk[4] << 16) |
                       ((u64)blk[5] << 24) | ((u64)blk[6] << 32) | ((u64)blk[7] << 40);
            }
            for (u32 py = 0; py < 4u; py++) {
                const u32 y = by * 4u + py;
                if (y >= h) break;
                u8* row = dst + (u64)y * dst_pitch;
                for (u32 px = 0; px < 4u; px++) {
                    const u32 x = bx * 4u + px;
                    if (x >= w) break;
                    const u32 bit = py * 4u + px;
                    const u32 ci = (cidx >> (bit * 2u)) & 3u;
                    u8 a = pal[ci][3];
                    if (bc_type == 2) {
                        const u8 nib = (blk[bit >> 1] >> ((bit & 1u) * 4u)) & 0xFu;
                        a = (u8)((nib << 4) | nib);
                    } else if (bc_type == 3) {
                        a = apal[(aidx >> (bit * 3u)) & 7u];
                    }
                    u8* o = row + x * 4u;
                    o[0] = pal[ci][0]; o[1] = pal[ci][1]; o[2] = pal[ci][2]; o[3] = a;
                }
            }
        }
    }
}

int main() {
    // BC1 solid red (RGB565 0xF800) with c0 > c1, all indices 0
    u8 bc1[8] = { 0x00, 0xF8, 0x00, 0x00, 0, 0, 0, 0 };
    u8 out[4 * 4 * 4] = {};
    uwp_decode_bc_rgba8(out, 16, bc1, 4, 4, 1);
    for (int i = 0; i < 16; ++i) {
        assert(out[i*4+0] == 255 && out[i*4+1] == 0 && out[i*4+2] == 0 && out[i*4+3] == 255);
    }
    // 2x2 and 1x1 small mips must not overflow
    u8 small_out[2 * 2 * 4];
    std::memset(small_out, 0xAA, sizeof(small_out));
    uwp_decode_bc_rgba8(small_out, 8, bc1, 2, 2, 1);
    assert(small_out[0] == 255 && small_out[3] == 255);
    u8 one_out[4] = {};
    uwp_decode_bc_rgba8(one_out, 4, bc1, 1, 1, 1);
    assert(one_out[0] == 255 && one_out[3] == 255);

    // BC2 explicit alpha = 0x77, solid green (0x07E0)
    u8 bc2[16] = { 0x77,0x77,0x77,0x77,0x77,0x77,0x77,0x77, 0xE0,0x07,0x00,0x00, 0,0,0,0 };
    uwp_decode_bc_rgba8(out, 16, bc2, 4, 4, 2);
    assert(out[0] == 0 && out[1] == 255 && out[2] == 0 && out[3] == 0x77);

    // BC3 interpolated alpha a0=200, a1=100, idx=0 -> 200, solid blue (0x001F)
    u8 bc3[16] = { 200,100,0,0,0,0,0,0, 0x1F,0x00,0x00,0x00, 0,0,0,0 };
    uwp_decode_bc_rgba8(out, 16, bc3, 4, 4, 3);
    assert(out[0] == 0 && out[1] == 0 && out[2] == 255 && out[3] == 200);

    std::puts("round20 cube BC1/BC2/BC3 & pace unit tests passed");
    return 0;
}
"""

def main() -> int:
    gcm = Path("ps3recomp/libs/video/cellGcmSys.c").read_text(encoding="utf-8")
    assert "#if defined(_WIN32) && !defined(PS3RECOMP_UWP)" in gcm, "dwmapi.dll must be guarded out on UWP"
    assert "#ifdef PS3RECOMP_UWP" in gcm, "pace_parse must short-circuit on UWP"
    with tempfile.TemporaryDirectory() as td:
        cpp = Path(td) / "test_r20.cpp"
        exe = Path(td) / "test_r20"
        cpp.write_text(SRC, encoding="utf-8")
        r = subprocess.run(["g++", "-O2", "-std=c++17", str(cpp), "-o", str(exe)])
        if r.returncode != 0:
            return r.returncode
        return subprocess.run([str(exe)]).returncode

if __name__ == "__main__":
    raise SystemExit(main())
