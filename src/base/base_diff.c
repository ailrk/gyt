#include "base_diff.h"

/*
 * Linear-space Myers (divide and conquer on the "middle snake"), in the
 * shape of git's xdiff:
 *
 *   1. strip the common prefix and suffix;
 *   2. with keys, drop elements whose key never occurs on the other side:
 *      they can't be part of any common subsequence, so removing them
 *      changes nothing about the result, and a file rewritten from top to
 *      bottom becomes an empty problem;
 *   3. recursively split the rest at the middle of an optimal path. Memory
 *      is two arrays of n + m diagonals, whatever the edit distance.
 *
 * A split searches at most max_d rounds. Past that it cuts at the point
 * that got furthest and goes on (the result stays a correct script, just
 * not always minimal; complete = false). Once a split is found exactly,
 * the halves are small enough to be solved exactly too.
 */

typedef struct {
    DiffEqFn *eq;
    void     *ctx;
    u64      *ia, *ib;       /* reduced index -> original index */
    u8       *ca, *cb;       /* changed flags, by original index */
    i64      *kvdf, *kvdb;   /* furthest x per diagonal, forward and backward */
    i64       mxcost;
    b32       approx;
} DiffCtx;

#define D_EQ(c, x, y) ((c)->eq((c)->ctx, (c)->ia[x], (c)->ib[y]))

typedef struct { i64 i1, i2; b32 min_lo, min_hi; } DiffSplit;

internal DiffSplit diff_split(DiffCtx *c, i64 off1, i64 lim1, i64 off2, i64 lim2, b32 need_min) {
    i64 *kvdf = c->kvdf, *kvdb = c->kvdb;
    i64 dmin = off1 - lim2, dmax = lim1 - off2;
    i64 fmid = off1 - off2, bmid = lim1 - lim2;
    b32 odd  = (fmid - bmid) & 1;
    i64 fmin = fmid, fmax = fmid, bmin = bmid, bmax = bmid;
    kvdf[fmid] = off1;
    kvdb[bmid] = lim1;

    for (i64 ec = 1;; ec++) {
        /* forward: one more round from the top left */
        if (fmin > dmin) kvdf[--fmin - 1] = -1; else ++fmin;
        if (fmax < dmax) kvdf[++fmax + 1] = -1; else --fmax;
        for (i64 d = fmax; d >= fmin; d -= 2) {
            i64 i1 = kvdf[d - 1] >= kvdf[d + 1] ? kvdf[d - 1] + 1 : kvdf[d + 1];
            i64 i2 = i1 - d;
            while (i1 < lim1 && i2 < lim2 && D_EQ(c, i1, i2)) { i1++; i2++; }
            kvdf[d] = i1;
            if (odd && bmin <= d && d <= bmax && kvdb[d] <= i1) return (DiffSplit){ i1, i2, b_true, b_true };
        }
        /* backward: one more round from the bottom right */
        if (bmin > dmin) kvdb[--bmin - 1] = INT64_MAX; else ++bmin;
        if (bmax < dmax) kvdb[++bmax + 1] = INT64_MAX; else --bmax;
        for (i64 d = bmax; d >= bmin; d -= 2) {
            i64 i1 = kvdb[d - 1] < kvdb[d + 1] ? kvdb[d - 1] : kvdb[d + 1] - 1;
            i64 i2 = i1 - d;
            while (i1 > off1 && i2 > off2 && D_EQ(c, i1 - 1, i2 - 1)) { i1--; i2--; }
            kvdb[d] = i1;
            if (!odd && fmin <= d && d <= fmax && i1 <= kvdf[d]) return (DiffSplit){ i1, i2, b_true, b_true };
        }
        if (need_min || ec < c->mxcost) continue;

        /* too expensive: cut where either search got furthest */
        i64 fbest = -1, fbest1 = -1;
        for (i64 d = fmax; d >= fmin; d -= 2) {
            i64 i1 = Min(kvdf[d], lim1), i2 = i1 - d;
            if (lim2 < i2) { i1 = lim2 + d; i2 = lim2; }
            if (fbest < i1 + i2) { fbest = i1 + i2; fbest1 = i1; }
        }
        i64 bbest = INT64_MAX, bbest1 = INT64_MAX;
        for (i64 d = bmax; d >= bmin; d -= 2) {
            i64 i1 = Max(off1, kvdb[d]), i2 = i1 - d;
            if (i2 < off2) { i1 = off2 + d; i2 = off2; }
            if (i1 + i2 < bbest) { bbest = i1 + i2; bbest1 = i1; }
        }
        c->approx = b_true;
        if ((lim1 + lim2) - bbest < fbest - (off1 + off2)) return (DiffSplit){ fbest1, fbest - fbest1, b_true, b_false };
        return (DiffSplit){ bbest1, bbest - bbest1, b_false, b_true };
    }
}

internal void diff_rec(DiffCtx *c, i64 off1, i64 lim1, i64 off2, i64 lim2, b32 need_min) {
    while (off1 < lim1 && off2 < lim2 && D_EQ(c, off1, off2)) { off1++; off2++; }
    while (off1 < lim1 && off2 < lim2 && D_EQ(c, lim1 - 1, lim2 - 1)) { lim1--; lim2--; }
    if (off1 == lim1) {
        for (i64 j = off2; j < lim2; j++) c->cb[c->ib[j]] = 1;
    } else if (off2 == lim2) {
        for (i64 i = off1; i < lim1; i++) c->ca[c->ia[i]] = 1;
    } else {
        DiffSplit s = diff_split(c, off1, lim1, off2, lim2, need_min);
        diff_rec(c, off1, s.i1, off2, s.i2, s.min_lo);
        diff_rec(c, s.i1, lim1, s.i2, lim2, s.min_hi);
    }
}

/* the set of keys present on one side (open addressing; key 0 kept aside) */
typedef struct { u64 *slot; u64 mask; b32 has_zero; } KeySet;

internal KeySet keyset_make(Arena *arena, u64 const *keys, u64 lo, u64 hi) {
    KeySet s = {0};
    u64 cap = 16;
    while (cap < 2 * (hi - lo)) cap <<= 1;
    s.slot = PushArray(arena, u64, cap);
    s.mask = cap - 1;
    for (u64 i = lo; i < hi; i++) {
        u64 k = keys[i];
        if (!k) { s.has_zero = b_true; continue; }
        u64 p = (k * 0x9e3779b97f4a7c15ull) & s.mask;
        while (s.slot[p] && s.slot[p] != k) p = (p + 1) & s.mask;
        s.slot[p] = k;
    }
    return s;
}

internal b32 keyset_has(KeySet *s, u64 k) {
    if (!k) return s->has_zero;
    u64 p = (k * 0x9e3779b97f4a7c15ull) & s->mask;
    while (s->slot[p]) {
        if (s->slot[p] == k) return b_true;
        p = (p + 1) & s->mask;
    }
    return b_false;
}

DiffResult DiffSeqKeys(Arena *arena, u64 const *ka, u64 const *kb, u64 n, u64 m,
                       DiffEqFn *eq, void *ctx, u64 max_d) {
    DiffResult res = {0};
    u64 pre = 0;
    while (pre < n && pre < m && eq(ctx, pre, pre)) pre++;
    u64 suf = 0;
    while (suf < n - pre && suf < m - pre && eq(ctx, n - 1 - suf, m - 1 - suf)) suf++;
    u64 alo = pre, ahi = n - suf, blo = pre, bhi = m - suf;
    if (alo == ahi && blo == bhi) { res.complete = b_true; return res; }

    ArenaTemp scratch = ScratchGet(&arena, 1);
    DiffCtx c = {0};
    c.eq     = eq;
    c.ctx    = ctx;
    c.mxcost = (i64)Max(max_d, 1);
    c.ca     = PushArray(scratch.arena, u8, n + 1);
    c.cb     = PushArray(scratch.arena, u8, m + 1);
    c.ia     = PushArrayNoZero(scratch.arena, u64, ahi - alo + 1);
    c.ib     = PushArrayNoZero(scratch.arena, u64, bhi - blo + 1);

    /* keep what can match; the rest is changed without being searched */
    u64 na = 0, nb = 0;
    if (ka && kb && ahi > alo && bhi > blo) {
        KeySet sa = keyset_make(scratch.arena, ka, alo, ahi);
        KeySet sb = keyset_make(scratch.arena, kb, blo, bhi);
        for (u64 i = alo; i < ahi; i++) { if (keyset_has(&sb, ka[i])) c.ia[na++] = i; else c.ca[i] = 1; }
        for (u64 j = blo; j < bhi; j++) { if (keyset_has(&sa, kb[j])) c.ib[nb++] = j; else c.cb[j] = 1; }
    } else {
        for (u64 i = alo; i < ahi; i++) c.ia[na++] = i;
        for (u64 j = blo; j < bhi; j++) c.ib[nb++] = j;
    }

    if (na && nb) {
        u64 diags = na + nb + 3;
        c.kvdf = PushArrayNoZero(scratch.arena, i64, diags) + nb + 1;
        c.kvdb = PushArrayNoZero(scratch.arena, i64, diags) + nb + 1;
    }
    diff_rec(&c, 0, (i64)na, 0, (i64)nb, b_false);

    /* changed flags -> hunks: unchanged elements of the two sides pair up in order */
    u64 hunks = 0;
    for (u64 i = alo, j = blo; i < ahi || j < bhi;) {
        if (i < ahi && j < bhi && !c.ca[i] && !c.cb[j]) { i++; j++; continue; }
        while (i < ahi && c.ca[i]) { i++; res.d++; }
        while (j < bhi && c.cb[j]) { j++; res.d++; }
        hunks++;
    }
    res.v = PushArrayNoZero(arena, DiffHunk, hunks);
    for (u64 i = alo, j = blo; i < ahi || j < bhi;) {
        if (i < ahi && j < bhi && !c.ca[i] && !c.cb[j]) { i++; j++; continue; }
        DiffHunk *h = &res.v[res.count++];
        h->a_lo = i; h->b_lo = j;
        while (i < ahi && c.ca[i]) i++;
        while (j < bhi && c.cb[j]) j++;
        h->a_hi = i; h->b_hi = j;
    }
    res.complete = !c.approx;
    ScratchRelease(scratch);
    return res;
}

DiffResult DiffSeq(Arena *arena, u64 n, u64 m, DiffEqFn *eq, void *ctx, u64 max_d) {
    return DiffSeqKeys(arena, 0, 0, n, m, eq, ctx, max_d);
}
