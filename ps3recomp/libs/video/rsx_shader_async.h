/*
 * rsx_shader_async.h -- the D3D12 backend's shader compile workers
 * (rsx_d3d12_backend.c: SHADER_ASYNC, the shader list's prewarm, record-time
 * kicks). Header-only, static, Windows.
 *
 * The on-disk DXBC cache names a compiled shader by its content: two
 * independent 64-bit hashes of (target, 0, HLSL source). sc_build compiles
 * (D3DCompile, flags 0) and writes the file as a temp file renamed into
 * place; sc_file_read accepts only a DXBC blob of its recorded size. The pool
 * runs sc_build on worker threads (below-normal priority; a record-time kick
 * runs at normal). A thread that needs a source a worker is building calls
 * sc_job_wait: a job still queued is taken back (the caller compiles it
 * itself, as it would have without the pool), a running one is waited for,
 * its worker raised to above-normal priority, after which the cache file is
 * there. A source compiles to the same DXBC whichever thread compiles it, so
 * the pool changes when a shader is compiled, never what it compiles to.
 *
 * Test: tests/test_shader_async.c (real D3DCompile; build line there).
 */
#ifndef RSX_SHADER_ASYNC_H
#define RSX_SHADER_ASYNC_H

#include <windows.h>
#include <d3dcompiler.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../runtime/platform/host_placement.h"   /* the compile workers run on every core */

/* The cache file of (source, target): FNV-1a 64 and a multiply-rotate hash,
 * both over (target, 0, source). */
static void sc_path(const char* dir, const char* src, size_t len, const char* target, char* path, size_t cap)
{
    unsigned long long h1 = 1469598103934665603ull, h2 = 0x9E3779B97F4A7C15ull ^ (unsigned long long)len;
    for (const char* t = target; ; t++) {
        unsigned char c = (unsigned char)*t;
        h1 = (h1 ^ c) * 1099511628211ull;
        h2 = ((h2 ^ c) * 0xFF51AFD7ED558CCDull); h2 ^= h2 >> 29;
        if (!c) break;
    }
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)src[i];
        h1 = (h1 ^ c) * 1099511628211ull;
        h2 = ((h2 ^ c) * 0xFF51AFD7ED558CCDull); h2 ^= h2 >> 29;
    }
    snprintf(path, cap, "%s\\%016llX%016llX_%s.dxbc", dir, h1, h2, target);
}

/* A cache file that is a DXBC blob of its recorded size, or nothing. */
static int sc_file_read(const char* path, ID3DBlob** out)
{
#ifdef PS3RECOMP_UWP
    FILE* f = fopen(path, "rb");
    if (!f) return 0;
    ID3DBlob* b = NULL;
    if (fseek(f, 0, SEEK_END) == 0) {
        long sz = ftell(f);
        if (sz >= 32 && sz < (16 << 20) && fseek(f, 0, SEEK_SET) == 0 &&
            SUCCEEDED(D3DCreateBlob((SIZE_T)sz, &b)) && b) {
            unsigned char* p = (unsigned char*)b->lpVtbl->GetBufferPointer(b);
            if (fread(p, 1, (size_t)sz, f) == (size_t)sz &&
                p[0] == 'D' && p[1] == 'X' && p[2] == 'B' && p[3] == 'C' &&
                (p[24] | (p[25] << 8) | (p[26] << 16) | ((unsigned)p[27] << 24)) == (unsigned)sz) {
                fclose(f); *out = b;
                return 1;
            }
            b->lpVtbl->Release(b);
        }
    }
    fclose(f);
    return 0;
#else
    HANDLE f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return 0;
    LARGE_INTEGER sz; ID3DBlob* b = NULL; DWORD got = 0;
    if (GetFileSizeEx(f, &sz) && sz.QuadPart >= 32 && sz.QuadPart < (16 << 20) &&
        SUCCEEDED(D3DCreateBlob((SIZE_T)sz.QuadPart, &b)) && b) {
        unsigned char* p = (unsigned char*)b->lpVtbl->GetBufferPointer(b);
        if (ReadFile(f, p, (DWORD)sz.QuadPart, &got, NULL) && got == (DWORD)sz.QuadPart &&
            p[0] == 'D' && p[1] == 'X' && p[2] == 'B' && p[3] == 'C' &&
            (p[24] | (p[25] << 8) | (p[26] << 16) | ((unsigned)p[27] << 24)) == (unsigned)sz.QuadPart) {
            CloseHandle(f); *out = b;
            return 1;
        }
        b->lpVtbl->Release(b);
    }
    CloseHandle(f);
    return 0;
#endif
}

/* D3DCompile, then the cache file (path "" = no cache): a temp file renamed
 * into place, so a crash or a second writer never leaves a partial entry. */
static HRESULT sc_build(const char* src, size_t len, const char* name, const char* target,
                        const char* path, ID3DBlob** out, ID3DBlob** err)
{
    HRESULT hr = D3DCompile(src, len, name, NULL, NULL, "main", target, 0, 0, out, err);
    if (path[0] && SUCCEEDED(hr) && *out) {
        char tmp[MAX_PATH + 112];
        snprintf(tmp, sizeof tmp, "%s.%lu.tmp", path, (unsigned long)GetCurrentThreadId());
#ifdef PS3RECOMP_UWP
        FILE* f = fopen(tmp, "wb");
        if (f) {
            size_t n = (size_t)(*out)->lpVtbl->GetBufferSize(*out);
            int ok = (fwrite((*out)->lpVtbl->GetBufferPointer(*out), 1, n, f) == n);
            fclose(f);
            if (!ok) {
                remove(tmp);
            } else {
                remove(path);
                if (rename(tmp, path) != 0) remove(tmp);
            }
        }
#else
        HANDLE f = CreateFileA(tmp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
        if (f != INVALID_HANDLE_VALUE) {
            DWORD n = (DWORD)(*out)->lpVtbl->GetBufferSize(*out), put = 0;
            BOOL ok = WriteFile(f, (*out)->lpVtbl->GetBufferPointer(*out), n, &put, NULL) && put == n;
            CloseHandle(f);
            if (!ok || !MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING)) DeleteFileA(tmp);
        }
#endif
    }
    return hr;
}

#define SC_JOBS_MAX 256
typedef struct {
    char* src; size_t len;
    const char* name; char target[8];
    char path[MAX_PATH + 96];
    volatile LONG refs;            /* the slot's + each waiter's */
    int state;                     /* 0 queued, 1 running (under s_scp.lk) */
    int hi;                        /* a record-time kick: before prewarm work */
    unsigned seq;
    HANDLE done;                   /* manual reset: compiled (or failed) */
    HANDLE worker;                 /* the thread running it */
} ScJob;
static struct {
    int on;                        /* -1 unknown, 0 off, 1 on (the backend's sc_async_on) */
    SRWLOCK lk;
    HANDLE sem;
    ScJob* slot[SC_JOBS_MAX];      /* queued and running jobs */
    volatile int n_lo, n_hi;       /* queued (read unlocked as a hint) */
    unsigned seq;
    int threads;
    volatile LONG built, failed, taken, waited, kicked;
} s_scp = { -1 };

static void sc_job_release(ScJob* j)
{
    if (InterlockedDecrement(&j->refs) == 0) {
        free(j->src);
        if (j->done) CloseHandle(j->done);
        free(j);
    }
}

static DWORD WINAPI sc_worker(LPVOID arg)
{
    (void)arg;
    ps3_host_unplace_thread();   /* compile bursts (a cold cache) must not crowd the shared cores the game waits on */
    HANDLE self = NULL;                          /* a real handle, for sc_job_wait's boost */
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &self,
                    THREAD_SET_INFORMATION | THREAD_QUERY_INFORMATION, FALSE, 0);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    for (;;) {
        WaitForSingleObject(s_scp.sem, INFINITE);
        ScJob* j = NULL;
        AcquireSRWLockExclusive(&s_scp.lk);
        int best = -1;
        for (int i = 0; i < SC_JOBS_MAX; i++) {
            const ScJob* q = s_scp.slot[i];
            if (!q || q->state != 0) continue;
            if (best < 0 || q->hi > s_scp.slot[best]->hi ||
                (q->hi == s_scp.slot[best]->hi && (int)(q->seq - s_scp.slot[best]->seq) < 0)) best = i;
        }
        if (best >= 0) {
            j = s_scp.slot[best]; j->state = 1; j->worker = self;
            if (j->hi) s_scp.n_hi--; else s_scp.n_lo--;
        }
        ReleaseSRWLockExclusive(&s_scp.lk);
        if (!j) continue;                       /* taken back by sc_job_wait */
        if (j->hi) SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);
        ID3DBlob *o = NULL, *e = NULL;
        const HRESULT hr = sc_build(j->src, j->len, j->name, j->target, j->path, &o, &e);
        if (o) o->lpVtbl->Release(o);
        if (e) e->lpVtbl->Release(e);
        InterlockedIncrement(SUCCEEDED(hr) ? &s_scp.built : &s_scp.failed);
        AcquireSRWLockExclusive(&s_scp.lk);
        for (int i = 0; i < SC_JOBS_MAX; i++) if (s_scp.slot[i] == j) { s_scp.slot[i] = NULL; break; }
        ReleaseSRWLockExclusive(&s_scp.lk);
        SetEvent(j->done);
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        sc_job_release(j);                      /* the slot's reference */
    }
    return 0;
}

/* Start n workers (1..16); the number started (0: the pool is off). */
static int sc_pool_start(int n)
{
    InitializeSRWLock(&s_scp.lk);
    s_scp.sem = CreateSemaphoreA(NULL, 0, 0x7FFFFFFF, NULL);
    if (!s_scp.sem) { s_scp.on = 0; return 0; }
    if (n < 1) n = 1;
    if (n > 16) n = 16;
    for (int i = 0; i < n; i++) {
        HANDLE h = CreateThread(NULL, 4u << 20, sc_worker, NULL, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
        if (!h) break;
        CloseHandle(h);
        s_scp.threads++;
    }
    s_scp.on = s_scp.threads ? 1 : 0;
    return s_scp.threads;
}

/* Hand a compile to the workers; 0 = not queued (the pool is off, the same
 * file is already queued or running, or every slot is in use). */
static int sc_submit(const char* src, size_t len, const char* name, const char* target, const char* path, int hi)
{
    if (s_scp.on != 1) return 0;
    ScJob* j = (ScJob*)calloc(1, sizeof *j);
    if (!j) return 0;
    j->src = (char*)malloc(len + 1);
    j->done = CreateEventA(NULL, TRUE, FALSE, NULL);
    if (!j->src || !j->done) { free(j->src); if (j->done) CloseHandle(j->done); free(j); return 0; }
    memcpy(j->src, src, len); j->src[len] = 0; j->len = len;
    j->name = name; snprintf(j->target, sizeof j->target, "%s", target);
    snprintf(j->path, sizeof j->path, "%s", path);
    j->refs = 1; j->hi = hi;
    int put = 0;
    AcquireSRWLockExclusive(&s_scp.lk);
    int free_i = -1, dup = 0;
    for (int i = 0; i < SC_JOBS_MAX; i++) {
        if (!s_scp.slot[i]) { if (free_i < 0) free_i = i; continue; }
        if (!strcmp(s_scp.slot[i]->path, path)) { dup = 1; break; }
    }
    if (!dup && free_i >= 0) {
        j->seq = s_scp.seq++;
        s_scp.slot[free_i] = j;
        if (hi) s_scp.n_hi++; else s_scp.n_lo++;
        put = 1;
    }
    ReleaseSRWLockExclusive(&s_scp.lk);
    if (!put) { sc_job_release(j); return 0; }
    ReleaseSemaphore(s_scp.sem, 1, NULL);
    return 1;
}

/* The caller needs `path`: 1 = a worker was building it and has finished
 * (read the file); 0 = compile it yourself (no job, or a queued one, which
 * this takes back). */
static int sc_job_wait(const char* path)
{
    if (s_scp.on != 1) return 0;
    ScJob *j = NULL, *tk = NULL;
    AcquireSRWLockExclusive(&s_scp.lk);
    for (int i = 0; i < SC_JOBS_MAX; i++) {
        ScJob* q = s_scp.slot[i];
        if (!q || strcmp(q->path, path)) continue;
        if (q->state == 0) {                     /* not started: the caller's */
            s_scp.slot[i] = NULL; tk = q;
            if (q->hi) s_scp.n_hi--; else s_scp.n_lo--;
        } else { j = q; InterlockedIncrement(&j->refs); }
        break;
    }
    ReleaseSRWLockExclusive(&s_scp.lk);
    if (tk) { InterlockedIncrement(&s_scp.taken); sc_job_release(tk); return 0; }
    if (!j) return 0;
    if (j->worker) SetThreadPriority(j->worker, THREAD_PRIORITY_ABOVE_NORMAL);
    WaitForSingleObject(j->done, INFINITE);
    sc_job_release(j);
    InterlockedIncrement(&s_scp.waited);
    return 1;
}

/* ST1 (PSO_PREWARM, rsx_pso_list.h): DXBC blobs held in memory by their cache
 * file's name. The pipeline prewarm reads the shaders of the pipelines it
 * makes from the cache files on its own threads and puts them here;
 * sc_compile looks a source's file name up here before it opens the file, so
 * a shader the prewarm read costs the walker no disk read. A blob here is
 * the file's bytes as sc_file_read accepted them -- the blob sc_compile would
 * have read. Empty (nothing ever put) with PSO_PREWARM=0. */
#define SC_MEM_SLOTS 32768                       /* power of two; half full at most */
typedef struct { unsigned long long h; char name[48]; ID3DBlob* b; } ScMemEnt;
static struct { SRWLOCK lk; ScMemEnt* e; int n; unsigned long long bytes; } s_scm;   /* (zero = SRWLOCK_INIT) */
static unsigned long long sc_mem_hash(const char* s)
{
    unsigned long long h = 1469598103934665603ull;
    for (; *s; s++) h = (h ^ (unsigned char)*s) * 1099511628211ull;
    return h ? h : 1ull;
}
/* The blob held for this file name (AddRef'd), or NULL. */
static ID3DBlob* sc_mem_find(const char* name)
{
    if (!s_scm.e) return NULL;                   /* (a first look; checked again under the lock: sc_mem_clear) */
    const unsigned long long h = sc_mem_hash(name);
    ID3DBlob* b = NULL;
    AcquireSRWLockShared(&s_scm.lk);
    for (unsigned i = (unsigned)(h ^ (h >> 31)) & (SC_MEM_SLOTS - 1u); s_scm.e && s_scm.e[i].h; i = (i + 1u) & (SC_MEM_SLOTS - 1u))
        if (s_scm.e[i].h == h && !strcmp(s_scm.e[i].name, name)) { b = s_scm.e[i].b; b->lpVtbl->AddRef(b); break; }
    ReleaseSRWLockShared(&s_scm.lk);
    return b;
}
/* Hold blob b (sc_file_read's) under its file name (its own reference). */
static void sc_mem_put(const char* name, ID3DBlob* b)
{
    if (strlen(name) >= sizeof s_scm.e[0].name) return;
    const unsigned long long h = sc_mem_hash(name);
    AcquireSRWLockExclusive(&s_scm.lk);
    if (!s_scm.e) s_scm.e = (ScMemEnt*)calloc(SC_MEM_SLOTS, sizeof *s_scm.e);
    if (s_scm.e && s_scm.n < (int)(SC_MEM_SLOTS / 2)) {
        unsigned i = (unsigned)(h ^ (h >> 31)) & (SC_MEM_SLOTS - 1u);
        for (; s_scm.e[i].h; i = (i + 1u) & (SC_MEM_SLOTS - 1u))
            if (s_scm.e[i].h == h && !strcmp(s_scm.e[i].name, name)) break;
        if (!s_scm.e[i].h) {
            s_scm.e[i].h = h;
            memcpy(s_scm.e[i].name, name, strlen(name) + 1);
            s_scm.e[i].b = b; b->lpVtbl->AddRef(b);
            s_scm.n++;
            s_scm.bytes += b->lpVtbl->GetBufferSize(b);
        }
    }
    ReleaseSRWLockExclusive(&s_scm.lk);
}
/* Shutdown (ST1 review): every blob held released and the map emptied; a later init starts with none. */
static void sc_mem_clear(void)
{
    AcquireSRWLockExclusive(&s_scm.lk);
    if (s_scm.e) {
        for (unsigned i = 0; i < SC_MEM_SLOTS; i++) if (s_scm.e[i].b) s_scm.e[i].b->lpVtbl->Release(s_scm.e[i].b);
        free(s_scm.e);
    }
    s_scm.e = NULL; s_scm.n = 0; s_scm.bytes = 0;
    ReleaseSRWLockExclusive(&s_scm.lk);
}

#endif /* RSX_SHADER_ASYNC_H */
