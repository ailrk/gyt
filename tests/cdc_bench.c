/*
 * Chunker comparison. Stateless: every dataset is generated in memory from a
 * fixed seed (same bytes on every run), nothing touches disk.
 *
 *   dist/cdc_bench [--markdown]     (CDC_MB=64 per dataset, CDC_THREADS=N)
 *
 * Reports
 *   speed   MB/s on one thread, and on all threads for chunkers that split
 *   shape   average chunk size, spread (sd as % of avg), share of max-size cuts
 *   dedup   bytes of an edited version not covered by the original's chunks
 *           (less is better; the floor is the edit plus ~1 chunk per edit site)
 *   simd    RAM (VectorCDC) per SIMD backend
 *   sizes   fastcdc-2p at different average sizes: dedup vs metadata
 */
#define _GNU_SOURCE
#include "../src/gyt/gyt.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

/* ------------------------------------------------------------------ */
/* deterministic data */

typedef struct { u64 s; } Rng;
internal u64 rnd(Rng *r) {
    u64 z = (r->s += 0x9e3779b97f4a7c15ull);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
    return z ^ (z >> 31);
}
internal void fill_random(Rng *r, u8 *p, usize n) { for (usize i = 0; i < n; i += 8) { u64 v = rnd(r); MemCopy(p + i, &v, Min((usize)8, n - i)); } }

internal void fill_text(Rng *r, u8 *p, usize n) {
    static char const *w[] = { "the", "quick", "brown", "fox", "jumps", "over", "lazy", "dog", "version", "control",
                               "binary", "file", "chunk", "data", "commit", "branch", "merge", "hash", "store", "tree" };
    for (usize i = 0; i < n;) {
        u64 v = rnd(r);
        char const *s = w[v % 20];
        while (*s && i < n) p[i++] = (u8)*s++;
        if (i < n) p[i++] = (v >> 32) % 9 == 0 ? '\n' : ' ';
    }
}

typedef enum { D_Random, D_Text, D_Records, D_Sparse, D_Archive, D_Pages, D_Bitmap, D_Pack, D_Count } Dataset;
global char const *g_dataset_name[D_Count] = { "random", "text", "records", "sparse", "archive", "pages", "bitmap", "pack" };
global char const *g_dataset_desc[D_Count] = {
    "incompressible bytes (compressed media, encrypted files)",
    "words, spaces, newlines (source, logs, csv)",
    "32-byte structs: increasing id, small ints, noisy floats (columnar data)",
    "mostly zeros with random islands (disk and VM images)",
    "concatenated files of 4-400 KiB, half text half binary (a tar/pack of assets)",
    "4 KiB pages with headers and records (a database file)",
    "4096x4096 RGBA pixels with smooth gradients and noise (an uncompressed texture)",
    "512 KiB asset blocks (a game pack file)",
};

internal String8 gen(Arena *a, Dataset d, usize n, Rng *r) {
    u8 *p = (u8*)ArenaPushAligned(a, n + 8, 8);
    switch (d) {
        case D_Random: fill_random(r, p, n); break;
        case D_Text:   fill_text(r, p, n); break;
        case D_Records:
            for (usize i = 0, id = 0; i < n; id++) {
                u8 rec[32] = {0};
                u32 v32 = (u32)id; MemCopy(rec, &v32, 4);
                u16 small = (u16)(rnd(r) % 100); MemCopy(rec + 4, &small, 2);
                f32 f = 100.0f + (f32)(rnd(r) % 1000) / 7.0f; MemCopy(rec + 8, &f, 4);
                rec[12] = (u8)(rnd(r) % 3);
                for (u32 k = 0; k < 32 && i < n; k++) p[i++] = rec[k];
            }
            break;
        case D_Sparse:
            MemZero(p, n);
            for (usize i = 0; i < n;) {
                i += (usize)(rnd(r) % KB(128));
                if (i >= n) break;
                usize len = Min((usize)(rnd(r) % KB(8)), n - i);
                fill_random(r, p + i, len);
                i += len;
            }
            break;
        case D_Archive:
            for (usize i = 0, f = 0; i < n; f++) {
                usize len = Min((usize)(KB(4) + rnd(r) % KB(400)), n - i);
                char hdr[64];
                int h = snprintf(hdr, sizeof(hdr), "FILE %06llu %08llu\n", (unsigned long long)f, (unsigned long long)len);
                usize hl = Min((usize)h, n - i);
                MemCopy(p + i, hdr, hl); i += hl;
                len = Min(len, n - i);
                if (f % 2) fill_text(r, p + i, len); else fill_random(r, p + i, len);
                i += len;
            }
            break;
        case D_Pages:
            for (usize pg = 0; pg * KB(4) < n; pg++) {
                u8 *page = p + pg * KB(4);
                usize len = Min((usize)KB(4), n - pg * KB(4));
                MemZero(page, len);
                u32 hdr[4] = { 0x0D0B0A0Eu, (u32)pg, (u32)(rnd(r) % 50), 0 };
                MemCopy(page, hdr, Min(len, sizeof(hdr)));
                for (usize k = 16; k + 24 <= len; k += 24) {       /* records, some slots empty */
                    if (rnd(r) % 4 == 0) continue;
                    u64 rec[3] = { pg * 1000 + k, rnd(r) % 100000, rnd(r) };
                    MemCopy(page + k, rec, 24);
                }
            }
            break;
        case D_Bitmap:
            for (usize i = 0; i + 4 <= n; i += 4) {
                usize px = i / 4, x = px % 4096, y = px / 4096;
                p[i] = (u8)(x / 16 + rnd(r) % 3); p[i+1] = (u8)(y / 16 + rnd(r) % 3);
                p[i+2] = (u8)((x + y) / 32); p[i+3] = 255;
            }
            break;
        case D_Pack:
            for (usize i = 0, b = 0; i < n; b++) {
                usize len = Min((usize)KB(512), n - i);
                if (b % 3 == 0) fill_text(r, p + i, len); else fill_random(r, p + i, len);
                i += len;
            }
            break;
        default: break;
    }
    return Str8(p, n);
}

/* ------------------------------------------------------------------ */
/* edits */

typedef enum { E_Insert, E_Scatter, E_Block, E_Files, E_PageUpdates, E_Rect, E_Reorder, E_Count } Edit;
global char const *g_edit_name[E_Count] = { "insert 100 B", "50 small edits", "insert 1 MiB", "change 3 files, add 1",
                                            "update 100 pages", "repaint 256x256", "reorder 10% of blocks" };

internal String8 edit(Arena *a, String8 d, Edit e, Rng *r) {
    switch (e) {
    case E_Insert: {
        u8 ins[100]; fill_random(r, ins, sizeof(ins));
        return Str8Cat3(a, Str8Prefix(d, d.size / 2), Str8(ins, sizeof(ins)), Str8Skip(d, d.size / 2));
    }
    case E_Block: {
        u8 *blk = (u8*)ArenaPushAligned(a, MB(1), 8); fill_random(r, blk, MB(1));
        return Str8Cat3(a, Str8Prefix(d, d.size / 3), Str8(blk, MB(1)), Str8Skip(d, d.size / 3));
    }
    case E_Scatter:
        for (u32 k = 0; k < 50; k++) {
            u64 pos = rnd(r) % d.size, len = 1 + rnd(r) % 64;
            u8 bytes[64]; fill_random(r, bytes, sizeof(bytes));
            switch (rnd(r) % 3) {
                case 0: d = Str8Cat3(a, Str8Prefix(d, pos), Str8(bytes, len), Str8Skip(d, pos)); break;
                case 1: d = Str8Cat2(a, Str8Prefix(d, pos), Str8Skip(d, pos + len)); break;
                default: { u8 *c = (u8*)ArenaPushAligned(a, d.size, 1); MemCopy(c, d.str, d.size); MemCopy(c + pos, bytes, Min(len, d.size - pos)); d = Str8(c, d.size); }
            }
        }
        return d;
    case E_Files: {
        /* three files grow or shrink a little, one new 100 KiB file in the middle */
        for (u32 k = 0; k < 3; k++) {
            u64 pos = rnd(r) % d.size, len = 200 + rnd(r) % 2000;
            u8 *bytes = (u8*)ArenaPush(a, len); fill_random(r, bytes, len);
            d = Str8Cat3(a, Str8Prefix(d, pos), Str8(bytes, len), Str8Skip(d, pos + (rnd(r) % 2 ? len / 2 : 0)));
        }
        u8 *f = (u8*)ArenaPush(a, KB(100)); fill_text(r, f, KB(100));
        return Str8Cat3(a, Str8Prefix(d, d.size / 2), Str8(f, KB(100)), Str8Skip(d, d.size / 2));
    }
    case E_PageUpdates: {
        u8 *c = (u8*)ArenaPushAligned(a, d.size, 8); MemCopy(c, d.str, d.size);
        for (u32 k = 0; k < 100; k++) {
            usize pg = (usize)(rnd(r) % (d.size / KB(4)));
            usize off = pg * KB(4) + 16 + (rnd(r) % 160) * 24;
            if (off + 24 <= d.size) fill_random(r, c + off, 24);
        }
        return Str8(c, d.size);
    }
    case E_Rect: {
        u8 *c = (u8*)ArenaPushAligned(a, d.size, 8); MemCopy(c, d.str, d.size);
        for (usize y = 1000; y < 1256; y++) for (usize x = 2000; x < 2256; x++) {
            usize i = (y * 4096 + x) * 4;
            if (i + 4 <= d.size) { c[i] = 200; c[i+1] = (u8)x; c[i+2] = (u8)y; }
        }
        return Str8(c, d.size);
    }
    case E_Reorder: {
        usize nb = d.size / KB(512);
        u8 *c = (u8*)ArenaPushAligned(a, d.size, 8); MemCopy(c, d.str, d.size);
        for (usize k = 0; k < nb / 20; k++) {                        /* swap pairs: 10% of blocks move */
            usize x = (usize)(rnd(r) % nb), y = (usize)(rnd(r) % nb);
            u8 *tmp = (u8*)ArenaPush(a, KB(512));
            MemCopy(tmp, c + x * KB(512), KB(512)); MemCopy(c + x * KB(512), c + y * KB(512), KB(512)); MemCopy(c + y * KB(512), tmp, KB(512));
        }
        return Str8(c, d.size);
    }
    default: return d;
    }
}

/* the edits that make sense for each dataset */
typedef struct { Dataset d; Edit e; } Scenario;
global Scenario const g_scenarios[] = {
    { D_Random, E_Insert }, { D_Random, E_Scatter }, { D_Random, E_Block },
    { D_Text, E_Insert }, { D_Text, E_Scatter }, { D_Text, E_Block },
    { D_Records, E_Scatter }, { D_Records, E_Block },
    { D_Sparse, E_Scatter }, { D_Sparse, E_Block },
    { D_Archive, E_Files },
    { D_Pages, E_PageUpdates },
    { D_Bitmap, E_Rect },
    { D_Pack, E_Reorder },
};

/* ------------------------------------------------------------------ */
/* measuring */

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

internal f64 mbps(usize n, u64 t0) { return (f64)n / MB(1) / ((f64)(OS_TimeNs() - t0) / 1e9 + 1e-9); }

internal void human(char *out, usize cap, u64 n) {
    if (n < 10240) snprintf(out, cap, "%llu B", (unsigned long long)n);
    else if (n < MB(10)) snprintf(out, cap, "%.0f KiB", (f64)n / 1024);
    else snprintf(out, cap, "%.1f MiB", (f64)n / MB(1));
}

global b32 g_md;
#define ROW_START() printf(g_md ? "|" : "  ")
#define CELL(fmt, ...) printf(g_md ? " " fmt " |" : "%12s", __VA_ARGS__)

internal Chunker mk(ChunkAlgo a, u32 avg) { return ChunkerMake(ChunkerAlgoName(a), Max(64u, avg / 4), avg, avg * 4); }

int main(int argc, char **argv) {
    g_md = argc > 1 && !strcmp(argv[1], "--markdown");
    HashInit(b_true);
    CDC_UseBackend(0);
    char const *env = getenv("CDC_MB");
    usize n = MB(env ? strtoull(env, 0, 10) : 64);
    env = getenv("CDC_THREADS");
    u32 threads = env ? (u32)strtoul(env, 0, 10) : OS_CoreCount();
    Arena *a = ArenaAlloc(GB(64));
    OS_SysInfo si = OS_GetSysInfo();

    printf(g_md ? "# CDC benchmark results\n\nGenerated by `just cdc-report` (`tests/cdc_bench.c`). %zu MiB per dataset, "
                  "%u threads, %s, sha256 %s, simd %s. Chunk sizes min/avg/max = 16/64/256 KiB unless noted.\n"
                : "cdc bench: %zu MiB per dataset, %u threads, %s, sha256 %s, simd %s; min/avg/max 16/64/256 KiB\n",
           (size_t)(n >> 20), threads, si.arch, HashImplName(), CDC_BackendName());

    /* datasets once */
    String8 base[D_Count];
    for (u32 d = 0; d < D_Count; d++) { Rng r = { 0x5eed + d }; base[d] = gen(a, (Dataset)d, n, &r); }

    if (g_md) {
        printf("\n## Datasets\n\n| dataset | what it models |\n|---|---|\n");
        for (u32 d = 0; d < D_Count; d++) printf("| %s | %s |\n", g_dataset_name[d], g_dataset_desc[d]);
    }

    /* speed and shape */
    printf(g_md ? "\n## Speed (MB/s, 1 thread / all threads) and chunk shape (avg, sd %%, max-size %%)\n\n| dataset |"
                : "\nspeed MB/s (x1 / xN) and shape (avg sd%% max%%)\n%-10s", "dataset");
    for (u32 c = 0; c < Chunk_Count; c++) printf(g_md ? " %s |" : "%28s", ChunkerAlgoName((ChunkAlgo)c));
    printf("\n");
    if (g_md) { printf("|---|"); for (u32 c = 0; c < Chunk_Count; c++) printf("---|"); printf("\n"); }
    for (u32 d = 0; d < D_Count; d++) {
        printf(g_md ? "| %s |" : "%-10s", g_dataset_name[d]);
        for (u32 c = 0; c < Chunk_Count; c++) {
            Chunker ck = mk((ChunkAlgo)c, (u32)KB(64));
            ArenaTemp t = ArenaTempBegin(a);
            u64 t0 = OS_TimeNs();
            ChunkLens l = ChunkBuffer(a, &ck, base[d], 1);
            f64 s1 = mbps(n, t0);
            f64 sn = 0;
            if (ck.splittable) {
                t0 = OS_TimeNs();
                ChunkLens lp = ChunkBuffer(a, &ck, base[d], threads);
                sn = mbps(n, t0);
                if (lp.count != l.count || !MemMatch(lp.v, l.v, l.count * 4)) { printf("\nBUG: parallel != serial\n"); return 1; }
            }
            f64 avg = (f64)n / (f64)l.count, var = 0;
            u64 at_max = 0;
            for (u64 i = 0; i < l.count; i++) { f64 dd = l.v[i] - avg; var += dd * dd; at_max += l.v[i] >= ck.max; }
            char speed[32], avgs[24], cell[96];
            if (sn > 0) snprintf(speed, sizeof(speed), "%.0f / %.0f", s1, sn); else snprintf(speed, sizeof(speed), "%.0f", s1);
            human(avgs, sizeof(avgs), (u64)avg);
            snprintf(cell, sizeof(cell), "%s; %s, %.0f%%, %.0f%%", speed, avgs, 100.0 * sqrt(var / (f64)l.count) / avg, 100.0 * (f64)at_max / (f64)l.count);
            printf(g_md ? " %s |" : "%28s", cell);
            ArenaTempEnd(t);
        }
        printf("\n");
    }

    /* dedup */
    printf(g_md ? "\n## Dedup: new bytes after an edit (less is better)\n\n| dataset | edit |" : "\nnew bytes after an edit\n%-10s %-22s", "dataset", "edit");
    for (u32 c = 0; c < Chunk_Count; c++) printf(g_md ? " %s |" : "%12s", ChunkerAlgoName((ChunkAlgo)c));
    printf("\n");
    if (g_md) { printf("|---|---|"); for (u32 c = 0; c < Chunk_Count; c++) printf("---|"); printf("\n"); }
    for (u32 s = 0; s < ArrayCount(g_scenarios); s++) {
        Scenario sc = g_scenarios[s];
        ArenaTemp t = ArenaTempBegin(a);
        Rng r = { 0xed17 + s };
        String8 v2 = edit(a, base[sc.d], sc.e, &r);
        printf(g_md ? "| %s | %s |" : "%-10s %-22s", g_dataset_name[sc.d], g_edit_name[sc.e]);
        for (u32 c = 0; c < Chunk_Count; c++) {
            Chunker ck = mk((ChunkAlgo)c, (u32)KB(64));
            char nb[24];
            human(nb, sizeof(nb), new_bytes(a, &ck, base[sc.d], v2, threads));
            printf(g_md ? " %s |" : "%12s", nb);
        }
        printf("\n");
        ArenaTempEnd(t);
    }

    /* simd */
    printf(g_md ? "\n## RAM (the algorithm VectorCDC vectorizes) per SIMD backend, random data\n\n| backend | MB/s | speedup |\n|---|---|---|\n"
                : "\nram per simd backend (random)\n");
    f64 scalar = 0;
    for (i32 b = (i32)CDC_BackendCount() - 1; b >= 0; b--) {
        if (!CDC_BackendUsable((u32)b)) continue;
        CDC_UseBackend(CDC_BackendAt((u32)b)->name);
        Chunker ck = mk(Chunk_RAM, (u32)KB(64));
        f64 best = 0;
        for (u32 rep = 0; rep < 3; rep++) {
            ArenaTemp t = ArenaTempBegin(a);
            u64 t0 = OS_TimeNs();
            ChunkBuffer(a, &ck, base[D_Random], 1);
            best = Max(best, mbps(n, t0));
            ArenaTempEnd(t);
        }
        if (!scalar) scalar = best;
        printf(g_md ? "| %s | %.0f | %.1fx |\n" : "  %-8s %8.0f MB/s  %.1fx\n", CDC_BackendAt((u32)b)->name, best, best / scalar);
    }
    CDC_UseBackend(0);

    /* chunk size sweep */
    printf(g_md ? "\n## fastcdc-2p at different average chunk sizes\n\nMetadata: chunk refs per GiB (each costs 36 bytes in a chunk-tree node, plus one object file).\n\n"
                  "| avg | chunks per GiB | random: 50 small edits | text: 50 small edits | archive: change 3 files, add 1 | pages: update 100 pages |\n|---|---|---|---|---|---|\n"
                : "\nfastcdc-2p sizes: avg, chunks/GiB, new bytes (random scatter, text scatter, archive files, pages)\n");
    u32 avgs[] = { (u32)KB(8), (u32)KB(16), (u32)KB(64), (u32)KB(256) };
    for (u32 k = 0; k < ArrayCount(avgs); k++) {
        Chunker ck = mk(Chunk_FastCDC2P, avgs[k]);
        ArenaTemp t = ArenaTempBegin(a);
        ChunkLens l = ChunkBuffer(a, &ck, base[D_Random], threads);
        u64 per_gib = (u64)((f64)l.count * (f64)GB(1) / (f64)n);
        Scenario sw[] = { { D_Random, E_Scatter }, { D_Text, E_Scatter }, { D_Archive, E_Files }, { D_Pages, E_PageUpdates } };
        char cells[4][24];
        for (u32 s = 0; s < 4; s++) {
            Rng r = { 0x51ce + s };
            String8 v2 = edit(a, base[sw[s].d], sw[s].e, &r);
            human(cells[s], sizeof(cells[s]), new_bytes(a, &ck, base[sw[s].d], v2, threads));
        }
        printf(g_md ? "| %u KiB | %llu | %s | %s | %s | %s |\n" : "  %3u KiB %8llu %12s %12s %12s %12s\n",
               avgs[k] / 1024, (unsigned long long)per_gib, cells[0], cells[1], cells[2], cells[3]);
        ArenaTempEnd(t);
    }
    return 0;
}
