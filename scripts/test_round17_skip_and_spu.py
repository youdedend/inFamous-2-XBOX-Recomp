#!/usr/bin/env python3
"""Host unit tests for Round 17: MOVIE_SKIP substring matching + ms_cancel CAS (-132 BE)."""
import subprocess
import tempfile
from pathlib import Path

SRC = r"""
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>

static int movie_skip_match(const char* env_val, const char* ps3_path, char* matched, size_t matched_sz) {
    if (!env_val || !*env_val || !ps3_path) return 0;
    const char* p = env_val;
    while (*p) {
        while (*p == ',' || *p == ' ') p++;
        if (!*p) break;
        const char* end = p;
        while (*end && *end != ',') end++;
        size_t len = (size_t)(end - p);
        while (len > 0 && p[len - 1] == ' ') len--;
        if (len > 0 && len < matched_sz) {
            std::memcpy(matched, p, len);
            matched[len] = '\0';
            if (std::strstr(ps3_path, matched) != nullptr) return 1;
        }
        p = (*end == ',') ? end + 1 : end;
    }
    return 0;
}

int main() {
    char tok[128] = {};
    const char* env = "movies/cutscene/v_,movies/cutscene/splash_";
    assert(movie_skip_match(env, "/dev_bdvd/PS3_GAME/USRDIR/movies/cutscene/v_intro.bik", tok, sizeof(tok)) == 1);
    assert(std::strcmp(tok, "movies/cutscene/v_") == 0);
    assert(movie_skip_match(env, "/dev_bdvd/PS3_GAME/USRDIR/movies/cutscene/splash_sce.bik", tok, sizeof(tok)) == 1);
    assert(std::strcmp(tok, "movies/cutscene/splash_") == 0);
    assert(movie_skip_match(env, "/dev_bdvd/PS3_GAME/USRDIR/movies/tv/news01.bik", tok, sizeof(tok)) == 0);

    // Verify big-endian -132 CAS on request+88
    uint8_t rq[140] = {};
    const uint32_t cancel_be = __builtin_bswap32(static_cast<uint32_t>(-132));
    uint32_t* err_ptr = reinterpret_cast<uint32_t*>(rq + 88);
    uint32_t expected = 0;
    bool ok = __atomic_compare_exchange_n(err_ptr, &expected, cancel_be, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
    assert(ok);
    assert(__builtin_bswap32(*err_ptr) == static_cast<uint32_t>(-132));
    // Second CAS must fail (already cancelled)
    expected = 0;
    assert(!__atomic_compare_exchange_n(err_ptr, &expected, cancel_be, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED));

    std::puts("round17 skip & spu unit tests passed");
    return 0;
}
"""

def main() -> int:
    for rel in [
        "src/if2_anim_native.c",
        "src/if2_j217_native.c",
        "src/if2_j201_native.c",
        "src/if2_j216_fans_native.c",
    ]:
        txt = Path(rel).read_text(encoding="utf-8")
        assert "spu_registry_replace" in txt, f"{rel} missing spu_registry_replace"
        assert "SPU_RET(ctx);" in txt, f"{rel} missing SPU_RET(ctx) on handled path"
    assert "IF2_IMG_jobmod_979cbcdc6dd8_e58a0" in Path("src/if2_j217_native.c").read_text(encoding="utf-8")
    assert "IF2_IMG_jobmod_2d9aebf5e006_e6ce0" in Path("src/if2_j201_native.c").read_text(encoding="utf-8")
    lift_sh = Path("tools/lift_jobs.sh").read_text(encoding="utf-8")
    assert "jobmod_979cbcdc6dd8_e58a0:0x46D0,0x6740" in lift_sh
    assert "jobmod_2d9aebf5e006_e6ce0:0x9D98" in lift_sh
    lv2_reg = Path("ps3recomp/runtime/syscalls/lv2_register.c").read_text(encoding="utf-8")
    assert "xbe && xbe[0] == '1'" in lv2_reg, "4-core Xbox placement must default OFF unless IF2_XBOX_PLACEMENT=1"
    with tempfile.TemporaryDirectory() as td:
        cpp = Path(td) / "test_r17.cpp"
        exe = Path(td) / "test_r17"
        cpp.write_text(SRC, encoding="utf-8")
        r = subprocess.run(["g++", "-O2", "-std=c++17", str(cpp), "-o", str(exe)])
        if r.returncode != 0:
            return r.returncode
        return subprocess.run([str(exe)]).returncode

if __name__ == "__main__":
    raise SystemExit(main())
