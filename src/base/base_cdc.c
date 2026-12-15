#include "base_cdc.h"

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
