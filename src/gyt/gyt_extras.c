#include "gyt.h"

#include <stdio.h>   /* snprintf */
#include <math.h>    /* sqrt */

/* gyt-only commands: stats, chunk, sysinfo */

i32 Cmd_Stats(Arena *arena, String8 *args, u32 count) {
    Unused(args);
    if (count) OS_Die(Str8Lit("stats takes no arguments"));
    Repo *r = Repo_Open(arena);
    Head  h = Repo_Head(r);

    /* every commit reachable from any branch or HEAD */
    HashSet seen      = HashSetMake(arena, 4096);
    HashSet manifests = HashSetMake(arena, 65536);
    u64 stack_cap = 1 << 20, top = 0;
    Hash *stack = PushArrayNoZero(arena, Hash, stack_cap);
    if (h.has_commit) stack[top++] = h.commit;
    String8List names = Repo_Refs(arena, r, Str8Lit("heads"));
    for (String8Node *n = names.first; n; n = n->next) {
        if (Repo_ReadBranch(r, n->string, &stack[top])) top++;
    }

    u64 commits = 0, snapshot_bytes = 0, unique_bytes = 0;
    while (top) {
        Hash id = stack[--top];
        if (!HashSetInsert(arena, &seen, id)) continue;
        commits++;
        ArenaTemp scratch = ScratchGet(&arena, 1);
        Commit c = Repo_ReadCommit(scratch.arena, r, id);
        for (u32 i = 0; i < c.parent_count && top < stack_cap; i++) stack[top++] = c.parents[i];
        ScratchRelease(scratch);
        FileList files = Repo_FlattenTree(r, c.tree);   /* on perm arena; fine for a report */
        for (u64 i = 0; i < files.count; i++) {
            snapshot_bytes += files.v[i].size;
            if (HashSetInsert(arena, &manifests, files.v[i].manifest)) unique_bytes += files.v[i].size;
        }
    }

    /* what's actually on disk */
    u64 objects = 0, stored = 0;
    String8 objdir = Str8PathJoin(arena, r->dir, Str8Lit("objects"));
    OS_NameList fan = OS_DirList(arena, objdir);
    for (u32 i = 0; i < fan.count; i++) {
        if (Str8Match(fan.names[i], Str8Lit("pack"))) continue;   /* counted from the indexes below */
        ArenaTemp scratch = ScratchGet(&arena, 1);
        String8 sub = Str8PathJoin(scratch.arena, objdir, fan.names[i]);
        OS_NameList objs = OS_DirList(scratch.arena, sub);
        for (u32 j = 0; j < objs.count; j++) {
            OS_Stat st = OS_StatPath(Str8PathJoin(scratch.arena, sub, objs.names[j]));
            if (st.kind != OS_Kind_File) continue;
            objects++;
            stored += st.size;
        }
        ScratchRelease(scratch);
    }
    PackStats ps = Pack_Stats(r);
    objects += ps.objects;
    stored  += ps.bytes;

    OS_PrintF("commits:            %llu\n", (unsigned long long)commits);
    OS_PrintF("all snapshots:      %.*s\n", Str8Expand(Fmt_Bytes(arena, snapshot_bytes)));
    OS_PrintF("unique file bytes:  %.*s  (what storing each distinct file version whole would cost)\n",
              Str8Expand(Fmt_Bytes(arena, unique_bytes)));
    OS_PrintF("stored:             %.*s in %llu objects\n",
              Str8Expand(Fmt_Bytes(arena, stored)), (unsigned long long)objects);
    if (stored) {
        OS_PrintF("dedup ratio:        %.2fx vs unique files, %.2fx vs all snapshots\n",
                  (f64)unique_bytes / (f64)stored, (f64)snapshot_bytes / (f64)stored);
    }
    return 0;
}

/* chunk files without a repo: compare chunkers on your own data.
 *   gyt chunk [--algo NAME | --all] [--threads N] <file> [<other-version>]
 * Per chunker: speed (1 thread, and all threads if it can split), chunk
 * size spread, and with two files how much of the second is already
 * covered by chunks of the first (higher = better dedup). */

typedef struct { f64 mbps1, mbpsn; u64 count; f64 avg, sd_pct, max_pct; u64 shared; } ChunkStat;

internal ChunkStat chunk_measure(Arena *arena, Chunker const *c, String8 a, String8 b, u32 threads) {
    ChunkStat st = {0};
    ArenaTemp t = ScratchGet(&arena, 1);
    f64 mb = (f64)a.size / (1024.0 * 1024.0);
    u64 t0 = OS_TimeNs();
    ChunkLens la = ChunkBuffer(t.arena, c, a, 1);
    st.mbps1 = mb / ((f64)(OS_TimeNs() - t0) / 1e9 + 1e-9);
    if (c->splittable && threads > 1) {
        t0 = OS_TimeNs();
        ChunkLens ln = ChunkBuffer(t.arena, c, a, threads);
        st.mbpsn = mb / ((f64)(OS_TimeNs() - t0) / 1e9 + 1e-9);
        if (ln.count != la.count || (la.count && !MemMatch(ln.v, la.v, la.count * 4))) {
            OS_DieF("%s: parallel cuts differ from serial (bug)", c->name);
        }
    }
    st.count = la.count;
    if (la.count) {
        st.avg = (f64)a.size / (f64)la.count;
        f64 var = 0; u64 at_max = 0;
        for (u64 i = 0; i < la.count; i++) { f64 dlt = la.v[i] - st.avg; var += dlt * dlt; at_max += la.v[i] >= c->max; }
        st.sd_pct  = 100.0 * sqrt(var / (f64)la.count) / st.avg;
        st.max_pct = 100.0 * (f64)at_max / (f64)la.count;
    }
    if (b.str) {
        HashSet set = HashSetMake(t.arena, la.count / 4 + 64);
        u64 at = 0;
        for (u64 i = 0; i < la.count; i++) { HashSetInsert(t.arena, &set, HashBytes(Str8(a.str + at, la.v[i]))); at += la.v[i]; }
        ChunkLens lb = ChunkBuffer(t.arena, c, b, threads);
        at = 0;
        for (u64 i = 0; i < lb.count; i++) {
            if (HashSetHas(&set, HashBytes(Str8(b.str + at, lb.v[i])))) st.shared += lb.v[i];
            at += lb.v[i];
        }
    }
    ScratchRelease(t);
    return st;
}

i32 Cmd_Chunk(Arena *arena, String8 *args, u32 count) {
    String8 files[2];
    u32 nfiles = 0, threads = OS_CoreCount();
    char const *only = 0;
    b32 all = b_false;
    for (u32 i = 0; i < count; i++) {
        if (Str8Match(args[i], Str8Lit("--all"))) all = b_true;
        else if (Str8Match(args[i], Str8Lit("--algo")) && i + 1 < count) only = Str8CStr(arena, args[++i]);
        else if (Str8Match(args[i], Str8Lit("--threads")) && i + 1 < count) threads = (u32)Str8ToU64(args[++i], 10);
        else if (nfiles < 2) files[nfiles++] = args[i];
        else nfiles = 3;
    }
    if (nfiles < 1 || nfiles > 2) OS_Die(Str8Lit("usage: gyt chunk [--algo NAME | --all] [--threads N] <file> [<other-version>]"));
    OS_Map ma = OS_FileMap(files[0]), mb = {0};
    if (!ma.ok) OS_DieF("cannot read %.*s", Str8Expand(files[0]));
    if (nfiles == 2) { mb = OS_FileMap(files[1]); if (!mb.ok) OS_DieF("cannot read %.*s", Str8Expand(files[1])); }

    OS_PrintF("%.*s: %.*s", Str8Expand(files[0]), Str8Expand(Fmt_Bytes(arena, ma.data.size)));
    if (nfiles == 2) OS_PrintF(", vs %.*s: %.*s", Str8Expand(files[1]), Str8Expand(Fmt_Bytes(arena, mb.data.size)));
    OS_PrintF("\n  %-11s %9s %9s %8s %9s %6s %6s", "chunker", "MB/s x1", "MB/s xN", "chunks", "avg", "sd%", "max%");
    if (nfiles == 2) OS_PrintF("  %10s %7s", "new bytes", "shared");
    OS_Print(Str8Lit("\n"));
    for (u32 a = 0; a < Chunk_Count; a++) {
        char const *name = ChunkerAlgoName((ChunkAlgo)a);
        if (only ? !Str8Match(Str8C(only), Str8C(name)) : (!all && a != Chunk_FastCDC)) continue;
        Chunker c = ChunkerMake(name, (u32)KB(16), (u32)KB(64), (u32)KB(256));
        ChunkStat st = chunk_measure(arena, &c, ma.data, mb.data, threads);
        char par[32] = "-";
        if (st.mbpsn > 0) snprintf(par, sizeof(par), "%.0f", st.mbpsn);
        OS_PrintF("  %-11s %9.0f %9s %8llu %9.*s %6.1f %6.1f", name, st.mbps1, par, (unsigned long long)st.count,
                  Str8Expand(Fmt_Bytes(arena, (u64)st.avg)), st.sd_pct, st.max_pct);
        if (nfiles == 2) {
            u64 nw = mb.data.size - st.shared;
            OS_PrintF("  %10.*s %6.2f%%", Str8Expand(Fmt_Bytes(arena, nw)), mb.data.size ? 100.0 * (f64)st.shared / (f64)mb.data.size : 0.0);
        }
        OS_Print(Str8Lit("\n"));
    }
    OS_FileUnmap(ma);
    OS_FileUnmap(mb);
    return 0;
}

/* what gyt detected about this machine and what it chose; works outside a repo */
i32 Cmd_Sysinfo(Arena *arena, String8 *args, u32 count) {
    Unused(args);
    if (count) OS_Die(Str8Lit("sysinfo takes no arguments"));
    Repo tmp = {0};
    tmp.arena = arena;
    tmp.root  = OS_GetCwd(arena);
    Repo_SetupParams(&tmp);
    Repo *r = &tmp;

    char const *storage[] = { "unknown", "solid state", "rotational", "memory (tmpfs)" };
    OS_PrintF("cpu:      %s, %u usable threads\n", r->sys.arch, r->sys.cores);
    OS_PrintF("memory:   %.*s total, %.*s available\n", Str8Expand(Fmt_Bytes(arena, r->sys.ram_total)),
              Str8Expand(Fmt_Bytes(arena, r->sys.ram_available)));
    OS_PrintF("storage:  %s (%.*s)\n", storage[r->storage], Str8Expand(r->root));
    OS_PrintF("chosen:   %u hash threads, %u write threads, batches of %.*s\n", r->threads, r->io_threads,
              Str8Expand(Fmt_Bytes(arena, r->batch_bytes)));

    /* throughput on 64 MiB of pseudo-random bytes, one thread */
    usize n = MB(64);
    u8 *buf = (u8*)ArenaPush(arena, n);
    u64 x = 0x9e3779b97f4a7c15ull;
    for (usize i = 0; i < n; i += 8) { x ^= x << 13; x ^= x >> 7; x ^= x << 17; MemCopy(buf + i, &x, 8); }
    String8 d = Str8(buf, n);

    char const *active = HashImplName();
    OS_Print(Str8Lit("sha256:\n"));
    for (u32 i = 0; i < HashBackendCount(); i++) {
        HashBackend const *b = HashBackendAt(i);
        b32 detected = b->detect(), usable = HashBackendUsable(i);
        b32 is_active = Str8Match(Str8C(b->name), Str8C(active));
        if (!usable) {
            OS_PrintF("    %-9s %-24s %s\n", b->name, b->desc, detected ? "FAILED self-test, not used" : "not on this CPU");
            continue;
        }
        HashUse(Str8C(b->name));
        u64 t0 = OS_TimeNs();
        HashBytes(d);
        f64 secs = (f64)(OS_TimeNs() - t0) / 1e9;
        OS_PrintF("  %s %-9s %-24s %6.0f MiB/s\n", is_active ? "*" : " ", b->name, b->desc, 64.0 / secs);
    }
    HashUse(Str8C(active));

    OS_PrintF("chunkers (64 MiB random, MB/s; * = used for new commits):\n");
    for (u32 a = 0; a < Chunk_Count; a++) {
        Chunker c = ChunkerMake(ChunkerAlgoName((ChunkAlgo)a), (u32)KB(16), (u32)KB(64), (u32)KB(256));
        ChunkStat st = chunk_measure(arena, &c, d, Str8(0, 0), r->threads);
        b32 in_use = Str8Match(Str8C(c.id), r->cdc_id);
        OS_PrintF("  %s %-11s %6.0f x1", in_use ? "*" : " ", c.name, st.mbps1);
        if (st.mbpsn > 0) OS_PrintF("  %6.0f x%u", st.mbpsn, r->threads);
        OS_Print(Str8Lit("\n"));
    }
    OS_PrintF("cdc simd (ram):\n");
    for (u32 i = 0; i < CDC_BackendCount(); i++) {
        CDC_Backend const *b = CDC_BackendAt(i);
        b32 usable = CDC_BackendUsable(i);
        OS_PrintF("  %s %-8s %s\n", Str8Match(Str8C(b->name), Str8C(CDC_BackendName())) ? "*" : " ", b->name,
                  usable ? "ok" : b->detect() ? "FAILED self-test, not used" : "not on this CPU");
    }
    OS_Print(Str8Lit("\noverride with GYT_SHA=<name>, GYT_CDC_SIMD=<name>, GYT_CHUNKER=<name>, GYT_THREADS=N, GYT_IO_THREADS=N\n"));
    return 0;
}
