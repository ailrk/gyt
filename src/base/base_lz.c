#include "base_lz.h"

#define LZ_MIN_MATCH  4
#define LZ_WINDOW     (1u << 24)            /* farthest a match reaches back */
#define LZ_MAX_VALUE  ((1u << 24) - 1)      /* biggest length-4 or distance-1 a code can carry */
#define LZ_BLOCK      (256u << 10)          /* input bytes per block (one set of codes) */
#define LZ_NCODES     56                    /* value codes (see the header) */
#define LZ_END        256
#define LZ_NLIT       (257 + LZ_NCODES)
#define LZ_NDIST      LZ_NCODES
#define LZ_MAXBITS    15
#define LZ_TBITS      11                    /* decoder lookup table */
#define LZ_LENS_BYTES ((LZ_NLIT + LZ_NDIST + 1) / 2)

enum { Block_Stored = 0, Block_Huffman = 1 };

/* ------------------------------------------------------------------ */
/* values: code + extra bits */

internal u32 lz_log2(u32 v) { return 31u - (u32)__builtin_clz(v); }

internal u32 value_code(u32 v, u32 *nbits, u32 *bits) {
    if (v < 16) { *nbits = 0; *bits = 0; return v; }
    u32 b = lz_log2(v);
    *nbits = b - 1;
    *bits = v & ((1u << (b - 1)) - 1);
    return 16 + 2 * (b - 4) + ((v >> (b - 1)) & 1);
}

internal u32 value_extra_bits(u32 code) { return code < 16 ? 0 : (code - 16) / 2 + 3; }

internal u32 value_base(u32 code) {
    if (code < 16) return code;
    u32 b = (code - 16) / 2 + 4;
    return (1u << b) | (((code - 16) & 1) << (b - 1));
}

/* ------------------------------------------------------------------ */
/* bits, least significant first */

typedef struct { u8 *p, *end; u64 buf; u32 cnt; b32 overflow; } BitW;

internal void bw_put(BitW *w, u64 v, u32 n) {
    w->buf |= v << w->cnt;
    w->cnt += n;
    while (w->cnt >= 8) {
        if (w->p < w->end) *w->p++ = (u8)w->buf; else w->overflow = b_true;
        w->buf >>= 8;
        w->cnt -= 8;
    }
}

internal void bw_align(BitW *w) { if (w->cnt) bw_put(w, 0, 8 - w->cnt); }

internal void bw_byte(BitW *w, u8 b) { if (w->p < w->end) *w->p++ = b; else w->overflow = b_true; }

typedef struct { u8 const *p, *end; u64 buf; u32 cnt, phantom; b32 bad; } BitR;

/* at least 32 bits in buf; past the end, zero bits that are counted as
 * phantom (consuming them makes the stream bad) */
internal void br_fill(BitR *r) {
    while (r->cnt <= 56) {
        if (r->p < r->end) r->buf |= (u64)*r->p++ << r->cnt;
        else r->phantom += 8;
        r->cnt += 8;
    }
}

internal u32 br_peek(BitR *r, u32 n) { if (r->cnt < n) br_fill(r); return (u32)(r->buf & ((1ull << n) - 1)); }

internal void br_skip(BitR *r, u32 n) {
    r->buf >>= n;
    r->cnt -= n;
    if (r->phantom > r->cnt) r->bad = b_true;     /* read past the end */
}

internal u32 br_get(BitR *r, u32 n) {
    if (!n) return 0;
    u32 v = br_peek(r, n);
    br_skip(r, n);
    return v;
}

/* back to the byte after the last bit read */
internal void br_align(BitR *r) {
    u32 drop = r->cnt % 8;
    br_skip(r, drop);
    u32 real = r->cnt - Min(r->cnt, r->phantom);
    r->p -= real / 8;
    r->buf = 0; r->cnt = 0; r->phantom = 0;
}

/* ------------------------------------------------------------------ */
/* Huffman codes */

typedef struct { u32 freq; i32 parent; } HNode;

internal int lz_sym_cmp(void const *a, void const *b, void *ctx) {
    u32 const *freq = (u32 const*)ctx;
    u32 x = *(u32 const*)a, y = *(u32 const*)b;
    if (freq[x] != freq[y]) return freq[x] < freq[y] ? -1 : 1;
    return x < y ? -1 : x > y;
}

/* insertion sort by (freq, symbol): n <= 313 and mostly few symbols */
internal void lz_sort_syms(u32 *syms, u32 m, u32 const *freq) {
    for (u32 i = 1; i < m; i++) {
        u32 s = syms[i], j = i;
        while (j && lz_sym_cmp(&syms[j - 1], &s, (void*)freq) > 0) { syms[j] = syms[j - 1]; j--; }
        syms[j] = s;
    }
}

/* code lengths for freq[0..n), at most LZ_MAXBITS: build the tree with two
 * queues; if it's too deep, flatten the frequencies and build again */
internal void huff_lengths(u32 const *freq_in, u32 n, u8 *len) {
    u32 freq[LZ_NLIT], syms[LZ_NLIT];
    HNode nodes[2 * LZ_NLIT];
    for (u32 i = 0; i < n; i++) freq[i] = freq_in[i];
    for (;;) {
        MemZero(len, n);
        u32 m = 0;
        for (u32 i = 0; i < n; i++) if (freq[i]) syms[m++] = i;
        if (!m) return;
        if (m == 1) { len[syms[0]] = 1; return; }
        lz_sort_syms(syms, m, freq);
        for (u32 i = 0; i < m; i++) nodes[i] = (HNode){ freq[syms[i]], -1 };
        u32 leaf = 0, inner = m, inner_head = m;
        while ((m - leaf) + (inner - inner_head) > 1) {
            u32 pick[2];
            for (u32 k = 0; k < 2; k++) {
                b32 take_leaf = leaf < m && (inner_head == inner || nodes[leaf].freq <= nodes[inner_head].freq);
                pick[k] = take_leaf ? leaf++ : inner_head++;
            }
            nodes[inner] = (HNode){ nodes[pick[0]].freq + nodes[pick[1]].freq, -1 };
            nodes[pick[0]].parent = nodes[pick[1]].parent = (i32)inner;
            inner++;
        }
        u32 maxlen = 0;
        for (u32 i = 0; i < m; i++) {
            u32 d = 0;
            for (i32 k = nodes[i].parent; k >= 0; k = nodes[k].parent) d++;
            len[syms[i]] = (u8)Min(d, 255u);
            maxlen = Max(maxlen, d);
        }
        if (maxlen <= LZ_MAXBITS) return;
        for (u32 i = 0; i < n; i++) if (freq[i]) freq[i] = (freq[i] >> 1) | 1;
    }
}

internal u32 bit_reverse(u32 v, u32 n) {
    u32 r = 0;
    for (u32 i = 0; i < n; i++) { r = (r << 1) | (v & 1); v >>= 1; }
    return r;
}

/* canonical codes, reversed for the LSB-first stream */
internal void huff_codes(u8 const *len, u32 n, u32 *code) {
    u32 count[LZ_MAXBITS + 1] = {0}, next[LZ_MAXBITS + 2] = {0};
    for (u32 i = 0; i < n; i++) count[len[i]]++;
    count[0] = 0;
    for (u32 b = 1; b <= LZ_MAXBITS; b++) next[b + 1] = (next[b] + count[b]) << 1;
    for (u32 i = 0; i < n; i++) code[i] = len[i] ? bit_reverse(next[len[i]]++, len[i]) : 0;
}

/* decoding: a table for codes up to LZ_TBITS bits, canonical walking for longer */
typedef struct {
    u16 table[1 << LZ_TBITS];      /* (symbol << 4) | length, 0 = longer code or none */
    u16 count[LZ_MAXBITS + 1];
    u16 sorted[LZ_NLIT];           /* symbols by (length, symbol) */
} HDec;

internal b32 hdec_build(HDec *d, u8 const *len, u32 n) {
    MemZero(d->count, sizeof(d->count));
    for (u32 i = 0; i < n; i++) d->count[len[i]]++;
    d->count[0] = 0;
    i32 left = 1;                                  /* over-subscribed codes are invalid */
    for (u32 b = 1; b <= LZ_MAXBITS; b++) { left <<= 1; left -= d->count[b]; if (left < 0) return b_false; }
    u16 offs[LZ_MAXBITS + 2] = {0};
    for (u32 b = 1; b <= LZ_MAXBITS; b++) offs[b + 1] = (u16)(offs[b] + d->count[b]);
    for (u32 i = 0; i < n; i++) if (len[i]) d->sorted[offs[len[i]]++] = (u16)i;
    MemZero(d->table, sizeof(d->table));
    u32 code = 0, k = 0;
    for (u32 b = 1; b <= LZ_TBITS; b++) {
        for (u32 c = 0; c < d->count[b]; c++, k++, code++) {
            u32 rev = bit_reverse(code, b);
            u16 entry = (u16)((d->sorted[k] << 4) | b);
            for (u32 fill = rev; fill < (1u << LZ_TBITS); fill += 1u << b) d->table[fill] = entry;
        }
        code <<= 1;
    }
    return b_true;
}

/* one symbol, or -1 on a code that doesn't exist */
internal i32 hdec_sym(HDec *d, BitR *r) {
    u32 peek = br_peek(r, LZ_MAXBITS);
    u16 e = d->table[peek & ((1u << LZ_TBITS) - 1)];
    if (e) { br_skip(r, e & 15); return e >> 4; }
    /* longer than the table: walk the canonical code bit by bit */
    i32 code = 0, first = 0, index = 0;
    for (u32 b = 1; b <= LZ_MAXBITS; b++) {
        code |= (i32)((peek >> (b - 1)) & 1);
        i32 cnt = d->count[b];
        if (code - first < cnt) { br_skip(r, b); return d->sorted[index + code - first]; }
        index += cnt;
        first = (first + cnt) << 1;
        code <<= 1;
    }
    return -1;
}

/* ------------------------------------------------------------------ */
/* compression */

typedef struct { u32 lit_or_len; u32 dist; } Tok;    /* dist 0: a literal */

internal u32 lz_read32(u8 const *p) { u32 v; MemCopy(&v, p, 4); return v; }

usize Lz_Bound(usize n) { return n + (n / LZ_BLOCK + 1) * 5 + 16; }

/* one block's tokens, as Huffman or stored, whichever is smaller */
internal void emit_block(BitW *w, Tok *t, u64 nt, String8 raw, b32 last) {
    u32 lf[LZ_NLIT] = {0}, df[LZ_NDIST] = {0};
    u64 extra = 0;
    for (u64 i = 0; i < nt; i++) {
        u32 nb, bits;
        if (!t[i].dist) { lf[t[i].lit_or_len]++; continue; }
        lf[257 + value_code(t[i].lit_or_len - LZ_MIN_MATCH, &nb, &bits)]++; extra += nb;
        df[value_code(t[i].dist - 1, &nb, &bits)]++; extra += nb;
    }
    lf[LZ_END]++;
    u8 ll[LZ_NLIT], dl[LZ_NDIST];
    huff_lengths(lf, LZ_NLIT, ll);
    huff_lengths(df, LZ_NDIST, dl);
    u64 cost = 8 + LZ_LENS_BYTES * 8 + extra + 8;
    for (u32 i = 0; i < LZ_NLIT; i++) cost += (u64)lf[i] * ll[i];
    for (u32 i = 0; i < LZ_NDIST; i++) cost += (u64)df[i] * dl[i];
    if (cost >= (raw.size + 5) * 8) {
        bw_byte(w, (u8)((Block_Stored << 1) | (last ? 1 : 0)));
        for (u32 k = 0; k < 4; k++) bw_byte(w, (u8)(raw.size >> (8 * k)));
        for (usize i = 0; i < raw.size; i++) bw_byte(w, raw.str[i]);
        return;
    }
    bw_byte(w, (u8)((Block_Huffman << 1) | (last ? 1 : 0)));
    u8 lens[LZ_NLIT + LZ_NDIST + 1] = {0};
    MemCopy(lens, ll, LZ_NLIT);
    MemCopy(lens + LZ_NLIT, dl, LZ_NDIST);
    for (u32 i = 0; i < LZ_LENS_BYTES; i++) bw_byte(w, (u8)(lens[2 * i] | (lens[2 * i + 1] << 4)));
    u32 lc[LZ_NLIT], dc[LZ_NDIST];
    huff_codes(ll, LZ_NLIT, lc);
    huff_codes(dl, LZ_NDIST, dc);
    for (u64 i = 0; i < nt; i++) {
        if (!t[i].dist) { bw_put(w, lc[t[i].lit_or_len], ll[t[i].lit_or_len]); continue; }
        u32 nb, bits;
        u32 c = value_code(t[i].lit_or_len - LZ_MIN_MATCH, &nb, &bits);
        bw_put(w, lc[257 + c], ll[257 + c]);
        bw_put(w, bits, nb);
        c = value_code(t[i].dist - 1, &nb, &bits);
        bw_put(w, dc[c], dl[c]);
        bw_put(w, bits, nb);
    }
    bw_put(w, lc[LZ_END], ll[LZ_END]);
    bw_align(w);
}

usize Lz_Compress(Arena *arena, u8 *dst, usize cap, String8 src, u32 level) {
    ArenaTemp t = ScratchGet(&arena, 1);
    usize n = src.size;
    u8 const *s = src.str;
    u32 max_chain = level <= 1 ? 4 : level == 2 ? 16 : 64;
    u32 nice = level <= 1 ? 32 : level == 2 ? 128 : 1024;
    u32 hbits = 10;
    while (hbits < 16 && (1ull << hbits) < n) hbits++;
    i32 *head = PushArrayNoZero(t.arena, i32, (u64)1 << hbits);
    MemSet(head, 0xff, sizeof(i32) << hbits);
    i32 *prev = PushArrayNoZero(t.arena, i32, n + 1);
    Tok *tok = PushArrayNoZero(t.arena, Tok, Min((usize)LZ_BLOCK, n) + 1);
    BitW w = { dst, dst + cap, 0, 0, b_false };
    #define LZ_HASH(p) ((lz_read32(p) * 2654435761u) >> (32 - hbits))

    usize pos = 0;
    if (!n) emit_block(&w, tok, 0, Str8(0, 0), b_true);
    while (pos < n) {
        usize block_start = pos, block_end = Min(n, pos + LZ_BLOCK);
        u64 nt = 0;
        while (pos < block_end) {
            u32 best = 0, best_d = 0;
            if (pos + LZ_MIN_MATCH <= n) {
                u32 h = LZ_HASH(s + pos);
                /* find, then insert this position */
                i32 cand = head[h];
                u32 chain = max_chain;
                usize limit = Min(n - pos, (usize)LZ_MAX_VALUE + LZ_MIN_MATCH);
                while (cand >= 0 && chain--) {
                    usize d = pos - (usize)cand;
                    if (d > LZ_WINDOW) break;
                    if (s[cand + best] == s[pos + best] && lz_read32(s + cand) == lz_read32(s + pos)) {
                        usize l = 4;
                        while (l < limit && s[cand + l] == s[pos + l]) l++;
                        if (l > best) { best = (u32)l; best_d = (u32)d; if (l >= nice || l == limit) break; }
                    }
                    cand = prev[cand];
                }
                prev[pos] = head[h];
                head[h] = (i32)pos;
                /* one step of lazy matching: a longer match at the next byte wins */
                if (best >= LZ_MIN_MATCH && best < nice && pos + 1 + LZ_MIN_MATCH <= n && pos + 1 < block_end) {
                    u32 h1 = LZ_HASH(s + pos + 1), b1 = 0;
                    i32 c1 = head[h1];
                    u32 ch1 = max_chain;
                    usize lim1 = Min(n - pos - 1, (usize)LZ_MAX_VALUE + LZ_MIN_MATCH);
                    while (c1 >= 0 && ch1--) {
                        usize d = pos + 1 - (usize)c1;
                        if (d > LZ_WINDOW) break;
                        if (s[c1 + b1] == s[pos + 1 + b1] && lz_read32(s + c1) == lz_read32(s + pos + 1)) {
                            usize l = 4;
                            while (l < lim1 && s[c1 + l] == s[pos + 1 + l]) l++;
                            if (l > b1) { b1 = (u32)l; if (l >= nice || l == lim1) break; }
                        }
                        c1 = prev[c1];
                    }
                    if (b1 > best + 1) best = 0;              /* emit a literal; the match starts next */
                }
            }
            if (best >= LZ_MIN_MATCH) {
                tok[nt++] = (Tok){ best, best_d };
                usize end = pos + best;
                for (usize q = pos + 1; q < end && q + LZ_MIN_MATCH <= n; q++) {
                    u32 h = LZ_HASH(s + q);
                    prev[q] = head[h];
                    head[h] = (i32)q;
                }
                pos = end;
                if (pos > block_end) block_end = pos;            /* a match may run past the block's end */
            } else {
                tok[nt++] = (Tok){ s[pos], 0 };
                pos++;
            }
            if (nt >= LZ_BLOCK) break;
        }
        emit_block(&w, tok, nt, Str8((u8*)s + block_start, pos - block_start), pos >= n);
    }
    #undef LZ_HASH
    ScratchRelease(t);
    return w.overflow ? 0 : (usize)(w.p - dst);
}

/* ------------------------------------------------------------------ */
/* decompression */

b32 Lz_Decompress(u8 *dst, usize n, String8 src) {
    BitR r = { src.str, src.str + src.size, 0, 0, 0, b_false };
    usize out = 0;
    HDec *dl = 0, *dd = 0;
    HDec decs[2];
    dl = &decs[0]; dd = &decs[1];
    for (;;) {
        if (r.p >= r.end) return b_false;
        u8 head = *r.p++;
        b32 last = head & 1;
        u32 type = (head >> 1) & 3;
        if (type == Block_Stored) {
            if (r.end - r.p < 4) return b_false;
            u32 len = (u32)r.p[0] | (u32)r.p[1] << 8 | (u32)r.p[2] << 16 | (u32)r.p[3] << 24;
            r.p += 4;
            if ((usize)(r.end - r.p) < len || n - out < len) return b_false;
            MemCopy(dst + out, r.p, len);
            r.p += len; out += len;
        } else if (type == Block_Huffman) {
            if (r.end - r.p < LZ_LENS_BYTES) return b_false;
            u8 lens[LZ_NLIT + LZ_NDIST + 1];
            for (u32 i = 0; i < LZ_LENS_BYTES; i++) { lens[2 * i] = r.p[i] & 15; lens[2 * i + 1] = r.p[i] >> 4; }
            r.p += LZ_LENS_BYTES;
            if (!hdec_build(dl, lens, LZ_NLIT) || !hdec_build(dd, lens + LZ_NLIT, LZ_NDIST)) return b_false;
            for (;;) {
                i32 sym = hdec_sym(dl, &r);
                if (sym < 0 || r.bad) return b_false;
                if (sym < 256) {
                    if (out >= n) return b_false;
                    dst[out++] = (u8)sym;
                    continue;
                }
                if (sym == LZ_END) break;
                u32 lc = (u32)sym - 257;
                u64 len = (u64)value_base(lc) + br_get(&r, value_extra_bits(lc)) + LZ_MIN_MATCH;
                i32 dsym = hdec_sym(dd, &r);
                if (dsym < 0 || r.bad) return b_false;
                u64 dist = (u64)value_base((u32)dsym) + br_get(&r, value_extra_bits((u32)dsym)) + 1;
                if (r.bad || dist > out || len > n - out) return b_false;
                u8 *o = dst + out, *from = o - dist;
                if (dist >= len) MemCopy(o, from, len);
                else for (u64 k = 0; k < len; k++) o[k] = from[k];   /* overlapping: a run */
                out += len;
            }
            br_align(&r);
            if (r.bad) return b_false;
        } else {
            return b_false;
        }
        if (last) break;
    }
    return out == n && r.p == r.end;
}
