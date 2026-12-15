/*
 * Chunker comparison. Stateless: every dataset is generated in memory from
 * a fixed seed, nothing touches disk.
 *
 *   dist/cdc_bench            (CDC_MB=64 dataset size, CDC_THREADS=N)
 *
 * Datasets (different byte statistics matter a lot to chunkers):
 *   random   incompressible bytes (media, compressed or encrypted files)
 *   text     words, spaces, newlines (source, logs, csv)
 *   records  fixed-layout structs with small ints and noisy floats (databases)
 *   sparse   mostly zeros with random islands (disk / VM images)
 *
 * Edits, each applied to a copy of the dataset:
 *   insert   100 bytes in the middle
 *   scatter  50 small inserts / deletes / overwrites spread over the file
 *   block    1 MiB inserted at 1/3
 *
 * Reported per chunker: speed, chunk size spread, and "new bytes": bytes of
 * the edited version not covered by chunks of the original. Less is better;
 * the floor is roughly the edit size plus one chunk per edit site.
 */
#define _GNU_SOURCE
#include "../src/gyt/gyt.h"

#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <string.h>

typedef struct { u64 s; } Rng;
internal u64 rnd(Rng *r) {
    u64 z = (r->s += 0x9e3779b97f4a7c15ull);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
    return z ^ (z >> 31);
}
internal void fill_random(Rng *r, u8 *p, usize n) { for (usize i = 0; i < n; i += 8) { u64 v = rnd(r); MemCopy(p + i, &v, Min((usize)8, n - i)); } }

internal String8 gen(Arena *a, char const *kind, usize n, Rng *r) {
    u8 *p = (u8*)ArenaPushAligned(a, n + 8, 8);
    if (!strcmp(kind, "random")) {
        fill_random(r, p, n);
    } else if (!strcmp(kind, "text")) {
        static char const *w[] = { "the", "quick", "brown", "fox", "jumps", "over", "lazy", "dog", "version", "control",
                                   "binary", "file", "chunk", "data", "commit", "branch", "merge", "hash", "store", "tree" };
        for (usize i = 0; i < n;) {
            u64 v = rnd(r);
            char const *s = w[v % 20];
            while (*s && i < n) p[i++] = (u8)*s++;
            if (i < n) p[i++] = (v >> 32) % 9 == 0 ? '\n' : ' ';
        }
    } else if (!strcmp(kind, "records")) {
        for (usize i = 0, id = 0; i < n; id++) {
            u8 rec[32] = {0};
            u32 v32 = (u32)id; MemCopy(rec, &v32, 4);              /* id, increasing */
            u16 small = (u16)(rnd(r) % 100); MemCopy(rec + 4, &small, 2);
            f32 f = 100.0f + (f32)(rnd(r) % 1000) / 7.0f; MemCopy(rec + 8, &f, 4);
            rec[12] = (u8)(rnd(r) % 3);                            /* flags; rest zero padding */
            for (u32 k = 0; k < 32 && i < n; k++) p[i++] = rec[k];
        }
    } else {                                                       /* sparse */
        MemZero(p, n);
        for (usize i = 0; i < n;) {
            usize gap = (usize)(rnd(r) % KB(128)), len = (usize)(rnd(r) % KB(8));
            i += gap;
            if (i >= n) break;
            len = Min(len, n - i);
            fill_random(r, p + i, len);
            i += len;
        }
    }
    return Str8(p, n);
}

internal String8 edit(Arena *a, String8 d, char const *kind, Rng *r) {
    if (!strcmp(kind, "insert")) {
        u8 ins[100]; fill_random(r, ins, sizeof(ins));
        return Str8Cat3(a, Str8Prefix(d, d.size / 2), Str8(ins, sizeof(ins)), Str8Skip(d, d.size / 2));
    }
    if (!strcmp(kind, "block")) {
        u8 *blk = (u8*)ArenaPushAligned(a, MB(1), 8); fill_random(r, blk, MB(1));
        return Str8Cat3(a, Str8Prefix(d, d.size / 3), Str8(blk, MB(1)), Str8Skip(d, d.size / 3));
    }
    /* scatter: 50 small edits */
    for (u32 e = 0; e < 50; e++) {
        u64 pos = rnd(r) % d.size, len = 1 + rnd(r) % 64;
        u8 bytes[64]; fill_random(r, bytes, sizeof(bytes));
        switch (rnd(r) % 3) {
            case 0: d = Str8Cat3(a, Str8Prefix(d, pos), Str8(bytes, len), Str8Skip(d, pos)); break;
            case 1: d = Str8Cat2(a, Str8Prefix(d, pos), Str8Skip(d, pos + len)); break;
            default: {
                u8 *c = (u8*)ArenaPushAligned(a, d.size, 1); MemCopy(c, d.str, d.size);
                MemCopy(c + pos, bytes, Min(len, d.size - pos));
                d = Str8(c, d.size);
            }
        }
    }
    return d;
}

internal u64 new_bytes(Arena *a, Chunker const *c, String8 v1, String8 v2, u32 threads) {
    ArenaTemp t = ArenaTempBegin(a);
    ChunkLens l1 = ChunkBuffer(a, c, v1, threads), l2 = ChunkBuffer(a, c, v2, threads);
    HashSet set = HashSetMake(a, l1.count / 4 + 64);
    u64 at = 0;
    for (u64 i = 0; i < l1.count; i++) { HashSetInsert(a, &set, HashBytes(Str8(v1.str + at, l1.v[i]))); at += l1.v[i]; }
    u64 fresh = 0;
    at = 0;
    for (u64 i = 0; i < l2.count; i++) {
        if (!HashSetHas(&set, HashBytes(Str8(v2.str + at, l2.v[i])))) fresh += l2.v[i];
        at += l2.v[i];
    }
    ArenaTempEnd(t);
    return fresh;
}

internal void human(char *out, usize cap, u64 n) {
    if (n < 10240) snprintf(out, cap, "%llu B", (unsigned long long)n);
    else if (n < MB(10)) snprintf(out, cap, "%.0f KiB", (f64)n / 1024);
    else snprintf(out, cap, "%.1f MiB", (f64)n / MB(1));
}

int main(void) {
    HashInit(b_true);
    CDC_UseBackend(0);
    char const *env = getenv("CDC_MB");
    usize n = MB(env ? strtoull(env, 0, 10) : 64);
    env = getenv("CDC_THREADS");
    u32 threads = env ? (u32)strtoul(env, 0, 10) : OS_CoreCount();
    Arena *a = ArenaAlloc(GB(64));

    char const *datasets[] = { "random", "text", "records", "sparse" };
    char const *edits[]    = { "insert", "scatter", "block" };
    printf("cdc bench: %zu MiB per dataset, %u threads, sha256 %s, simd %s; min/avg/max 16/64/256 KiB\n",
           (size_t)(n >> 20), threads, HashImplName(), CDC_BackendName());

    for (u32 di = 0; di < ArrayCount(datasets); di++) {
        Rng r = { 0x5eed + di };
        ArenaTemp t = ArenaTempBegin(a);
        String8 base = gen(a, datasets[di], n, &r);
        String8 v[3];
        for (u32 e = 0; e < 3; e++) v[e] = edit(a, base, edits[e], &r);

        printf("\n%s\n  %-11s %8s %8s %8s %6s %6s  %10s %10s %10s\n", datasets[di], "chunker", "MB/s x1", "MB/s xN",
               "avg", "sd%", "max%", "new:insert", "scatter", "block");
        for (u32 ai = 0; ai < Chunk_Count; ai++) {
            Chunker c = ChunkerMake(ChunkerAlgoName((ChunkAlgo)ai), (u32)KB(16), (u32)KB(64), (u32)KB(256));
            ArenaTemp t2 = ArenaTempBegin(a);
            u64 t0 = OS_TimeNs();
            ChunkLens l = ChunkBuffer(a, &c, base, 1);
            f64 s1 = (f64)(OS_TimeNs() - t0) / 1e9;
            char par[16] = "-";
            if (c.splittable) {
                t0 = OS_TimeNs();
                ChunkLens lp = ChunkBuffer(a, &c, base, threads);
                snprintf(par, sizeof(par), "%.0f", (f64)n / MB(1) / ((f64)(OS_TimeNs() - t0) / 1e9));
                if (lp.count != l.count || !MemMatch(lp.v, l.v, l.count * 4)) { printf("BUG: parallel != serial\n"); return 1; }
            }
            f64 avg = (f64)n / (f64)l.count, var = 0;
            u64 at_max = 0;
            for (u64 i = 0; i < l.count; i++) { f64 dd = l.v[i] - avg; var += dd * dd; at_max += l.v[i] >= c.max; }
            char nb[3][24];
            for (u32 e = 0; e < 3; e++) human(nb[e], sizeof(nb[e]), new_bytes(a, &c, base, v[e], threads));
            char avgs[24]; human(avgs, sizeof(avgs), (u64)avg);
            printf("  %-11s %8.0f %8s %8s %6.1f %6.1f  %10s %10s %10s\n", c.name, (f64)n / MB(1) / s1, par, avgs,
                   100.0 * sqrt(var / (f64)l.count) / avg, 100.0 * (f64)at_max / (f64)l.count, nb[0], nb[1], nb[2]);
            ArenaTempEnd(t2);
        }
        ArenaTempEnd(t);
    }
    printf("\nnew bytes: edited version not covered by the original's chunks (less = better dedup).\n"
           "edit sizes: insert 100 B, scatter ~1.6 KiB over 50 sites, block 1 MiB.\n");
    return 0;
}
