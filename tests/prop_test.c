#define _GNU_SOURCE
#include "prop.h"
#include "../src/gyt/gyt.h"

#define GOLDEN_FASTCDC   "9239c68401ced5a6c893be28c692d38480f0be9d0850f233114434a2772440f7"
#define GOLDEN_FASTCDC2P "9239c68401ced5a6c893be28c692d38480f0be9d0850f233114434a2772440f7"  /* = fastcdc here: they differ only when a cut falls <64 B past min */
#define GOLDEN_ULTRACDC  "259a8f8afaa42a200fa4d034fa5b00208e99628bc29e35fa34f7ef93de63dff8"
#define GOLDEN_RAM       "9c183c6dd68b534742e72be1fa5e82a9b679b458df4c4fd5dfbf7b670f4e21f6"
#define GOLDEN_AE        "41ea3dd94d6d0280b581f0c5333db9d292bd7e6443ab266c6ea658000742bada"

#include <stdlib.h>
#include <stdio.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <time.h>

/* ------------------------------------------------------------------ */
/* helpers */

internal Hash sha_ref(String8 data, b32 hw) {
    HashInit(hw);
    Hash h = HashBytes(data);
    HashInit(b_true);
    return h;
}

/* random split points: feeds `data` to a HashCtx in random-sized pieces */
internal Hash sha_split(Rng *rng, String8 data) {
    HashCtx c;
    HashBegin(&c);
    while (data.size) {
        usize take = (usize)RngRange(rng, 0, Min(data.size, (usize)200));
        HashUpdate(&c, Str8Prefix(data, take));
        data = Str8Skip(data, take);
    }
    return HashEnd(&c);
}

internal Hash rand_hash(Rng *rng) {
    Hash h;
    RngFill(rng, h.b, 32);
    return h;
}

/* names that stress the codecs: spaces, dots, utf-8, no newlines */
internal String8 rand_name(Rng *rng, Arena *a) {
    static char const *parts[] = { "a", "b", "c d", "e.bin", "f-g_h", "ü", " x", "y " };
    u32 n = (u32)RngRange(rng, 1, 3);
    String8List l = {0};
    for (u32 i = 0; i < n; i++) Str8ListPush(a, &l, Str8C(parts[RngNext(rng) % ArrayCount(parts)]));
    return Str8ListJoin(a, &l, Str8Lit(""));
}

/* ------------------------------------------------------------------ */
/* SHA-256 */

PROP(sha256_known_vectors) {
    Unused(ctx);
    struct { char const *in; char const *hex; } v[] = {
        { "",    "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855" },
        { "abc", "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad" },
        { "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq",
                 "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1" },
    };
    for (u32 hw = 0; hw < 2; hw++) {
        for (u32 i = 0; i < ArrayCount(v); i++) {
            Hash want, got = sha_ref(Str8C(v[i].in), hw);
            HashFromHex(Str8C(v[i].hex), &want);
            CheckF(HashMatch(got, want), "vector %u, hw=%u", i, hw);
        }
        /* one million 'a' */
        u8 *m = (u8*)ArenaPush(ctx->arena, 1000000);
        for (u32 i = 0; i < 1000000; i++) m[i] = 'a';
        Hash want;
        HashFromHex(Str8Lit("cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"), &want);
        CheckF(HashMatch(sha_ref(Str8(m, 1000000), hw), want), "million a, hw=%u", hw);
    }
}

/* a backend the CPU claims to support must agree with portable; otherwise
 * it would be silently skipped and hw == portable would pass trivially */
PROP(sha256_detected_backends_pass_selftest) {
    Unused(ctx);
    for (u32 i = 0; i < HashBackendCount(); i++) {
        HashBackend const *b = HashBackendAt(i);
        if (b->detect()) CheckF(HashBackendUsable(i), "backend %s detected but fails self-test", b->name);
    }
    /* and each usable one hashes random data like portable */
    for (u32 i = 0; i < HashBackendCount(); i++) {
        if (!HashBackendUsable(i)) continue;
        String8 d = RngBytes(ctx->rng, ctx->arena, (usize)RngRange(ctx->rng, 0, 100000));
        Check(HashUse(Str8C(HashBackendAt(i)->name)));
        Hash h = HashBytes(d);
        Check(HashUse(Str8Lit("portable")));
        CheckF(HashMatch(h, HashBytes(d)), "backend %s disagrees", HashBackendAt(i)->name);
    }
    HashInit(b_true);
}

PROP(sha256_streaming_eq_oneshot) {
    String8 d = RngBytes(ctx->rng, ctx->arena, (usize)RngRange(ctx->rng, 0, ctx->size * 50));
    Check(HashMatch(sha_split(ctx->rng, d), HashBytes(d)));
}

PROP(sha256_hw_eq_portable) {
    String8 d = RngBytes(ctx->rng, ctx->arena, (usize)RngRange(ctx->rng, 0, ctx->size * 300));
    Check(HashMatch(sha_ref(d, b_true), sha_ref(d, b_false)));
}

PROP(hash_hex_roundtrip) {
    Hash h = rand_hash(ctx->rng), back;
    String8 hex = HashToHex(ctx->arena, h);
    Check(hex.size == HASH_HEX_LEN && Str8IsHex(hex));
    Check(HashFromHex(hex, &back) && HashMatch(h, back));
    Check(!HashFromHex(Str8Prefix(hex, 63), &back));
}

/* ------------------------------------------------------------------ */
/* content hash: streaming in any split == block-parallel definition */

PROP(content_stream_eq_blocks) {
    usize n = (usize)RngRange(ctx->rng, 0, ctx->size * 40000);   /* up to ~4 MiB */
    if (RngChance(ctx->rng, 20)) n = (n / CONTENT_BLOCK) * CONTENT_BLOCK;  /* exact multiples */
    String8 d = RngBytes(ctx->rng, ctx->arena, n);

    ContentCtx c;
    ContentBegin(&c, n);
    for (String8 rest = d; rest.size;) {
        usize take = (usize)RngRange(ctx->rng, 1, Min(rest.size, (usize)(CONTENT_BLOCK + 7)));
        ContentUpdate(&c, Str8Prefix(rest, take));
        rest = Str8Skip(rest, take);
    }
    Hash streamed = ContentEnd(&c);

    u64 nb = (n + CONTENT_BLOCK - 1) / CONTENT_BLOCK;
    Hash *blocks = PushArray(ctx->arena, Hash, nb + 1);
    for (u64 i = 0; i < nb; i++) {
        blocks[i] = HashBytes(Str8Substr(d, i * CONTENT_BLOCK, Min(n, (i + 1) * CONTENT_BLOCK)));
    }
    Check(HashMatch(streamed, ContentFromBlocks(n, blocks, nb)));
    /* size is part of the hash */
    if (n) Check(!HashMatch(streamed, ContentFromBlocks(n - 1, blocks, nb)));
}

/* ------------------------------------------------------------------ */
/* CDC */

internal CDC_Params rand_params(Rng *rng) {
    u32 avg = 1u << RngRange(rng, 8, 16);
    u32 min = avg / (u32)RngRange(rng, 2, 8);
    u32 max = avg * (u32)RngRange(rng, 2, 8);
    return CDC_MakeParams(min, avg, max);
}

PROP(cdc_partition_and_bounds) {
    CDC_Params p = rand_params(ctx->rng);
    String8 d = RngBytes(ctx->rng, ctx->arena, (usize)RngRange(ctx->rng, 0, ctx->size * 20000));
    usize at = 0, total = 0;
    while (at < d.size) {
        usize n  = CDC_Cut(&p, d.str + at, d.size - at);
        b32 last = at + n == d.size;
        CheckF(n > 0 && n <= p.max, "chunk %zu outside (0, %u]", (size_t)n, p.max);
        CheckF(last || n >= p.min, "non-final chunk %zu < min %u", (size_t)n, p.min);
        /* deterministic: same input, same cut */
        Check(CDC_Cut(&p, d.str + at, d.size - at) == n);
        at += n; total += n;
    }
    Check(total == d.size);
}

/* cutting depends only on content: chunking a suffix that starts at a cut
 * point reproduces the same remaining cuts */
PROP(cdc_cut_points_are_local) {
    CDC_Params p = CDC_MakeParams(1024, 4096, 16384);
    String8 d = RngBytes(ctx->rng, ctx->arena, (usize)RngRange(ctx->rng, 1, ctx->size * 5000));
    usize cuts[4096], nc = 0;
    for (usize at = 0; at < d.size && nc < ArrayCount(cuts);) { at += CDC_Cut(&p, d.str + at, d.size - at); cuts[nc++] = at; }
    if (nc < 2) return;
    usize start = cuts[RngRange(ctx->rng, 0, nc - 2)];
    usize k = 0;
    while (cuts[k] != start) k++;
    for (usize at = start; at < d.size; ) {
        at += CDC_Cut(&p, d.str + at, d.size - at);
        CheckF(at == cuts[++k], "resumed cut %zu != %zu", (size_t)at, (size_t)cuts[k]);
    }
}

/* an edit only disturbs chunks near it: most chunks survive an insertion */
PROP(cdc_insert_preserves_most_chunks) {
    CDC_Params p = CDC_MakeParams(1024, 4096, 16384);
    usize n = (usize)RngRange(ctx->rng, 200000, 200000 + ctx->size * 10000);
    String8 a = RngBytes(ctx->rng, ctx->arena, n);
    usize pos = (usize)RngRange(ctx->rng, 0, n);
    String8 ins = RngBytes(ctx->rng, ctx->arena, (usize)RngRange(ctx->rng, 1, 64));
    String8 b = Str8Cat3(ctx->arena, Str8Prefix(a, pos), ins, Str8Skip(a, pos));

    HashSet set = HashSetMake(ctx->arena, 4096);
    for (usize at = 0; at < a.size;) {
        usize c = CDC_Cut(&p, a.str + at, a.size - at);
        HashSetInsert(ctx->arena, &set, HashBytes(Str8(a.str + at, c)));
        at += c;
    }
    usize shared = 0;
    for (usize at = 0; at < b.size;) {
        usize c = CDC_Cut(&p, b.str + at, b.size - at);
        if (HashSetHas(&set, HashBytes(Str8(b.str + at, c)))) shared += c;
        at += c;
    }
    /* Cuts usually re-align within a chunk or two after an edit, but now and
     * then take longer, so a tight bound would flake on correct code. 8
     * max-size chunks is far beyond chance; a chunker that never re-aligns
     * (the bug this guards against) loses everything after the edit. */
    usize lost = b.size - shared;
    CheckF(lost <= 8 * p.max + ins.size, "insert of %zu bytes changed %zu bytes", (size_t)ins.size, (size_t)lost);
}

/* chunk boundaries are part of the on-disk format: if they move, new
 * commits stop deduplicating against old ones. Pin them for fixed input. */
PROP(cdc_golden_boundaries) {
    Unused(ctx);
    Rng fixed = { 42 };
    Arena *a = ctx->arena;
    String8 d = RngBytes(&fixed, a, MB(4));
    CDC_Params p = CDC_MakeParams((u32)KB(16), (u32)KB(64), (u32)KB(256));
    HashCtx h;
    HashBegin(&h);
    u64 n = 0;
    for (usize at = 0; at < d.size; n++) {
        u64 cut = CDC_Cut(&p, d.str + at, d.size - at);
        HashUpdate(&h, Str8((u8*)&cut, 8));
        at += cut;
    }
    String8 got = HashToHex(a, HashEnd(&h));
    CheckF(Str8Match(got, Str8Lit("9239c68401ced5a6c893be28c692d38480f0be9d0850f233114434a2772440f7")), "boundaries changed: %llu chunks, %.*s",
           (unsigned long long)n, Str8Expand(got));
}

/* ------------------------------------------------------------------ */
/* all chunkers */

/* small parameters so small inputs produce many chunks */
internal Chunker rand_chunker(Rng *rng, ChunkAlgo a) {
    u32 avg = 1u << RngRange(rng, 8, 12);
    return ChunkerMake(ChunkerAlgoName(a), Max(64u, avg / 4), avg, avg * 4);
}

PROP(chunkers_partition_bounds_local) {
    for (u32 a = 0; a < Chunk_Count; a++) {
        Chunker c = rand_chunker(ctx->rng, (ChunkAlgo)a);
        String8 d = RngBytes(ctx->rng, ctx->arena, (usize)RngRange(ctx->rng, 0, ctx->size * 2000));
        if (RngChance(ctx->rng, 25)) MemZero(d.str, d.size / 2);       /* low-entropy half */
        u64 lo_bound = c.algo == Chunk_RAM ? c.window : c.min;
        u64 *cuts = PushArrayNoZero(ctx->arena, u64, d.size + 1), nc = 0;
        for (usize at = 0; at < d.size;) {
            usize n = ChunkerCut(&c, d.str + at, d.size - at);
            b32 last = at + n == d.size;
            CheckF(n > 0 && n <= c.max, "%s: chunk %zu > max %u", c.name, (size_t)n, c.max);
            CheckF(last || n >= lo_bound, "%s: chunk %zu < %llu", c.name, (size_t)n, (unsigned long long)lo_bound);
            CheckF(ChunkerCut(&c, d.str + at, d.size - at) == n, "%s: not deterministic", c.name);
            at += n;
            cuts[nc++] = at;
        }
        /* resuming at any cut reproduces the remaining cuts */
        if (nc > 1) {
            u64 k = RngRange(ctx->rng, 0, nc - 2);
            for (u64 at = cuts[k], j = k + 1; at < d.size; j++) {
                at += ChunkerCut(&c, d.str + at, d.size - at);
                CheckF(at == cuts[j], "%s: resumed cut differs", c.name);
            }
        }
    }
}

/* two-phase == serial: candidates over random segments, merged, selected */
PROP(fastcdc2p_two_phase_equals_serial) {
    Chunker c = rand_chunker(ctx->rng, Chunk_FastCDC2P);
    String8 d = RngBytes(ctx->rng, ctx->arena, (usize)RngRange(ctx->rng, 0, ctx->size * 3000));
    if (RngChance(ctx->rng, 20)) for (usize i = 0; i < d.size; i++) d.str[i] = (u8)(i % 7);  /* periodic */

    u64 cap = ChunkerCandidateCap(&c, d.size) + d.size;   /* periodic data can have many */
    ChunkCand *all = PushArrayNoZero(ctx->arena, ChunkCand, cap);
    u64 n = 0;
    for (u64 lo = 0; lo < d.size;) {
        u64 hi = Min(d.size, lo + RngRange(ctx->rng, 1, 5000));
        u64 got = ChunkerCandidates(&c, d.str, d.size, lo, hi, all + n, cap - n);
        Check(got != ~0ull);
        n += got;
        lo = hi;
    }
    u32 *lens = PushArrayNoZero(ctx->arena, u32, d.size + 1);
    u64 count = ChunkerSelect(&c, d.size, all, n, lens, d.size + 1);
    u64 at = 0;
    for (u64 k = 0; k < count; k++) {
        usize want = ChunkerCut(&c, d.str + at, d.size - at);
        CheckF(lens[k] == want, "chunk %llu: two-phase %u, serial %zu", (unsigned long long)k, lens[k], (size_t)want);
        at += lens[k];
    }
    Check(at == d.size);
}

/* the real multi-threaded path, on input big enough to take it */
PROP(fastcdc2p_threads_equal_serial) {
    Chunker c = ChunkerMake("fastcdc-2p", (u32)KB(16), (u32)KB(64), (u32)KB(256));
    String8 d = RngBytes(ctx->rng, ctx->arena, MB(17) + RngRange(ctx->rng, 0, MB(4)));
    ChunkLens a = ChunkBuffer(ctx->arena, &c, d, 1);
    ChunkLens b = ChunkBuffer(ctx->arena, &c, d, (u32)RngRange(ctx->rng, 2, 16));
    Check(a.count == b.count && MemMatch(a.v, b.v, a.count * 4));
}

PROP(cdc_simd_backends_match_scalar) {
    u8 *p = (u8*)ArenaPush(ctx->arena, 5000);
    usize n = (usize)RngRange(ctx->rng, 0, 5000);
    u8 top = (u8)RngRange(ctx->rng, 1, 255);
    for (usize i = 0; i < n; i++) p[i] = (u8)(RngNext(ctx->rng) % (top + 1u));
    u8 v = (u8)RngRange(ctx->rng, 0, 255);
    CDC_Backend const *scalar = CDC_BackendAt(CDC_BackendCount() - 1);
    for (u32 i = 0; i < CDC_BackendCount(); i++) {
        if (!CDC_BackendUsable(i)) continue;
        CDC_Backend const *b = CDC_BackendAt(i);
        CheckF(b->max_u8(p, n) == scalar->max_u8(p, n), "%s max", b->name);
        CheckF(b->find_ge(p, n, v) == scalar->find_ge(p, n, v), "%s find_ge", b->name);
    }
}

/* boundaries of every chunker are format: pin them */
PROP(chunkers_golden_boundaries) {
    static char const *golden[Chunk_Count] = { GOLDEN_FASTCDC, GOLDEN_FASTCDC2P, GOLDEN_ULTRACDC, GOLDEN_RAM, GOLDEN_AE };
    Rng fixed = { 42 };
    String8 d = RngBytes(&fixed, ctx->arena, MB(4));
    String8List bad = {0};
    for (u32 a = 0; a < Chunk_Count; a++) {
        Chunker c = ChunkerMake(ChunkerAlgoName((ChunkAlgo)a), (u32)KB(16), (u32)KB(64), (u32)KB(256));
        HashCtx h;
        HashBegin(&h);
        for (usize at = 0; at < d.size;) {
            u64 cut = ChunkerCut(&c, d.str + at, d.size - at);
            HashUpdate(&h, Str8((u8*)&cut, 8));
            at += cut;
        }
        String8 got = HashToHex(ctx->arena, HashEnd(&h));
        if (!Str8Match(got, Str8C(golden[a]))) Str8ListPushF(ctx->arena, &bad, "%s=%.*s ", c.name, Str8Expand(got));
    }
    CheckF(bad.node_count == 0, "boundaries changed: %.*s", Str8Expand(Str8ListJoin(ctx->arena, &bad, Str8Lit(""))));
}

/* ------------------------------------------------------------------ */
/* object codecs: decode(encode(x)) == x */

PROP(manifest_roundtrip) {
    Manifest m = {0};
    m.chunker     = RngChance(ctx->rng, 50) ? Str8Lit("whole") : Str8Lit("fastcdc-gear1:1/2/3");
    m.content     = rand_hash(ctx->rng);
    m.size        = RngNext(ctx->rng);
    m.chunk_count = RngRange(ctx->rng, 0, ctx->size * 3);
    m.chunks      = PushArray(ctx->arena, ChunkRef, m.chunk_count + 1);
    for (u64 i = 0; i < m.chunk_count; i++) { m.chunks[i].id = rand_hash(ctx->rng); m.chunks[i].len = (u32)RngNext(ctx->rng); }
    String8 enc = Manifest_Encode(ctx->arena, &m);
    Manifest d  = Manifest_Decode(ctx->arena, enc);
    Check(Str8Match(d.chunker, m.chunker) && HashMatch(d.content, m.content) && d.size == m.size);
    Check(d.chunk_count == m.chunk_count);
    for (u64 i = 0; i < m.chunk_count; i++) Check(HashMatch(d.chunks[i].id, m.chunks[i].id) && d.chunks[i].len == m.chunks[i].len);
    Check(Str8Match(Manifest_Encode(ctx->arena, &d), enc));
}

PROP(tree_roundtrip) {
    Tree t = {0};
    t.count   = RngRange(ctx->rng, 0, ctx->size);
    t.entries = PushArray(ctx->arena, TreeEntry, t.count + 1);
    EntryKind kinds[] = { Entry_File, Entry_Exec, Entry_Dir };
    for (u64 i = 0; i < t.count; i++) {
        TreeEntry *e = &t.entries[i];
        e->kind = kinds[RngNext(ctx->rng) % 3];
        e->id   = rand_hash(ctx->rng);
        if (e->kind != Entry_Dir) { e->content = rand_hash(ctx->rng); e->size = RngNext(ctx->rng); }
        e->name = rand_name(ctx->rng, ctx->arena);
    }
    String8 enc = Tree_Encode(ctx->arena, &t);
    Tree d = Tree_DecodeRaw(ctx->arena, enc);         /* the encoding; names are checked below */
    Check(d.count == t.count);
    for (u64 i = 0; i < t.count; i++) {
        TreeEntry *a = &t.entries[i], *b = &d.entries[i];
        CheckF(a->kind == b->kind && HashMatch(a->id, b->id) && HashMatch(a->content, b->content) &&
               a->size == b->size && Str8Match(a->name, b->name),
               "entry %llu ('%.*s') differs", (unsigned long long)i, Str8Expand(a->name));
    }
}

/* a tree is refused exactly when a name is unsafe or repeated */
PROP(tree_names_checked) {
    static char const *names[] = { "a", "b", "a.b", "a-b", "", ".", "..", "x/y", ".git", ".GYT", ".git. ", "git~1",
                                   ".gitx", "..a", "...", "git", ".gy" };
    static b32 const safe[]    = { 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 1 };
    Tree t = {0};
    t.count   = RngRange(ctx->rng, 1, 6);
    t.entries = PushArray(ctx->arena, TreeEntry, t.count);
    b32 ok = b_true;
    for (u64 i = 0; i < t.count; i++) {
        u32 k = (u32)(RngNext(ctx->rng) % ArrayCount(names));
        t.entries[i].kind = RngChance(ctx->rng, 50) ? Entry_Dir : Entry_File;
        t.entries[i].name = Str8C(names[k]);
        ok &= safe[k];
        for (u64 j = 0; j < i; j++) ok &= !Str8Match(t.entries[j].name, t.entries[i].name);
    }
    String8 bad = {0};
    CheckF(!Tree_Problem(&t, &bad) == ok, "names judged %s", ok ? "bad" : "fine");
}

internal Ident rand_ident(Rng *rng, Arena *a) {
    Ident id = {0};
    id.name  = Str8Trim(rand_name(rng, a));           /* git trims names too */
    if (!id.name.size) id.name = Str8Lit("n");
    id.email = Str8F(a, "u%llu@example.com", (unsigned long long)RngRange(rng, 0, 999));
    id.time  = (i64)RngRange(rng, 0, 4000000000ull);
    id.tz    = (i32)RngRange(rng, 0, 26 * 60) - 12 * 60;
    return id;
}

PROP(commit_roundtrip) {
    Commit c = {0};
    c.tree         = rand_hash(ctx->rng);
    c.parent_count = (u32)RngRange(ctx->rng, 0, 3);
    c.parents      = PushArray(ctx->arena, Hash, 4);
    for (u32 i = 0; i < c.parent_count; i++) c.parents[i] = rand_hash(ctx->rng);
    c.author    = rand_ident(ctx->rng, ctx->arena);
    c.committer = rand_ident(ctx->rng, ctx->arena);
    /* messages may contain newlines and blank lines */
    String8List l = {0};
    for (u32 i = 0, n = (u32)RngRange(ctx->rng, 1, 5); i < n; i++) Str8ListPush(ctx->arena, &l, rand_name(ctx->rng, ctx->arena));
    c.message = Str8ListJoin(ctx->arena, &l, RngChance(ctx->rng, 50) ? Str8Lit("\n") : Str8Lit("\n\n"));

    Commit d = Commit_Decode(ctx->arena, Commit_Encode(ctx->arena, &c));
    Check(HashMatch(d.tree, c.tree) && d.parent_count == c.parent_count);
    for (u32 i = 0; i < c.parent_count; i++) Check(HashMatch(d.parents[i], c.parents[i]));
    Ident *x[2] = { &c.author, &c.committer }, *y[2] = { &d.author, &d.committer };
    for (u32 k = 0; k < 2; k++) {
        CheckF(Str8Match(x[k]->name, y[k]->name) && Str8Match(x[k]->email, y[k]->email) && x[k]->time == y[k]->time && x[k]->tz == y[k]->tz,
               "ident %u: '%.*s' tz %d vs '%.*s' tz %d", k, Str8Expand(x[k]->name), x[k]->tz, Str8Expand(y[k]->name), y[k]->tz);
    }
    Check(Str8Match(d.message, c.message));
}

/* ------------------------------------------------------------------ */
/* base data structures */

PROP(str8_eat_join_roundtrip) {
    String8List parts = {0};
    for (u32 i = 0, n = (u32)RngRange(ctx->rng, 1, ctx->size); i < n; i++) {
        String8 s = rand_name(ctx->rng, ctx->arena);
        Str8ListPush(ctx->arena, &parts, RngChance(ctx->rng, 10) ? Str8Lit("") : s);
    }
    String8 joined = Str8ListJoin(ctx->arena, &parts, Str8Lit("/"));
    String8 rest = joined;
    for (String8Node *n = parts.first; n; n = n->next) Check(Str8Match(Str8Eat(&rest, '/'), n->string));
    Check(rest.size == 0);
}

PROP(str8_cmp_is_total_order) {
    String8 a = rand_name(ctx->rng, ctx->arena), b = rand_name(ctx->rng, ctx->arena), c = rand_name(ctx->rng, ctx->arena);
    if (RngChance(ctx->rng, 20)) b = a;
    i32 ab = Str8Cmp(a, b), ba = Str8Cmp(b, a), bc = Str8Cmp(b, c), ac = Str8Cmp(a, c);
    Check((ab < 0) == (ba > 0) && (ab == 0) == Str8Match(a, b));
    if (ab <= 0 && bc <= 0) Check(ac <= 0);
    /* prefix sorts first, which tree building relies on */
    Check(Str8Cmp(a, Str8Cat2(ctx->arena, a, Str8Lit("/x"))) < 0);
}

PROP(hashset_matches_model) {
    u64 n = RngRange(ctx->rng, 1, ctx->size * 20);
    HashSet set = HashSetMake(ctx->arena, (u64)RngRange(ctx->rng, 1, 64));
    Hash *model = PushArray(ctx->arena, Hash, n);
    u64 model_count = 0;
    for (u64 i = 0; i < n; i++) {
        Hash h = (model_count && RngChance(ctx->rng, 30)) ? model[RngNext(ctx->rng) % model_count] : rand_hash(ctx->rng);
        b32 in_model = b_false;
        for (u64 k = 0; k < model_count; k++) if (HashMatch(model[k], h)) in_model = b_true;
        Check(HashSetHas(&set, h) == in_model);
        Check(HashSetInsert(ctx->arena, &set, h) == !in_model);
        if (!in_model) model[model_count++] = h;
        Check(set.count == model_count);
    }
}

PROP(arena_temp_restores_and_aligns) {
    Arena *a = ctx->arena;
    usize before = ArenaPos(a);
    ArenaTemp t = ArenaTempBegin(a);
    for (u32 i = 0, n = (u32)RngRange(ctx->rng, 1, ctx->size * 10); i < n; i++) {
        usize align = (usize)1 << RngRange(ctx->rng, 0, 6);
        u8 *p = (u8*)ArenaPushAligned(a, (usize)RngRange(ctx->rng, 0, 5000), align);
        Check(((usize)p & (align - 1)) == 0);
    }
    ArenaTempEnd(t);
    Check(ArenaPos(a) == before);
    /* scratch never aliases the arena passed as conflict */
    ArenaTemp s1 = ScratchGet(0, 0);
    ArenaTemp s2 = ScratchGet(&s1.arena, 1);
    Check(s1.arena != s2.arena);
    ScratchRelease(s2);
    ScratchRelease(s1);
}

/* ------------------------------------------------------------------ */
/* chunk-tree manifests (needs a store: uses a repo in ctx->tmp) */

internal Repo *tmp_repo(PropCtx *ctx) {
    Repo_Init(ctx->arena, ctx->tmp, Str8Lit("master"), b_false);
    Repo *r = PushStruct(ctx->arena, Repo);
    r->arena = ctx->arena;
    r->root  = ctx->tmp;
    r->dir   = Str8PathJoin(ctx->arena, ctx->tmp, Str8Lit(".gyt"));
    Repo_SetupParams(r);
    return r;
}

internal Manifest rand_manifest(Rng *rng, Arena *a, u64 n) {
    Manifest m = {0};
    m.chunker     = Str8Lit("test");
    m.content     = rand_hash(rng);
    m.chunk_count = n;
    m.chunks      = PushArrayNoZero(a, ChunkRef, n + 1);
    for (u64 i = 0; i < n; i++) { m.chunks[i].id = rand_hash(rng); m.chunks[i].len = (u32)RngRange(rng, 1, 1 << 20); m.size += m.chunks[i].len; }
    return m;
}

PROP(manifest_tree_roundtrip) {
    Repo *r = tmp_repo(ctx);
    u64 n = RngRange(ctx->rng, 0, RngChance(ctx->rng, 30) ? 70 : ctx->size * 300);
    Manifest m = rand_manifest(ctx->rng, ctx->arena, n);
    Hash id = Repo_PutManifest(r, &m);
    Manifest d = Repo_ReadManifest(ctx->arena, r, id);
    Check(d.chunk_count == n && d.size == m.size && HashMatch(d.content, m.content));
    for (u64 i = 0; i < n; i++) CheckF(HashMatch(d.chunks[i].id, m.chunks[i].id) && d.chunks[i].len == m.chunks[i].len, "chunk %llu", (unsigned long long)i);
    Check(n > 64 ? d.depth > 0 && d.top_count <= 64 : d.depth == 0);
}

/* one changed / inserted / deleted chunk rewrites ~one node per level */
PROP(manifest_tree_edit_is_local) {
    Repo *r = tmp_repo(ctx);
    u64 n = RngRange(ctx->rng, 1000, 1000 + ctx->size * 300);
    Manifest m = rand_manifest(ctx->rng, ctx->arena, n);
    Repo_PutManifest(r, &m);
    Manifest m2 = m;
    m2.chunks = PushArrayNoZero(ctx->arena, ChunkRef, n + 1);
    MemCopy(m2.chunks, m.chunks, sizeof(ChunkRef) * n);
    u64 pos = RngRange(ctx->rng, 0, n - 1);
    switch (RngNext(ctx->rng) % 3) {
        case 0: m2.chunks[pos].id = rand_hash(ctx->rng); break;
        case 1: MemMove(&m2.chunks[pos + 1], &m2.chunks[pos], sizeof(ChunkRef) * (n - pos));
                m2.chunks[pos].id = rand_hash(ctx->rng); m2.chunk_count++; break;
        default: MemMove(&m2.chunks[pos], &m2.chunks[pos + 1], sizeof(ChunkRef) * (n - pos - 1)); m2.chunk_count--; break;
    }
    u64 before = r->stats.objects_new;
    Hash id = Repo_PutManifest(r, &m2);
    u64 written = r->stats.objects_new - before;
    Manifest d = Repo_ReadManifest(ctx->arena, r, id);
    /* manifest + up to 2 nodes per level (an edit at a boundary touches two) */
    CheckF(written <= 1 + 2 * d.depth + 1, "%llu objects for one edit, depth %u", (unsigned long long)written, d.depth);
    Check(d.chunk_count == m2.chunk_count);
}

/* ------------------------------------------------------------------ */
/* generic diff */

typedef struct { u8 *a, *b; } ByteSeqCtx;
internal b32 byte_eq(void *p, u64 i, u64 j) { ByteSeqCtx *c = (ByteSeqCtx*)p; return c->a[i] == c->b[j]; }

/* small alphabet so sequences share a lot */
/* a small alphabet makes long matches; a larger one leaves letters that
 * only one side has (what DiffSeqKeys drops) */
internal u8 *rand_seq(Rng *rng, Arena *a, u64 n, u64 letters) {
    u8 *v = PushArrayNoZero(a, u8, n + 1);
    for (u64 i = 0; i < n; i++) v[i] = (u8)('a' + RngNext(rng) % letters);
    return v;
}

/* hunks are ordered, disjoint, and everything between them is equal */
internal void check_script(u8 *a, u64 n, u8 *b, u64 m, DiffResult d) {
    u64 ai = 0, bi = 0;
    for (u64 k = 0; k < d.count; k++) {
        DiffHunk *h = &d.v[k];
        Check(h->a_lo >= ai && h->b_lo >= bi && h->a_lo <= h->a_hi && h->b_lo <= h->b_hi);
        Check(h->a_lo - ai == h->b_lo - bi);
        for (; ai < h->a_lo; ai++, bi++) Check(a[ai] == b[bi]);
        Check(h->a_hi > h->a_lo || h->b_hi > h->b_lo);
        ai = h->a_hi; bi = h->b_hi;
    }
    Check(n - ai == m - bi);
    for (; ai < n; ai++, bi++) Check(a[ai] == b[bi]);
}

internal u64 *byte_keys(Arena *arena, u8 *s, u64 n) {
    u64 *k = PushArrayNoZero(arena, u64, n + 1);
    for (u64 i = 0; i < n; i++) k[i] = s[i];
    return k;
}

PROP(diff_script_is_valid) {
    u64 n = RngRange(ctx->rng, 0, ctx->size * 3), m = RngRange(ctx->rng, 0, ctx->size * 3);
    u64 letters = RngRange(ctx->rng, 2, 12);
    u8 *a = rand_seq(ctx->rng, ctx->arena, n, letters), *b = rand_seq(ctx->rng, ctx->arena, m, letters);
    if (RngChance(ctx->rng, 30)) { b = a; m = n; }
    ByteSeqCtx c = { a, b };
    u64 max_d = RngChance(ctx->rng, 20) ? RngRange(ctx->rng, 0, 5) : 100000;   /* also the give-up path */
    DiffResult d = DiffSeq(ctx->arena, n, m, byte_eq, &c, max_d);
    check_script(a, n, b, m, d);
    if (b == a) Check(d.count == 0);
    /* keyed: elements unique to one side are dropped before the search */
    u64 *ka = byte_keys(ctx->arena, a, n), *kb = byte_keys(ctx->arena, b, m);
    DiffResult dk = DiffSeqKeys(ctx->arena, ka, kb, n, m, byte_eq, &c, max_d);
    check_script(a, n, b, m, dk);
}

/* Myers is minimal: d == n + m - 2 * LCS (LCS by plain dynamic programming) */
PROP(diff_is_minimal) {
    u64 n = RngRange(ctx->rng, 0, ctx->size), m = RngRange(ctx->rng, 0, ctx->size);
    u64 letters = RngRange(ctx->rng, 2, 12);
    u8 *a = rand_seq(ctx->rng, ctx->arena, n, letters), *b = rand_seq(ctx->rng, ctx->arena, m, letters);
    ByteSeqCtx c = { a, b };
    DiffResult d = DiffSeq(ctx->arena, n, m, byte_eq, &c, 100000);
    Check(d.complete);
    u32 *dp = PushArray(ctx->arena, u32, (n + 1) * (m + 1));
    for (u64 i = 1; i <= n; i++) for (u64 j = 1; j <= m; j++) {
        dp[i * (m + 1) + j] = a[i-1] == b[j-1] ? dp[(i-1) * (m + 1) + j - 1] + 1
                            : Max(dp[(i-1) * (m + 1) + j], dp[i * (m + 1) + j - 1]);
    }
    u64 lcs = dp[n * (m + 1) + m];
    u64 cost = 0;
    for (u64 k = 0; k < d.count; k++) cost += (d.v[k].a_hi - d.v[k].a_lo) + (d.v[k].b_hi - d.v[k].b_lo);
    CheckF(cost == n + m - 2 * lcs, "cost %llu, optimal %llu", (unsigned long long)cost, (unsigned long long)(n + m - 2 * lcs));
    /* dropping unmatched elements keeps it minimal */
    DiffResult dk = DiffSeqKeys(ctx->arena, byte_keys(ctx->arena, a, n), byte_keys(ctx->arena, b, m), n, m, byte_eq, &c, 100000);
    Check(dk.complete);
    CheckF(dk.d == n + m - 2 * lcs, "keyed cost %llu, optimal %llu", (unsigned long long)dk.d, (unsigned long long)(n + m - 2 * lcs));
}

/* ------------------------------------------------------------------ */
/* three-way text merge */

/* lines from a small vocabulary (so sides collide), sometimes no final newline */
internal String8 rand_text(Rng *rng, Arena *a, u64 lines, u32 vocab) {
    String8List l = {0};
    for (u64 i = 0; i < lines; i++) Str8ListPushF(a, &l, "%c\n", (char)('a' + RngRange(rng, 0, vocab - 1)));
    String8 s = Str8ListJoin(a, &l, Str8Lit(""));
    if (s.size && RngChance(rng, 20)) s = Str8Chop(s, 1);
    return s;
}

/* a few random line edits (delete, insert, replace) of s */
internal String8 rand_edit(Rng *rng, Arena *a, String8 s, u32 vocab) {
    String8List in = {0}, out = {0};
    for (String8 rest = s; rest.size;) {
        usize nl = Str8FindByte(rest, '\n');
        String8 line = nl == STR8_NOT_FOUND ? rest : Str8Prefix(rest, nl + 1);
        Str8ListPush(a, &in, line);
        rest = Str8Skip(rest, line.size);
    }
    for (String8Node *n = in.first; n; n = n->next) {
        u64 op = RngRange(rng, 0, 9);
        if (op == 0) continue;                                                 /* delete */
        if (op == 1) Str8ListPushF(a, &out, "%c\n", (char)('a' + RngRange(rng, 0, vocab - 1)));   /* insert before */
        if (op == 2) { Str8ListPushF(a, &out, "%c\n", (char)('a' + RngRange(rng, 0, vocab - 1))); continue; }  /* replace */
        Str8ListPush(a, &out, n->string);
    }
    if (RngChance(rng, 20)) Str8ListPushF(a, &out, "%c\n", (char)('a' + RngRange(rng, 0, vocab - 1)));
    return Str8ListJoin(a, &out, Str8Lit(""));
}

PROP(merge3_one_side_changed_takes_it) {
    String8 b = rand_text(ctx->rng, ctx->arena, RngRange(ctx->rng, 0, ctx->size), 4);
    String8 x = rand_edit(ctx->rng, ctx->arena, b, 4);
    Merge3Result r1 = Merge3(ctx->arena, b, x, b, 0), r2 = Merge3(ctx->arena, b, b, x, 0);
    Check(r1.conflicts == 0 && Str8Match(r1.text, x));
    Check(r2.conflicts == 0 && Str8Match(r2.text, x));
}

PROP(merge3_same_change_on_both_sides) {
    String8 b = rand_text(ctx->rng, ctx->arena, RngRange(ctx->rng, 0, ctx->size), 4);
    String8 x = rand_edit(ctx->rng, ctx->arena, b, 4);
    Merge3Result r = Merge3(ctx->arena, b, x, x, 0);
    Check(r.conflicts == 0 && Str8Match(r.text, x));
}

/* edits to separate parts of a file (one untouched line between) merge
 * cleanly into both edits */
PROP(merge3_disjoint_edits_merge_cleanly) {
    Arena *a = ctx->arena;
    u64 n1 = RngRange(ctx->rng, 0, ctx->size), n2 = RngRange(ctx->rng, 0, ctx->size);
    String8List base = {0}, ours = {0}, theirs = {0}, want = {0};
    String8List r1 = {0}, r2 = {0};
    for (u64 i = 0; i < n1; i++) Str8ListPushF(a, &r1, "base-1-%llu\n", (unsigned long long)i);
    for (u64 i = 0; i < n2; i++) Str8ListPushF(a, &r2, "base-2-%llu\n", (unsigned long long)i);
    /* each side rewrites its own region: keep, drop or replace each line, maybe add some */
    u64 fresh = 0;
    for (String8Node *nd = r1.first; nd; nd = nd->next) {
        Str8ListPush(a, &base, nd->string);
        u64 op = RngRange(ctx->rng, 0, 3);
        if (op == 0) continue;
        if (op == 1) Str8ListPushF(a, &ours, "ours-%llu\n", (unsigned long long)fresh++);
        else Str8ListPush(a, &ours, nd->string);
    }
    if (RngChance(ctx->rng, 50)) Str8ListPushF(a, &ours, "ours-%llu\n", (unsigned long long)fresh++);
    Str8ListPush(a, &base, Str8Lit("anchor\n"));
    String8 ours_part = Str8ListJoin(a, &ours, Str8Lit(""));
    for (String8Node *nd = r2.first; nd; nd = nd->next) {
        Str8ListPush(a, &base, nd->string);
        u64 op = RngRange(ctx->rng, 0, 3);
        if (op == 0) continue;
        if (op == 1) Str8ListPushF(a, &theirs, "theirs-%llu\n", (unsigned long long)fresh++);
        else Str8ListPush(a, &theirs, nd->string);
    }
    if (RngChance(ctx->rng, 50)) Str8ListPushF(a, &theirs, "theirs-%llu\n", (unsigned long long)fresh++);
    String8 theirs_part = Str8ListJoin(a, &theirs, Str8Lit(""));
    String8 b  = Str8ListJoin(a, &base, Str8Lit(""));
    String8 r1s = Str8ListJoin(a, &r1, Str8Lit("")), r2s = Str8ListJoin(a, &r2, Str8Lit(""));
    String8 o  = Str8F(a, "%.*sanchor\n%.*s", Str8Expand(ours_part), Str8Expand(r2s));
    String8 t  = Str8F(a, "%.*sanchor\n%.*s", Str8Expand(r1s), Str8Expand(theirs_part));
    Str8ListPush(a, &want, ours_part); Str8ListPush(a, &want, Str8Lit("anchor\n")); Str8ListPush(a, &want, theirs_part);
    Merge3Result r = Merge3(a, b, o, t, 0);
    CheckF(r.conflicts == 0, "%llu conflicts", (unsigned long long)r.conflicts);
    Check(Str8Match(r.text, Str8ListJoin(a, &want, Str8Lit(""))));
}

/* a clean merge doesn't depend on which side is "ours" */
PROP(merge3_clean_merge_is_symmetric) {
    String8 b = rand_text(ctx->rng, ctx->arena, RngRange(ctx->rng, 0, ctx->size), 5);
    String8 x = rand_edit(ctx->rng, ctx->arena, b, 5), y = rand_edit(ctx->rng, ctx->arena, b, 5);
    Merge3Result xy = Merge3(ctx->arena, b, x, y, 0), yx = Merge3(ctx->arena, b, y, x, 0);
    Check(xy.conflicts == yx.conflicts);
    if (!xy.conflicts) Check(Str8Match(xy.text, yx.text));
}

/* every conflict has an opening and a closing marker, and equal sides never conflict */
PROP(merge3_markers_balanced) {
    Arena *a = ctx->arena;
    String8 b = rand_text(ctx->rng, a, RngRange(ctx->rng, 1, ctx->size), 3);
    String8 x = rand_edit(ctx->rng, a, b, 3), y = rand_edit(ctx->rng, a, b, 3);
    Merge3Opts opts = { Str8Lit("O"), Str8Lit("B"), Str8Lit("T"), RngChance(ctx->rng, 50) };
    Merge3Result r = Merge3(a, b, x, y, &opts);
    /* markers are balanced and counted */
    u64 open = 0, mid = 0, close = 0;
    for (String8 rest = r.text; rest.size;) {
        String8 line = Str8Eat(&rest, '\n');
        open  += Str8Match(line, Str8Lit("<<<<<<< O"));
        mid   += Str8Match(line, Str8Lit("======="));
        close += Str8Match(line, Str8Lit(">>>>>>> T"));
    }
    Check(open == r.conflicts && close == r.conflicts && mid >= r.conflicts);
    if (Str8Match(x, y)) Check(r.conflicts == 0);
}

PROP(merge3_examples) {
    Arena *a = ctx->arena;
    Merge3Opts o = { Str8Lit("HEAD"), Str8Lit("base"), Str8Lit("other"), b_false };
    /* adjacent changes conflict, like git */
    Merge3Result r = Merge3(a, Str8Lit("1\n2\n3\n4\n"), Str8Lit("1\nX\n3\n4\n"), Str8Lit("1\n2\nY\n4\n"), &o);
    Check(r.conflicts == 1);
    Check(Str8Match(r.text, Str8Lit("1\n<<<<<<< HEAD\nX\n3\n=======\n2\nY\n>>>>>>> other\n4\n")));
    /* separated changes merge */
    r = Merge3(a, Str8Lit("1\n2\n3\n4\n5\n"), Str8Lit("1\nX\n3\n4\n5\n"), Str8Lit("1\n2\n3\nY\n5\n"), &o);
    Check(r.conflicts == 0 && Str8Match(r.text, Str8Lit("1\nX\n3\nY\n5\n")));
    /* common lines are moved out of the conflict */
    r = Merge3(a, Str8Lit("a\n"), Str8Lit("same\nours\nend\n"), Str8Lit("same\ntheirs\nend\n"), &o);
    Check(Str8Match(r.text, Str8Lit("same\n<<<<<<< HEAD\nours\n=======\ntheirs\n>>>>>>> other\nend\n")));
    /* diff3 style shows the base, untrimmed */
    o.diff3 = b_true;
    r = Merge3(a, Str8Lit("a\n"), Str8Lit("b\n"), Str8Lit("c\n"), &o);
    Check(Str8Match(r.text, Str8Lit("<<<<<<< HEAD\nb\n||||||| base\na\n=======\nc\n>>>>>>> other\n")));
    o.diff3 = b_false;
    /* a side without a final newline gets one before the marker */
    r = Merge3(a, Str8Lit("a"), Str8Lit("b"), Str8Lit("c"), &o);
    Check(Str8Match(r.text, Str8Lit("<<<<<<< HEAD\nb\n=======\nc\n>>>>>>> other\n")));
    /* refine: lines both sides share inside a conflict move out, splitting it */
    r = Merge3(a, Str8Lit("b\n"), Str8Lit("x1\nk1\nk2\nk3\nk4\nx2\n"), Str8Lit("y1\nk1\nk2\nk3\nk4\ny2\n"), &o);
    Check(r.conflicts == 2);
    Check(Str8Match(r.text, Str8Lit("<<<<<<< HEAD\nx1\n=======\ny1\n>>>>>>> other\nk1\nk2\nk3\nk4\n<<<<<<< HEAD\nx2\n=======\ny2\n>>>>>>> other\n")));
    /* simplify: conflicts at most 3 unchanged lines apart become one */
    r = Merge3(a, Str8Lit("1\nm\nm2\n2\n"), Str8Lit("A1\nm\nm2\nA2\n"), Str8Lit("B1\nm\nm2\nB2\n"), &o);
    Check(r.conflicts == 1);
    Check(Str8Match(r.text, Str8Lit("<<<<<<< HEAD\nA1\nm\nm2\nA2\n=======\nB1\nm\nm2\nB2\n>>>>>>> other\n")));
    /* ... and so do conflicts separated only by lines without letters or digits */
    r = Merge3(a, Str8Lit("1\n}\n}\n}\n}\n2\n"), Str8Lit("A1\n}\n}\n}\n}\nA2\n"), Str8Lit("B1\n}\n}\n}\n}\nB2\n"), &o);
    Check(r.conflicts == 1);
    /* four unchanged lines with text keep them apart */
    r = Merge3(a, Str8Lit("1\nk1\nk2\nk3\nk4\n2\n"), Str8Lit("A1\nk1\nk2\nk3\nk4\nA2\n"), Str8Lit("B1\nk1\nk2\nk3\nk4\nB2\n"), &o);
    Check(r.conflicts == 2);
    /* both add at the same place: conflict; at different places: clean */
    r = Merge3(a, Str8Lit(""), Str8Lit("x\n"), Str8Lit("y\n"), &o);
    Check(r.conflicts == 1);
    r = Merge3(a, Str8Lit("m\n"), Str8Lit("x\nm\n"), Str8Lit("m\ny\n"), &o);
    Check(r.conflicts == 0 && Str8Match(r.text, Str8Lit("x\nm\ny\n")));
}

/* ------------------------------------------------------------------ */
/* compression */

/* text-like: words from a small vocabulary, with occasional runs and noise */
internal String8 rand_compressible(Rng *rng, Arena *a, usize n) {
    static char const *words[] = { "the ", "chunk ", "manifest ", "tree ", "commit ", "gyt ", "of ", "and ", "\n", "0123 ", "{ ", "} ", "int ", "return " };
    u8 *p = (u8*)ArenaPushAligned(a, n + 1, 1);
    usize i = 0;
    while (i < n) {
        u64 r = RngRange(rng, 0, 99);
        if (r < 3) { usize run = Min(n - i, (usize)RngRange(rng, 1, 3000)); u8 b = (u8)RngNext(rng); for (usize k = 0; k < run; k++) p[i++] = b; }
        else if (r < 6) { usize k = Min(n - i, (usize)RngRange(rng, 1, 40)); RngFill(rng, p + i, k); i += k; }
        else { char const *w = words[RngRange(rng, 0, ArrayCount(words) - 1)]; for (usize k = 0; w[k] && i < n; k++) p[i++] = (u8)w[k]; }
    }
    return Str8(p, n);
}

internal String8 lz_roundtrip(PropCtx *ctx, String8 in, u32 level) {
    usize cap = Lz_Bound(in.size);
    u8 *z = (u8*)ArenaPushAligned(ctx->arena, cap, 1);
    usize zn = Lz_Compress(ctx->arena, z, cap, in, level);
    Check(zn > 0 && zn <= cap);
    u8 *out = (u8*)ArenaPushAligned(ctx->arena, in.size + 1, 1);
    Check(Lz_Decompress(out, in.size, Str8(z, zn)));
    Check(MemMatch(out, in.str, in.size));
    /* the exact size matters: one byte less or more is a failure */
    if (in.size) Check(!Lz_Decompress(out, in.size - 1, Str8(z, zn)));
    return Str8(z, zn);
}

PROP(lz_roundtrip_random) {
    usize n = RngChance(ctx->rng, 10) ? 0 : RngRange(ctx->rng, 0, ctx->size * 3000);
    String8 in = RngBytes(ctx->rng, ctx->arena, n);
    String8 z = lz_roundtrip(ctx, in, (u32)RngRange(ctx->rng, 1, 3));
    Check(z.size <= Lz_Bound(n));
}

PROP(lz_roundtrip_compressible) {
    usize n = RngRange(ctx->rng, 0, ctx->size * 7000);             /* up to 700 KB: several blocks */
    String8 in = rand_compressible(ctx->rng, ctx->arena, n);
    String8 z = lz_roundtrip(ctx, in, (u32)RngRange(ctx->rng, 1, 3));
    if (n > 20000) CheckF(z.size * 10 < n * 4, "ratio %.2f on text-like data", (f64)n / (f64)z.size);
}

PROP(lz_long_runs_and_overlaps) {
    usize n = RngRange(ctx->rng, 1, ctx->size * 5000);
    u8 *p = (u8*)ArenaPushAligned(ctx->arena, n, 1);
    u32 period = (u32)RngRange(ctx->rng, 1, 9);                     /* matches overlapping their source */
    for (usize i = 0; i < n; i++) p[i] = (u8)('a' + (i % period));
    String8 z = lz_roundtrip(ctx, Str8(p, n), 2);
    if (n > 10000) Check(z.size < n / 50);
}

/* repeats of short tokens, ending inside a match, in an exact-size heap
 * buffer so ASan sees any read past the end (a lazy match that ran to the
 * end of the input used to read one byte too far) */
PROP(lz_matches_ending_at_the_end) {
    u32 ntok = (u32)RngRange(ctx->rng, 1, 6);
    String8 toks[6];
    for (u32 k = 0; k < ntok; k++) toks[k] = RngBytes(ctx->rng, ctx->arena, RngRange(ctx->rng, 4, 40));
    usize cap = ctx->size * 200 + 64, n = 0;
    u8 *tmp = (u8*)ArenaPushAligned(ctx->arena, cap + 64, 1);
    while (n < cap) {
        String8 t = toks[RngNext(ctx->rng) % ntok];
        if (RngChance(ctx->rng, 20)) { tmp[n++] = (u8)RngNext(ctx->rng); continue; }
        MemCopy(tmp + n, t.str, t.size); n += t.size;
    }
    n -= RngRange(ctx->rng, 0, 3);
    u8 *heap = (u8*)malloc(n);
    MemCopy(heap, tmp, n);
    lz_roundtrip(ctx, Str8(heap, n), (u32)RngRange(ctx->rng, 1, 3));
    free(heap);
}

/* anything at all may come off the network: the decoder must never read or
 * write out of bounds (ASan watches), only say no */
PROP(lz_decoder_survives_garbage) {
    usize n = RngRange(ctx->rng, 0, ctx->size * 50);
    String8 junk = RngBytes(ctx->rng, ctx->arena, RngRange(ctx->rng, 0, ctx->size * 50));
    if (junk.size && RngChance(ctx->rng, 50)) junk.str[0] = (u8)(RngRange(ctx->rng, 0, 3) << 1 | RngRange(ctx->rng, 0, 1));
    u8 *out = (u8*)ArenaPushAligned(ctx->arena, n + 1, 1);
    Lz_Decompress(out, n, junk);
}

PROP(lz_decoder_survives_damage) {
    String8 in = rand_compressible(ctx->rng, ctx->arena, RngRange(ctx->rng, 1, ctx->size * 2000));
    usize cap = Lz_Bound(in.size);
    u8 *z = (u8*)ArenaPushAligned(ctx->arena, cap, 1);
    usize zn = Lz_Compress(ctx->arena, z, cap, in, 2);
    Check(zn);
    u32 flips = (u32)RngRange(ctx->rng, 1, 8);
    for (u32 k = 0; k < flips; k++) z[RngRange(ctx->rng, 0, zn - 1)] ^= (u8)(1u << RngRange(ctx->rng, 0, 7));
    usize cut = RngChance(ctx->rng, 30) ? RngRange(ctx->rng, 0, zn) : zn;
    u8 *out = (u8*)ArenaPushAligned(ctx->arena, in.size + 1, 1);
    Lz_Decompress(out, in.size, Str8(z, cut));                      /* true or false, but no crash */
}

/* ------------------------------------------------------------------ */
/* binary diff */

internal Repo *mem_repo(Arena *a) {
    Repo *r = PushStruct(a, Repo);
    r->arena = a;
    Repo_SetupParams(r);
    return r;
}

/* apply random edits: inserts, deletes, overwrites */
internal String8 mutate(Rng *rng, Arena *a, String8 d, u32 edits) {
    for (u32 e = 0; e < edits; e++) {
        u64 pos = RngRange(rng, 0, d.size);
        u64 len = RngRange(rng, 1, RngChance(rng, 20) ? KB(200) : 64);
        switch (RngNext(rng) % 3) {
            case 0: d = Str8Cat3(a, Str8Prefix(d, pos), RngBytes(rng, a, len), Str8Skip(d, pos)); break;
            case 1: d = Str8Cat2(a, Str8Prefix(d, pos), Str8Skip(d, pos + len)); break;
            default: {
                u8 *p = (u8*)ArenaPushAligned(a, d.size, 1);
                MemCopy(p, d.str, d.size);
                for (u64 i = pos; i < Min(d.size, pos + len); i++) p[i] = (u8)RngNext(rng);
                d = Str8(p, d.size);
            }
        }
    }
    return d;
}

/* old + hunks == new: equal gaps match and each hunk's b bytes are the new bytes */
PROP(bindiff_reconstructs_new) {
    Repo *r = mem_repo(ctx->arena);
    String8 a = RngBytes(ctx->rng, ctx->arena, RngRange(ctx->rng, 0, ctx->size * KB(20)));
    String8 b = mutate(ctx->rng, ctx->arena, a, (u32)RngRange(ctx->rng, 0, 1 + ctx->size / 10));
    Blob ba = Blob_FromBytes(a), bb = Blob_FromBytes(b);
    BinDiff d = BinDiff_Compute(ctx->arena, r, &ba, &bb);

    u8 *out = (u8*)ArenaPushAligned(ctx->arena, b.size + 1, 1);
    u64 ai = 0, o = 0;
    for (u64 k = 0; k < d.count; k++) {
        ByteHunk *h = &d.v[k];
        Check(h->a_off >= ai && h->a_off + h->a_len <= a.size && h->b_off + h->b_len <= b.size);
        MemCopy(out + o, a.str + ai, h->a_off - ai); o += h->a_off - ai;
        Check(o == h->b_off);
        MemCopy(out + o, b.str + h->b_off, h->b_len); o += h->b_len;
        ai = h->a_off + h->a_len;
    }
    MemCopy(out + o, a.str + ai, a.size - ai); o += a.size - ai;
    Check(o == b.size && MemMatch(out, b.str, b.size));
    if (Str8Match(a, b)) Check(d.count == 0);
}

/* a single insertion of k bytes is reported as exactly that */
PROP(bindiff_single_insert_is_exact) {
    Repo *r = mem_repo(ctx->arena);
    String8 a = RngBytes(ctx->rng, ctx->arena, RngRange(ctx->rng, 1, ctx->size * KB(40)));
    u64 pos = RngRange(ctx->rng, 0, a.size), k = RngRange(ctx->rng, 1, 1 + ctx->size * 10);
    String8 b = Str8Cat3(ctx->arena, Str8Prefix(a, pos), RngBytes(ctx->rng, ctx->arena, k), Str8Skip(a, pos));
    Blob ba = Blob_FromBytes(a), bb = Blob_FromBytes(b);
    BinDiff d = BinDiff_Compute(ctx->arena, r, &ba, &bb);
    CheckF(d.count == 1 && d.ins == k && d.del == 0, "%llu hunks, +%llu -%llu for a %llu-byte insert",
           (unsigned long long)d.count, (unsigned long long)d.ins, (unsigned long long)d.del, (unsigned long long)k);
}

/* ------------------------------------------------------------------ */
/* whole repo against a model:
 *
 *   random edits -> commit -> remember what's on disk
 *   ... repeat ...
 *   checkout every commit in random order -> disk == remembered, and clean
 *
 * The disk snapshot uses plain sha256 of file bytes, not gyt's code. */

typedef struct { String8 path; Hash sha; b32 exec; } DiskFile;
typedef struct { DiskFile *v; u64 count; Hash commit; } DiskSnap;

internal void disk_walk(Arena *a, String8 root, String8 rel, DiskFile *out, u64 *count, u64 cap) {
    ArenaTemp s = ScratchGet(&a, 1);
    OS_NameList names = OS_DirList(s.arena, Str8PathJoin(s.arena, root, rel));
    for (u32 i = 0; i < names.count; i++) {
        if (rel.size == 0 && Str8Match(names.names[i], Str8Lit(".gyt"))) continue;
        String8 child = Str8PathJoin(a, rel, names.names[i]);
        String8 abs = Str8PathJoin(s.arena, root, child);
        OS_Stat st = OS_StatPath(abs);
        if (st.kind == OS_Kind_Dir) { disk_walk(a, root, child, out, count, cap); continue; }
        if (*count == cap) continue;
        DiskFile *f = &out[(*count)++];
        f->path = child;
        f->exec = (st.mode & 0100) != 0;
        ArenaTemp t = ArenaTempBegin(s.arena);
        f->sha = HashBytes(OS_FileRead(s.arena, abs));
        ArenaTempEnd(t);
    }
    ScratchRelease(s);
}

internal int diskfile_cmp(void const *a, void const *b) {
    return Str8Cmp(((DiskFile const*)a)->path, ((DiskFile const*)b)->path);
}

internal DiskSnap disk_snap(Arena *a, String8 root) {
    DiskSnap s = {0};
    s.v = PushArray(a, DiskFile, 4096);
    disk_walk(a, root, Str8(0, 0), s.v, &s.count, 4096);
    qsort(s.v, s.count, sizeof(DiskFile), diskfile_cmp);
    return s;
}

/* 0 if equal, else what differs (names the file) */
internal char const *snap_diff(DiskSnap a, DiskSnap b) {
    static char msg[512];
    u64 i = 0, j = 0;
    while (i < a.count || j < b.count) {
        i32 c = i == a.count ? 1 : j == b.count ? -1 : Str8Cmp(a.v[i].path, b.v[j].path);
        if (c < 0) { snprintf(msg, sizeof(msg), "'%.*s' only in the first", Str8Expand(a.v[i].path)); return msg; }
        if (c > 0) { snprintf(msg, sizeof(msg), "'%.*s' only in the second", Str8Expand(b.v[j].path)); return msg; }
        if (!HashMatch(a.v[i].sha, b.v[j].sha)) { snprintf(msg, sizeof(msg), "'%.*s' content differs", Str8Expand(a.v[i].path)); return msg; }
        if (a.v[i].exec != b.v[j].exec) { snprintf(msg, sizeof(msg), "'%.*s' exec bit differs", Str8Expand(a.v[i].path)); return msg; }
        i++; j++;
    }
    return 0;
}

internal void write_file(String8 path, String8 data, b32 exec) {
    i32 fd = OS_FileCreate(path, exec ? 0755 : 0644);   /* in place, like an editor */
    Check(fd >= 0);
    OS_WriteAll(fd, data);
    OS_Close(fd);
}

/* sizes that hit each storage path: empty, whole, around the whole/CDC
 * boundary, multi-chunk, multi content-block */
internal usize rand_file_size(Rng *rng, u32 size) {
    switch (RngNext(rng) % 6) {
        case 0:  return 0;
        case 1:  return (usize)RngRange(rng, 1, 300);
        case 2:  return (usize)RngRange(rng, KB(64) - 2, KB(64) + 2);
        case 3:  return (usize)RngRange(rng, 1, KB(64));
        case 4:  return (usize)RngRange(rng, KB(64), KB(64) + size * KB(8));
        default: return size > 50 ? (usize)RngRange(rng, MB(1) - 10, MB(1) + KB(300)) : (usize)RngRange(rng, 1, KB(4));
    }
}

/* path made of a few short components, so files and dirs collide often */
internal String8 rand_path(Rng *rng, Arena *a) {
    static char const *parts[] = { "a", "b", "c d", "e.bin" };
    u32 depth = (u32)RngRange(rng, 1, 3);
    String8List l = {0};
    for (u32 i = 0; i < depth; i++) Str8ListPush(a, &l, Str8C(parts[RngNext(rng) % ArrayCount(parts)]));
    return Str8ListJoin(a, &l, Str8Lit("/"));
}

/* can `rel` be created as a file? no prefix may be a file, it may not be a dir */
internal b32 can_create(Arena *a, String8 root, String8 rel) {
    for (usize i = 0; i < rel.size; i++) {
        if (rel.str[i] != '/') continue;
        if (OS_StatPath(Str8PathJoin(a, root, Str8Prefix(rel, i))).kind == OS_Kind_File) return b_false;
    }
    return OS_StatPath(Str8PathJoin(a, root, rel)).kind != OS_Kind_Dir;
}

internal void random_edit(PropCtx *ctx, String8 root, DiskSnap cur) {
    Rng *rng = ctx->rng;
    Arena *a = ctx->arena;
    u32 op = cur.count ? (u32)(RngNext(rng) % 5) : 0;
    if (op == 0) {                                      /* create / replace */
        String8 rel = rand_path(rng, a);
        if (!can_create(a, root, rel)) return;
        String8 abs = Str8PathJoin(a, root, rel);
        OS_MkDirP(Str8PathDir(abs));
        write_file(abs, RngBytes(rng, a, rand_file_size(rng, ctx->size)), RngChance(rng, 20));
        return;
    }
    DiskFile *f = &cur.v[RngNext(rng) % cur.count];
    String8 abs = Str8PathJoin(a, root, f->path);
    String8 old = OS_FileRead(a, abs);
    if (op == 1) {                                      /* delete, prune empty dirs */
        OS_FileDelete(abs);
        for (String8 d = Str8PathDir(f->path); d.size; d = Str8PathDir(d)) {
            if (!OS_RmDir(Str8PathJoin(a, root, d))) break;
        }
    } else if (op == 2) {                               /* insert bytes in the middle */
        usize pos = (usize)RngRange(rng, 0, old.size);
        String8 ins = RngBytes(rng, a, (usize)RngRange(rng, 1, 100));
        write_file(abs, Str8Cat3(a, Str8Prefix(old, pos), ins, Str8Skip(old, pos)), f->exec);
    } else if (op == 3) {                               /* same-size overwrite (racy mtime case) */
        if (!old.size) return;
        u8 *p = (u8*)ArenaPush(a, old.size);
        MemCopy(p, old.str, old.size);
        p[RngNext(rng) % old.size] ^= (u8)RngRange(rng, 1, 255);
        write_file(abs, Str8(p, old.size), f->exec);
    } else {                                            /* flip exec bit */
        OS_Chmod(abs, f->exec ? 0644 : 0755);
    }
}

/* make files look old so the stat cache trusts them; every backdate gets a
 * fresh timestamp (a real edit always moves mtime too) */
internal void backdate_some(Rng *rng, String8 root, DiskSnap cur) {
    static u64 tick;
    u64 base = OS_TimeUnixNs() - 1000ull * 1000000000ull;
    for (u64 i = 0; i < cur.count; i++) {
        if (!RngChance(rng, 60)) continue;
        u64 t = base + (++tick) * 1000003ull;
        struct timespec ts[2] = { { (time_t)(t / 1000000000ull), (long)(t % 1000000000ull) },
                                  { (time_t)(t / 1000000000ull), (long)(t % 1000000000ull) } };
        ArenaTemp s = ScratchGet(0, 0);
        utimensat(AT_FDCWD, Str8CStr(s.arena, Str8PathJoin(s.arena, root, cur.v[i].path)), ts, 0);
        ScratchRelease(s);
    }
}

internal i32 gyt_cmd(i32 (*fn)(Arena*, String8*, u32), String8 *args, u32 count) {
    Arena *a = ArenaAlloc(GB(4));
    i32 rc = fn(a, args, count);
    ArenaRelease(a);
    return rc;
}

internal Hash head_commit(void) {
    Arena *a = ArenaAlloc(GB(1));
    Repo *r = Repo_Open(a);
    Head h  = Repo_Head(r);
    Hash id = h.commit;
    ArenaRelease(a);
    return id;
}

PROP(repo_checkout_restores_every_commit) {
    Rng *rng = ctx->rng;
    String8 root = ctx->tmp;
    Check(chdir(Str8CStr(ctx->arena, root)) == 0);
    if (RngChance(rng, 50)) setenv("GYT_THREADS", RngChance(rng, 50) ? "1" : "3", 1);

    String8 dot = Str8Lit(".");
    gyt_cmd(Cmd_Init, &dot, 1);

    u32 commits = (u32)RngRange(rng, 1, 2 + ctx->size / 12);
    DiskSnap *snaps = PushArray(ctx->arena, DiskSnap, commits);
    u32 nsnaps = 0;
    for (u32 c = 0; c < commits; c++) {
        DiskSnap cur = disk_snap(ctx->arena, root);
        for (u32 e = 0, n = (u32)RngRange(rng, 1, 6); e < n; e++) {
            random_edit(ctx, root, cur);
            cur = disk_snap(ctx->arena, root);
        }
        if (RngChance(rng, 70)) backdate_some(rng, root, cur);
        /* status fills the stat cache (and adopts HEAD manifests) that the
         * commit then trusts; a wrong entry shows up at checkout below */
        if (RngChance(rng, 50)) gyt_cmd(Cmd_Status, 0, 0);
        String8 all = Str8Lit("-A");
        Check(gyt_cmd(Cmd_Add, &all, 1) == 0);
        String8 args[2] = { Str8Lit("-m"), Str8F(ctx->arena, "c%u", c) };
        i32 rc = gyt_cmd(Cmd_Commit, args, 2);
        if (rc == 1) {   /* "nothing to commit": must really be unchanged */
            /* before the first commit, "nothing to commit" means nothing on disk (like git) */
            char const *why = nsnaps ? snap_diff(snaps[nsnaps - 1], cur) : (cur.count ? "files on disk but no commit" : 0);
            CheckF(!why, "commit said clean but disk changed: %s", why);
            continue;
        }
        Check(rc == 0);
        cur.commit = head_commit();
        snaps[nsnaps++] = cur;
    }

    /* visit every snapshot in random order, twice */
    for (u32 round = 0; nsnaps && round < 2 * nsnaps; round++) {
        u32 k = (u32)(RngNext(rng) % nsnaps);
        if (RngChance(rng, 30)) setenv("GYT_NO_CACHE", "1", 1); else unsetenv("GYT_NO_CACHE");
        String8 co[2] = { Str8Lit("-q"), HashToHex(ctx->arena, snaps[k].commit) };
        Check(gyt_cmd(Cmd_Checkout, co, 2) == 0);
        char const *diff = snap_diff(snaps[k], disk_snap(ctx->arena, root));
        CheckF(!diff, "after checkout of commit #%u: %s", k, diff);
        String8 all = Str8Lit("-A");
        Check(gyt_cmd(Cmd_Add, &all, 1) == 0);
        String8 args[2] = { Str8Lit("-m"), Str8Lit("should be clean") };
        CheckF(gyt_cmd(Cmd_Commit, args, 2) == 1, "tree not clean after checkout of #%u", k);
    }
}

/* storing the same bytes twice never grows the chunk store */
PROP(repo_identical_content_is_deduped) {
    String8 root = ctx->tmp;
    Check(chdir(Str8CStr(ctx->arena, root)) == 0);
    String8 dot = Str8Lit(".");
    gyt_cmd(Cmd_Init, &dot, 1);
    String8 data = RngBytes(ctx->rng, ctx->arena, (usize)RngRange(ctx->rng, 1, ctx->size * KB(20)));
    write_file(Str8Lit("one"), data, 0);
    String8 all = Str8Lit("-A");
    Check(gyt_cmd(Cmd_Add, &all, 1) == 0);
    String8 args[2] = { Str8Lit("-m"), Str8Lit("1") };
    Check(gyt_cmd(Cmd_Commit, args, 2) == 0);

    Arena *a = ArenaAlloc(GB(1));
    Repo *r = Repo_Open(a);
    write_file(Str8Lit("two"), data, 0);
    ScanOpts so = { .untracked = b_true };
    FileList files = Repo_ScanWorktree(r, so);
    Check(files.count == 2);
    FileRef *todo[2] = { &files.v[0], &files.v[1] };
    Repo_HashFiles(r, todo, 2, b_true);
    Check(r->stats.chunks_new == 0);
    Check(HashMatch(files.v[0].manifest, files.v[1].manifest));
    ArenaRelease(a);
}

/* ------------------------------------------------------------------ */

int main(void) {
    HashInit(b_true);
    CDC_UseBackend(0);
    setenv("GYT_AUTHOR_NAME", "Prop", 1);    setenv("GYT_AUTHOR_EMAIL", "prop@test", 1);
    setenv("GYT_COMMITTER_NAME", "Prop", 1); setenv("GYT_COMMITTER_EMAIL", "prop@test", 1);
    setenv("GYT_CONFIG_GLOBAL", "/dev/null", 1);
    PropDef props[] = {
        PROP_ENTRY(sha256_known_vectors, 1),
        PROP_ENTRY(sha256_detected_backends_pass_selftest, 20),
        PROP_ENTRY(sha256_streaming_eq_oneshot, 0),
        PROP_ENTRY(sha256_hw_eq_portable, 0),
        PROP_ENTRY(hash_hex_roundtrip, 0),
        PROP_ENTRY(content_stream_eq_blocks, 30),
        PROP_ENTRY(cdc_partition_and_bounds, 0),
        PROP_ENTRY(cdc_cut_points_are_local, 0),
        PROP_ENTRY(cdc_insert_preserves_most_chunks, 30),
        PROP_ENTRY(cdc_golden_boundaries, 1),
        PROP_ENTRY(chunkers_partition_bounds_local, 0),
        PROP_ENTRY(fastcdc2p_two_phase_equals_serial, 0),
        PROP_ENTRY(fastcdc2p_threads_equal_serial, 5),
        PROP_ENTRY(cdc_simd_backends_match_scalar, 0),
        PROP_ENTRY(chunkers_golden_boundaries, 1),
        PROP_ENTRY(diff_script_is_valid, 0),
        PROP_ENTRY(diff_is_minimal, 0),
        PROP_ENTRY(merge3_one_side_changed_takes_it, 0),
        PROP_ENTRY(merge3_same_change_on_both_sides, 0),
        PROP_ENTRY(merge3_disjoint_edits_merge_cleanly, 0),
        PROP_ENTRY(merge3_clean_merge_is_symmetric, 0),
        PROP_ENTRY(merge3_markers_balanced, 0),
        PROP_ENTRY(merge3_examples, 1),
        PROP_ENTRY(lz_roundtrip_random, 0),
        PROP_ENTRY(lz_roundtrip_compressible, 0),
        PROP_ENTRY(lz_long_runs_and_overlaps, 0),
        PROP_ENTRY(lz_matches_ending_at_the_end, 0),
        PROP_ENTRY(lz_decoder_survives_garbage, 0),
        PROP_ENTRY(lz_decoder_survives_damage, 0),
        PROP_ENTRY(bindiff_reconstructs_new, 40),
        PROP_ENTRY(bindiff_single_insert_is_exact, 40),
        PROP_ENTRY(manifest_roundtrip, 0),
        PROP_ENTRY(manifest_tree_roundtrip, 40),
        PROP_ENTRY(manifest_tree_edit_is_local, 40),
        PROP_ENTRY(tree_roundtrip, 0),
        PROP_ENTRY(tree_names_checked, 0),
        PROP_ENTRY(commit_roundtrip, 0),
        PROP_ENTRY(str8_eat_join_roundtrip, 0),
        PROP_ENTRY(str8_cmp_is_total_order, 0),
        PROP_ENTRY(hashset_matches_model, 0),
        PROP_ENTRY(arena_temp_restores_and_aligns, 0),
        PROP_ENTRY(repo_identical_content_is_deduped, 20),
        PROP_ENTRY(repo_checkout_restores_every_commit, 40),
    };
    return PropRunAll(props, ArrayCount(props));
}
