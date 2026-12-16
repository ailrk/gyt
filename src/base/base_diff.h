#ifndef BASE_DIFF_H
#define BASE_DIFF_H

#include "base_types.h"
#include "base_arena.h"

/*
 * Myers' O(ND) diff over two abstract sequences a[0..n) and b[0..m),
 * compared through a callback, so the same code diffs lines, chunk ids or
 * fine-grained byte chunks.
 *
 * Result: hunks in order; each replaces a[a_lo..a_hi) with b[b_lo..b_hi)
 * (one side may be empty). Everything between hunks is equal.
 *
 * Linear space. Each split searches at most max_d rounds; past that it
 * cuts at the furthest point reached (complete = false): still a correct
 * diff, just not always minimal.
 *
 * DiffSeqKeys also takes a key per element (equal elements must have equal
 * keys, e.g. a line hash). Elements whose key never occurs on the other
 * side are marked changed without being searched, which keeps total
 * rewrites cheap and doesn't change the result.
 */

typedef b32 DiffEqFn(void *ctx, u64 i, u64 j);

typedef struct {
    u64 a_lo, a_hi;
    u64 b_lo, b_hi;
} DiffHunk;

typedef struct {
    DiffHunk *v;
    u64       count;
    u64       d;          /* edit distance (insertions + deletions) if complete */
    b32       complete;
} DiffResult;

DiffResult DiffSeq(Arena *arena, u64 n, u64 m, DiffEqFn *eq, void *ctx, u64 max_d);
DiffResult DiffSeqKeys(Arena *arena, u64 const *ka, u64 const *kb, u64 n, u64 m,
                       DiffEqFn *eq, void *ctx, u64 max_d);

#endif /* BASE_DIFF_H */
