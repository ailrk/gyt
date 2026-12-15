#include "base_cdc.h"

#include <stdio.h>    /* snprintf for ids */
#if defined(__x86_64__)
#include <immintrin.h>
#include <cpuid.h>
#define CDC_HAVE_X86 1
#endif
#if defined(__aarch64__)
#include <arm_neon.h>
#define CDC_HAVE_ARM 1
#endif

/* The gear table is generated, not pasted: splitmix64 from a fixed seed.
 * Changing the seed changes every chunk boundary, so it's part of the
 * on-disk format (the chunker id in manifests says "gear1"). */
global u64 g_gear[256];
global b32 g_gear_ready;

internal void gear_init(void) {
    u64 x = 0x67797467797467ull; /* "gytgytg" */
    for (u32 i = 0; i < 256; i++) {
        x += 0x9e3779b97f4a7c15ull;
        u64 z = x;
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
        z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
        g_gear[i] = z ^ (z >> 31);
    }
    g_gear_ready = b_true;
}

/* `bits` ones in the top of the word: fp's high bits mix the most input */
internal u64 top_mask(u32 bits) {
    return bits == 0 ? 0 : (~0ull) << (64 - bits);
}

CDC_Params CDC_MakeParams(u32 min, u32 avg, u32 max) {
    Assert(IsPow2(avg) && min < avg && avg < max);
    if (!g_gear_ready) gear_init();
    u32 bits = 0;
    while ((1u << bits) < avg) bits++;
    CDC_Params p;
    p.min    = min;
    p.avg    = avg;
    p.max    = max;
    p.mask_s = top_mask(bits + 2);
    p.mask_l = top_mask(bits - 2);
    return p;
}

usize CDC_Cut(CDC_Params const *p, u8 const *data, usize len) {
    if (len <= p->min) return len;
    usize end    = Min(len, (usize)p->max);
    usize normal = Min(end, (usize)p->avg);
    u64   fp     = 0;
    usize i      = p->min;
    for (; i < normal; i++) {
        fp = (fp << 1) + g_gear[data[i]];
        if (!(fp & p->mask_s)) return i + 1;
    }
    for (; i < end; i++) {
        fp = (fp << 1) + g_gear[data[i]];
        if (!(fp & p->mask_l)) return i + 1;
    }
    return end;
}

/* ------------------------------------------------------------------ */
/* fastcdc-2p: window gear hash, two phases */

/* gear hash of the 64-byte window ending at i (fewer bytes near 0) */
internal u64 gear_window(u8 const *d, u64 i) {
    u64 fp = 0;
    u64 start = i >= 63 ? i - 63 : 0;
    for (u64 k = start; k <= i; k++) fp = (fp << 1) + g_gear[d[k]];
    return fp;
}

internal usize fastcdc2p_cut(Chunker const *c, u8 const *d, usize len) {
    CDC_Params const *p = &c->gear;
    if (len <= p->min) return len;
    usize end    = Min(len, (usize)p->max);
    usize normal = Min(end, (usize)p->avg);
    usize i      = p->min;
    u64   fp     = gear_window(d, i - 1);   /* window ending just before i */
    for (; i < normal; i++) {
        fp = (fp << 1) + g_gear[d[i]];
        if (!(fp & p->mask_s)) return i + 1;
    }
    for (; i < end; i++) {
        fp = (fp << 1) + g_gear[d[i]];
        if (!(fp & p->mask_l)) return i + 1;
    }
    return end;
}

u64 ChunkerCandidateCap(Chunker const *c, u64 bytes) {
    Unused(c);
    return bytes / 1024 + 64;   /* loose mask has >= 10 bits: ~1/16k per byte; generous */
}

/* every i in [lo, hi) whose window hash passes the loose mask */
u64 ChunkerCandidates(Chunker const *c, u8 const *d, u64 len, u64 lo, u64 hi, ChunkCand *out, u64 cap) {
    Assert(c->splittable);
    CDC_Params const *p = &c->gear;
    hi = Min(hi, len);
    if (lo >= hi) return 0;
    u64 fp = lo ? gear_window(d, lo - 1) : 0;
    u64 n = 0;
    for (u64 i = lo; i < hi; i++) {
        fp = (fp << 1) + g_gear[d[i]];
        if (Unlikely(!(fp & p->mask_l))) {
            if (n == cap) return ~0ull;          /* caller sized it wrong */
            out[n].pos    = i;
            out[n].strict = !(fp & p->mask_s);
            out[n]._pad   = 0;
            n++;
        }
    }
    return n;
}

/* replay fastcdc2p_cut over a sorted candidate list for the whole buffer */
u64 ChunkerSelect(Chunker const *c, u64 len, ChunkCand const *cands, u64 n, u32 *lens, u64 cap) {
    CDC_Params const *p = &c->gear;
    u64 s = 0, k = 0, count = 0;
    while (s < len) {
        u64 cut;
        if (len - s <= p->min) {
            cut = len;
        } else {
            u64 end    = Min(len, s + p->max);
            u64 normal = Min(end, s + p->avg);
            while (k < n && cands[k].pos < s + p->min) k++;
            cut = end;
            u64 j = k;
            for (; j < n && cands[j].pos < normal; j++) {
                if (cands[j].strict) { cut = cands[j].pos + 1; break; }
            }
            if (cut == end) {
                while (j < n && cands[j].pos < normal) j++;
                if (j < n && cands[j].pos < end) cut = cands[j].pos + 1;
            }
        }
        if (count == cap) return ~0ull;
        lens[count++] = (u32)(cut - s);
        s = cut;
    }
    return count;
}

/* ------------------------------------------------------------------ */
/* ultracdc */

#define ULTRA_LEST    64      /* identical 8-byte windows in a row before jumping */

internal u64 load_u64(u8 const *p) { u64 v; MemCopy(&v, p, 8); return v; }

/* popcount(b ^ 0xAA) per byte: a table, since popcount without -mpopcnt is
 * a libgcc call per byte and this must not depend on build flags */
global u8  g_pc_aa[256];
global b32 g_pc_ready;
internal void pc_init(void) {
    for (u32 b = 0; b < 256; b++) { u32 v = b ^ 0xAA, n = 0; while (v) { n += v & 1; v >>= 1; } g_pc_aa[b] = (u8)n; }
    g_pc_ready = b_true;
}
internal i32 dist_u64(u64 w) {
    i32 d = 0;
    for (u32 j = 0; j < 8; j++) d += g_pc_aa[(u8)(w >> (8*j))];
    return d;
}

internal usize ultracdc_cut(Chunker const *c, u8 const *d, usize len) {
    if (len <= c->min) return len;
    usize end    = Min(len, (usize)c->max);
    usize normal = Min(end, (usize)c->avg);
    usize i      = c->min;                         /* min >= 8 */
    u64   out    = load_u64(d + i - 8);
    i32   dist   = dist_u64(out);
    u32   t      = c->t_s;
    u32   low    = 0;
    for (; i + 8 <= end; i += 8) {
        if (i >= normal) t = c->t_l;
        u64 in = load_u64(d + i);
        if (in == out) {                           /* low-entropy run: skip ahead */
            if (++low >= ULTRA_LEST) return i + 8;
            continue;
        }
        low = 0;
        for (u32 j = 0; j < 8; j++) {
            if ((u32)dist <= t) return i + j;
            u8 bo = (u8)(out >> (8*j)), bi = (u8)(in >> (8*j));
            dist += g_pc_aa[bi] - g_pc_aa[bo];
        }
        out = in;
    }
    return end;
}

/* ------------------------------------------------------------------ */
/* hashless: RAM and AE, with SIMD backends for the byte scans */

internal b32 detect_yes(void) { return b_true; }

internal u8 max_u8_scalar(u8 const *p, usize n) {
    u8 m = 0;
    for (usize i = 0; i < n; i++) if (p[i] > m) m = p[i];
    return m;
}
internal usize find_ge_scalar(u8 const *p, usize n, u8 v) {
    for (usize i = 0; i < n; i++) if (p[i] >= v) return i;
    return n;
}

#if CDC_HAVE_X86
/* SSE2 is part of x86-64, so no detection needed */
internal u8 max_u8_sse2(u8 const *p, usize n) {
    __m128i m = _mm_setzero_si128();
    usize i = 0;
    for (; i + 16 <= n; i += 16) m = _mm_max_epu8(m, _mm_loadu_si128((__m128i const*)(p + i)));
    u8 lanes[16];
    _mm_storeu_si128((__m128i*)lanes, m);
    u8 r = max_u8_scalar(lanes, 16);
    for (; i < n; i++) if (p[i] > r) r = p[i];
    return r;
}
internal usize find_ge_sse2(u8 const *p, usize n, u8 v) {
    __m128i vv = _mm_set1_epi8((char)v);
    usize i = 0;
    for (; i + 16 <= n; i += 16) {
        __m128i x = _mm_loadu_si128((__m128i const*)(p + i));
        u32 mask = (u32)_mm_movemask_epi8(_mm_cmpeq_epi8(_mm_max_epu8(x, vv), x));   /* x >= v */
        if (mask) return i + (usize)__builtin_ctz(mask);
    }
    for (; i < n; i++) if (p[i] >= v) return i;
    return n;
}

internal b32 detect_avx2(void) {
    u32 a, b, c, d;
    if (!__get_cpuid(1, &a, &b, &c, &d) || !(c & bit_OSXSAVE)) return b_false;
    u32 lo, hi;
    __asm__ volatile ("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
    if ((lo & 6) != 6) return b_false;          /* OS saves YMM state */
    return __get_cpuid_count(7, 0, &a, &b, &c, &d) && (b & bit_AVX2);
}
__attribute__((target("avx2")))
internal u8 max_u8_avx2(u8 const *p, usize n) {
    __m256i m = _mm256_setzero_si256();
    usize i = 0;
    for (; i + 32 <= n; i += 32) m = _mm256_max_epu8(m, _mm256_loadu_si256((__m256i const*)(p + i)));
    u8 lanes[32];
    _mm256_storeu_si256((__m256i*)lanes, m);
    u8 r = max_u8_scalar(lanes, 32);
    for (; i < n; i++) if (p[i] > r) r = p[i];
    return r;
}
__attribute__((target("avx2")))
internal usize find_ge_avx2(u8 const *p, usize n, u8 v) {
    __m256i vv = _mm256_set1_epi8((char)v);
    usize i = 0;
    for (; i + 32 <= n; i += 32) {
        __m256i x = _mm256_loadu_si256((__m256i const*)(p + i));
        u32 mask = (u32)_mm256_movemask_epi8(_mm256_cmpeq_epi8(_mm256_max_epu8(x, vv), x));
        if (mask) return i + (usize)__builtin_ctz(mask);
    }
    for (; i < n; i++) if (p[i] >= v) return i;
    return n;
}
#endif

#if CDC_HAVE_ARM
/* NEON is part of AArch64 */
internal u8 max_u8_neon(u8 const *p, usize n) {
    uint8x16_t m = vdupq_n_u8(0);
    usize i = 0;
    for (; i + 16 <= n; i += 16) m = vmaxq_u8(m, vld1q_u8(p + i));
    u8 r = vmaxvq_u8(m);
    for (; i < n; i++) if (p[i] > r) r = p[i];
    return r;
}
internal usize find_ge_neon(u8 const *p, usize n, u8 v) {
    uint8x16_t vv = vdupq_n_u8(v);
    usize i = 0;
    for (; i + 16 <= n; i += 16) {
        uint8x16_t ge = vcgeq_u8(vld1q_u8(p + i), vv);
        if (vmaxvq_u8(ge)) {
            for (usize k = 0; k < 16; k++) if (p[i + k] >= v) return i + k;
        }
    }
    for (; i < n; i++) if (p[i] >= v) return i;
    return n;
}
#endif

global CDC_Backend const g_cdc_backends[] = {
#if CDC_HAVE_X86
    { "avx2",   detect_avx2, max_u8_avx2, find_ge_avx2 },
    { "sse2",   detect_yes,  max_u8_sse2, find_ge_sse2 },
#endif
#if CDC_HAVE_ARM
    { "neon",   detect_yes,  max_u8_neon, find_ge_neon },
#endif
    { "scalar", detect_yes,  max_u8_scalar, find_ge_scalar },
};
global CDC_Backend const *g_cdc = &g_cdc_backends[ArrayCount(g_cdc_backends) - 1];

u32 CDC_BackendCount(void) { return ArrayCount(g_cdc_backends); }
CDC_Backend const *CDC_BackendAt(u32 i) { return &g_cdc_backends[i]; }
char const *CDC_BackendName(void) { return g_cdc->name; }

b32 CDC_BackendUsable(u32 i) {
    CDC_Backend const *b = &g_cdc_backends[i];
    if (!b->detect()) return b_false;
    /* self-test against scalar on lengths around the vector widths */
    u8 buf[300];
    u64 x = 0x853c49e6748fea9bull;
    for (u32 k = 0; k < sizeof(buf); k++) { x = x * 6364136223846793005ull + 1; buf[k] = (u8)(x >> 59); } /* 0..31 */
    for (u32 n = 0; n <= sizeof(buf); n += 7) {
        if (b->max_u8(buf, n) != max_u8_scalar(buf, n)) return b_false;
        for (u32 v = 0; v < 34; v += 3) {
            if (b->find_ge(buf, n, (u8)v) != find_ge_scalar(buf, n, (u8)v)) return b_false;
        }
    }
    return b_true;
}

b32 CDC_UseBackend(char const *name) {
    for (u32 i = 0; i < ArrayCount(g_cdc_backends); i++) {
        b32 named = name && name[0];
        if (named && !Str8Match(Str8C(name), Str8C(g_cdc_backends[i].name))) continue;
        if (!CDC_BackendUsable(i)) { if (named) return b_false; continue; }
        g_cdc = &g_cdc_backends[i];
        return b_true;
    }
    return b_false;
}

internal usize ram_cut(Chunker const *c, u8 const *d, usize len) {
    usize w = c->window;
    if (len <= w) return len;
    usize end = Min(len, (usize)c->max);
    u8 m = g_cdc->max_u8(d, w);
    usize at = g_cdc->find_ge(d + w, end - w, m);
    return at == end - w ? end : w + at + 1;
}

internal usize ae_cut(Chunker const *c, u8 const *d, usize len) {
    usize end = Min(len, (usize)c->max);
    if (len <= c->min) return len;
    u8 mv = d[0];
    usize mp = 0;
    for (usize i = 1; i < end; i++) {
        if (d[i] > mv) { mv = d[i]; mp = i; }
        else if (i == mp + c->window && i + 1 >= c->min) return i + 1;
    }
    return end;
}

/* ------------------------------------------------------------------ */

global char const *g_algo_names[Chunk_Count] = { "fastcdc", "fastcdc-2p", "ultracdc", "ram", "ae" };

char const *ChunkerAlgoName(ChunkAlgo a) { return a < Chunk_Count ? g_algo_names[a] : "?"; }

Chunker ChunkerMake(char const *name, u32 min, u32 avg, u32 max) {
    Chunker c = {0};
    i32 algo = -1;
    for (u32 a = 0; a < Chunk_Count; a++) {
        if (name && Str8Match(Str8C(name), Str8C(g_algo_names[a]))) algo = (i32)a;
    }
    if (algo < 0) return c;
    c.algo = (ChunkAlgo)algo;
    c.name = g_algo_names[algo];
    c.min = min; c.avg = avg; c.max = max;
    switch (c.algo) {
        case Chunk_FastCDC:
            c.gear = CDC_MakeParams(min, avg, max);
            snprintf(c.id, sizeof(c.id), "fastcdc-gear1:%u/%u/%u", min, avg, max);  /* the original id */
            break;
        case Chunk_FastCDC2P:
            Assert(min >= 64);
            c.gear = CDC_MakeParams(min, avg, max);
            c.splittable = b_true;
            snprintf(c.id, sizeof(c.id), "fastcdc-2p:%u/%u/%u", min, avg, max);
            break;
        case Chunk_UltraCDC:
            if (!g_pc_ready) pc_init();
            /* Calibrated for 16/64/256 KiB: random data averages ~62 KiB,
             * ASCII text ~100 KiB (its bit pattern sits further from the
             * 0xAA pattern, so it cuts less often). Chunk size depends on
             * the data's bit statistics: an inherent UltraCDC trait. */
            c.t_s = 15; c.t_l = 21;
            snprintf(c.id, sizeof(c.id), "ultracdc:%u/%u/%u:%u/%u", min, avg, max, c.t_s, c.t_l);
            break;
        case Chunk_RAM:
            /* random bytes: window max is ~255, the next 255 comes ~256 B later */
            c.window = avg > 512 ? avg - 256 : avg / 2;
            snprintf(c.id, sizeof(c.id), "ram:%u/%u", c.window, max);
            break;
        case Chunk_AE:
            c.window = avg > 512 ? avg - 256 : avg / 2;
            snprintf(c.id, sizeof(c.id), "ae:%u/%u/%u", min, c.window, max);
            break;
        default: break;
    }
    return c;
}

usize ChunkerCut(Chunker const *c, u8 const *d, usize len) {
    switch (c->algo) {
        case Chunk_FastCDC:   return CDC_Cut(&c->gear, d, len);
        case Chunk_FastCDC2P: return fastcdc2p_cut(c, d, len);
        case Chunk_UltraCDC:  return ultracdc_cut(c, d, len);
        case Chunk_RAM:       return ram_cut(c, d, len);
        case Chunk_AE:        return ae_cut(c, d, len);
        default:              return len;
    }
}
