#include "gyt.h"

#include <math.h>    /* log2 for entropy */
#include <stdlib.h>  /* qsort */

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

#define TEXT_SNIFF      8000
#define REFINE_MAX      MB(32)     /* larger changed regions stay chunk-precise */
#define MERGE_GAP       8          /* hunks closer than this are shown as one */
#define MAP_CELLS       64
#define MAX_D_COARSE    4096
#define MAX_D_FINE      4096
#define MAX_D_TEXT      4096
#define CONTEXT_LINES   3

/* ------------------------------------------------------------------ */
/* blobs */

Blob Blob_FromBytes(String8 data) {
    Blob b = {0};
    b.present = b_true;
    b.size    = data.size;
    b.data    = data;
    return b;
}

Blob Blob_FromFile(Arena *arena, Repo *r, FileRef *f) {
    Blob b = {0};
    b.present = b_true;
    b.stored  = b_true;
    b.m       = Repo_FileManifest(arena, r, f->manifest, f->size, f->content);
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
    if (r->partial_remote.size) {                    /* a partial clone: the range's chunks in one fetch */
        ArenaTemp t = ScratchGet(&arena, 1);
        Hash *ids = PushArrayNoZero(t.arena, Hash, b->m.chunk_count + 1);
        u64 n = 0;
        for (u64 i = l; i < b->m.chunk_count && b->offs[i] < hi; i++) ids[n++] = b->m.chunks[i].id;
        Store_Prefetch(r, ids, n);
        ScratchRelease(t);
    }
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
    u64 *ka = PushArrayNoZero(scratch.arena, u64, pa.count + 1), *kb = PushArrayNoZero(scratch.arena, u64, pb.count + 1);
    for (u64 i = 0; i < pa.count; i++) ka[i] = pa.v[i].h;
    for (u64 j = 0; j < pb.count; j++) kb[j] = pb.v[j].h;
    DiffResult d = DiffSeqKeys(scratch.arena, ka, kb, pa.count, pb.count, piece_eq, &ctx, MAX_D_FINE);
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
    u64 *ka = PushArrayNoZero(scratch.arena, u64, ca.count + 1), *kb = PushArrayNoZero(scratch.arena, u64, cb.count + 1);
    for (u64 i = 0; i < ca.count; i++) MemCopy(&ka[i], ca.v[i].id.b, 8);
    for (u64 j = 0; j < cb.count; j++) MemCopy(&kb[j], cb.v[j].id.b, 8);
    DiffResult d = DiffSeqKeys(scratch.arena, ka, kb, ca.count, cb.count, chunk_eq, &ctx, MAX_D_COARSE);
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
    OutF(o, "      %s%s 0x%010llx  ", Out_Col(o, color), label, (unsigned long long)off);
    for (u32 i = 0; i < 16; i++) {
        if (i < bytes.size) OutF(o, "%02x ", bytes.str[i]); else OutF(o, "   ");
    }
    OutF(o, " |");
    for (u32 i = 0; i < bytes.size && i < 16; i++) {
        u8 c = bytes.str[i];
        OutF(o, "%c", (c >= 32 && c < 127) ? c : '.');
    }
    OutF(o, "|%s%s\n", total > 16 ? " ..." : "", Out_Col(o, C_RESET));
}

internal void report_binary(Out *o, Repo *r, Blob *a, Blob *b, b32 hex) {
    Arena *arena = o->arena;
    BinDiff d = BinDiff_Compute(arena, r, a, b);
    i64 delta = (i64)b->size - (i64)a->size;
    OutF(o, "binary: %.*s -> %.*s (%s%.*s)\n",
         Str8Expand(Fmt_Bytes(arena, a->size)), Str8Expand(Fmt_Bytes(arena, b->size)),
         delta < 0 ? "-" : "+", Str8Expand(Fmt_Bytes(arena, (u64)(delta < 0 ? -delta : delta))));
    if (d.count == 0) { OutF(o, "\n"); return; }

    u64 shared = b->size - Min(b->size, d.ins);
    OutF(o, "  pattern:  %s\n", classify(&d, a->size, b->size));
    OutF(o, "  changed:  %s+%.*s%s added, %s-%.*s%s removed in %llu region%s%s\n",
         Out_Col(o, C_GREEN), Str8Expand(Fmt_Bytes(arena, d.ins)), Out_Col(o, C_RESET),
         Out_Col(o, C_RED), Str8Expand(Fmt_Bytes(arena, d.del)), Out_Col(o, C_RESET),
         (unsigned long long)d.count, d.count == 1 ? "" : "s", d.exact ? "" : " (some regions chunk-precise only)");
    OutF(o, "  shared:   %.2f%% of the new file is unchanged\n", b->size ? 100.0 * (f64)shared / (f64)b->size : 100.0);
    OutF(o, "  storage:  %.*s in %llu new chunk%s\n", Str8Expand(Fmt_Bytes(arena, d.new_chunk_bytes)),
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
    if (a->size) OutF(o, "  old    %s%.*s%s\n", Out_Col(o, C_RED), Str8Expand(density_row(arena, &d, a->size, b_false, o->utf8)), Out_Col(o, C_RESET));
    if (b->size) OutF(o, "  new    %s%.*s%s\n", Out_Col(o, C_GREEN), Str8Expand(density_row(arena, &d, b->size, b_true, o->utf8)), Out_Col(o, C_RESET));
    String8 sh = shift_row(arena, &d, b->size, o->utf8);
    if (sh.size) OutF(o, "  shift  %s%.*s%s  %s%.*s at end\n", Out_Col(o, C_CYAN), Str8Expand(sh), Out_Col(o, C_RESET),
                      delta < 0 ? "-" : "+", Str8Expand(Fmt_Bytes(arena, (u64)(delta < 0 ? -delta : delta))));
    OutF(o, "  %s       0%*s%.*s  (%d cells, %.*s each; height ~ log bytes changed)%s\n", Out_Col(o, C_DIM), MAP_CELLS - 1, "",
         Str8Expand(Fmt_Bytes(arena, b->size ? b->size : a->size)), MAP_CELLS,
         Str8Expand(Fmt_Bytes(arena, (b->size ? b->size : a->size) / MAP_CELLS)), Out_Col(o, C_RESET));

    u64 show = Min(d.count, (u64)12);
    for (u64 i = 0; i < show; i++) {
        ByteHunk *h = &d.v[i];
        char const *kind = !h->a_len ? "insert" : !h->b_len ? "delete" : h->a_len == h->b_len ? "overwrite" : "replace";
        OutF(o, "  %s@ 0x%llx%s  %-9s", Out_Col(o, C_CYAN), (unsigned long long)h->b_off, Out_Col(o, C_RESET), kind);
        if (h->a_len) OutF(o, " -%.*s", Str8Expand(Fmt_Bytes(arena, h->a_len)));
        if (h->b_len) OutF(o, " +%.*s", Str8Expand(Fmt_Bytes(arena, h->b_len)));
        if (h->a_off != h->b_off) OutF(o, "  %s(old 0x%llx)%s", Out_Col(o, C_DIM), (unsigned long long)h->a_off, Out_Col(o, C_RESET));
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
    l.v = PushArrayNoZero(arena, String8, n + 1);
    l.h = PushArrayNoZero(arena, u64, n + 1);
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
    OutF(o, "%s%c%.*s%s\n", Out_Col(o, color), sign, Str8Expand(body), Out_Col(o, C_RESET));
    if (last_no_eol) OutF(o, "\\ No newline at end of file\n");
}

/* line diff; prints hunks when o != 0 */
internal void text_diff(Out *o, Arena *arena, String8 ta, String8 tb, u64 *added, u64 *removed) {
    Lines la = split_lines(arena, ta), lb = split_lines(arena, tb);
    LineEqCtx ctx = { &la, &lb };
    DiffResult d = DiffSeqKeys(arena, la.h, lb.h, la.count, lb.count, line_eq, &ctx, MAX_D_TEXT);
    *added = *removed = 0;
    for (u64 i = 0; i < d.count; i++) { *added += d.v[i].b_hi - d.v[i].b_lo; *removed += d.v[i].a_hi - d.v[i].a_lo; }
    if (!o) return;
    /* group diff hunks whose context overlaps */
    for (u64 i = 0; i < d.count;) {
        u64 j = i;
        while (j + 1 < d.count && d.v[j + 1].a_lo - d.v[j].a_hi <= 2 * CONTEXT_LINES) j++;
        u64 a_lo = d.v[i].a_lo > CONTEXT_LINES ? d.v[i].a_lo - CONTEXT_LINES : 0;
        u64 b_lo = d.v[i].b_lo - (d.v[i].a_lo - a_lo);
        u64 a_hi = Min(la.count, d.v[j].a_hi + CONTEXT_LINES);
        u64 b_hi = d.v[j].b_hi + (a_hi - d.v[j].a_hi);
        u64 al = a_hi - a_lo, bl = b_hi - b_lo;
        /* git omits ",1" counts */
        String8 ra = al == 1 ? Str8F(arena, "%llu", (unsigned long long)(a_lo + 1))
                             : Str8F(arena, "%llu,%llu", (unsigned long long)(al ? a_lo + 1 : a_lo), (unsigned long long)al);
        String8 rb = bl == 1 ? Str8F(arena, "%llu", (unsigned long long)(b_lo + 1))
                             : Str8F(arena, "%llu,%llu", (unsigned long long)(bl ? b_lo + 1 : b_lo), (unsigned long long)bl);
        OutF(o, "%s@@ -%.*s +%.*s @@%s\n", Out_Col(o, C_CYAN), Str8Expand(ra), Str8Expand(rb), Out_Col(o, C_RESET));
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
}

internal b32 sniff_text(Arena *arena, Repo *r, Blob *b) {
    if (!b->present) return b_true;
    if (b->size > r->big_file) return b_false;
    ArenaTemp t = ScratchGet(&arena, 1);
    String8 head = Blob_Read(t.arena, r, b, 0, TEXT_SNIFF);
    b32 text = Str8FindByte(head, 0) == STR8_NOT_FOUND;
    ScratchRelease(t);
    return text;
}

/* what the attributes say: 1 text, 0 binary, -1 undecided (sniff) */
internal i32 text_attr(Repo *r, String8 path) {
    AttrValue dv = Attr_Get(r, path, Str8Lit("diff"));
    if (dv.state == Attr_Unset) return 0;
    if (dv.state == Attr_Set) return 1;
    AttrValue tv = Attr_Get(r, path, Str8Lit("text"));
    if (tv.state == Attr_Unset) return 0;
    if (tv.state == Attr_Set) return 1;
    return -1;
}

/* attributes first (diff, -diff, binary, text, -text), then a NUL sniff */
internal b32 is_text(Arena *arena, Repo *r, String8 path, Blob *a, Blob *b) {
    i32 at = text_attr(r, path);
    if (at >= 0) return at;
    return sniff_text(arena, r, a) && sniff_text(arena, r, b);
}

/* the sniff on bytes already read */
internal b32 sniff_data(Repo *r, Blob *b, String8 data) {
    if (!b->present) return b_true;
    if (b->size > r->big_file) return b_false;
    return Str8FindByte(Str8Prefix(data, Min(data.size, (usize)TEXT_SNIFF)), 0) == STR8_NOT_FOUND;
}

b32 Diff_IsText(Arena *arena, Repo *r, String8 path, Blob *a, Blob *b) { return is_text(arena, r, path, a, b); }

/* ------------------------------------------------------------------ */
/* changes between file lists */

b32 File_Same(FileRef *a, FileRef *b) { return HashMatch(a->content, b->content) && a->exec == b->exec; }

b32 File_SameOpt(FileRef *a, FileRef *b) { return (!a || !b) ? a == b : File_Same(a, b); }

String8 Change_Path(Change *c) { return c->b ? c->b->path : c->a->path; }

internal int change_cmp(void const *x, void const *y) {
    Change *a = (Change*)x, *b = (Change*)y;
    return Str8Cmp(Change_Path(a), Change_Path(b));
}

Changes Changes_Compute(Arena *arena, FileList a, FileList b, b32 renames, Pathspec *ps) {
    Changes ch = {0};
    ch.v = PushArrayNoZero(arena, Change, a.count + b.count + 1);
    u64 i = 0, j = 0;
    while (i < a.count || j < b.count) {
        i32 c = (i == a.count) ? 1 : (j == b.count) ? -1 : Str8Cmp(a.v[i].path, b.v[j].path);
        FileRef *fa = c <= 0 ? &a.v[i] : 0, *fb = c >= 0 ? &b.v[j] : 0;
        if (c <= 0) i++;
        if (c >= 0) j++;
        if (fa && fb && File_Same(fa, fb)) continue;
        if (ps && !Pathspec_Match(ps, fa ? fa->path : fb->path)) continue;
        ch.v[ch.count++] = (Change){ fa && fb ? Ch_Mod : fa ? Ch_Del : Ch_Add, fa, fb, 0 };
    }
    if (renames) {
        /* exact renames: a deletion and an addition with the same (non-empty) content */
        u64 dels = 0, adds = 0;
        for (u64 k = 0; k < ch.count; k++) { dels += ch.v[k].kind == Ch_Del; adds += ch.v[k].kind == Ch_Add; }
        if (dels && adds && dels * adds <= 4000000ull) {
            for (u64 d = 0; d < ch.count; d++) {
                if (ch.v[d].kind != Ch_Del || !ch.v[d].a->size) continue;
                for (u64 k = 0; k < ch.count; k++) {
                    if (ch.v[k].kind != Ch_Add || !HashMatch(ch.v[k].b->content, ch.v[d].a->content)) continue;
                    ch.v[k].kind  = Ch_Ren;
                    ch.v[k].a     = ch.v[d].a;
                    ch.v[k].score = RENAME_MAX_SCORE;
                    ch.v[d].kind = 0;                 /* consumed */
                    break;
                }
            }
            u64 w = 0;
            for (u64 k = 0; k < ch.count; k++) if (ch.v[k].kind) ch.v[w++] = ch.v[k];
            ch.count = w;
        }
        qsort(ch.v, ch.count, sizeof(Change), change_cmp);
    }
    return ch;
}

/* ------------------------------------------------------------------ */
/* rendering, in git's formats */


internal Blob side_blob(Arena *arena, Repo *r, FileRef *f, b32 working) {
    Blob b = {0};
    if (!f) return b;
    if (working) {
        String8 abs = Str8PathJoin(arena, r->root, f->path);
        OS_Map map = OS_FileMap(abs);   /* unmapped at exit */
        if (!map.ok) OS_DieF("cannot read %.*s", Str8Expand(abs));
        b = Blob_FromBytes(map.data);
    } else {
        b = Blob_FromFile(arena, r, f);
    }
    b.exec = f->exec;
    return b;
}

/* ------------------------------------------------------------------ */
/* renames by similarity, like git's diffcore-rename
 *
 * Score (0..RENAME_MAX_SCORE): bytes the two files share / the bigger
 * size. For files up to SIM_SPAN_MAX that is git's measure exactly: cut
 * each file after every newline or 64 bytes, hash the pieces, and count,
 * per hash, the bytes both files have. Bigger files (gyt's usual case) are
 * compared by their content-defined chunks instead, straight from the
 * manifests, without reading them: an edit leaves most chunks shared.
 *
 * Matching, as git: first files whose basename is unique among the
 * remaining deletions and additions and that are at least 75% similar;
 * then every remaining pair at >= 50%, best first (same basename wins a
 * tie), each file used once. Skipped when deletions x additions exceed
 * RENAME_LIMIT squared, like diff.renameLimit. */

#define SIM_SPAN_MAX   MB(8)
#define SIM_HASHBASE   107927
#define RENAME_MIN     (RENAME_MAX_SCORE / 2)
#define RENAME_BASE    (RENAME_MIN + (RENAME_MAX_SCORE - RENAME_MIN) / 2)
#define RENAME_LIMIT   1000

u32 Rename_Percent(u32 score) { return (u32)((u64)score * 100 / RENAME_MAX_SCORE); }

typedef struct { u32 h; u32 cnt; } Span;
typedef struct {
    b32       ready, big;
    u64       size;
    Span     *span;   u64 nspan;     /* small: sorted by hash, counts merged */
    ChunkRef *chunks; u64 nchunks;   /* big: sorted by id */
    String8   base;                  /* basename */
} SimInfo;

internal int span_cmp(void const *x, void const *y) {
    u32 a = ((Span const*)x)->h, b = ((Span const*)y)->h;
    return a < b ? -1 : a > b;
}
internal int chunkref_cmp(void const *x, void const *y) { return MemCmp(((ChunkRef const*)x)->id.b, ((ChunkRef const*)y)->id.b, 32); }

/* git's hash_chars(): pieces end at '\n' or after 64 bytes; text drops CR before LF */
internal void span_table(Arena *arena, String8 d, SimInfo *si) {
    b32 text = Str8FindByte(Str8Prefix(d, Min(d.size, (usize)TEXT_SNIFF)), 0) == STR8_NOT_FOUND;
    Span *v = PushArrayNoZero(arena, Span, d.size / 1 + 1);
    u64 n = 0;
    u32 acc1 = 0, acc2 = 0, len = 0;
    for (usize i = 0; i < d.size; i++) {
        u32 c = d.str[i];
        u32 old1 = acc1;
        if (text && c == '\r' && i + 1 < d.size && d.str[i + 1] == '\n') continue;
        acc1 = (acc1 << 7) ^ (acc2 >> 25);
        acc2 = (acc2 << 7) ^ (old1 >> 25);
        acc1 += c;
        if (++len < 64 && c != '\n') continue;
        v[n++] = (Span){ (acc1 + acc2 * 0x61) % SIM_HASHBASE, len };
        len = 0; acc1 = acc2 = 0;
    }
    if (len) v[n++] = (Span){ (acc1 + acc2 * 0x61) % SIM_HASHBASE, len };
    qsort(v, n, sizeof(Span), span_cmp);
    u64 w = 0;
    for (u64 k = 0; k < n; k++) {
        if (w && v[w - 1].h == v[k].h) v[w - 1].cnt += v[k].cnt;
        else v[w++] = v[k];
    }
    si->span = v; si->nspan = w;
}

internal void sim_prepare(Arena *arena, Repo *r, FileRef *f, b32 working, SimInfo *si) {
    if (si->ready) return;
    si->ready = b_true;
    si->size = f->size;
    usize slash = Str8FindByteRev(f->path, '/');
    si->base = slash == STR8_NOT_FOUND ? f->path : Str8Skip(f->path, slash + 1);
    Blob b = side_blob(arena, r, f, working);
    si->size = b.size;
    if (b.size <= SIM_SPAN_MAX) {
        span_table(arena, Blob_Read(arena, r, &b, 0, b.size), si);
    } else {
        si->big = b_true;
        ChunkSeq cs = chunk_seq(arena, r, &b);
        si->chunks = PushArrayNoZero(arena, ChunkRef, cs.count + 1);
        MemCopy(si->chunks, cs.v, sizeof(ChunkRef) * cs.count);
        si->nchunks = cs.count;
        qsort(si->chunks, si->nchunks, sizeof(ChunkRef), chunkref_cmp);
    }
}

/* git's estimate_similarity(): 0 if the sizes alone rule it out */
internal u32 sim_score(SimInfo *a, SimInfo *b) {
    u64 max = Max(a->size, b->size), min = Min(a->size, b->size);
    if (!max || max * (RENAME_MAX_SCORE - RENAME_MIN) < (max - min) * RENAME_MAX_SCORE) return 0;
    u64 shared = 0;
    if (a->big || b->big) {
        if (!a->big || !b->big) return 0;
        for (u64 i = 0, j = 0; i < a->nchunks && j < b->nchunks;) {
            i32 c = MemCmp(a->chunks[i].id.b, b->chunks[j].id.b, 32);
            if (c < 0) i++;
            else if (c > 0) j++;
            else { shared += a->chunks[i].len; i++; j++; }
        }
    } else {
        for (u64 i = 0, j = 0; i < a->nspan && j < b->nspan;) {
            if (a->span[i].h < b->span[j].h) i++;
            else if (a->span[i].h > b->span[j].h) j++;
            else { shared += Min(a->span[i].cnt, b->span[j].cnt); i++; j++; }
        }
    }
    return (u32)(shared * RENAME_MAX_SCORE / max);
}

typedef struct { u32 score; b32 same_base; u32 dst, src; } SimPair;

internal int simpair_cmp(void const *x, void const *y) {
    SimPair const *a = (SimPair const*)x, *b = (SimPair const*)y;
    if (a->score != b->score) return a->score > b->score ? -1 : 1;
    if (a->same_base != b->same_base) return a->same_base ? -1 : 1;
    if (a->dst != b->dst) return a->dst < b->dst ? -1 : 1;
    return a->src < b->src ? -1 : a->src > b->src;
}

void Changes_Similar(Arena *arena, Repo *r, Changes *ch, b32 a_work, b32 b_work) {
    ArenaTemp t = ScratchGet(&arena, 1);
    u32 *dels = PushArrayNoZero(t.arena, u32, ch->count + 1), *adds = PushArrayNoZero(t.arena, u32, ch->count + 1);
    u32 nd = 0, na = 0;
    for (u64 k = 0; k < ch->count; k++) {
        Change *c = &ch->v[k];
        if (c->kind == Ch_Del && c->a->size) dels[nd++] = (u32)k;
        if (c->kind == Ch_Add && c->b->size) adds[na++] = (u32)k;
    }
    if (!nd || !na || (u64)nd * na > (u64)RENAME_LIMIT * RENAME_LIMIT) { ScratchRelease(t); return; }
    SimInfo *ds = PushArray(t.arena, SimInfo, nd), *as = PushArray(t.arena, SimInfo, na);
    b32 *d_used = PushArray(t.arena, b32, nd), *a_used = PushArray(t.arena, b32, na);
    u32 *a_src = PushArrayNoZero(t.arena, u32, na), *a_score = PushArrayNoZero(t.arena, u32, na);
    for (u32 i = 0; i < nd; i++) {
        String8 p = ch->v[dels[i]].a->path;
        usize sl = Str8FindByteRev(p, '/');
        ds[i].base = sl == STR8_NOT_FOUND ? p : Str8Skip(p, sl + 1);
        ds[i].size = ch->v[dels[i]].a->size;
    }
    for (u32 j = 0; j < na; j++) {
        String8 p = ch->v[adds[j]].b->path;
        usize sl = Str8FindByteRev(p, '/');
        as[j].base = sl == STR8_NOT_FOUND ? p : Str8Skip(p, sl + 1);
        as[j].size = ch->v[adds[j]].b->size;
    }
    /* 1: unique basenames on both sides, at the higher threshold */
    for (u32 i = 0; i < nd; i++) {
        u32 same_d = 0, same_a = 0, hit = 0;
        for (u32 k = 0; k < nd; k++) same_d += Str8Match(ds[k].base, ds[i].base);
        for (u32 k = 0; k < na; k++) if (Str8Match(as[k].base, ds[i].base)) { same_a++; hit = k; }
        if (same_d != 1 || same_a != 1) continue;
        sim_prepare(t.arena, r, ch->v[dels[i]].a, a_work, &ds[i]);
        sim_prepare(t.arena, r, ch->v[adds[hit]].b, b_work, &as[hit]);
        u32 sc = sim_score(&ds[i], &as[hit]);
        if (sc < RENAME_BASE) continue;
        d_used[i] = a_used[hit] = b_true;
        a_src[hit] = i; a_score[hit] = sc;
    }
    /* 2: every remaining pair, best first */
    SimPair *pairs = PushArrayNoZero(t.arena, SimPair, (u64)nd * na + 1);
    u64 np = 0;
    for (u32 j = 0; j < na; j++) {
        if (a_used[j]) continue;
        for (u32 i = 0; i < nd; i++) {
            if (d_used[i]) continue;
            u64 mx = Max(ds[i].size, as[j].size), mn = Min(ds[i].size, as[j].size);
            if (mx * (RENAME_MAX_SCORE - RENAME_MIN) < (mx - mn) * RENAME_MAX_SCORE) continue;   /* before reading anything */
            sim_prepare(t.arena, r, ch->v[dels[i]].a, a_work, &ds[i]);
            sim_prepare(t.arena, r, ch->v[adds[j]].b, b_work, &as[j]);
            u32 sc = sim_score(&ds[i], &as[j]);
            if (sc >= RENAME_MIN) pairs[np++] = (SimPair){ sc, Str8Match(ds[i].base, as[j].base), j, i };
        }
    }
    qsort(pairs, np, sizeof(SimPair), simpair_cmp);
    for (u64 k = 0; k < np; k++) {
        SimPair *p = &pairs[k];
        if (a_used[p->dst] || d_used[p->src]) continue;
        a_used[p->dst] = d_used[p->src] = b_true;
        a_src[p->dst] = p->src; a_score[p->dst] = p->score;
    }
    /* apply: the addition becomes the rename, the deletion goes */
    b32 any = b_false;
    for (u32 j = 0; j < na; j++) {
        if (!a_used[j]) continue;
        Change *add = &ch->v[adds[j]], *del = &ch->v[dels[a_src[j]]];
        add->kind  = Ch_Ren;
        add->a     = del->a;
        add->score = a_score[j];
        del->kind  = 0;
        any = b_true;
    }
    if (any) {
        u64 w = 0;
        for (u64 k = 0; k < ch->count; k++) if (ch->v[k].kind) ch->v[w++] = ch->v[k];
        ch->count = w;
        qsort(ch->v, ch->count, sizeof(Change), change_cmp);
    }
    ScratchRelease(t);
}

internal char const *mode_str(FileRef *f) { return f->exec ? "100755" : "100644"; }

/* "dir/{a => b}" like git's rename display */
String8 Diff_RenameName(Arena *arena, String8 a, String8 b) {
    usize pre = 0;
    for (usize i = 0; i < Min(a.size, b.size) && a.str[i] == b.str[i]; i++) if (a.str[i] == '/') pre = i + 1;
    usize suf = 0;
    for (usize i = 1; i <= Min(a.size, b.size) - pre && a.str[a.size - i] == b.str[b.size - i]; i++) if (a.str[a.size - i] == '/') suf = i;
    if (!pre && !suf) return Str8F(arena, "%.*s => %.*s", Str8Expand(a), Str8Expand(b));
    return Str8F(arena, "%.*s{%.*s => %.*s}%.*s", (int)pre, (char*)a.str,
                 Str8Expand(Str8Substr(a, pre, a.size - suf)), Str8Expand(Str8Substr(b, pre, b.size - suf)),
                 (int)suf, (char*)(a.str + a.size - suf));
}

typedef struct { u64 ins, del; b32 binary; u64 a_size, b_size; } FileStat;

internal FileStat file_stat(Arena *arena, Repo *r, Change *c, DiffOpts *opts) {
    FileStat fs = {0};
    ArenaTemp t = ScratchGet(&arena, 1);
    Blob ba = side_blob(t.arena, r, c->a, opts->a_work), bb = side_blob(t.arena, r, c->b, opts->b_work);
    fs.a_size = ba.size; fs.b_size = bb.size;
    if (c->kind == Ch_Ren && HashMatch(c->a->content, c->b->content)) { ScratchRelease(t); return fs; }
    /* text or binary: the attributes, else a sniff. Small files are read
     * once and sniffed from what was read (sniffing first read every small
     * file twice); bigger ones are sniffed first, so a binary isn't read
     * whole for nothing. */
    i32 text = text_attr(r, Change_Path(c));
    String8 da = {0}, db = {0};
    b32 have = b_false;
    if (text < 0 && ba.size <= MB(1) && bb.size <= MB(1)) {
        da = Blob_Read(t.arena, r, &ba, 0, ba.size);
        db = Blob_Read(t.arena, r, &bb, 0, bb.size);
        have = b_true;
        text = sniff_data(r, &ba, da) && sniff_data(r, &bb, db);
    } else if (text < 0) {
        text = sniff_text(t.arena, r, &ba) && sniff_text(t.arena, r, &bb);
    }
    if (!text) {
        fs.binary = b_true;
    } else {
        if (!have) { da = Blob_Read(t.arena, r, &ba, 0, ba.size); db = Blob_Read(t.arena, r, &bb, 0, bb.size); }
        text_diff(0, t.arena, da, db, &fs.ins, &fs.del);
    }
    ScratchRelease(t);
    return fs;
}

DiffTotals Diff_Totals(Arena *arena, Repo *r, Changes ch, DiffOpts *opts) {
    DiffTotals t = {0};
    t.files = ch.count;
    for (u64 i = 0; i < ch.count; i++) {
        FileStat fs = file_stat(arena, r, &ch.v[i], opts);
        t.ins += fs.ins; t.del += fs.del;
    }
    return t;
}

String8 Diff_TotalsLine(Arena *arena, DiffTotals t) {
    String8List l = {0};
    Str8ListPushF(arena, &l, " %llu file%s changed", (unsigned long long)t.files, t.files == 1 ? "" : "s");
    if (t.ins || !t.del) Str8ListPushF(arena, &l, ", %llu insertion%s(+)", (unsigned long long)t.ins, t.ins == 1 ? "" : "s");
    if (t.del || !t.ins) Str8ListPushF(arena, &l, ", %llu deletion%s(-)", (unsigned long long)t.del, t.del == 1 ? "" : "s");
    return Str8ListJoin(arena, &l, Str8Lit(""));
}

internal void render_stat(Out *o, Repo *r, Changes ch, DiffOpts *opts) {
    Arena *arena = o->arena;
    FileStat *fs = PushArrayNoZero(arena, FileStat, ch.count + 1);
    String8 *names = PushArrayNoZero(arena, String8, ch.count + 1);
    u64 name_w = 0, max_change = 0, ins = 0, del = 0;
    for (u64 i = 0; i < ch.count; i++) {
        Change *c = &ch.v[i];
        fs[i] = file_stat(arena, r, c, opts);
        names[i] = Repo_ShowPath(arena, r, Change_Path(c));
        if (c->kind == Ch_Ren) names[i] = Diff_RenameName(arena, Repo_ShowPath(arena, r, c->a->path), names[i]);
        name_w = Max(name_w, names[i].size);
        max_change = Max(max_change, fs[i].ins + fs[i].del);
        ins += fs[i].ins; del += fs[i].del;
    }
    u64 count_w = 1;
    for (u64 m = max_change; m >= 10; m /= 10) count_w++;
    b32 any_bin = b_false;
    for (u64 i = 0; i < ch.count; i++) any_bin |= fs[i].binary;
    if (any_bin && count_w < 3) count_w = 3;              /* room for "Bin" */
    i64 graph_w = 80 - (i64)name_w - (i64)count_w - 4;
    if (graph_w < 10) graph_w = 10;
    for (u64 i = 0; i < ch.count; i++) {
        if (fs[i].binary) {
            OutF(o, " %-*.*s | %*s %llu -> %llu bytes\n", (int)name_w, Str8Expand(names[i]), (int)count_w, "Bin",
                 (unsigned long long)fs[i].a_size, (unsigned long long)fs[i].b_size);
            continue;
        }
        u64 n = fs[i].ins + fs[i].del, pi = fs[i].ins, pd = fs[i].del;
        if (max_change > (u64)graph_w) {                   /* scale the bar, keep at least one mark */
            pi = (fs[i].ins * (u64)graph_w + max_change - 1) / max_change;
            pd = (fs[i].del * (u64)graph_w + max_change - 1) / max_change;
        }
        String8 plus = Str8F(arena, "%.*s", (int)pi, "++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++");
        String8 minus = Str8F(arena, "%.*s", (int)pd, "--------------------------------------------------------------------------------");
        if (!n) { OutF(o, " %-*.*s | %*llu\n", (int)name_w, Str8Expand(names[i]), (int)count_w, 0ull); continue; }   /* git: no trailing space */
        OutF(o, " %-*.*s | %*llu %s%.*s%s%s%.*s%s\n", (int)name_w, Str8Expand(names[i]), (int)count_w, (unsigned long long)n,
             Out_Col(o, C_GREEN), Str8Expand(plus), Out_Col(o, C_RESET), Out_Col(o, C_RED), Str8Expand(minus), Out_Col(o, C_RESET));
    }
    DiffTotals t = { ch.count, ins, del };
    OutF(o, "%.*s\n", Str8Expand(Diff_TotalsLine(arena, t)));
}

internal String8 ab_path(Arena *arena, char const *side, String8 path) {
    return Path_Quote(arena, Str8F(arena, "%s/%.*s", side, Str8Expand(path)));
}

internal void render_patch(Out *o, Repo *r, Change *c, DiffOpts *opts) {
    Arena *arena = o->arena;
    String8 ap = c->a ? c->a->path : c->b->path, bp = c->b ? c->b->path : c->a->path;
    OutF(o, "%sdiff --git %.*s %.*s%s\n", Out_Col(o, C_BOLD), Str8Expand(ab_path(arena, "a", ap)), Str8Expand(ab_path(arena, "b", bp)), Out_Col(o, C_RESET));
    b32 same_content = c->a && c->b && HashMatch(c->a->content, c->b->content);
    if (c->kind == Ch_Add) OutF(o, "%snew file mode %s%s\n", Out_Col(o, C_BOLD), mode_str(c->b), Out_Col(o, C_RESET));
    if (c->kind == Ch_Del) OutF(o, "%sdeleted file mode %s%s\n", Out_Col(o, C_BOLD), mode_str(c->a), Out_Col(o, C_RESET));
    if (c->a && c->b && c->a->exec != c->b->exec) OutF(o, "%sold mode %s\nnew mode %s%s\n", Out_Col(o, C_BOLD), mode_str(c->a), mode_str(c->b), Out_Col(o, C_RESET));
    if (c->kind == Ch_Ren) {
        OutF(o, "%ssimilarity index %u%%\nrename from %.*s\nrename to %.*s%s\n", Out_Col(o, C_BOLD), Rename_Percent(c->score),
             Str8Expand(Path_Quote(arena, ap)), Str8Expand(Path_Quote(arena, bp)), Out_Col(o, C_RESET));
    }
    if (same_content) return;
    String8 ha = c->a ? Hash_Short(arena, c->a->content) : Str8Lit("0000000");
    String8 hb = c->b ? Hash_Short(arena, c->b->content) : Str8Lit("0000000");
    if (c->a && c->b && c->a->exec == c->b->exec) OutF(o, "%sindex %.*s..%.*s %s%s\n", Out_Col(o, C_BOLD), Str8Expand(ha), Str8Expand(hb), mode_str(c->b), Out_Col(o, C_RESET));
    else OutF(o, "%sindex %.*s..%.*s%s\n", Out_Col(o, C_BOLD), Str8Expand(ha), Str8Expand(hb), Out_Col(o, C_RESET));

    ArenaTemp t = ScratchGet(&arena, 1);
    Blob ba = side_blob(t.arena, r, c->a, opts->a_work), bb = side_blob(t.arena, r, c->b, opts->b_work);
    b32 text = !opts->force_binary && is_text(t.arena, r, Change_Path(c), &ba, &bb);
    if (text) {
        OutF(o, "%s--- %.*s\n+++ %.*s%s\n", Out_Col(o, C_BOLD),
             Str8Expand(c->a ? ab_path(arena, "a", ap) : Str8Lit("/dev/null")),
             Str8Expand(c->b ? ab_path(arena, "b", bp) : Str8Lit("/dev/null")), Out_Col(o, C_RESET));
        u64 add, del;
        text_diff(o, t.arena, Blob_Read(t.arena, r, &ba, 0, ba.size), Blob_Read(t.arena, r, &bb, 0, bb.size), &add, &del);
    } else if (c->a && c->b) {
        report_binary(o, r, &ba, &bb, opts->hex);
    } else {
        OutF(o, "binary: %s, %.*s\n", c->a ? "deleted" : "new file", Str8Expand(Fmt_Bytes(arena, (c->a ? &ba : &bb)->size)));
    }
    ScratchRelease(t);
}

void Diff_Render(Out *o, Repo *r, Changes ch, DiffOpts *opts) {
    Arena *arena = o->arena;
    if (opts->name_only) {
        for (u64 i = 0; i < ch.count; i++) OutF(o, "%.*s\n", Str8Expand(Path_Quote(arena, Repo_ShowPath(arena, r, Change_Path(&ch.v[i])))));
        return;
    }
    if (opts->name_status) {
        for (u64 i = 0; i < ch.count; i++) {
            Change *c = &ch.v[i];
            if (c->kind == Ch_Ren) OutF(o, "R%03u\t%.*s\t%.*s\n", Rename_Percent(c->score), Str8Expand(Path_Quote(arena, Repo_ShowPath(arena, r, c->a->path))),
                                        Str8Expand(Path_Quote(arena, Repo_ShowPath(arena, r, c->b->path))));
            else OutF(o, "%c\t%.*s\n", (char)c->kind, Str8Expand(Path_Quote(arena, Repo_ShowPath(arena, r, Change_Path(c)))));
        }
        return;
    }
    if (opts->stat) render_stat(o, r, ch, opts);
    if (opts->patch) {
        if (opts->stat && ch.count) OutF(o, "\n");
        for (u64 i = 0; i < ch.count; i++) render_patch(o, r, &ch.v[i], opts);
    }
}

/* ------------------------------------------------------------------ */
/* gyt diff [--cached] [<rev> [<rev>] | <a>..<b> | <a>...<b>] [-- <path>...] */

i32 Cmd_Diff(Arena *arena, String8 *args, u32 count) {
    String8 revs[2];
    u32 nrevs = 0, first_path = count;
    DiffOpts opts = { .patch = b_true };
    b32 cached = b_false, exit_code = b_false, quiet = b_false;
    for (u32 i = 0; i < count; i++) {
        String8 a = args[i];
        if (Str8Match(a, Str8Lit("--"))) { first_path = i + 1; break; }
        if (Str8Match(a, Str8Lit("--cached")) || Str8Match(a, Str8Lit("--staged"))) cached = b_true;
        else if (Str8Match(a, Str8Lit("--stat")))        { opts.stat = b_true; opts.patch = b_false; }
        else if (Str8Match(a, Str8Lit("-p")) || Str8Match(a, Str8Lit("--patch"))) opts.patch = b_true;
        else if (Str8Match(a, Str8Lit("--patch-with-stat"))) { opts.patch = b_true; opts.stat = b_true; }
        else if (Str8Match(a, Str8Lit("--name-only")))   opts.name_only = b_true;
        else if (Str8Match(a, Str8Lit("--name-status"))) opts.name_status = b_true;
        else if (Str8Match(a, Str8Lit("--hex")))         opts.hex = b_true;
        else if (Str8Match(a, Str8Lit("--summary")))     opts.force_binary = b_true;
        else if (Str8Match(a, Str8Lit("--exit-code")))   exit_code = b_true;
        else if (Str8Match(a, Str8Lit("--quiet")))       { quiet = b_true; exit_code = b_true; }
        else if (a.size && a.str[0] == '-')              OS_DieF("unknown option '%.*s'", Str8Expand(a));
        else if (nrevs < 2)                              revs[nrevs++] = a;
        else OS_Die(Str8Lit("usage: gyt diff [--cached] [<rev> [<rev>]] [--stat] [--name-only] [--name-status] [-- <path>...]"));
    }

    Repo *r = Repo_Open(arena);
    Pathspec ps = Pathspec_Make(arena, r, args + first_path, count > first_path ? count - first_path : 0);

    /* a..b and a...b */
    if (nrevs == 1) {
        usize dots = Str8FindSubstr(revs[0], Str8Lit(".."));
        if (dots != STR8_NOT_FOUND) {
            b32 three = dots + 2 < revs[0].size && revs[0].str[dots + 2] == '.';
            String8 lhs = Str8Prefix(revs[0], dots), rhs = Str8Skip(revs[0], dots + (three ? 3 : 2));
            Hash ha = Repo_Resolve(r, lhs.size ? lhs : Str8Lit("HEAD")), hb = Repo_Resolve(r, rhs.size ? rhs : Str8Lit("HEAD"));
            if (three && !Repo_MergeBase(r, ha, hb, &ha)) OS_DieF("%.*s: no merge base", Str8Expand(revs[0]));
            revs[0] = HashToHex(arena, ha);
            revs[1] = HashToHex(arena, hb);
            nrevs = 2;
        }
    }

    FileList a = {0}, b = {0};
    if (cached) {
        if (nrevs > 1) OS_Die(Str8Lit("--cached takes at most one revision"));
        if (r->bare) OS_Die(Str8Lit("this operation must be run in a work tree"));
        Head h = Repo_Head(r);
        if (nrevs == 1) a = Repo_CommitFiles(r, Repo_Resolve(r, revs[0]));
        else if (h.has_commit) a = Repo_CommitFiles(r, h.commit);
        Index_Load(r);
        b = r->index;
    } else if (nrevs == 2) {
        /* only the files that differ: identical subtrees aren't read */
        Hash ta = Repo_ReadCommit(arena, r, Repo_Resolve(r, revs[0])).tree;
        Hash tb = Repo_ReadCommit(arena, r, Repo_Resolve(r, revs[1])).tree;
        Repo_TreeDiffFiles(r, ta, tb, &a, &b);
    } else {
        if (r->bare) OS_Die(Str8Lit("this operation must be run in a work tree"));
        ScanOpts so = { .untracked = b_false };
        WorkState ws = Repo_State(r, so);
        a = nrevs == 1 ? Repo_CommitFiles(r, Repo_Resolve(r, revs[0])) : ws.index;
        b = ws.work;
        opts.b_work = b_true;
    }

    Changes ch = Changes_Compute(arena, a, b, b_true, &ps);
    Changes_Similar(arena, r, &ch, b_false, opts.b_work);
    if (!quiet && ch.count) {
        Out o = Out_Make(arena, r);
        if (opts.patch) Out_StartPager(arena, r);
        Diff_Render(&o, r, ch, &opts);
        Out_Flush(&o);
    }
    return exit_code && ch.count ? 1 : 0;
}
