#include "gyt.h"

/*
 * Chunking a whole buffer. Splittable chunkers on big inputs run phase 1
 * (candidate search) over segments on all threads, then phase 2 (selection)
 * serially; everything else is a serial loop. Both give identical cuts.
 */

#define PAR_MIN_BYTES  MB(16)   /* below this, threads cost more than they save */
#define PAR_SEG_BYTES  MB(4)

typedef struct {
    Chunker const *c;
    String8        data;
    u64            seg_bytes, segs;
    ChunkCand    **cands;       /* per segment */
    u64           *counts;      /* per segment; ~0 = overflow */
    u64            cap;
    u64            next;
} CandCtx;

internal void cand_worker(void *p) {
    CandCtx *x = (CandCtx*)p;
    for (;;) {
        u64 s = AtomicFetchAdd(&x->next, 1);
        if (s >= x->segs) break;
        u64 lo = s * x->seg_bytes, hi = Min(x->data.size, lo + x->seg_bytes);
        x->counts[s] = ChunkerCandidates(x->c, x->data.str, x->data.size, lo, hi, x->cands[s], x->cap);
    }
}

internal ChunkLens chunk_serial(Arena *arena, Chunker const *c, String8 d) {
    ChunkLens out = {0};
    u64 cap = d.size / Max(1u, Min(c->min, c->window ? c->window : c->min)) + 2;
    out.v = PushArrayNoZero(arena, u32, cap);
    for (u64 at = 0; at < d.size;) {
        u64 n = ChunkerCut(c, d.str + at, d.size - at);
        out.v[out.count++] = (u32)n;
        at += n;
    }
    return out;
}

ChunkLens ChunkBuffer(Arena *arena, Chunker const *c, String8 d, u32 threads) {
    if (!c->splittable || threads <= 1 || d.size < PAR_MIN_BYTES) return chunk_serial(arena, c, d);

    ArenaTemp scratch = ScratchGet(&arena, 1);
    CandCtx x = {0};
    x.c         = c;
    x.data      = d;
    x.seg_bytes = PAR_SEG_BYTES;
    x.segs      = (d.size + x.seg_bytes - 1) / x.seg_bytes;
    x.cap       = ChunkerCandidateCap(c, x.seg_bytes);
    x.cands     = PushArrayNoZero(scratch.arena, ChunkCand*, x.segs);
    x.counts    = PushArrayNoZero(scratch.arena, u64, x.segs);
    for (u64 s = 0; s < x.segs; s++) x.cands[s] = PushArrayNoZero(scratch.arena, ChunkCand, x.cap);
    OS_ParallelRun((u32)Min((u64)threads, x.segs), cand_worker, &x);

    u64 total = 0;
    for (u64 s = 0; s < x.segs; s++) {
        if (x.counts[s] == ~0ull) {          /* pathological repetition: do it serially */
            ScratchRelease(scratch);
            return chunk_serial(arena, c, d);
        }
        total += x.counts[s];
    }
    ChunkCand *all = PushArrayNoZero(scratch.arena, ChunkCand, total + 1);
    u64 k = 0;
    for (u64 s = 0; s < x.segs; s++) {
        MemCopy(all + k, x.cands[s], sizeof(ChunkCand) * x.counts[s]);
        k += x.counts[s];
    }
    ChunkLens out = {0};
    u64 cap = d.size / c->min + 2;
    out.v = PushArrayNoZero(arena, u32, cap);    /* on the caller's arena, not scratch */
    out.count = ChunkerSelect(c, d.size, all, total, out.v, cap);
    Assert(out.count != ~0ull);
    ScratchRelease(scratch);
    return out;
}
