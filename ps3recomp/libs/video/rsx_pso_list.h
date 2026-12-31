/*
 * rsx_pso_list.h -- ST1 PSO_PREWARM: the D3D12 backend's pipeline list and its launch prewarm.
 * Included once by rsx_d3d12_backend.c (after create_pso_dbt); static, Windows.
 *
 * Why. A guest pipeline the renderer has not made in this process is made on the walker when its
 * first draw replays: CreateGraphicsPipelineState takes 0.3-0.7 ms when the driver's own disk cache
 * has it and 3-15 ms when it does not (the first run of a new exe path; the ST1 census: 13-19 ms of
 * one frame in the street pan and in the boat polycut), and its shaders' DXBC is read from the disk
 * cache first. Content that comes into view brings several pipelines at once.
 *
 * What. Every guest pipeline the walker makes is described field by field -- its full D3D12
 * description, with the shaders named by their DXBC cache files (content-addressed: the file name is
 * a hash of the HLSL) and pinned by size and FNV-1a 64 of their bytecode -- as a PslDesc, and the
 * PslDesc is appended to <cache dir>\psolist.bin the first time a process makes it. At device init the
 * newest PSO_PREWARM_MAX records (default 6144) by last use are read, and PSO_PREWARM_THREADS (2)
 * below-normal threads on any core make them: read both DXBC files (kept in the in-memory DXBC map,
 * sc_mem, which sc_compile reads before the disk), rebuild the description, check that it serializes
 * back to the record byte for byte, create the pipeline and keep it in a table keyed by the record.
 * The walker, on a miss of its own pipeline cache, builds the description exactly as before,
 * serializes it and looks it up: a hit needs the same record (memcmp: every field) and the same VS
 * and PS bytecode (memcmp of the bytes); the draw then takes that pipeline instead of creating one.
 * A pipeline is a function of its description and the root signature (the same object: the record
 * holds only pipelines on vp_root_sig), so a draw gets the pipeline it would have created. A miss
 * creates as before and enters the table (and the list). When the walker's own cache evicts a
 * pipeline, the table lets go of its entry too (it pins nothing the walker dropped).
 *
 * PSO_PREWARM=0: the old path exactly (no list, no table, no DXBC map). Off with a diagnostic that
 * rewrites the HLSL (sl_hlsl_rewritten) or a pipeline field (CULL_OFF, CULL_FLIP, CMASK_FORCE,
 * DEPTH_OFF, DEPTH_OFF_FP, FP_MRT_WRITTEN_ONLY, FP_CTRL_AUTO).
 *
 * The list ('IF2PSL02'; 'IF2PSL01' files are read and rewritten): records { u32 size, u32 session,
 * u64 key } + size bytes. size = sizeof(PslDesc): a description (key = FNV-1a 64 of it), written in
 * that session; size 0: a mark -- the key was used (a table hit or a create) in that session, or, with
 * session PSL_DEAD, the prewarm could not make it (a shader the cache no longer has, a description that
 * does not round-trip, a failed create). Reading stops at the first bad record. Each launch is a session
 * (the file's newest + 1). At launch a record is kept when it is not dead and was used within the last
 * PSO_LIST_SESSIONS sessions (default 16), at most 2 x PSO_PREWARM_MAX (min 1024) of them, the most
 * recently used; the file is rewritten to the kept records (each with its last session) when it has a
 * bad tail or the old format, holds 256 or more records not kept, is over half PSL_FILE_MAX, or is over
 * 1 MB and more than half of it would go. The file is rewritten only after it was read and parsed whole;
 * one that exists but cannot be read (open, size, memory, an unknown format) is left as it is and not
 * written that session, and a failed rewrite of a file with a bad tail or the old format leaves it
 * unwritten too (an append would follow records a reader stops before).
 * [pso] lines: the list read (records, marks, kept, dropped and why, the session), the prewarm's end
 * (made / failed / stale, the DXBC held, how much the process's private bytes grew meanwhile -- the
 * game's own allocations included), and every 60 s the walker's table hits, creates, appends and marks.
 */
#ifndef RSX_PSO_LIST_H
#define RSX_PSO_LIST_H

#include <psapi.h>

#define PSL_VER       0x31534C50u      /* 'PLS1': the PslDesc layout */
#define PSL_TABLE     (1u << 15)       /* table slots (power of two); half full at most */
#define PSL_KEYS      (1u << 16)       /* the key set's slots (walker-only) */
#define PSL_FILE_MAX  (32u << 20)
#define PSL_DEAD      0xFFFFFFFFu      /* a mark's session: the prewarm could not make this record */
#define PSL_HC        8192u            /* the walker's bytecode-hash cache (power of two) */
#define PSL_FNV0      1469598103934665603ull
typedef struct {
    u32 ver, dbt;
    char vs[48], ps[48];               /* the DXBC cache files' names */
    u32 vs_n, ps_n;                    /* bytecode sizes */
    u64 vs_h, ps_h;                    /* FNV-1a 64 of the bytecode */
    u32 blend[2 + 8 * 10];             /* AlphaToCoverage, Independent; per target 10 fields */
    u32 sample_mask;
    u32 rast[11];
    u32 ds[14];
    u32 nel;
    struct { char sem[16]; u32 idx, fmt, slot, off, cls, step; } el[16];
    u32 cut, topo, nrt, rtv[8], dsv, smp_n, smp_q, node, flags;
} PslDesc;
typedef struct {
    u64 key;                           /* FNV-1a 64 of the PslDesc; 0: empty */
    PslDesc* d;                        /* NULL with a key: the walker evicted it (a tombstone) */
    ID3DBlob *vs, *ps;                 /* the bytecode it was made from */
    ID3D12PipelineState* pso;
} PslEnt;
/* flags: 1 its description is in the file (kept), 2 in the prewarm window, 4 appended now, 8 marked used now */
typedef struct { u64 key; u32 flags; int ent; } PslKey;
typedef struct { size_t off; u32 last, pos; int dead; } PslFileEnt;   /* psl_start: a key in the file */
typedef struct { u32 size, sess; u64 key; } PslRec;                  /* 'IF2PSL01': sess was a zero field */
static struct {
    int on;                            /* -1 unknown, 0 off, 1 on */
    SRWLOCK lk;                        /* the table */
    SRWLOCK flk;                       /* the file: the walker's appends, the prewarm's marks */
    PslEnt* t; int n;
    PslKey* keys; int nkeys;           /* the walker's view of the list */
    FILE* f; u64 bytes; u32 sess; int dirty;
    PslDesc* win; int nwin;            /* the prewarm window, oldest first */
    volatile LONG next, made, failed, stale, dup, left;
    HANDLE th[8]; int nth;             /* the prewarm threads (joined at shutdown) */
    ID3D12Device* dev;                 /* the prewarm's device and root signature (references of its own) */
    ID3D12RootSignature* rs;
    double t0;
    SIZE_T priv0;
    u64 st_hit, st_create, st_append, st_mark, st_dead, st_full, st_ffull, st_evict;
} s_psl = { -1 };
static struct { u64 nh; const void* p; u32 n; u64 h; } s_pslh[PSL_HC];   /* the walker's: a DXBC name's bytecode FNV */

static u64 psl_fnv(const void* p, size_t n, u64 h)
{
    for (size_t i = 0; i < n; i++) h = (h ^ ((const u8*)p)[i]) * 1099511628211ull;
    return h;
}
static u64 psl_key(const PslDesc* d)
{
    const u64 h = psl_fnv(d, sizeof *d, PSL_FNV0);
    return h ? h : 1u;
}
static u32 psl_fbits(float f) { u32 u; memcpy(&u, &f, 4); return u; }
static float psl_bitsf(u32 u) { float f; memcpy(&f, &u, 4); return f; }
/* The walker's FNV-1a 64 of a shader's bytecode, hashed once per DXBC file name and blob (the name is a hash
 * of the HLSL, so one name is one bytecode; the blob's address and size are checked too). */
static u64 psl_bch(const char* name, const void* p, size_t n)
{
    const u64 nh = psl_fnv(name, strlen(name), PSL_FNV0) | 1u;
    u32 b = (u32)(nh ^ (nh >> 29)) & (PSL_HC - 1u);
    for (int i = 0; i < 8; i++, b = (b + 1u) & (PSL_HC - 1u)) {
        if (s_pslh[b].nh && s_pslh[b].nh != nh) continue;
        if (!s_pslh[b].nh || s_pslh[b].p != p || s_pslh[b].n != (u32)n) {
            s_pslh[b].nh = nh; s_pslh[b].p = p; s_pslh[b].n = (u32)n; s_pslh[b].h = psl_fnv(p, n, PSL_FNV0);
        }
        return s_pslh[b].h;
    }
    return psl_fnv(p, n, PSL_FNV0);
}

/* pd (a guest pipeline on vp_root_sig) as a record; 0: not recordable. kh: the bytecode hashes when the caller
 * has them (the prewarm: checked against the files), NULL: the walker's, hashed here. */
static int psl_ser(const D3D12_GRAPHICS_PIPELINE_STATE_DESC* pd, int dbt, const char* vsn, const char* psn,
                   const u64* kh, PslDesc* o)
{
    memset(o, 0, sizeof *o);
    if (!vsn || !psn || !vsn[0] || !psn[0] || strlen(vsn) >= sizeof o->vs || strlen(psn) >= sizeof o->ps ||
        !s_psl.rs || pd->pRootSignature != s_psl.rs || !pd->VS.pShaderBytecode || !pd->PS.pShaderBytecode ||
        pd->DS.BytecodeLength || pd->HS.BytecodeLength || pd->GS.BytecodeLength ||
        pd->StreamOutput.NumEntries || pd->StreamOutput.pSODeclaration || pd->StreamOutput.NumStrides ||
        pd->StreamOutput.pBufferStrides || pd->StreamOutput.RasterizedStream ||
        pd->CachedPSO.CachedBlobSizeInBytes || pd->CachedPSO.pCachedBlob ||
        pd->InputLayout.NumElements > 16 || pd->NumRenderTargets > 8) return 0;
    o->ver = PSL_VER; o->dbt = dbt ? 1u : 0u;
    memcpy(o->vs, vsn, strlen(vsn)); memcpy(o->ps, psn, strlen(psn));
    o->vs_n = (u32)pd->VS.BytecodeLength; o->ps_n = (u32)pd->PS.BytecodeLength;
    o->vs_h = kh ? kh[0] : psl_bch(vsn, pd->VS.pShaderBytecode, pd->VS.BytecodeLength);
    o->ps_h = kh ? kh[1] : psl_bch(psn, pd->PS.pShaderBytecode, pd->PS.BytecodeLength);
    const D3D12_BLEND_DESC* b = &pd->BlendState;
    o->blend[0] = (u32)b->AlphaToCoverageEnable; o->blend[1] = (u32)b->IndependentBlendEnable;
    for (int i = 0; i < 8; i++) {
        const D3D12_RENDER_TARGET_BLEND_DESC* r = &b->RenderTarget[i];
        u32* q = &o->blend[2 + i * 10];
        q[0] = (u32)r->BlendEnable; q[1] = (u32)r->LogicOpEnable; q[2] = (u32)r->SrcBlend; q[3] = (u32)r->DestBlend;
        q[4] = (u32)r->BlendOp; q[5] = (u32)r->SrcBlendAlpha; q[6] = (u32)r->DestBlendAlpha; q[7] = (u32)r->BlendOpAlpha;
        q[8] = (u32)r->LogicOp; q[9] = (u32)r->RenderTargetWriteMask;
    }
    o->sample_mask = pd->SampleMask;
    const D3D12_RASTERIZER_DESC* rs = &pd->RasterizerState;
    o->rast[0] = (u32)rs->FillMode; o->rast[1] = (u32)rs->CullMode; o->rast[2] = (u32)rs->FrontCounterClockwise;
    o->rast[3] = (u32)rs->DepthBias; o->rast[4] = psl_fbits(rs->DepthBiasClamp);
    o->rast[5] = psl_fbits(rs->SlopeScaledDepthBias); o->rast[6] = (u32)rs->DepthClipEnable;
    o->rast[7] = (u32)rs->MultisampleEnable; o->rast[8] = (u32)rs->AntialiasedLineEnable;
    o->rast[9] = rs->ForcedSampleCount; o->rast[10] = (u32)rs->ConservativeRaster;
    const D3D12_DEPTH_STENCIL_DESC* ds = &pd->DepthStencilState;
    o->ds[0] = (u32)ds->DepthEnable; o->ds[1] = (u32)ds->DepthWriteMask; o->ds[2] = (u32)ds->DepthFunc;
    o->ds[3] = (u32)ds->StencilEnable; o->ds[4] = ds->StencilReadMask; o->ds[5] = ds->StencilWriteMask;
    o->ds[6] = (u32)ds->FrontFace.StencilFailOp; o->ds[7] = (u32)ds->FrontFace.StencilDepthFailOp;
    o->ds[8] = (u32)ds->FrontFace.StencilPassOp; o->ds[9] = (u32)ds->FrontFace.StencilFunc;
    o->ds[10] = (u32)ds->BackFace.StencilFailOp; o->ds[11] = (u32)ds->BackFace.StencilDepthFailOp;
    o->ds[12] = (u32)ds->BackFace.StencilPassOp; o->ds[13] = (u32)ds->BackFace.StencilFunc;
    o->nel = pd->InputLayout.NumElements;
    for (u32 i = 0; i < o->nel; i++) {
        const D3D12_INPUT_ELEMENT_DESC* e = &pd->InputLayout.pInputElementDescs[i];
        if (!e->SemanticName || strlen(e->SemanticName) >= sizeof o->el[i].sem) return 0;
        memcpy(o->el[i].sem, e->SemanticName, strlen(e->SemanticName));
        o->el[i].idx = e->SemanticIndex; o->el[i].fmt = (u32)e->Format; o->el[i].slot = e->InputSlot;
        o->el[i].off = e->AlignedByteOffset; o->el[i].cls = (u32)e->InputSlotClass;
        o->el[i].step = e->InstanceDataStepRate;
    }
    o->cut = (u32)pd->IBStripCutValue; o->topo = (u32)pd->PrimitiveTopologyType; o->nrt = pd->NumRenderTargets;
    for (int i = 0; i < 8; i++) o->rtv[i] = (u32)pd->RTVFormats[i];
    o->dsv = (u32)pd->DSVFormat; o->smp_n = pd->SampleDesc.Count; o->smp_q = pd->SampleDesc.Quality;
    o->node = pd->NodeMask; o->flags = (u32)pd->Flags;
    return 1;
}
/* The description a record holds, on vp_root_sig with these shaders. */
static void psl_build(const PslDesc* r, ID3DBlob* vs, ID3DBlob* ps, D3D12_GRAPHICS_PIPELINE_STATE_DESC* pd,
                      D3D12_INPUT_ELEMENT_DESC* il)
{
    memset(pd, 0, sizeof *pd);
    memset(il, 0, 16 * sizeof *il);
    pd->pRootSignature = s_psl.rs;
    pd->VS.pShaderBytecode = vs->lpVtbl->GetBufferPointer(vs); pd->VS.BytecodeLength = vs->lpVtbl->GetBufferSize(vs);
    pd->PS.pShaderBytecode = ps->lpVtbl->GetBufferPointer(ps); pd->PS.BytecodeLength = ps->lpVtbl->GetBufferSize(ps);
    D3D12_BLEND_DESC* b = &pd->BlendState;
    b->AlphaToCoverageEnable = (BOOL)r->blend[0]; b->IndependentBlendEnable = (BOOL)r->blend[1];
    for (int i = 0; i < 8; i++) {
        D3D12_RENDER_TARGET_BLEND_DESC* t = &b->RenderTarget[i];
        const u32* q = &r->blend[2 + i * 10];
        t->BlendEnable = (BOOL)q[0]; t->LogicOpEnable = (BOOL)q[1]; t->SrcBlend = (D3D12_BLEND)q[2];
        t->DestBlend = (D3D12_BLEND)q[3]; t->BlendOp = (D3D12_BLEND_OP)q[4]; t->SrcBlendAlpha = (D3D12_BLEND)q[5];
        t->DestBlendAlpha = (D3D12_BLEND)q[6]; t->BlendOpAlpha = (D3D12_BLEND_OP)q[7];
        t->LogicOp = (D3D12_LOGIC_OP)q[8]; t->RenderTargetWriteMask = (UINT8)q[9];
    }
    pd->SampleMask = r->sample_mask;
    D3D12_RASTERIZER_DESC* rs = &pd->RasterizerState;
    rs->FillMode = (D3D12_FILL_MODE)r->rast[0]; rs->CullMode = (D3D12_CULL_MODE)r->rast[1];
    rs->FrontCounterClockwise = (BOOL)r->rast[2]; rs->DepthBias = (INT)r->rast[3];
    rs->DepthBiasClamp = psl_bitsf(r->rast[4]); rs->SlopeScaledDepthBias = psl_bitsf(r->rast[5]);
    rs->DepthClipEnable = (BOOL)r->rast[6]; rs->MultisampleEnable = (BOOL)r->rast[7];
    rs->AntialiasedLineEnable = (BOOL)r->rast[8]; rs->ForcedSampleCount = r->rast[9];
    rs->ConservativeRaster = (D3D12_CONSERVATIVE_RASTERIZATION_MODE)r->rast[10];
    D3D12_DEPTH_STENCIL_DESC* ds = &pd->DepthStencilState;
    ds->DepthEnable = (BOOL)r->ds[0]; ds->DepthWriteMask = (D3D12_DEPTH_WRITE_MASK)r->ds[1];
    ds->DepthFunc = (D3D12_COMPARISON_FUNC)r->ds[2]; ds->StencilEnable = (BOOL)r->ds[3];
    ds->StencilReadMask = (UINT8)r->ds[4]; ds->StencilWriteMask = (UINT8)r->ds[5];
    ds->FrontFace.StencilFailOp = (D3D12_STENCIL_OP)r->ds[6]; ds->FrontFace.StencilDepthFailOp = (D3D12_STENCIL_OP)r->ds[7];
    ds->FrontFace.StencilPassOp = (D3D12_STENCIL_OP)r->ds[8]; ds->FrontFace.StencilFunc = (D3D12_COMPARISON_FUNC)r->ds[9];
    ds->BackFace.StencilFailOp = (D3D12_STENCIL_OP)r->ds[10]; ds->BackFace.StencilDepthFailOp = (D3D12_STENCIL_OP)r->ds[11];
    ds->BackFace.StencilPassOp = (D3D12_STENCIL_OP)r->ds[12]; ds->BackFace.StencilFunc = (D3D12_COMPARISON_FUNC)r->ds[13];
    for (u32 i = 0; i < r->nel && i < 16; i++) {
        il[i].SemanticName = r->el[i].sem; il[i].SemanticIndex = r->el[i].idx; il[i].Format = (DXGI_FORMAT)r->el[i].fmt;
        il[i].InputSlot = r->el[i].slot; il[i].AlignedByteOffset = r->el[i].off;
        il[i].InputSlotClass = (D3D12_INPUT_CLASSIFICATION)r->el[i].cls; il[i].InstanceDataStepRate = r->el[i].step;
    }
    pd->InputLayout.pInputElementDescs = il; pd->InputLayout.NumElements = r->nel;
    pd->IBStripCutValue = (D3D12_INDEX_BUFFER_STRIP_CUT_VALUE)r->cut;
    pd->PrimitiveTopologyType = (D3D12_PRIMITIVE_TOPOLOGY_TYPE)r->topo;
    pd->NumRenderTargets = r->nrt;
    for (int i = 0; i < 8; i++) pd->RTVFormats[i] = (DXGI_FORMAT)r->rtv[i];
    pd->DSVFormat = (DXGI_FORMAT)r->dsv; pd->SampleDesc.Count = r->smp_n; pd->SampleDesc.Quality = r->smp_q;
    pd->NodeMask = r->node; pd->Flags = (D3D12_PIPELINE_STATE_FLAGS)r->flags;
}
static int psl_blob_same(ID3DBlob* a, const void* p, size_t n)
{
    return a && a->lpVtbl->GetBufferSize(a) == n && (a->lpVtbl->GetBufferPointer(a) == p ||
                                                       !memcmp(a->lpVtbl->GetBufferPointer(a), p, n));
}

/* --- the walker's key set (no lock: walker and init only) ----------------------------------- */
static PslKey* psl_keyslot(u64 k, int add)
{
    if (!s_psl.keys) return NULL;
    for (u32 b = (u32)(k ^ (k >> 31)) & (PSL_KEYS - 1u); ; b = (b + 1u) & (PSL_KEYS - 1u)) {
        if (s_psl.keys[b].key == k) return &s_psl.keys[b];
        if (!s_psl.keys[b].key) {
            if (!add || s_psl.nkeys >= (int)(PSL_KEYS / 2)) return NULL;
            s_psl.keys[b].key = k; s_psl.keys[b].flags = 0; s_psl.keys[b].ent = -1; s_psl.nkeys++;
            return &s_psl.keys[b];
        }
    }
}

/* --- the table (SRW lock: the prewarm threads and the walker) -------------------------------- */
static PslEnt* psl_slot_locked(u64 k)
{
    for (u32 b = (u32)(k ^ (k >> 29)) & (PSL_TABLE - 1u); ; b = (b + 1u) & (PSL_TABLE - 1u))
        if (s_psl.t[b].key == k || !s_psl.t[b].key) return &s_psl.t[b];
}
/* Insert (the table's own references); 1 = it holds this record now (put or already there). An evicted
 * key's tombstone takes the new pipeline. */
static int psl_insert(const PslDesc* d, u64 k, ID3DBlob* vs, ID3DBlob* ps, ID3D12PipelineState* pso)
{
    PslDesc* c = (PslDesc*)malloc(sizeof *c);
    if (!c) return 0;
    memcpy(c, d, sizeof *c);
    int put = 0;
    AcquireSRWLockExclusive(&s_psl.lk);
    PslEnt* e = psl_slot_locked(k);
    if (e->key == k && e->pso) put = 1;                    /* made by the other side first */
    else if (e->key == k || s_psl.n < (int)(PSL_TABLE / 2)) {
        if (!e->key) { e->key = k; s_psl.n++; }
        e->d = c; c = NULL;
        e->vs = vs; vs->lpVtbl->AddRef(vs);
        e->ps = ps; ps->lpVtbl->AddRef(ps);
        e->pso = pso; pso->lpVtbl->AddRef(pso);
        put = 1;
    } else s_psl.st_full++;
    ReleaseSRWLockExclusive(&s_psl.lk);
    free(c);
    return put;
}
/* The walker: the table's pipeline for this exact description (AddRef'd), or NULL. */
static ID3D12PipelineState* psl_find(const PslDesc* d, u64 k, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* pd)
{
    ID3D12PipelineState* p = NULL;
    AcquireSRWLockShared(&s_psl.lk);
    const PslEnt* e = psl_slot_locked(k);
    if (e->key == k && e->pso && !memcmp(e->d, d, sizeof *d) &&
        psl_blob_same(e->vs, pd->VS.pShaderBytecode, pd->VS.BytecodeLength) &&
        psl_blob_same(e->ps, pd->PS.pShaderBytecode, pd->PS.BytecodeLength)) {
        p = e->pso; p->lpVtbl->AddRef(p);
    }
    ReleaseSRWLockShared(&s_psl.lk);
    return p;
}
/* The walker's cache evicted a pipeline of record k (its own reference goes to the pipeline graveyard): the
 * table drops its entry and references too. Whatever the open command list names stays alive through the
 * walker's reference; a table pipeline the walker never took was never recorded. */
static void psl_evict(u64 k)
{
    if (s_psl.on != 1 || !s_psl.t) return;
    PslDesc* d = NULL; ID3DBlob *vs = NULL, *ps = NULL; ID3D12PipelineState* p = NULL;
    AcquireSRWLockExclusive(&s_psl.lk);
    PslEnt* e = psl_slot_locked(k);
    if (e->key == k && e->pso) {
        d = e->d; vs = e->vs; ps = e->ps; p = e->pso;
        e->d = NULL; e->vs = e->ps = NULL; e->pso = NULL;       /* the key stays: a tombstone */
        s_psl.st_evict++;
    }
    ReleaseSRWLockExclusive(&s_psl.lk);
    if (p) p->lpVtbl->Release(p);
    if (vs) vs->lpVtbl->Release(vs);
    if (ps) ps->lpVtbl->Release(ps);
    free(d);
}

/* --- the list file --------------------------------------------------------------------------- */
/* One record (under flk); 1 = written. A short write stops the appends (a reader stops before the partial
 * record). */
static int psl_write(u32 size, u32 sess, u64 key, const void* payload)
{
    if (!s_psl.f) return 0;
    if (s_psl.bytes + sizeof(PslRec) + size > PSL_FILE_MAX) { s_psl.st_ffull++; return 0; }
    const PslRec h = { size, sess, key };
    if (fwrite(&h, sizeof h, 1, s_psl.f) != 1 || (size && fwrite(payload, size, 1, s_psl.f) != 1)) {
        fclose(s_psl.f); s_psl.f = NULL;
        return 0;
    }
    s_psl.bytes += sizeof h + size;
    return 1;
}
static void psl_append(const PslDesc* d, u64 k)
{
    AcquireSRWLockExclusive(&s_psl.flk);
    const int w = psl_write((u32)sizeof *d, s_psl.sess, k, d);
    if (s_psl.f) fflush(s_psl.f);
    ReleaseSRWLockExclusive(&s_psl.flk);
    if (w) s_psl.st_append++;
}
/* A mark: record k used in session sess, or (PSL_DEAD) not makeable; flushed with the next batch's report. */
static void psl_mark(u64 k, u32 sess)
{
    AcquireSRWLockExclusive(&s_psl.flk);
    const int w = psl_write(0u, sess, k, NULL);
    s_psl.dirty |= w;
    ReleaseSRWLockExclusive(&s_psl.flk);
    if (!w) return;
    if (sess == PSL_DEAD) InterlockedIncrement64((volatile LONG64*)&s_psl.st_dead);
    else s_psl.st_mark++;
}
/* The walker took record k from the table: marked used once a session (a record not in the file was
 * appended when it was made, in this session). */
static void psl_used(u64 k)
{
    PslKey* q = psl_keyslot(k, 0);
    if (q && (q->flags & 1u) && !(q->flags & 12u)) { q->flags |= 8u; psl_mark(k, s_psl.sess); }
}
/* The walker made pso for record d (a miss): into the table; appended when the file does not hold it, else
 * marked used. */
static void psl_put(const PslDesc* d, u64 k, ID3DBlob* vs, ID3DBlob* ps, ID3D12PipelineState* pso)
{
    s_psl.st_create++;
    (void)psl_insert(d, k, vs, ps, pso);
    PslKey* q = psl_keyslot(k, 1);
    if (!q) return;
    if (!(q->flags & 1u)) { if (!(q->flags & 4u)) { q->flags |= 4u; psl_append(d, k); } }
    else if (!(q->flags & 12u)) { q->flags |= 8u; psl_mark(k, s_psl.sess); }
}

/* --- the prewarm ----------------------------------------------------------------------------- */
static ID3DBlob* psl_blob(const char* name, u32 n, u64 h)
{
    ID3DBlob* b = sc_mem_find(name);
    if (!b) {
        const char* dir = sc_dir();
        char path[MAX_PATH + 96];
        if (!dir) return NULL;
        snprintf(path, sizeof path, "%s\\%s", dir, name);
        if (!sc_file_read(path, &b)) return NULL;
        sc_mem_put(name, b);
    }
    if (b->lpVtbl->GetBufferSize(b) != n || psl_fnv(b->lpVtbl->GetBufferPointer(b), n, PSL_FNV0) != h) {
        b->lpVtbl->Release(b);
        return NULL;
    }
    return b;
}
static void psl_make(const PslDesc* r)
{
    const u64 k = psl_key(r);
    AcquireSRWLockShared(&s_psl.lk);
    const int have = psl_slot_locked(k)->key == k;
    ReleaseSRWLockShared(&s_psl.lk);
    if (have) { InterlockedIncrement(&s_psl.dup); return; }
    ID3DBlob* vs = psl_blob(r->vs, r->vs_n, r->vs_h);
    ID3DBlob* ps = vs ? psl_blob(r->ps, r->ps_n, r->ps_h) : NULL;
    if (!vs || !ps) {                                      /* a shader the cache no longer has: stale */
        if (vs) vs->lpVtbl->Release(vs);
        InterlockedIncrement(&s_psl.stale);
        psl_mark(k, PSL_DEAD);
        return;
    }
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd;
    D3D12_INPUT_ELEMENT_DESC il[16];
    psl_build(r, vs, ps, &pd, il);
    PslDesc chk;
    const u64 kh[2] = { r->vs_h, r->ps_h };                /* (psl_blob checked both against the files) */
    ID3D12PipelineState* pso = NULL;
    HRESULT hr = E_FAIL;
    if (psl_ser(&pd, (int)r->dbt, r->vs, r->ps, kh, &chk) && !memcmp(&chk, r, sizeof chk) &&
        (!r->dbt || dbt_supported() == 1)) {
        if (r->dbt) hr = create_pso_dbt(&pd, &pso);
        else hr = s_psl.dev->lpVtbl->CreateGraphicsPipelineState(s_psl.dev, &pd, &IID_ID3D12PipelineState,
                                                                 (void**)&pso);
    }
    if (SUCCEEDED(hr) && pso) {
        (void)psl_insert(r, k, vs, ps, pso);
        pso->lpVtbl->Release(pso);                         /* the table keeps its own */
        InterlockedIncrement(&s_psl.made);
    } else { InterlockedIncrement(&s_psl.failed); psl_mark(k, PSL_DEAD); }
    vs->lpVtbl->Release(vs); ps->lpVtbl->Release(ps);
}
static SIZE_T psl_private(void)
{
    PROCESS_MEMORY_COUNTERS_EX pm;
    memset(&pm, 0, sizeof pm);
    if (!K32GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&pm, sizeof pm)) return 0;
    return pm.PrivateUsage;
}
static DWORD WINAPI psl_worker(LPVOID arg)
{
    (void)arg;
    ps3_host_unplace_thread();     /* (any core: never the walker's or the SPU workers' placed ones) */
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    for (;;) {
        const LONG i = InterlockedIncrement(&s_psl.next) - 1;
        if (i >= s_psl.nwin) break;
        psl_make(&s_psl.win[i]);
    }
    if (InterlockedDecrement(&s_psl.left) == 0) {
        LARGE_INTEGER f, c; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&c);
        const SIZE_T pv = psl_private();
        printf("[pso] prewarm done in %.2f s: %d record(s), %ld pipeline(s) made, %ld failed, %ld stale (a shader not in the"
               " cache), %ld made first by the walker; table %d; DXBC held %.1f MB in %d blob(s); process private"
               " bytes %+.0f MB meanwhile\n",
               (double)c.QuadPart / (double)f.QuadPart - s_psl.t0, s_psl.nwin, (long)s_psl.made, (long)s_psl.failed,
               (long)s_psl.stale, (long)s_psl.dup, s_psl.n, (double)s_scm.bytes / 1048576.0, s_scm.n,
               ((double)pv - (double)s_psl.priv0) / 1048576.0);
        fflush(stdout);
    }
    return 0;
}
static int psl_env_off(void)
{
    static const char* const v[] = { "CULL_OFF", "CULL_FLIP", "CMASK_FORCE", "DEPTH_OFF", "DEPTH_OFF_FP",
                                     "FP_MRT_WRITTEN_ONLY", "FP_CTRL_AUTO" };
    for (size_t i = 0; i < sizeof v / sizeof v[0]; i++) if (getenv(v[i])) return 1;
    return sl_hlsl_rewritten();
}
static int psl_on(void) { return s_psl.on == 1; }
/* PSO_PREWARM_VERIFY=1 (diagnostic, the oracle): a table hit is also created twice from the walker's
 * own description (the old path); the driver blobs (GetCachedBlob) are compared -- table vs fresh 1,
 * and fresh 2 vs fresh 1 (the control: how much a blob varies between two creations of one
 * description) -- and a difference is located. */
static struct { int on; u64 n, same, differ, noblob, c_same, c_differ, stable_bad, sizes, outside;
                size_t lo, hi, clo, chi; u64 d_same, d_bad; } s_pslv = { -1, 0, 0, 0, 0, 0, 0, 0, 0, 0, (size_t)-1, 0,
                                                                     (size_t)-1, 0, 0, 0 };
#define PSLV_W0 832u                     /* NVIDIA: the bytes two own creations of one description may differ in */
#define PSLV_W1 896u
/* Lowest / highest differing offset of a and b (same size), and whether any lies outside [PSLV_W0, PSLV_W1). */
static int psl_blob_span(ID3DBlob* a, ID3DBlob* b, size_t* lo, size_t* hi)
{
    const SIZE_T n = a->lpVtbl->GetBufferSize(a);
    const u8 *pa = (const u8*)a->lpVtbl->GetBufferPointer(a), *pb = (const u8*)b->lpVtbl->GetBufferPointer(b);
    int out = 0;
    for (SIZE_T i = 0; i < n; i++)
        if (pa[i] != pb[i]) {
            if (i < *lo) *lo = i;
            if (i > *hi) *hi = i;
            if (i < PSLV_W0 || i >= PSLV_W1) out = 1;
        }
    return out;
}
static ID3DBlob* psl_blob_of(ID3D12PipelineState* p)
{
    ID3DBlob* b = NULL;
    if (!p || FAILED(p->lpVtbl->GetCachedBlob(p, &b))) return NULL;
    return b;
}
static int psl_blob_cmp(ID3DBlob* a, ID3DBlob* b, size_t* first, size_t* ndiff)
{
    *first = 0; *ndiff = 0;
    const SIZE_T na = a->lpVtbl->GetBufferSize(a), nb = b->lpVtbl->GetBufferSize(b);
    const u8 *pa = (const u8*)a->lpVtbl->GetBufferPointer(a), *pb = (const u8*)b->lpVtbl->GetBufferPointer(b);
    if (na != nb) { *ndiff = (size_t)-1; return 1; }
    for (SIZE_T i = 0; i < na; i++) if (pa[i] != pb[i]) { if (!*ndiff) *first = i; (*ndiff)++; }
    return *ndiff != 0;
}
static void psl_verify(ID3D12PipelineState* hit, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* pd, int dbt,
                       const PslDesc* rec, ID3DBlob* vsb, ID3DBlob* pb)
{
    if (s_pslv.on < 0) { const char* v = getenv("PSO_PREWARM_VERIFY"); s_pslv.on = v && *v && *v != '0'; }
    if (!s_pslv.on) return;
    {   /* the description the table's pipeline was made from, rebuilt from the record, against the walker's own */
        D3D12_GRAPHICS_PIPELINE_STATE_DESC a = *pd, b;
        D3D12_INPUT_ELEMENT_DESC il[16];
        psl_build(rec, vsb, pb, &b, il);
        int bad = a.InputLayout.NumElements != b.InputLayout.NumElements;
        for (UINT i = 0; !bad && i < a.InputLayout.NumElements; i++) {
            D3D12_INPUT_ELEMENT_DESC x = a.InputLayout.pInputElementDescs[i], y = il[i];
            bad = strcmp(x.SemanticName, y.SemanticName) != 0;
            x.SemanticName = y.SemanticName = NULL;
            bad = bad || memcmp(&x, &y, sizeof x) != 0;
        }
        a.InputLayout.pInputElementDescs = b.InputLayout.pInputElementDescs = NULL;
        size_t at = 0;
        if (!bad && memcmp(&a, &b, sizeof a)) {
            bad = 1;
            while (at < sizeof a && ((const u8*)&a)[at] == ((const u8*)&b)[at]) at++;
        }
        if (bad) {
            if (s_pslv.d_bad++ < 8)
                fprintf(stderr, "[pso] verify: a table pipeline's description DIFFERS from the walker's own (byte %zu of"
                                " the description, or the input layout)%c", at, 10);
        } else s_pslv.d_same++;
    }
    ID3D12PipelineState *f1 = NULL, *f2 = NULL;
    for (int k = 0; k < 2; k++) {
        ID3D12PipelineState** o = k ? &f2 : &f1;
        if (dbt) (void)create_pso_dbt(pd, o);
        else (void)s_d3d.device->lpVtbl->CreateGraphicsPipelineState(s_d3d.device, pd, &IID_ID3D12PipelineState,
                                                                      (void**)o);
    }
    ID3DBlob *a = psl_blob_of(hit), *b = psl_blob_of(f1), *c = psl_blob_of(f2);
    s_pslv.n++;
    if (a && b && c) {
        size_t fo, nd, cfo, cnd;
        const int d = psl_blob_cmp(a, b, &fo, &nd), cd = psl_blob_cmp(c, b, &cfo, &cnd);
        if (cd) {
            s_pslv.c_differ++;
            if (nd != (size_t)-1 && cnd != (size_t)-1) (void)psl_blob_span(c, b, &s_pslv.clo, &s_pslv.chi);
        } else s_pslv.c_same++;
        if (!d) s_pslv.same++;
        else {
            s_pslv.differ++;
            if (nd == (size_t)-1 || psl_blob_span(a, b, &s_pslv.lo, &s_pslv.hi)) s_pslv.outside++;
            /* the bytes the walker's own two creations agree on: the table's must match there */
            const SIZE_T n = a->lpVtbl->GetBufferSize(a);
            size_t bad = 0;
            if (n != b->lpVtbl->GetBufferSize(b) || n != c->lpVtbl->GetBufferSize(c)) { s_pslv.sizes++; bad = 1; }
            else {
                const u8 *pa = (const u8*)a->lpVtbl->GetBufferPointer(a), *pb = (const u8*)b->lpVtbl->GetBufferPointer(b),
                         *pc = (const u8*)c->lpVtbl->GetBufferPointer(c);
                for (SIZE_T i = 0; i < n; i++) if (pb[i] == pc[i] && pa[i] != pb[i]) bad++;
            }
            if (bad) s_pslv.stable_bad++;
            if (s_pslv.outside && s_pslv.outside <= 8 && (fo < PSLV_W0 || fo >= PSLV_W1))
                fprintf(stderr, "[pso] verify: a prewarmed pipeline's driver blob DIFFERS from the walker's own outside"
                                " %u..%u (%zu bytes; %zu differ from offset %zu; the control %zu from %zu)%c",
                        PSLV_W0, PSLV_W1 - 1u, (size_t)n, nd, fo, cnd, cfo, 10);
        }
    } else s_pslv.noblob++;
    if (a) a->lpVtbl->Release(a);
    if (b) b->lpVtbl->Release(b);
    if (c) c->lpVtbl->Release(c);
    if (f1) f1->lpVtbl->Release(f1);
    if (f2) f2->lpVtbl->Release(f2);
    if ((s_pslv.n & 63u) == 1u)
        fprintf(stderr, "[pso] verify: %llu table hits: description equal to the walker's own %llu, DIFFERENT %llu;"
                        " made again: driver blob same %llu / different %llu (bytes %lld..%lld; %llu outside %u..%u, sizes"
                        " %llu); control (walker vs walker) %llu same / %llu different (bytes %lld..%lld); %llu without a"
                        " blob%c",
                (unsigned long long)s_pslv.n, (unsigned long long)s_pslv.d_same, (unsigned long long)s_pslv.d_bad,
                (unsigned long long)s_pslv.same, (unsigned long long)s_pslv.differ,
                s_pslv.differ ? (long long)s_pslv.lo : -1LL, s_pslv.differ ? (long long)s_pslv.hi : -1LL,
                (unsigned long long)s_pslv.outside, PSLV_W0, PSLV_W1 - 1u, (unsigned long long)s_pslv.sizes,
                (unsigned long long)s_pslv.c_same, (unsigned long long)s_pslv.c_differ,
                s_pslv.c_differ ? (long long)s_pslv.clo : -1LL, s_pslv.c_differ ? (long long)s_pslv.chi : -1LL,
                (unsigned long long)s_pslv.noblob, 10);
}
/* Every batch: the marks written since flushed. [pso] at most every 60 s while the walker takes or makes
 * pipelines: hits, creates, appends, marks, evictions. */
static void psl_report(void)
{
    if (s_psl.on != 1) return;
    if (s_psl.dirty) {
        AcquireSRWLockExclusive(&s_psl.flk);
        if (s_psl.f) fflush(s_psl.f);
        s_psl.dirty = 0;
        ReleaseSRWLockExclusive(&s_psl.flk);
    }
    static u64 last;
    static double tl;
    const u64 k = s_psl.st_hit + s_psl.st_create;
    if (k == last) return;
    LARGE_INTEGER f, c; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&c);
    const double t = (double)c.QuadPart / (double)f.QuadPart;
    if (t - tl < 60.0) return;
    tl = t; last = k;
    if (s_pslv.n)
        fprintf(stderr, "[pso] verify: %llu table hits: description equal to the walker's own %llu, DIFFERENT %llu;"
                        " made again: driver blob same %llu / different %llu (bytes %lld..%lld; %llu outside %u..%u, sizes"
                        " %llu); control (walker vs walker) %llu same / %llu different (bytes %lld..%lld); %llu without a"
                        " blob%c",
                (unsigned long long)s_pslv.n, (unsigned long long)s_pslv.d_same, (unsigned long long)s_pslv.d_bad,
                (unsigned long long)s_pslv.same, (unsigned long long)s_pslv.differ,
                s_pslv.differ ? (long long)s_pslv.lo : -1LL, s_pslv.differ ? (long long)s_pslv.hi : -1LL,
                (unsigned long long)s_pslv.outside, PSLV_W0, PSLV_W1 - 1u, (unsigned long long)s_pslv.sizes,
                (unsigned long long)s_pslv.c_same, (unsigned long long)s_pslv.c_differ,
                s_pslv.c_differ ? (long long)s_pslv.clo : -1LL, s_pslv.c_differ ? (long long)s_pslv.chi : -1LL,
                (unsigned long long)s_pslv.noblob, 10);
    fprintf(stderr, "[pso] walker: %llu pipeline(s) from the prewarm table, %llu created (%llu appended to the list,"
                    " %llu marked used, %llu marked dead by the prewarm%s); %llu let go after the walker evicted them;"
                    " table %d%s%c", (unsigned long long)s_psl.st_hit, (unsigned long long)s_psl.st_create,
            (unsigned long long)s_psl.st_append, (unsigned long long)s_psl.st_mark, (unsigned long long)s_psl.st_dead,
            s_psl.st_ffull ? ", the file full" : "", (unsigned long long)s_psl.st_evict, s_psl.n,
            s_psl.st_full ? " (full)" : "", 10);
}
static const PslFileEnt* s_psl_sort;   /* psl_start's qsort: its entries */
static int psl_ord(const void* a, const void* b)   /* by last use, then by newest position: oldest first */
{
    const PslFileEnt *x = &s_psl_sort[*(const int*)a], *y = &s_psl_sort[*(const int*)b];
    if (x->last != y->last) return x->last < y->last ? -1 : 1;
    return x->pos < y->pos ? -1 : (x->pos > y->pos ? 1 : 0);
}
/* At device init (vp_root_sig made, before any guest draw): read the list, keep / rewrite it, start the prewarm. */
static void psl_start(void)
{
    if (s_psl.on >= 0) return;
    s_psl.on = 0;
    const char* e = getenv("PSO_PREWARM");
    if ((e && *e == '0') || !s_d3d.device || !s_d3d.vp_root_sig) return;
    const char* dir = sc_dir();
    if (!dir) return;
    if (psl_env_off()) { printf("[pso] list/prewarm off: a diagnostic rewrites the HLSL or a pipeline field\n"); return; }
    int wmax = 6144, nth = 2, ksess = 16;
    { const char* m = getenv("PSO_PREWARM_MAX"); if (m && *m) wmax = atoi(m); }
    { const char* m = getenv("PSO_PREWARM_THREADS"); if (m && *m) nth = atoi(m); }
    { const char* m = getenv("PSO_LIST_SESSIONS"); if (m && *m) ksess = atoi(m); }
    if (wmax < 0) wmax = 0;
    if (wmax > (int)(PSL_TABLE / 2)) wmax = (int)(PSL_TABLE / 2);
    if (nth < 1) nth = 1;
    if (nth > 8) nth = 8;
    if (ksess < 1) ksess = 1;
    const int keep = 2 * (wmax > 512 ? wmax : 512);
    s_psl.t = (PslEnt*)calloc(PSL_TABLE, sizeof *s_psl.t);
    s_psl.keys = (PslKey*)calloc(PSL_KEYS, sizeof *s_psl.keys);
    if (!s_psl.t || !s_psl.keys) return;
    LARGE_INTEGER f, c0, c1; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&c0);
    char path[MAX_PATH + 64], tmp[MAX_PATH + 80];
    snprintf(path, sizeof path, "%s\\psolist.bin", dir);
    static const char magic1[8] = { 'I', 'F', '2', 'P', 'S', 'L', '0', '1' };
    static const char magic2[8] = { 'I', 'F', '2', 'P', 'S', 'L', '0', '2' };
    /* read: absent = an empty list; present but unreadable = left as it is, not written this session */
    u8* buf = NULL; size_t len = 0;
    const char* why = NULL;
    FILE* r = fopen(path, "rb");
    if (r) {
        fseek(r, 0, SEEK_END); const long n = ftell(r); fseek(r, 0, SEEK_SET);
        if (n < 0 || (size_t)n > PSL_FILE_MAX + (1u << 20)) why = "its size";
        else if (n > 0) {
            if (!(buf = (u8*)malloc((size_t)n))) why = "memory";
            else if (fread(buf, 1, (size_t)n, r) != (size_t)n) why = "a short read";
            else len = (size_t)n;
        }
        fclose(r);
    } else if (GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES) why = "it cannot be opened";
    int v1 = 0;
    if (!why && len) {
        if (len >= 8 && !memcmp(buf, magic2, 8)) v1 = 0;
        else if (len >= 8 && !memcmp(buf, magic1, 8)) v1 = 1;
        else why = "an unknown format";
    }
    /* parse: per key its newest description, its last session, its newest position, dead or not */
    const size_t rs = sizeof(PslRec), ds = sizeof(PslDesc);
    PslFileEnt* fe = NULL; int nfe = 0, nrec = 0, nmark = 0; size_t good = 8; u32 maxs = 0;
    if (!why && len) {
        fe = (PslFileEnt*)malloc((len / (rs + ds) + 1) * sizeof *fe);
        if (!fe) why = "memory";
        for (size_t o = 8; fe && o + rs <= len; ) {
            const PslRec* h = (const PslRec*)(buf + o);
            if (h->size == ds && o + rs + ds <= len) {
                const PslDesc* d = (const PslDesc*)(h + 1);
                if (d->ver != PSL_VER || psl_key(d) != h->key || h->sess == PSL_DEAD || (v1 && h->sess)) break;
                PslKey* q = psl_keyslot(h->key, 1);
                if (!q) break;
                if (!(q->flags & 1u)) { q->flags |= 1u; q->ent = nfe; fe[nfe].last = 0; nfe++; }
                PslFileEnt* x = &fe[q->ent];
                x->off = o + rs; x->dead = 0; x->pos = (u32)nrec;
                if (h->sess > x->last) x->last = h->sess;
                if (h->sess > maxs) maxs = h->sess;
                o += rs + ds;
            } else if (!v1 && h->size == 0) {
                const PslKey* q = psl_keyslot(h->key, 0);
                if (q && (q->flags & 1u)) {
                    PslFileEnt* x = &fe[q->ent];
                    if (h->sess == PSL_DEAD) x->dead = 1;
                    else { x->dead = 0; x->pos = (u32)nrec; if (h->sess > x->last) x->last = h->sess; }
                }
                if (h->sess != PSL_DEAD && h->sess > maxs) maxs = h->sess;
                nmark++;
                o += rs;
            } else break;
            nrec++; good = o;
        }
    }
    s_psl.sess = (maxs < PSL_DEAD - 1u) ? maxs + 1u : maxs;
    /* kept: not dead, used within ksess sessions; the newest `keep` of those by last use */
    int* ord = NULL; int nk = 0, ndead = 0, nold = 0;
    if (!why && nfe) {
        if (!(ord = (int*)malloc((size_t)nfe * sizeof *ord))) why = "memory";
        for (int i = 0; ord && i < nfe; i++) {
            if (fe[i].dead) ndead++;
            else if (s_psl.sess - fe[i].last > (u32)ksess) nold++;
            else ord[nk++] = i;
        }
        if (ord) { s_psl_sort = fe; qsort(ord, (size_t)nk, sizeof *ord, psl_ord); }
    }
    const int ncap = nk > keep ? nk - keep : 0;            /* ord[0 .. ncap): over the cap (the least recently used) */
    for (int i = 0; i < nfe; i++) {                        /* only the kept are "in the file" for the walker */
        PslKey* q = psl_keyslot(((const PslRec*)(buf + fe[i].off - rs))->key, 0);
        if (q) q->flags &= ~1u;
    }
    for (int j = ncap; j < nk; j++) {
        PslKey* q = psl_keyslot(((const PslRec*)(buf + fe[ord[j]].off - rs))->key, 0);
        if (q) q->flags |= 1u;
    }
    const size_t kept_bytes = 8 + (size_t)(nk - ncap) * (rs + ds);
    const int dropped = nfe - (nk - ncap);
    int appendable = !why;
    if (!why) {
        const int rewrite = !len || v1 || good != len || len > PSL_FILE_MAX / 2 || dropped >= 256 ||
                            (len > (1u << 20) && len - kept_bytes > len / 2);
        if (rewrite) {
            snprintf(tmp, sizeof tmp, "%s.%lu.tmp", path, (unsigned long)GetCurrentProcessId());
            FILE* w = fopen(tmp, "wb");
            int ok = w != NULL;
            if (w) {
                ok = fwrite(magic2, 1, 8, w) == 8;
                for (int j = ncap; j < nk && ok; j++) {
                    const PslFileEnt* x = &fe[ord[j]];
                    const PslRec h = { (u32)ds, x->last, ((const PslRec*)(buf + x->off - rs))->key };
                    ok = fwrite(&h, rs, 1, w) == 1 && fwrite(buf + x->off, ds, 1, w) == 1;
                }
                ok = (fclose(w) == 0) && ok;
            }
            if (ok && MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING)) {
                s_psl.bytes = kept_bytes;
                if (len) printf("[pso] list rewritten: %d record(s) and %d mark(s) -> %d\n", nrec - nmark, nmark, nk - ncap);
            } else {
                DeleteFileA(tmp);
                /* the file stays as it was: appends follow only a whole file in this format */
                if (!len || v1 || good != len) appendable = 0;
                else s_psl.bytes = (u64)len;
                printf("[pso] list %s could not be rewritten: %s\n", path,
                       appendable ? "appending to it as it is" : "not written this session");
            }
        } else s_psl.bytes = (u64)len;
    } else printf("[pso] list %s could not be read (%s): left as it is, not written this session\n", path, why);
    if (appendable) s_psl.f = fopen(path, "ab");
    /* the prewarm window: the newest wmax kept records, oldest first */
    const int w0 = (nk - ncap) > wmax ? nk - wmax : ncap;
    if (!why && nk > w0) {
        s_psl.win = (PslDesc*)malloc((size_t)(nk - w0) * sizeof *s_psl.win);
        for (int j = w0; s_psl.win && j < nk; j++) {
            const PslFileEnt* x = &fe[ord[j]];
            memcpy(&s_psl.win[s_psl.nwin++], buf + x->off, ds);
            PslKey* q = psl_keyslot(((const PslRec*)(buf + x->off - rs))->key, 0);
            if (q) q->flags |= 2u;
        }
    }
    free(ord); free(fe); free(buf);
    s_psl.dev = s_d3d.device; s_psl.dev->lpVtbl->AddRef(s_psl.dev);
    s_psl.rs = s_d3d.vp_root_sig; s_psl.rs->lpVtbl->AddRef(s_psl.rs);
    (void)dbt_supported();                                 /* decided before the threads may need it */
    s_psl.on = 1;
    QueryPerformanceCounter(&c1);
    s_psl.t0 = (double)c1.QuadPart / (double)f.QuadPart;
    s_psl.priv0 = psl_private();
    printf("[pso] list %s: %d record(s) and %d mark(s), %d distinct, %d kept (dropped: %d dead, %d unused for over %d"
           " session(s), %d over the cap of %d); session %u; prewarming the newest %d on %d thread(s) (read in %.1f ms)%s\n",
           path, nrec - nmark, nmark, nfe, nk - ncap, ndead, nold, ksess, ncap, keep, s_psl.sess, s_psl.nwin, nth,
           1e3 * (double)(c1.QuadPart - c0.QuadPart) / (double)f.QuadPart, s_psl.f ? "" : " (not appending)");
    if (!s_psl.nwin) return;
    s_psl.left = nth;
    for (int i = 0; i < nth; i++) {
        HANDLE h = CreateThread(NULL, 1u << 20, psl_worker, NULL, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
        if (h) s_psl.th[s_psl.nth++] = h; else InterlockedDecrement(&s_psl.left);
    }
}
/* Shutdown (the GPU idle): the prewarm threads stop after the record in hand and are joined; the file is
 * closed; the table's and the list's references are released; a later init starts from nothing. */
static void psl_shutdown(void)
{
    InterlockedExchange(&s_psl.next, 0x40000000);
    if (s_psl.nth) {
        const DWORD w = WaitForMultipleObjects((DWORD)s_psl.nth, s_psl.th, TRUE, 10000);
        for (int i = 0; i < s_psl.nth; i++) CloseHandle(s_psl.th[i]);
        s_psl.nth = 0;
        if (w == WAIT_TIMEOUT || w == WAIT_FAILED) {
            fprintf(stderr, "[pso] shutdown: a prewarm thread did not stop; its table is left as it is%c", 10);
            return;
        }
    }
    AcquireSRWLockExclusive(&s_psl.flk);
    if (s_psl.f) { fclose(s_psl.f); s_psl.f = NULL; }
    ReleaseSRWLockExclusive(&s_psl.flk);
    if (s_psl.t)
        for (u32 i = 0; i < PSL_TABLE; i++) {
            PslEnt* x = &s_psl.t[i];
            if (x->pso) x->pso->lpVtbl->Release(x->pso);
            if (x->vs) x->vs->lpVtbl->Release(x->vs);
            if (x->ps) x->ps->lpVtbl->Release(x->ps);
            free(x->d);
        }
    free(s_psl.t); free(s_psl.keys); free(s_psl.win);
    if (s_psl.rs) s_psl.rs->lpVtbl->Release(s_psl.rs);
    if (s_psl.dev) s_psl.dev->lpVtbl->Release(s_psl.dev);
    memset(&s_psl, 0, sizeof s_psl);
    memset(s_pslh, 0, sizeof s_pslh);
    s_psl.on = -1;
}

#endif /* RSX_PSO_LIST_H */
