#include "base_hash.h"

#if defined(__x86_64__)
#include <immintrin.h>
#include <cpuid.h>
#define HASH_HAVE_X86 1
#endif

#if defined(__aarch64__)
#include <arm_neon.h>
#include <sys/auxv.h>
#ifndef HWCAP_SHA2
#define HWCAP_SHA2 (1 << 6)
#endif
#define HASH_HAVE_ARM 1
#endif

global u32 const sha256_k[64] = {
    0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
    0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
    0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
    0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
    0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
    0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
    0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
    0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2,
};

#define Rotr32(x,n) (((x) >> (n)) | ((x) << (32 - (n))))

internal void sha256_block_portable(u32 *s, u8 const *p) {
    u32 w[64];
    for (u32 i = 0; i < 16; i++) {
        w[i] = (u32)p[4*i] << 24 | (u32)p[4*i+1] << 16 | (u32)p[4*i+2] << 8 | (u32)p[4*i+3];
    }
    for (u32 i = 16; i < 64; i++) {
        u32 s0 = Rotr32(w[i-15], 7) ^ Rotr32(w[i-15], 18) ^ (w[i-15] >> 3);
        u32 s1 = Rotr32(w[i-2], 17) ^ Rotr32(w[i-2], 19)  ^ (w[i-2] >> 10);
        w[i] = w[i-16] + s0 + w[i-7] + s1;
    }
    u32 a = s[0], b = s[1], c = s[2], d = s[3], e = s[4], f = s[5], g = s[6], h = s[7];
    for (u32 i = 0; i < 64; i++) {
        u32 S1 = Rotr32(e, 6) ^ Rotr32(e, 11) ^ Rotr32(e, 25);
        u32 ch = (e & f) ^ (~e & g);
        u32 t1 = h + S1 + ch + sha256_k[i] + w[i];
        u32 S0 = Rotr32(a, 2) ^ Rotr32(a, 13) ^ Rotr32(a, 22);
        u32 mj = (a & b) ^ (a & c) ^ (b & c);
        u32 t2 = S0 + mj;
        h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    s[0] += a; s[1] += b; s[2] += c; s[3] += d; s[4] += e; s[5] += f; s[6] += g; s[7] += h;
}

internal void sha256_blocks_portable(u32 *s, u8 const *p, usize n) {
    for (usize i = 0; i < n; i++) sha256_block_portable(s, p + 64*i);
}

#if HASH_HAVE_X86
/* SHA extensions (Intel Goldmont+/Ice Lake+, AMD Zen+): 4 rounds per
 * sha256rnds2 pair. State is kept as ABEF / CDGH as the instructions want. */
__attribute__((target("sha,sse4.1,ssse3")))
internal void sha256_blocks_shani(u32 *state, u8 const *p, usize n) {
    __m128i const shuf = _mm_set_epi64x(0x0c0d0e0f08090a0bull, 0x0405060700010203ull);
    __m128i tmp    = _mm_loadu_si128((__m128i const*)&state[0]);
    __m128i state1 = _mm_loadu_si128((__m128i const*)&state[4]);
    tmp    = _mm_shuffle_epi32(tmp, 0xB1);           /* CDAB */
    state1 = _mm_shuffle_epi32(state1, 0x1B);        /* EFGH */
    __m128i state0 = _mm_alignr_epi8(tmp, state1, 8);/* ABEF */
    state1 = _mm_blend_epi16(state1, tmp, 0xF0);     /* CDGH */

    for (usize b = 0; b < n; b++, p += 64) {
        __m128i abef = state0, cdgh = state1;
        __m128i w[4];
#pragma GCC unroll 16
        for (u32 i = 0; i < 16; i++) {
            if (i < 4) {
                w[i] = _mm_shuffle_epi8(_mm_loadu_si128((__m128i const*)(p + 16*i)), shuf);
            } else {
                /* W[i] from W[i-4..i-1] */
                __m128i t = _mm_sha256msg1_epu32(w[i & 3], w[(i + 1) & 3]);
                t = _mm_add_epi32(t, _mm_alignr_epi8(w[(i + 3) & 3], w[(i + 2) & 3], 4));
                w[i & 3] = _mm_sha256msg2_epu32(t, w[(i + 3) & 3]);
            }
            __m128i msg = _mm_add_epi32(w[i & 3], _mm_loadu_si128((__m128i const*)&sha256_k[4*i]));
            state1 = _mm_sha256rnds2_epu32(state1, state0, msg);
            msg    = _mm_shuffle_epi32(msg, 0x0E);
            state0 = _mm_sha256rnds2_epu32(state0, state1, msg);
        }
        state0 = _mm_add_epi32(state0, abef);
        state1 = _mm_add_epi32(state1, cdgh);
    }

    tmp    = _mm_shuffle_epi32(state0, 0x1B);        /* FEBA */
    state1 = _mm_shuffle_epi32(state1, 0xB1);        /* DCHG */
    state0 = _mm_blend_epi16(tmp, state1, 0xF0);     /* DCBA */
    state1 = _mm_alignr_epi8(state1, tmp, 8);        /* HGFE */
    _mm_storeu_si128((__m128i*)&state[0], state0);
    _mm_storeu_si128((__m128i*)&state[4], state1);
}
#endif

#if HASH_HAVE_ARM
/* ARMv8 crypto extensions: sha256h/h2 do 4 rounds, su0/su1 the schedule.
 * State stays ABCD / EFGH. */
__attribute__((target("+sha2")))
internal void sha256_blocks_armv8(u32 *state, u8 const *p, usize n) {
    uint32x4_t s0 = vld1q_u32(&state[0]), s1 = vld1q_u32(&state[4]);
    for (usize b = 0; b < n; b++, p += 64) {
        uint32x4_t abcd = s0, efgh = s1;
        uint32x4_t w[4];
        for (u32 i = 0; i < 4; i++) {
            w[i] = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(p + 16*i)));
        }
#pragma GCC unroll 16
        for (u32 i = 0; i < 16; i++) {
            uint32x4_t wk = vaddq_u32(w[i & 3], vld1q_u32(&sha256_k[4*i]));
            if (i < 12) {   /* schedule the words for group i + 4 */
                w[i & 3] = vsha256su1q_u32(vsha256su0q_u32(w[i & 3], w[(i + 1) & 3]), w[(i + 2) & 3], w[(i + 3) & 3]);
            }
            uint32x4_t t = s0;
            s0 = vsha256hq_u32(s0, s1, wk);
            s1 = vsha256h2q_u32(s1, t, wk);
        }
        s0 = vaddq_u32(s0, abcd);
        s1 = vaddq_u32(s1, efgh);
    }
    vst1q_u32(&state[0], s0);
    vst1q_u32(&state[4], s1);
}
#endif

/* ------------------------------------------------------------------ */
/* backends: picked once at startup; a hardware backend is only used if
 * the CPU says it has the feature AND it agrees with the portable code on
 * a self-test, so a broken fast path can never write bad hashes */

internal b32 detect_always(void) { return b_true; }
#if HASH_HAVE_X86
internal b32 detect_shani(void) {
    u32 a, b, c, d;
    b32 sse41 = __get_cpuid(1, &a, &b, &c, &d) && (c & bit_SSE4_1);
    b32 sha   = __get_cpuid_count(7, 0, &a, &b, &c, &d) && (b & (1u << 29));
    return sse41 && sha;
}
#endif
#if HASH_HAVE_ARM
internal b32 detect_armv8(void) { return (getauxval(AT_HWCAP) & HWCAP_SHA2) != 0; }
#endif

/* best first */
global HashBackend const g_hash_backends[] = {
#if HASH_HAVE_X86
    { "sha-ni",   "x86 SHA extensions",     detect_shani,  sha256_blocks_shani },
#endif
#if HASH_HAVE_ARM
    { "armv8",    "ARMv8 SHA2 extensions",  detect_armv8,  sha256_blocks_armv8 },
#endif
    { "portable", "plain C",                detect_always, sha256_blocks_portable },
};

global HashBlocksFn *g_sha256_blocks = sha256_blocks_portable;
global char const   *g_sha256_impl   = "portable";

u32 HashBackendCount(void) { return ArrayCount(g_hash_backends); }
HashBackend const *HashBackendAt(u32 i) { return &g_hash_backends[i]; }

internal Hash hash_with(HashBlocksFn *fn, String8 data) {
    HashBlocksFn *saved = g_sha256_blocks;
    g_sha256_blocks = fn;
    Hash h = HashBytes(data);
    g_sha256_blocks = saved;
    return h;
}

b32 HashBackendUsable(u32 i) {
    HashBackend const *b = &g_hash_backends[i];
    if (!b->detect()) return b_false;
    if (b->blocks == sha256_blocks_portable) return b_true;
    /* self-test: lengths around block and padding boundaries */
    u8 buf[1031];
    u64 x = 0x243f6a8885a308d3ull;
    for (u32 k = 0; k < sizeof(buf); k++) { x = x * 6364136223846793005ull + 1442695040888963407ull; buf[k] = (u8)(x >> 56); }
    u32 lens[] = { 0, 3, 55, 56, 63, 64, 65, 127, 128, 200, 1031 };
    for (u32 k = 0; k < ArrayCount(lens); k++) {
        String8 d = Str8(buf, lens[k]);
        if (!HashMatch(hash_with(b->blocks, d), hash_with(sha256_blocks_portable, d))) return b_false;
    }
    return b_true;
}

b32 HashUse(String8 name) {
    for (u32 i = 0; i < ArrayCount(g_hash_backends); i++) {
        HashBackend const *b = &g_hash_backends[i];
        if (name.size && !Str8Match(name, Str8C(b->name))) continue;
        if (!HashBackendUsable(i)) { if (name.size) return b_false; continue; }
        g_sha256_blocks = b->blocks;
        g_sha256_impl   = b->name;
        return b_true;
    }
    return b_false;
}

void HashInit(b32 allow_hw) {
    if (!allow_hw || !HashUse(Str8(0, 0))) HashUse(Str8Lit("portable"));
}

char const *HashImplName(void) { return g_sha256_impl; }

void HashBegin(HashCtx *ctx) {
    static u32 const iv[8] = {
        0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19,
    };
    MemCopy(ctx->state, iv, sizeof(iv));
    ctx->total   = 0;
    ctx->buf_len = 0;
}

void HashUpdate(HashCtx *ctx, String8 data) {
    u8 const *p = data.str;
    usize     n = data.size;
    ctx->total += n;
    if (ctx->buf_len) {
        usize take = Min(n, 64 - ctx->buf_len);
        MemCopy(ctx->buf + ctx->buf_len, p, take);
        ctx->buf_len += (u32)take; p += take; n -= take;
        if (ctx->buf_len < 64) return;
        g_sha256_blocks(ctx->state, ctx->buf, 1);
        ctx->buf_len = 0;
    }
    if (n >= 64) {
        usize blocks = n / 64;
        g_sha256_blocks(ctx->state, p, blocks);
        p += blocks * 64; n -= blocks * 64;
    }
    if (n) { MemCopy(ctx->buf, p, n); ctx->buf_len = (u32)n; }
}

Hash HashEnd(HashCtx *ctx) {
    u64 bits = ctx->total * 8;
    u8  pad[72] = { 0x80 };
    usize pad_len = (ctx->buf_len < 56) ? (56 - ctx->buf_len) : (120 - ctx->buf_len);
    for (u32 i = 0; i < 8; i++) pad[pad_len + i] = (u8)(bits >> (56 - 8*i));
    u64 total = ctx->total;
    HashUpdate(ctx, Str8(pad, pad_len + 8));
    ctx->total = total;
    Hash h;
    for (u32 i = 0; i < 8; i++) {
        h.b[4*i]   = (u8)(ctx->state[i] >> 24);
        h.b[4*i+1] = (u8)(ctx->state[i] >> 16);
        h.b[4*i+2] = (u8)(ctx->state[i] >> 8);
        h.b[4*i+3] = (u8)(ctx->state[i]);
    }
    return h;
}

Hash HashBytes(String8 data) {
    HashCtx ctx;
    HashBegin(&ctx);
    HashUpdate(&ctx, data);
    return HashEnd(&ctx);
}

u8 *PutHashHex(u8 *p, Hash h) {
    static u8 const digits[] = "0123456789abcdef";
    for (u32 i = 0; i < 32; i++) { *p++ = digits[h.b[i] >> 4]; *p++ = digits[h.b[i] & 15]; }
    return p;
}

String8 HashToHex(Arena *arena, Hash h) {
    static u8 const digits[] = "0123456789abcdef";
    u8 *buf = (u8*)ArenaPushAligned(arena, HASH_HEX_LEN + 1, 1);
    for (u32 i = 0; i < 32; i++) {
        buf[2*i]   = digits[h.b[i] >> 4];
        buf[2*i+1] = digits[h.b[i] & 15];
    }
    buf[HASH_HEX_LEN] = 0;
    return Str8(buf, HASH_HEX_LEN);
}

internal i32 hex_nibble(u8 c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

b32 HashFromHex(String8 hex, Hash *out) {
    if (hex.size != HASH_HEX_LEN) return b_false;
    i32 bad = 0;
    for (u32 i = 0; i < 32; i++) {
        i32 hi = hex_nibble(hex.str[2*i]), lo = hex_nibble(hex.str[2*i + 1]);
        bad |= hi | lo;                       /* any -1 sets the sign bit */
        out->b[i] = (u8)((hi << 4) | (lo & 15));
    }
    return bad >= 0;
}

b32 HashMatch(Hash a, Hash b) { return MemMatch(a.b, b.b, 32); }

b32 HashIsZero(Hash h) {
    for (u32 i = 0; i < 32; i++) if (h.b[i]) return b_false;
    return b_true;
}

HashSet HashSetMake(Arena *arena, u64 slot_count) {
    HashSet set = {0};
    set.slots      = PushArray(arena, HashSetNode*, slot_count);
    set.slot_count = slot_count;
    return set;
}

internal HashSetNode **hashset_slot(HashSet *set, Hash h) {
    u64 k;
    MemCopy(&k, h.b, sizeof(k));      /* already uniformly distributed */
    return &set->slots[k % set->slot_count];
}

b32 HashSetHas(HashSet *set, Hash h) {
    for (HashSetNode *n = *hashset_slot(set, h); n; n = n->next) {
        if (HashMatch(n->h, h)) return b_true;
    }
    return b_false;
}

b32 HashSetInsert(Arena *arena, HashSet *set, Hash h) {
    if (HashSetHas(set, h)) return b_false;
    HashSetNode **slot = hashset_slot(set, h);
    HashSetNode *n = PushStruct(arena, HashSetNode);
    n->h    = h;
    n->next = *slot;
    *slot   = n;
    set->count++;
    return b_true;
}
