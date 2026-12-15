#ifndef PROP_H
#define PROP_H

/*
 * Tiny property-testing framework.
 *
 *   PROP(name) { u64 n = RngRange(rng, 0, size * 100); ... Check(x == y); }
 *
 * Each property runs N cases. Case i gets its own seed and a `size` that
 * grows from 1 to 100, so early cases are small. On failure the same seed is
 * replayed at smaller sizes and the smallest failing size is reported
 * (shrinking by size). The report contains the exact command to replay it:
 *
 *   PROP_SEED=<seed> PROP_SIZE=<size> PROP_ONLY=<name> dist/prop
 *
 * Env: PROP_N (cases per property, default 100), PROP_SEED, PROP_SIZE,
 * PROP_ONLY (substring match on name).
 */

#include "../src/base/base_types.h"
#include "../src/base/base_arena.h"
#include "../src/base/base_string.h"
#include "../src/os/os.h"

#include <setjmp.h>

typedef struct { u64 s; } Rng;

internal u64 RngNext(Rng *r) {                      /* splitmix64 */
    u64 z = (r->s += 0x9e3779b97f4a7c15ull);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
    return z ^ (z >> 31);
}
internal u64  RngRange(Rng *r, u64 lo, u64 hi) { return hi <= lo ? lo : lo + RngNext(r) % (hi - lo + 1); }
internal b32  RngChance(Rng *r, u32 percent)   { return RngNext(r) % 100 < percent; }
internal void RngFill(Rng *r, u8 *p, usize n) {
    usize i = 0;
    for (; i + 8 <= n; i += 8) { u64 v = RngNext(r); MemCopy(p + i, &v, 8); }
    if (i < n) { u64 v = RngNext(r); MemCopy(p + i, &v, n - i); }
}
internal String8 RngBytes(Rng *r, Arena *a, usize n) {
    u8 *p = (u8*)ArenaPushAligned(a, n + 1, 1);
    RngFill(r, p, n);
    return Str8(p, n);
}

typedef struct {
    Rng     *rng;
    u32      size;       /* 1..100 */
    Arena   *arena;      /* reset after every case */
    String8  tmp;        /* fresh empty directory for this case */
} PropCtx;

typedef void PropFn(PropCtx *ctx);

typedef struct {
    char const *name;
    PropFn     *fn;
    u32         cases;   /* 0 = PROP_N default; 1 = plain unit test */
} PropDef;

/* failure plumbing */
extern jmp_buf     g_prop_jmp;
extern char        g_prop_msg[1024];
void PropFailF(char const *file, int line, char const *fmt, ...) __attribute__((noreturn, format(printf, 3, 4)));

#define Check(c) \
    do { if (!(c)) PropFailF(__FILE__, __LINE__, "%s", #c); } while (0)
#define CheckF(c, ...) \
    do { if (!(c)) PropFailF(__FILE__, __LINE__, __VA_ARGS__); } while (0)

#define PROP(name) internal void prop_##name(PropCtx *ctx)
#define PROP_ENTRY(name, cases) { #name, prop_##name, cases }

i32 PropRunAll(PropDef const *props, u32 count);

#endif /* PROP_H */
