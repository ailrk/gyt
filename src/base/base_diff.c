#include "base_diff.h"

enum { OP_EQ, OP_DEL, OP_INS };

internal DiffResult one_hunk(Arena *arena, u64 a_lo, u64 a_hi, u64 b_lo, u64 b_hi, b32 complete) {
    DiffResult r = {0};
    r.v = PushArrayNoZero(arena, DiffHunk, 1);
    r.v[0].a_lo = a_lo; r.v[0].a_hi = a_hi;
    r.v[0].b_lo = b_lo; r.v[0].b_hi = b_hi;
    r.count    = 1;
    r.d        = (a_hi - a_lo) + (b_hi - b_lo);
    r.complete = complete;
    return r;
}

DiffResult DiffSeq(Arena *arena, u64 n, u64 m, DiffEqFn *eq, void *ctx, u64 max_d) {
    DiffResult res = {0};
    u64 pre = 0;
    while (pre < n && pre < m && eq(ctx, pre, pre)) pre++;
    u64 suf = 0;
    while (suf < n - pre && suf < m - pre && eq(ctx, n - 1 - suf, m - 1 - suf)) suf++;

    i64 N = (i64)(n - pre - suf), M = (i64)(m - pre - suf);
    if (N == 0 && M == 0) { res.complete = b_true; return res; }
    if (N == 0 || M == 0) return one_hunk(arena, pre, pre + (u64)N, pre, pre + (u64)M, b_true);

    ArenaTemp scratch = ScratchGet(&arena, 1);
    i64 dmax = Min(N + M, (i64)max_d);
    i64 off  = dmax + 1;
    /* V[k] = furthest x on diagonal k; x <= N < 2^31 for anything we diff */
    i32  *v     = PushArray(scratch.arena, i32, (u64)(2 * dmax + 3));
    i32 **trace = PushArrayNoZero(scratch.arena, i32*, (u64)dmax + 1);
    i64 found = -1;

    for (i64 d = 0; d <= dmax && found < 0; d++) {
        /* keep V[-d-1 .. d+1] as it was before round d, for backtracking */
        i32 *snap = PushArrayNoZero(scratch.arena, i32, (u64)(2 * d + 3));
        MemCopy(snap, v + off - d - 1, sizeof(i32) * (u64)(2 * d + 3));
        trace[d] = snap;
        for (i64 k = -d; k <= d; k += 2) {
            i64 x;
            if (k == -d || (k != d && v[off + k - 1] < v[off + k + 1])) x = v[off + k + 1];      /* down: insert */
            else                                                         x = v[off + k - 1] + 1;  /* right: delete */
            i64 y = x - k;
            while (x < N && y < M && eq(ctx, pre + (u64)x, pre + (u64)y)) { x++; y++; }
            v[off + k] = (i32)x;
            if (x >= N && y >= M) { found = d; break; }
        }
    }

    if (found < 0) {
        ScratchRelease(scratch);
        return one_hunk(arena, pre, pre + (u64)N, pre, pre + (u64)M, b_false);
    }

    /* walk back from (N, M) to (0, 0), recording ops in reverse */
    u8 *ops = PushArrayNoZero(scratch.arena, u8, (u64)(N + M));
    u64 nops = 0;
    i64 x = N, y = M;
    for (i64 d = found; d >= 0; d--) {
        i32 *vs = trace[d];
#define VS(k) vs[(k) + d + 1]
        i64 k  = x - y;
        i64 pk = (k == -d || (k != d && VS(k - 1) < VS(k + 1))) ? k + 1 : k - 1;
        i64 px = VS(pk), py = px - pk;
#undef VS
        while (x > px && y > py) { ops[nops++] = OP_EQ; x--; y--; }
        if (d > 0) ops[nops++] = (x == px) ? OP_INS : OP_DEL;
        x = px; y = py;
    }

    /* forward: group consecutive non-equal ops into hunks */
    u64 hunks = 0;
    for (u64 i = nops, open = 0; i > 0; i--) {
        if (ops[i - 1] == OP_EQ) open = 0;
        else if (!open) { open = 1; hunks++; }
    }
    res.v        = PushArrayNoZero(arena, DiffHunk, hunks);
    res.d        = (u64)found;
    res.complete = b_true;
    u64 ai = pre, bi = pre;
    DiffHunk *h = 0;
    for (u64 i = nops; i > 0; i--) {
        u8 op = ops[i - 1];
        if (op == OP_EQ) {
            if (h) { h->a_hi = ai; h->b_hi = bi; h = 0; }
            ai++; bi++;
            continue;
        }
        if (!h) { h = &res.v[res.count++]; h->a_lo = ai; h->b_lo = bi; }
        if (op == OP_DEL) ai++; else bi++;
    }
    if (h) { h->a_hi = ai; h->b_hi = bi; }
    ScratchRelease(scratch);
    return res;
}
