/* src/if2_j217_native.c -- native SPU accelerator for Job 217 (jobmod_a8878f357356_e58a0,
 * arc / sprite particle emitter: LS 0x46D0 and 0x6740).
 *
 * Adapted from MIT-licensed code:
 *   SamiEnazi/infamous2-port (natives/spu/job217_lift_native.c + job217_vec.inc)
 *   Copyright (c) 2026 the infamous2-recomp contributors
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <immintrin.h>

#include "spu_context.h"
#include "spu_helpers.h"

#if defined(__clang__)
#pragma STDC FP_CONTRACT OFF
#elif defined(__GNUC__)
#pragma GCC optimize("fp-contract=off")
#endif

#ifndef SPU_LS_BASE
#define SPU_LS_BASE(c) ((c)->ls)
#endif

#include "if2_job_images.h"
#if defined(IF2_IMG_jobmod_979cbcdc6dd8_e58a0)
#define J217_IMAGE IF2_IMG_jobmod_979cbcdc6dd8_e58a0
#elif defined(IF2_IMG_jobmod_a8878f357356_e58a0)
#define J217_IMAGE IF2_IMG_jobmod_a8878f357356_e58a0
#else
#define J217_IMAGE IF2_IMG_MISSING
#endif

#define NOINL __attribute__((noinline))

#include "if2_j217_vec.inc"

typedef void (*spu_fn_t)(spu_context*);
extern spu_fn_t spu_registry_replace(int image_id, uint32_t addr, spu_fn_t fn);

static spu_fn_t s_orig[2];

static void j217_hook_46d0(spu_context* ctx)
{
    if (v46d0(ctx)) {
        SPU_RET(ctx);
        return;
    }
    if (s_orig[0]) s_orig[0](ctx);
}

static void j217_hook_6740(spu_context* ctx)
{
    if (v6740(ctx)) {
        SPU_RET(ctx);
        return;
    }
    if (s_orig[1]) s_orig[1](ctx);
}

void if2_j217_configure(void)
{
    const char* e = getenv("IF2_J217_NATIVE");
    if (e && e[0] == '0') {
        fprintf(stderr, "[j217] native disabled (IF2_J217_NATIVE=0)\n");
        return;
    }
    if (J217_IMAGE == IF2_IMG_MISSING) {
        fprintf(stderr, "[j217] skipped: IF2_IMG_jobmod_a8878f357356_e58a0 missing\n");
        return;
    }
    s_orig[0] = spu_registry_replace(J217_IMAGE, 0x46D0u, j217_hook_46d0);
    s_orig[1] = spu_registry_replace(J217_IMAGE, 0x6740u, j217_hook_6740);
    fprintf(stderr, "[j217] native active (img=%d 0x46D0=%d 0x6740=%d)\n",
            J217_IMAGE, s_orig[0] != NULL, s_orig[1] != NULL);
}
