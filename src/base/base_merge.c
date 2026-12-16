#include "base_merge.h"
#include "base_diff.h"

#define MERGE_MAX_D (1u << 16)    /* past this edit distance a diff is coarse but still correct */

typedef struct { String8 *v; u64 *h; u64 count; } MLines;

internal u64 line_hash(String8 s) {
    u64 h = 0xcbf29ce484222325ull;
    for (usize i = 0; i < s.size; i++) { h ^= s.str[i]; h *= 0x100000001b3ull; }
    return h;
}

internal MLines mlines(Arena *arena, String8 s) {
    MLines l = {0};
    u64 n = 0;
    for (usize i = 0; i < s.size; i++) n += s.str[i] == '\n';
    n += s.size && s.str[s.size - 1] != '\n';
    l.v = PushArrayNoZero(arena, String8, n + 1);
    l.h = PushArrayNoZero(arena, u64, n + 1);
    while (s.size) {
        usize nl = Str8FindByte(s, '\n');
        String8 line = nl == STR8_NOT_FOUND ? s : Str8Prefix(s, nl + 1);
        l.v[l.count] = line;
        l.h[l.count] = line_hash(line);
        l.count++;
        s = Str8Skip(s, line.size);
    }
    return l;
}

typedef struct { MLines *a, *b; } MEq;
internal b32 mline_eq(void *p, u64 i, u64 j) {
    MEq *c = (MEq*)p;
    return c->a->h[i] == c->b->h[j] && Str8Match(c->a->v[i], c->b->v[j]);
}

internal b32 same_lines(MLines *a, u64 alo, u64 ahi, MLines *b, u64 blo, u64 bhi) {
    if (ahi - alo != bhi - blo) return b_false;
    for (u64 k = 0; k < ahi - alo; k++) {
        if (a->h[alo + k] != b->h[blo + k] || !Str8Match(a->v[alo + k], b->v[blo + k])) return b_false;
    }
    return b_true;
}

/* The merge is built as a list of pieces, then refined and simplified the
 * way git's xdiff does at its default level (XDL_MERGE_ZEALOUS_ALNUM):
 *
 *   refine    inside a conflict, diff our lines against theirs: lines they
 *             share move out of the markers, splitting the conflict
 *   simplify  two conflicts with only a short run (<= 3 lines) of unchanged
 *             lines between them, or lines without any letter or digit
 *             (a lone "}"), become one conflict
 *
 * Neither applies to the diff3 style, as in git. */

typedef struct { String8 *v; u64 count, cap; } LineVec;

typedef enum { Piece_Same, Piece_Changed, Piece_Conflict } PieceKind;
typedef struct {
    PieceKind kind;        /* Same: unchanged lines (a gap between conflicts), Changed: one side's change */
    LineVec   a, b, t;     /* Same/Changed use a; Conflict uses ours (a), base (b), theirs (t) */
} Piece;
typedef struct { Piece *v; u64 count, cap; } PieceVec;

internal void lv_push(Arena *arena, LineVec *l, String8 s) {
    if (l->count == l->cap) {
        u64 cap = l->cap ? l->cap * 2 : 8;
        String8 *n = PushArrayNoZero(arena, String8, cap);
        if (l->count) MemCopy(n, l->v, sizeof(String8) * l->count);
        l->v = n; l->cap = cap;
    }
    l->v[l->count++] = s;
}
internal void lv_range(Arena *arena, LineVec *l, MLines *src, u64 lo, u64 hi) { for (u64 k = lo; k < hi; k++) lv_push(arena, l, src->v[k]); }
internal void lv_cat(Arena *arena, LineVec *l, LineVec *x) { for (u64 k = 0; k < x->count; k++) lv_push(arena, l, x->v[k]); }

internal Piece *pv_push(Arena *arena, PieceVec *p, PieceKind kind) {
    if (p->count == p->cap) {
        u64 cap = p->cap ? p->cap * 2 : 16;
        Piece *n = PushArrayNoZero(arena, Piece, cap);
        if (p->count) MemCopy(n, p->v, sizeof(Piece) * p->count);
        p->v = n; p->cap = cap;
    }
    Piece *x = &p->v[p->count++];
    MemZero(x, sizeof(*x));
    x->kind = kind;
    return x;
}

/* a run of lines as a piece, merged into the previous piece of the same kind */
internal void pv_lines(Arena *arena, PieceVec *p, PieceKind kind, MLines *src, u64 lo, u64 hi) {
    if (lo >= hi) return;
    Piece *x = p->count && p->v[p->count - 1].kind == kind ? &p->v[p->count - 1] : pv_push(arena, p, kind);
    lv_range(arena, &x->a, src, lo, hi);
}

/* refine: split a conflict where both sides share lines */
internal void refine(Arena *arena, PieceVec *out, Piece *c) {
    MLines A = { c->a.v, PushArrayNoZero(arena, u64, c->a.count + 1), c->a.count };
    MLines T = { c->t.v, PushArrayNoZero(arena, u64, c->t.count + 1), c->t.count };
    for (u64 k = 0; k < A.count; k++) A.h[k] = line_hash(A.v[k]);
    for (u64 k = 0; k < T.count; k++) T.h[k] = line_hash(T.v[k]);
    MEq eq = { &A, &T };
    DiffResult d = DiffSeq(arena, A.count, T.count, mline_eq, &eq, MERGE_MAX_D);
    u64 ai = 0;
    for (u64 k = 0; k < d.count; k++) {
        pv_lines(arena, out, Piece_Same, &A, ai, d.v[k].a_lo);
        Piece *x = pv_push(arena, out, Piece_Conflict);
        lv_range(arena, &x->a, &A, d.v[k].a_lo, d.v[k].a_hi);
        lv_range(arena, &x->t, &T, d.v[k].b_lo, d.v[k].b_hi);
        x->b = c->b;                              /* not shown outside diff3 style */
        ai = d.v[k].a_hi;
    }
    pv_lines(arena, out, Piece_Same, &A, ai, A.count);
}

internal b32 has_alnum(LineVec *l) {
    for (u64 k = 0; k < l->count; k++) {
        for (usize i = 0; i < l->v[k].size; i++) {
            u8 ch = l->v[k].str[i];
            if ((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z')) return b_true;
        }
    }
    return b_false;
}

typedef struct { Arena *arena; String8List out; } MOut;

internal void emit_vec(MOut *o, LineVec *l) { for (u64 k = 0; k < l->count; k++) Str8ListPush(o->arena, &o->out, l->v[k]); }

/* a conflict side: its lines, plus a newline if the last one lacks it */
internal void emit_side(MOut *o, LineVec *l) {
    emit_vec(o, l);
    if (l->count) {
        String8 last = l->v[l->count - 1];
        if (!last.size || last.str[last.size - 1] != '\n') Str8ListPush(o->arena, &o->out, Str8Lit("\n"));
    }
}

internal void marker(MOut *o, char const *m, String8 label) {
    if (label.size) Str8ListPushF(o->arena, &o->out, "%s %.*s\n", m, Str8Expand(label));
    else Str8ListPushF(o->arena, &o->out, "%s\n", m);
}

Merge3Result Merge3(Arena *arena, String8 base, String8 ours, String8 theirs, Merge3Opts *opts) {
    Merge3Opts none = {0};
    if (!opts) opts = &none;
    Merge3Result res = {0};
    MLines B = mlines(arena, base), A = mlines(arena, ours), T = mlines(arena, theirs);
    MEq ea = { &B, &A }, et = { &B, &T };
    /* hunks: a_* is the base range, b_* the side's range */
    DiffResult da = DiffSeq(arena, B.count, A.count, mline_eq, &ea, MERGE_MAX_D);
    DiffResult dt = DiffSeq(arena, B.count, T.count, mline_eq, &et, MERGE_MAX_D);

    PieceVec pieces = {0};
    u64 i = 0, j = 0, pos = 0;
    i64 off_a = 0, off_t = 0;      /* side index = base index + off, outside hunks */
    while (i < da.count || j < dt.count) {
        /* a region: the earliest hunk, plus every hunk of either side that
         * overlaps or touches it, transitively */
        b32 take_a = j >= dt.count || (i < da.count && da.v[i].a_lo <= dt.v[j].a_lo);
        u64 lo = take_a ? da.v[i].a_lo : dt.v[j].a_lo;
        u64 hi = take_a ? da.v[i].a_hi : dt.v[j].a_hi;
        u64 i0 = i, j0 = j;
        for (b32 grew = b_true; grew;) {
            grew = b_false;
            while (i < da.count && da.v[i].a_lo <= hi) { hi = Max(hi, da.v[i].a_hi); i++; grew = b_true; }
            while (j < dt.count && dt.v[j].a_lo <= hi) { hi = Max(hi, dt.v[j].a_hi); j++; grew = b_true; }
        }
        pv_lines(arena, &pieces, Piece_Same, &B, pos, lo);

        i64 grow_a = 0, grow_t = 0;
        for (u64 k = i0; k < i; k++) grow_a += (i64)(da.v[k].b_hi - da.v[k].b_lo) - (i64)(da.v[k].a_hi - da.v[k].a_lo);
        for (u64 k = j0; k < j; k++) grow_t += (i64)(dt.v[k].b_hi - dt.v[k].b_lo) - (i64)(dt.v[k].a_hi - dt.v[k].a_lo);
        u64 a_lo = (u64)((i64)lo + off_a), a_hi = (u64)((i64)hi + off_a + grow_a);
        u64 t_lo = (u64)((i64)lo + off_t), t_hi = (u64)((i64)hi + off_t + grow_t);
        b32 changed_a = i > i0, changed_t = j > j0;

        b32 one_sided = !changed_t || !changed_a || same_lines(&A, a_lo, a_hi, &T, t_lo, t_hi);
        if (one_sided && (!pieces.count || pieces.v[pieces.count - 1].kind != Piece_Changed)) {
            pv_push(arena, &pieces, Piece_Changed);  /* even a pure deletion separates conflicts */
        }
        if (!changed_t)      pv_lines(arena, &pieces, Piece_Changed, &A, a_lo, a_hi);
        else if (!changed_a) pv_lines(arena, &pieces, Piece_Changed, &T, t_lo, t_hi);
        else if (one_sided)  pv_lines(arena, &pieces, Piece_Changed, &A, a_lo, a_hi);
        else {
            Piece c = {0};
            c.kind = Piece_Conflict;
            lv_range(arena, &c.a, &A, a_lo, a_hi);
            lv_range(arena, &c.b, &B, lo, hi);
            lv_range(arena, &c.t, &T, t_lo, t_hi);
            if (opts->diff3) *pv_push(arena, &pieces, Piece_Conflict) = c;
            else refine(arena, &pieces, &c);
        }
        off_a += grow_a;
        off_t += grow_t;
        pos = hi;
    }
    pv_lines(arena, &pieces, Piece_Same, &B, pos, B.count);

    /* simplify: conflict, short or letterless unchanged gap, conflict -> one conflict */
    if (!opts->diff3) {
        PieceVec s2 = {0};
        for (u64 k = 0; k < pieces.count; k++) {
            Piece *x = &pieces.v[k];
            if (x->kind == Piece_Conflict && s2.count >= 2 && s2.v[s2.count - 1].kind == Piece_Same &&
                s2.v[s2.count - 2].kind == Piece_Conflict) {
                Piece *gap = &s2.v[s2.count - 1], *prev = &s2.v[s2.count - 2];
                if (gap->a.count <= 3 || !has_alnum(&gap->a)) {
                    LineVec na = {0}, nt = {0};
                    lv_cat(arena, &na, &prev->a); lv_cat(arena, &na, &gap->a); lv_cat(arena, &na, &x->a);
                    lv_cat(arena, &nt, &prev->t); lv_cat(arena, &nt, &gap->a); lv_cat(arena, &nt, &x->t);
                    prev->a = na; prev->t = nt;
                    s2.count--;                       /* drop the gap */
                    continue;
                }
            }
            if (x->kind == Piece_Conflict && s2.count && s2.v[s2.count - 1].kind == Piece_Conflict) {
                Piece *prev = &s2.v[s2.count - 1];      /* back to back: one conflict */
                LineVec na = {0}, nt = {0};
                lv_cat(arena, &na, &prev->a); lv_cat(arena, &na, &x->a);
                lv_cat(arena, &nt, &prev->t); lv_cat(arena, &nt, &x->t);
                prev->a = na; prev->t = nt;
                continue;
            }
            *pv_push(arena, &s2, x->kind) = *x;
        }
        pieces = s2;
    }

    MOut o = { arena, {0} };
    for (u64 k = 0; k < pieces.count; k++) {
        Piece *x = &pieces.v[k];
        if (x->kind != Piece_Conflict) { emit_vec(&o, &x->a); continue; }
        marker(&o, "<<<<<<<", opts->ours);
        emit_side(&o, &x->a);
        if (opts->diff3) {
            marker(&o, "|||||||", opts->base);
            emit_side(&o, &x->b);
        }
        marker(&o, "=======", Str8(0, 0));
        emit_side(&o, &x->t);
        marker(&o, ">>>>>>>", opts->theirs);
        res.conflicts++;
    }
    res.text = Str8ListJoin(arena, &o.out, Str8Lit(""));
    return res;
}
