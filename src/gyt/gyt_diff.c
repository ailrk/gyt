#include "gyt.h"

#include <math.h>    /* log2 for entropy */

/*
 * gyt diff
 *
 * Text files (no NUL in the first 8 KB, both sides <= 8 MB): unified diff
 * over lines.
 *
 * Binary files: there are no lines, so describe the change instead.
 *   1. coarse: Myers over the two chunk-id sequences (the stored 64 KiB CDC
 *      chunks). Cheap even for huge files: a 1 GB file is ~15k ids.
 *   2. fine: each changed region is re-cut with a tiny CDC (~128 B), diffed
 *      again, and every resulting hunk trimmed to its exact differing bytes.
 * Then report: pattern, bytes added/removed, what's shared, where (a map),
 * entropy of the new bytes, and the list of regions (with --hex, the bytes).
 */

#define TEXT_MAX        MB(8)
#define TEXT_SNIFF      8000
#define REFINE_MAX      MB(32)     /* larger changed regions stay chunk-precise */
#define MERGE_GAP       8          /* hunks closer than this are shown as one */
#define MAP_CELLS       64
#define MAX_D_COARSE    4096
#define MAX_D_FINE      4096
#define MAX_D_TEXT      4096
#define CONTEXT_LINES   3

/* ------------------------------------------------------------------ */
/* output: buffered on an arena, written once at the end */

typedef struct {
    Arena      *arena;
    String8List list;
    b32         color;
    b32         utf8;
} Out;

#define OutF(o, ...) Str8ListPushF((o)->arena, &(o)->list, __VA_ARGS__)
internal char const *col(Out *o, char const *c) { return o->color ? c : ""; }
#define C_RESET "\x1b[0m"
#define C_BOLD  "\x1b[1m"
#define C_RED   "\x1b[31m"
#define C_GREEN "\x1b[32m"
#define C_CYAN  "\x1b[36m"
#define C_DIM   "\x1b[2m"

internal String8 human(Arena *a, u64 n) {
    char const *u[] = { "B", "KiB", "MiB", "GiB", "TiB" };
    f64 v = (f64)n; u32 i = 0;
    while (v >= 1024.0 && i + 1 < ArrayCount(u)) { v /= 1024.0; i++; }
    return i == 0 ? Str8F(a, "%llu B", (unsigned long long)n) : Str8F(a, "%.1f %s", v, u[i]);
}

/* ------------------------------------------------------------------ */
/* blobs */

Blob Blob_FromBytes(String8 data) {
    Blob b = {0};
    b.present = b_true;
    b.size    = data.size;
    b.data    = data;
    return b;
}

Blob Blob_FromManifest(Arena *arena, Repo *r, Hash manifest) {
    Blob b = {0};
    b.present = b_true;
    b.stored  = b_true;
    b.m       = Repo_ReadManifest(arena, r, manifest);
    b.size    = b.m.size;
    b.offs    = PushArrayNoZero(arena, u64, b.m.chunk_count + 1);
    u64 at = 0;
    for (u64 i = 0; i < b.m.chunk_count; i++) { b.offs[i] = at; at += b.m.chunks[i].len; }
    b.offs[b.m.chunk_count] = at;
    return b;
}

/* bytes [lo, hi); a slice for in-memory blobs, a copy for stored ones */
String8 Blob_Read(Arena *arena, Repo *r, Blob *b, u64 lo, u64 hi) {
    hi = Min(hi, b->size);
    if (lo >= hi) return Str8(0, 0);
    if (!b->stored) return Str8Substr(b->data, lo, hi);

    u8 *out = (u8*)ArenaPushAligned(arena, hi - lo, 1);
    u64 l = 0, h = b->m.chunk_count;                 /* last chunk starting <= lo */
    while (h - l > 1) { u64 mid = (l + h) / 2; if (b->offs[mid] <= lo) l = mid; else h = mid; }
    for (u64 i = l; i < b->m.chunk_count && b->offs[i] < hi; i++) {
        ArenaTemp t = ScratchGet(&arena, 1);
        String8 c = Store_GetKind(t.arena, r, b->m.chunks[i].id, Obj_Chunk);
        u64 c_lo = Max(lo, b->offs[i]), c_hi = Min(hi, b->offs[i] + c.size);
        MemCopy(out + (c_lo - lo), c.str + (c_lo - b->offs[i]), c_hi - c_lo);
        ScratchRelease(t);
    }
    return Str8(out, hi - lo);
}

/* ------------------------------------------------------------------ */
/* coarse level: chunk ids */

typedef struct { ChunkRef *v; u64 *offs; u64 count; } ChunkSeq;

internal ChunkSeq chunk_seq(Arena *arena, Repo *r, Blob *b) {
    ChunkSeq s = {0};
    if (!b->present) return s;
    if (b->stored && Str8Match(b->m.chunker, r->cdc_id)) {
        s.v = b->m.chunks; s.offs = b->offs; s.count = b->m.chunk_count;
        return s;
    }
    /* different chunker (or bytes only): cut with the repo's chunker so
     * both sides are comparable */
    String8 d = Blob_Read(arena, r, b, 0, b->size);
    ChunkLens lens = ChunkBuffer(arena, &r->chunker, d, r->threads ? r->threads : 1);
    s.v    = PushArrayNoZero(arena, ChunkRef, lens.count + 1);
    s.offs = PushArrayNoZero(arena, u64, lens.count + 1);
    u64 at = 0;
    for (u64 k = 0; k < lens.count; k++) {
        s.offs[k]     = at;
        s.v[k].id     = Store_ChunkId(Str8(d.str + at, lens.v[k]));
        s.v[k].len    = lens.v[k];
        at += lens.v[k];
    }
    s.count = lens.count;
    s.offs[s.count] = at;
    return s;
}

typedef struct { ChunkSeq *a, *b; } ChunkEqCtx;
internal b32 chunk_eq(void *p, u64 i, u64 j) {
    ChunkEqCtx *c = (ChunkEqCtx*)p;
    return HashMatch(c->a->v[i].id, c->b->v[j].id);
}

/* ------------------------------------------------------------------ */
/* fine level: tiny CDC pieces compared by a 64-bit hash, then bytes */

typedef struct { u64 off; u32 len; u64 h; } Piece;
typedef struct { Piece *v; u64 count; String8 data; } PieceSeq;

internal u64 fnv64(u8 const *p, usize n) {
    u64 h = 0xcbf29ce484222325ull;
    for (usize i = 0; i < n; i++) { h ^= p[i]; h *= 0x100000001b3ull; }
    return h;
}

internal PieceSeq piece_seq(Arena *arena, CDC_Params const *p, String8 d) {
    PieceSeq s = {0};
    s.data = d;
    s.v = PushArrayNoZero(arena, Piece, d.size / p->min + 1);
    for (u64 at = 0; at < d.size;) {
        u64 n = CDC_Cut(p, d.str + at, d.size - at);
        s.v[s.count].off = at; s.v[s.count].len = (u32)n; s.v[s.count].h = fnv64(d.str + at, n);
        s.count++;
        at += n;
    }
    return s;
}

typedef struct { PieceSeq *a, *b; } PieceEqCtx;
internal b32 piece_eq(void *p, u64 i, u64 j) {
    PieceEqCtx *c = (PieceEqCtx*)p;
    Piece *x = &c->a->v[i], *y = &c->b->v[j];
    return x->h == y->h && x->len == y->len && MemMatch(c->a->data.str + x->off, c->b->data.str + y->off, x->len);
}

typedef struct { ByteHunk *v; u64 count, cap; } HunkList;

internal void hunk_push(Arena *arena, HunkList *l, ByteHunk h) {
    if (h.a_len == 0 && h.b_len == 0) return;
    if (l->count == l->cap) {
        u64 cap = l->cap ? l->cap * 2 : 64;
        ByteHunk *v = PushArrayNoZero(arena, ByteHunk, cap);
        if (l->count) MemCopy(v, l->v, sizeof(ByteHunk) * l->count);
        l->v = v; l->cap = cap;
    }
    l->v[l->count++] = h;
}

/* shrink a hunk to the bytes that actually differ */
internal ByteHunk trim(String8 a, String8 b, ByteHunk h) {
    while (h.a_len && h.b_len && a.str[h.a_off] == b.str[h.b_off]) { h.a_off++; h.b_off++; h.a_len--; h.b_len--; }
    while (h.a_len && h.b_len && a.str[h.a_off + h.a_len - 1] == b.str[h.b_off + h.b_len - 1]) { h.a_len--; h.b_len--; }
    return h;
}

/* refine one changed region; offsets out are absolute */
internal b32 refine(Arena *arena, Repo *r, Blob *a, Blob *b, ByteHunk region, HunkList *out) {
    if (region.a_len > REFINE_MAX || region.b_len > REFINE_MAX) { hunk_push(arena, out, region); return b_false; }
    ArenaTemp scratch = ScratchGet(&arena, 1);
    String8 da = Blob_Read(scratch.arena, r, a, region.a_off, region.a_off + region.a_len);
    String8 db = Blob_Read(scratch.arena, r, b, region.b_off, region.b_off + region.b_len);
    CDC_Params fine = CDC_MakeParams(32, 128, 1024);
    PieceSeq pa = piece_seq(scratch.arena, &fine, da), pb = piece_seq(scratch.arena, &fine, db);
    PieceEqCtx ctx = { &pa, &pb };
    DiffResult d = DiffSeq(scratch.arena, pa.count, pb.count, piece_eq, &ctx, MAX_D_FINE);
    for (u64 i = 0; i < d.count; i++) {
        DiffHunk *dh = &d.v[i];
        ByteHunk h;
        h.a_off = dh->a_lo < pa.count ? pa.v[dh->a_lo].off : da.size;
        h.b_off = dh->b_lo < pb.count ? pb.v[dh->b_lo].off : db.size;
        h.a_len = (dh->a_hi < pa.count ? pa.v[dh->a_hi].off : da.size) - h.a_off;
        h.b_len = (dh->b_hi < pb.count ? pb.v[dh->b_hi].off : db.size) - h.b_off;
        h = trim(da, db, h);
        h.a_off += region.a_off;
        h.b_off += region.b_off;
        hunk_push(arena, out, h);
    }
    ScratchRelease(scratch);
    return b_true;
}

BinDiff BinDiff_Compute(Arena *arena, Repo *r, Blob *a, Blob *b) {
    BinDiff res = {0};
    res.exact = b_true;
    ArenaTemp scratch = ScratchGet(&arena, 1);
    ChunkSeq ca = chunk_seq(scratch.arena, r, a), cb = chunk_seq(scratch.arena, r, b);

    /* what the new side carries that the old doesn't (by chunk) */
    HashSet have = HashSetMake(scratch.arena, ca.count / 4 + 64);
    for (u64 i = 0; i < ca.count; i++) HashSetInsert(scratch.arena, &have, ca.v[i].id);
    for (u64 j = 0; j < cb.count; j++) {
        if (!HashSetHas(&have, cb.v[j].id)) { res.new_chunks++; res.new_chunk_bytes += cb.v[j].len; }
    }

    ChunkEqCtx ctx = { &ca, &cb };
    DiffResult d = DiffSeq(scratch.arena, ca.count, cb.count, chunk_eq, &ctx, MAX_D_COARSE);
    HunkList out = {0};
    for (u64 i = 0; i < d.count; i++) {
        DiffHunk *dh = &d.v[i];
        ByteHunk region;
        region.a_off = ca.count ? ca.offs[dh->a_lo] : 0;
        region.b_off = cb.count ? cb.offs[dh->b_lo] : 0;
        region.a_len = (ca.count ? ca.offs[dh->a_hi] : 0) - region.a_off;
        region.b_len = (cb.count ? cb.offs[dh->b_hi] : 0) - region.b_off;
        if (!refine(arena, r, a, b, region, &out)) res.exact = b_false;
    }

    /* merge hunks separated by a few equal bytes: easier to read */
    u64 w = 0;
    for (u64 i = 0; i < out.count; i++) {
        if (w && out.v[i].a_off - (out.v[w-1].a_off + out.v[w-1].a_len) <= MERGE_GAP) {
            ByteHunk *p = &out.v[w-1];
            p->a_len = out.v[i].a_off + out.v[i].a_len - p->a_off;
            p->b_len = out.v[i].b_off + out.v[i].b_len - p->b_off;
        } else {
            out.v[w++] = out.v[i];
        }
    }
    res.v     = out.v;
    res.count = w;
    for (u64 i = 0; i < res.count; i++) { res.ins += res.v[i].b_len; res.del += res.v[i].a_len; }
    ScratchRelease(scratch);
    return res;
}

/* ------------------------------------------------------------------ */
/* binary report */

internal char const *classify(BinDiff *d, u64 a_size, u64 b_size) {
    if (d->count == 0) return a_size == b_size ? "metadata only" : "unknown";
    u64 shared = b_size - Min(b_size, d->ins);
    if (a_size && b_size && shared * 10 < b_size) return "rewritten (little in common)";
    if (d->count == 1) {
        ByteHunk *h = &d->v[0];
        if (h->a_len == 0 && h->b_off == a_size) return "append";
        if (h->b_len == 0 && h->a_off + h->a_len == a_size && h->b_off == b_size) return "truncate";
        if (h->a_len == 0 && h->b_off == 0) return "prepend";
    }
    b32 all_ins = b_true, all_del = b_true, all_same = b_true;
    for (u64 i = 0; i < d->count; i++) {
        if (d->v[i].a_len) all_ins = b_false;
        if (d->v[i].b_len) all_del = b_false;
        if (d->v[i].a_len != d->v[i].b_len) all_same = b_false;
    }
    if (all_ins)  return d->count == 1 ? "insertion" : "insertions";
    if (all_del)  return d->count == 1 ? "deletion" : "deletions";
    if (all_same) return d->count == 1 ? "in-place overwrite" : "in-place overwrites";
    if (d->count > 16) return "scattered edits";
    return "mixed edits";
}

/* Change graph, MAP_CELLS cells across the file:
 *   density: bar height ~ log(bytes changed in the cell), so a 5-byte edit
 *            in a GB file is still visible and a rewritten region is full
 *   shift:   how far bytes in this cell moved from where they were in the
 *            old file: '·' same place, '>' pushed later, '<' pulled earlier
 * Together they show the pattern: an insert is a bump then '>' to the end,
 * an overwrite is a bump with no shift, an append is a bump at the end. */

internal void put_glyph(String8List *l, Arena *arena, b32 utf8, u32 level) {
    static char const *bars[]  = { "\xc2\xb7", "\xe2\x96\x81", "\xe2\x96\x82", "\xe2\x96\x83", "\xe2\x96\x84",
                                   "\xe2\x96\x85", "\xe2\x96\x86", "\xe2\x96\x87", "\xe2\x96\x88" };
    static char const  ascii[] = " _.:-=+*#";
    if (utf8) Str8ListPush(arena, l, Str8C(bars[level]));
    else      Str8ListPush(arena, l, Str8(&ascii[level], 1));
}

internal String8 density_row(Arena *arena, BinDiff *d, u64 size, b32 new_side, b32 utf8) {
    f64 cov[MAP_CELLS] = {0};
    b32 point[MAP_CELLS] = {0};
    f64 cell = size ? (f64)size / MAP_CELLS : 1;
    for (u64 i = 0; i < d->count; i++) {
        u64 off = new_side ? d->v[i].b_off : d->v[i].a_off;
        u64 len = new_side ? d->v[i].b_len : d->v[i].a_len;
        if (!len) { point[(u32)Min((f64)(MAP_CELLS - 1), (f64)off / cell)] = b_true; continue; }
        for (u64 at = off; at < off + len;) {
            u32 c = (u32)Min((f64)(MAP_CELLS - 1), (f64)at / cell);
            u64 end = Min(off + len, (u64)ceil((c + 1) * cell));
            if (end <= at) end = at + 1;
            cov[c] += (f64)(end - at);
            at = end;
        }
    }
    String8List l = {0};
    for (u32 c = 0; c < MAP_CELLS; c++) {
        u32 level = 0;
        if (cov[c] >= cell * 0.99) {
            level = 8;            /* fully changed */
        } else if (cov[c] > 0) {
            f64 frac = log2(1.0 + cov[c]) / log2(1.0 + cell);
            level = 1 + (u32)Min(6.0, frac * 7.0);
        } else if (point[c]) {
            level = 1;            /* zero-width change on this side (insert/delete point) */
        }
        put_glyph(&l, arena, utf8, level);
    }
    return Str8ListJoin(arena, &l, Str8Lit(""));
}

/* returns empty if nothing moved */
internal String8 shift_row(Arena *arena, BinDiff *d, u64 size, b32 utf8) {
    String8List l = {0};
    f64 cell = size ? (f64)size / MAP_CELLS : 1;
    b32 any = b_false;
    for (u32 c = 0; c < MAP_CELLS; c++) {
        u64 at = (u64)((c + 0.5) * cell);    /* cell centre, new-file offset */
        i64 shift = 0;
        for (u64 i = 0; i < d->count && d->v[i].b_off + d->v[i].b_len <= at; i++) {
            shift += (i64)d->v[i].b_len - (i64)d->v[i].a_len;
        }
        if (shift) any = b_true;
        String8 g = shift > 0 ? Str8Lit(">") : shift < 0 ? Str8Lit("<")
                  : utf8 ? Str8Lit("\xc2\xb7") : Str8Lit(".");
        Str8ListPush(arena, &l, g);
    }
    return any ? Str8ListJoin(arena, &l, Str8Lit("")) : Str8(0, 0);
}

internal f64 entropy(String8 s) {
    if (!s.size) return 0;
    u64 hist[256] = {0};
    for (usize i = 0; i < s.size; i++) hist[s.str[i]]++;
    f64 e = 0;
    for (u32 i = 0; i < 256; i++) if (hist[i]) { f64 p = (f64)hist[i] / (f64)s.size; e -= p * log2(p); }
    return e;
}

internal void hex_line(Out *o, char const *label, char const *color, u64 off, String8 bytes, u64 total) {
    OutF(o, "      %s%s 0x%010llx  ", col(o, color), label, (unsigned long long)off);
    for (u32 i = 0; i < 16; i++) {
        if (i < bytes.size) OutF(o, "%02x ", bytes.str[i]); else OutF(o, "   ");
    }
    OutF(o, " |");
    for (u32 i = 0; i < bytes.size && i < 16; i++) {
        u8 c = bytes.str[i];
        OutF(o, "%c", (c >= 32 && c < 127) ? c : '.');
    }
    OutF(o, "|%s%s\n", total > 16 ? " ..." : "", col(o, C_RESET));
}

internal void report_binary(Out *o, Repo *r, String8 path, Blob *a, Blob *b, b32 hex) {
    Arena *arena = o->arena;
    BinDiff d = BinDiff_Compute(arena, r, a, b);
    i64 delta = (i64)b->size - (i64)a->size;
    OutF(o, "%s%sbinary %.*s%s  %.*s -> %.*s (%s%.*s)\n", col(o, C_BOLD), col(o, C_CYAN), Str8Expand(path), col(o, C_RESET),
         Str8Expand(human(arena, a->size)), Str8Expand(human(arena, b->size)),
         delta < 0 ? "-" : "+", Str8Expand(human(arena, (u64)(delta < 0 ? -delta : delta))));
    if (a->exec != b->exec) OutF(o, "  mode:     %s -> %s\n", a->exec ? "755" : "644", b->exec ? "755" : "644");
    if (d.count == 0) { OutF(o, "\n"); return; }

    u64 shared = b->size - Min(b->size, d.ins);
    OutF(o, "  pattern:  %s\n", classify(&d, a->size, b->size));
    OutF(o, "  changed:  %s+%.*s%s added, %s-%.*s%s removed in %llu region%s%s\n",
         col(o, C_GREEN), Str8Expand(human(arena, d.ins)), col(o, C_RESET),
         col(o, C_RED), Str8Expand(human(arena, d.del)), col(o, C_RESET),
         (unsigned long long)d.count, d.count == 1 ? "" : "s", d.exact ? "" : " (some regions chunk-precise only)");
    OutF(o, "  shared:   %.2f%% of the new file is unchanged\n", b->size ? 100.0 * (f64)shared / (f64)b->size : 100.0);
    OutF(o, "  storage:  %.*s in %llu new chunk%s\n", Str8Expand(human(arena, d.new_chunk_bytes)),
         (unsigned long long)d.new_chunks, d.new_chunks == 1 ? "" : "s");

    /* entropy of what was added (sampled) says what kind of bytes they are */
    if (d.ins) {
        ArenaTemp t = ScratchGet(&arena, 1);
        String8List sample = {0};
        u64 budget = MB(1);
        for (u64 i = 0; i < d.count && budget; i++) {
            u64 take = Min(budget, d.v[i].b_len);
            Str8ListPush(t.arena, &sample, Blob_Read(t.arena, r, b, d.v[i].b_off, d.v[i].b_off + take));
            budget -= take;
        }
        String8 s = Str8ListJoin(t.arena, &sample, Str8Lit(""));
        f64 e = entropy(s);
        char const *hint = s.size < 64 ? "" : e > 7.9 ? " (random-looking: compressed or encrypted?)"
                         : e < 1.0 ? " (mostly one byte value: zeros or padding?)"
                         : e < 5.0 ? " (structured / text-like)" : "";
        OutF(o, "  entropy:  %.2f bits/byte in added bytes%s\n", e, hint);
        ScratchRelease(t);
    }
    if (a->size) OutF(o, "  old    %s%.*s%s\n", col(o, C_RED), Str8Expand(density_row(arena, &d, a->size, b_false, o->utf8)), col(o, C_RESET));
    if (b->size) OutF(o, "  new    %s%.*s%s\n", col(o, C_GREEN), Str8Expand(density_row(arena, &d, b->size, b_true, o->utf8)), col(o, C_RESET));
    String8 sh = shift_row(arena, &d, b->size, o->utf8);
    if (sh.size) OutF(o, "  shift  %s%.*s%s  %s%.*s at end\n", col(o, C_CYAN), Str8Expand(sh), col(o, C_RESET),
                      delta < 0 ? "-" : "+", Str8Expand(human(arena, (u64)(delta < 0 ? -delta : delta))));
    OutF(o, "  %s       0%*s%.*s  (%d cells, %.*s each; height ~ log bytes changed)%s\n", col(o, C_DIM), MAP_CELLS - 1, "",
         Str8Expand(human(arena, b->size ? b->size : a->size)), MAP_CELLS,
         Str8Expand(human(arena, (b->size ? b->size : a->size) / MAP_CELLS)), col(o, C_RESET));

    u64 show = Min(d.count, (u64)12);
    for (u64 i = 0; i < show; i++) {
        ByteHunk *h = &d.v[i];
        char const *kind = !h->a_len ? "insert" : !h->b_len ? "delete" : h->a_len == h->b_len ? "overwrite" : "replace";
        OutF(o, "  %s@ 0x%llx%s  %-9s", col(o, C_CYAN), (unsigned long long)h->b_off, col(o, C_RESET), kind);
        if (h->a_len) OutF(o, " -%.*s", Str8Expand(human(arena, h->a_len)));
        if (h->b_len) OutF(o, " +%.*s", Str8Expand(human(arena, h->b_len)));
        if (h->a_off != h->b_off) OutF(o, "  %s(old 0x%llx)%s", col(o, C_DIM), (unsigned long long)h->a_off, col(o, C_RESET));
        OutF(o, "\n");
        if (hex && i < 6) {
            ArenaTemp t = ScratchGet(&arena, 1);
            if (h->a_len) hex_line(o, "-", C_RED,   h->a_off, Blob_Read(t.arena, r, a, h->a_off, h->a_off + 16), h->a_len);
            if (h->b_len) hex_line(o, "+", C_GREEN, h->b_off, Blob_Read(t.arena, r, b, h->b_off, h->b_off + 16), h->b_len);
            ScratchRelease(t);
        }
    }
    if (d.count > show) OutF(o, "  ... %llu more regions\n", (unsigned long long)(d.count - show));
    OutF(o, "\n");
}

/* ------------------------------------------------------------------ */
/* text */

typedef struct { String8 *v; u64 *h; u64 count; b32 no_eol; } Lines;

internal Lines split_lines(Arena *arena, String8 s) {
    Lines l = {0};
    u64 n = 0;
    for (usize i = 0; i < s.size; i++) n += s.str[i] == '\n';
    n += s.size && s.str[s.size - 1] != '\n';
    l.v = PushArrayNoZero(arena, String8, n);
    l.h = PushArrayNoZero(arena, u64, n);
    while (s.size) {
        usize nl = Str8FindByte(s, '\n');
        String8 line = nl == STR8_NOT_FOUND ? s : Str8Prefix(s, nl + 1);
        if (nl == STR8_NOT_FOUND) l.no_eol = b_true;
        l.v[l.count] = line;
        l.h[l.count] = fnv64(line.str, line.size);
        l.count++;
        s = Str8Skip(s, line.size);
    }
    return l;
}

typedef struct { Lines *a, *b; } LineEqCtx;
internal b32 line_eq(void *p, u64 i, u64 j) {
    LineEqCtx *c = (LineEqCtx*)p;
    return c->a->h[i] == c->b->h[j] && Str8Match(c->a->v[i], c->b->v[j]);
}

internal void out_line(Out *o, char sign, char const *color, String8 line, b32 last_no_eol) {
    String8 body = (line.size && line.str[line.size - 1] == '\n') ? Str8Chop(line, 1) : line;
    OutF(o, "%s%c%.*s%s\n", col(o, color), sign, Str8Expand(body), col(o, C_RESET));
    if (last_no_eol) OutF(o, "\\ No newline at end of file\n");
}

internal void report_text(Out *o, String8 path, String8 ta, String8 tb, b32 a_present, b32 b_present,
                          u64 *added, u64 *removed, b32 print) {
    Arena *arena = o->arena;
    Lines la = split_lines(arena, ta), lb = split_lines(arena, tb);
    LineEqCtx ctx = { &la, &lb };
    DiffResult d = DiffSeq(arena, la.count, lb.count, line_eq, &ctx, MAX_D_TEXT);
    *added = *removed = 0;
    for (u64 i = 0; i < d.count; i++) { *added += d.v[i].b_hi - d.v[i].b_lo; *removed += d.v[i].a_hi - d.v[i].a_lo; }
    if (!print) return;

    OutF(o, "%s--- %s%.*s\n+++ %s%.*s%s\n", col(o, C_BOLD),
         a_present ? "a/" : "", Str8Expand(a_present ? path : Str8Lit("/dev/null")),
         b_present ? "b/" : "", Str8Expand(b_present ? path : Str8Lit("/dev/null")), col(o, C_RESET));
    /* group diff hunks whose context overlaps */
    for (u64 i = 0; i < d.count;) {
        u64 j = i;
        while (j + 1 < d.count && d.v[j + 1].a_lo - d.v[j].a_hi <= 2 * CONTEXT_LINES) j++;
        u64 a_lo = d.v[i].a_lo > CONTEXT_LINES ? d.v[i].a_lo - CONTEXT_LINES : 0;
        u64 b_lo = d.v[i].b_lo - (d.v[i].a_lo - a_lo);
        u64 a_hi = Min(la.count, d.v[j].a_hi + CONTEXT_LINES);
        u64 b_hi = d.v[j].b_hi + (a_hi - d.v[j].a_hi);
        OutF(o, "%s@@ -%llu,%llu +%llu,%llu @@%s\n", col(o, C_CYAN),
             (unsigned long long)(a_hi > a_lo ? a_lo + 1 : a_lo), (unsigned long long)(a_hi - a_lo),
             (unsigned long long)(b_hi > b_lo ? b_lo + 1 : b_lo), (unsigned long long)(b_hi - b_lo), col(o, C_RESET));
        u64 ai = a_lo;
        for (u64 k = i; k <= j; k++) {
            for (; ai < d.v[k].a_lo; ai++) out_line(o, ' ', "", la.v[ai], la.no_eol && ai + 1 == la.count);
            for (u64 x = d.v[k].a_lo; x < d.v[k].a_hi; x++) out_line(o, '-', C_RED, la.v[x], la.no_eol && x + 1 == la.count);
            for (u64 y = d.v[k].b_lo; y < d.v[k].b_hi; y++) out_line(o, '+', C_GREEN, lb.v[y], lb.no_eol && y + 1 == lb.count);
            ai = d.v[k].a_hi;
        }
        for (; ai < a_hi; ai++) out_line(o, ' ', "", la.v[ai], la.no_eol && ai + 1 == la.count);
        i = j + 1;
    }
    if (!d.complete) OutF(o, "%s(too many changes for a minimal diff; shown as one block)%s\n", col(o, C_DIM), col(o, C_RESET));
}

internal b32 looks_text(Arena *arena, Repo *r, Blob *b) {
    if (!b->present) return b_true;
    if (b->size > TEXT_MAX) return b_false;
    ArenaTemp t = ScratchGet(&arena, 1);
    String8 head = Blob_Read(t.arena, r, b, 0, TEXT_SNIFF);
    b32 text = Str8FindByte(head, 0) == STR8_NOT_FOUND;
    ScratchRelease(t);
    return text;
}

/* ------------------------------------------------------------------ */
/* command */

internal b32 utf8_locale(void) {
    String8 vars[] = { Str8Lit("LC_ALL"), Str8Lit("LC_CTYPE"), Str8Lit("LANG") };
    for (u32 i = 0; i < ArrayCount(vars); i++) {
        String8 v = OS_GetEnv(vars[i]);
        if (!v.size) continue;
        for (usize k = 0; k + 3 <= v.size; k++) {
            u8 a = v.str[k] | 32, b = v.str[k+1] | 32, c = v.str[k+2] | 32;
            if (a == 'u' && b == 't' && c == 'f') return b_true;
        }
        return b_false;
    }
    return b_false;
}

internal b32 path_selected(String8 path, String8 *filters, u32 n) {
    if (!n) return b_true;
    for (u32 i = 0; i < n; i++) {
        String8 f = filters[i];
        while (f.size > 1 && f.str[f.size - 1] == '/') f = Str8Chop(f, 1);
        if (Str8Match(f, Str8Lit(".")) || Str8Match(path, f)) return b_true;
        if (Str8HasPrefix(path, f) && path.size > f.size && path.str[f.size] == '/') return b_true;
    }
    return b_false;
}

internal Blob side_blob(Arena *arena, Repo *r, FileRef *f, b32 working) {
    Blob b = {0};
    if (!f) return b;
    if (working) {
        String8 abs = Str8PathJoin(arena, r->root, f->path);
        OS_Map map = OS_FileMap(abs);   /* unmapped at exit */
        if (!map.ok) OS_DieF("cannot read %.*s", Str8Expand(abs));
        b = Blob_FromBytes(map.data);
    } else {
        b = Blob_FromManifest(arena, r, f->manifest);
    }
    b.exec = f->exec;
    return b;
}

i32 Cmd_Diff(Arena *arena, String8 *args, u32 count) {
    String8 revs[2];
    u32 nrevs = 0, nfilters = 0;
    String8 *filters = PushArray(arena, String8, count + 1);
    b32 stat = b_false, hex = b_false, summary = b_false, after_dashes = b_false;
    for (u32 i = 0; i < count; i++) {
        String8 a = args[i];
        if (after_dashes)                          filters[nfilters++] = a;
        else if (Str8Match(a, Str8Lit("--")))      after_dashes = b_true;
        else if (Str8Match(a, Str8Lit("--stat")))  stat = b_true;
        else if (Str8Match(a, Str8Lit("--hex")))   hex = b_true;
        else if (Str8Match(a, Str8Lit("--summary"))) summary = b_true;
        else if (a.size && a.str[0] == '-')        OS_DieF("diff: unknown option '%.*s'", Str8Expand(a));
        else if (nrevs < 2)                        revs[nrevs++] = a;
        else OS_Die(Str8Lit("usage: gyt diff [<rev> [<rev>]] [--stat] [--hex] [--summary] [-- <path>...]"));
    }

    Repo *r = Repo_Open(arena);
    Head  h = Repo_Head(r);
    FileList old = {0}, new = {0};
    if (nrevs >= 1) {
        old = Repo_FlattenTree(r, Repo_ReadCommit(arena, r, Repo_Resolve(r, revs[0])).tree);
    } else if (h.has_commit) {
        old = Repo_FlattenTree(r, Repo_ReadCommit(arena, r, h.commit).tree);
    }
    b32 working = nrevs < 2;
    if (working) {
        new = Repo_ScanWorktree(r, b_false);
        Repo_AdoptManifests(new, old);
        Repo_SaveCache(r, new);
    } else {
        new = Repo_FlattenTree(r, Repo_ReadCommit(arena, r, Repo_Resolve(r, revs[1])).tree);
    }

    Out o = { arena, {0}, OS_IsTerminal(OS_STDOUT) && !OS_GetEnv(Str8Lit("NO_COLOR")).size, utf8_locale() };
    u64 files = 0, tot_add = 0, tot_del = 0;
    u64 i = 0, j = 0;
    while (i < old.count || j < new.count) {
        i32 c = (i == old.count) ? 1 : (j == new.count) ? -1 : Str8Cmp(old.v[i].path, new.v[j].path);
        FileRef *fa = c <= 0 ? &old.v[i] : 0;
        FileRef *fb = c >= 0 ? &new.v[j] : 0;
        if (c <= 0) i++;
        if (c >= 0) j++;
        String8 path = fa ? fa->path : fb->path;
        if (fa && fb && HashMatch(fa->content, fb->content) && fa->exec == fb->exec) continue;
        if (!path_selected(path, filters, nfilters)) continue;
        files++;

        Blob ba = side_blob(arena, r, fa, b_false);
        Blob bb = side_blob(arena, r, fb, working);
        char const *what = !fa ? "added" : !fb ? "deleted" : "modified";

        b32 text = !summary && looks_text(arena, r, &ba) && looks_text(arena, r, &bb);
        if (text) {
            String8 ta = Blob_Read(arena, r, &ba, 0, ba.size), tb = Blob_Read(arena, r, &bb, 0, bb.size);
            u64 add, del;
            if (!stat) {
                OutF(&o, "%sdiff %.*s (%s)%s\n", col(&o, C_BOLD), Str8Expand(path), what, col(&o, C_RESET));
                if (fa && fb && fa->exec != fb->exec) OutF(&o, "mode %s -> %s\n", fa->exec ? "755" : "644", fb->exec ? "755" : "644");
            }
            report_text(&o, path, ta, tb, ba.present, bb.present, &add, &del, !stat);
            if (!stat) OutF(&o, "\n");
            else OutF(&o, " %-40.*s | %s+%llu%s %s-%llu%s lines\n", Str8Expand(path), col(&o, C_GREEN), (unsigned long long)add,
                      col(&o, C_RESET), col(&o, C_RED), (unsigned long long)del, col(&o, C_RESET));
            tot_add += add; tot_del += del;
        } else if (stat) {
            BinDiff d = BinDiff_Compute(arena, r, &ba, &bb);
            OutF(&o, " %-40.*s | %s+%.*s%s %s-%.*s%s in %llu region%s (binary, %s)\n", Str8Expand(path),
                 col(&o, C_GREEN), Str8Expand(human(arena, d.ins)), col(&o, C_RESET),
                 col(&o, C_RED), Str8Expand(human(arena, d.del)), col(&o, C_RESET),
                 (unsigned long long)d.count, d.count == 1 ? "" : "s", classify(&d, ba.size, bb.size));
        } else if (!fa || !fb) {
            Blob *x = fa ? &ba : &bb;
            OutF(&o, "%s%sbinary %.*s%s  %s, %.*s\n\n", col(&o, C_BOLD), col(&o, C_CYAN), Str8Expand(path), col(&o, C_RESET),
                 what, Str8Expand(human(arena, x->size)));
        } else {
            report_binary(&o, r, path, &ba, &bb, hex);
        }
    }
    if (stat && files) {
        OutF(&o, " %llu file%s changed, %llu line insertions(+), %llu line deletions(-)\n",
             (unsigned long long)files, files == 1 ? "" : "s", (unsigned long long)tot_add, (unsigned long long)tot_del);
    }
    OS_Print(Str8ListJoin(arena, &o.list, Str8Lit("")));
    return 0;
}
