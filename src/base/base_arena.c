#include "base_arena.h"
#include "../os/os.h"

#define ARENA_HEADER    64
#define SCRATCH_COUNT   2
#define SCRATCH_RESERVE GB(8)

global __thread Arena *g_scratch[SCRATCH_COUNT];

Arena *ArenaAlloc(usize cap) {
    usize total  = ARENA_HEADER + cap;
    u8   *mem    = (u8*)OS_MemReserve(total);
    Arena *arena = (Arena*)mem;
    arena->base  = mem + ARENA_HEADER;
    arena->pos   = 0;
    arena->cap   = cap;
    return arena;
}

void ArenaRelease(Arena *arena) {
    OS_MemRelease(arena, ARENA_HEADER + arena->cap);
}

void *ArenaPushAligned(Arena *arena, usize size, usize align) {
    usize start = AlignUpPow2(arena->pos, align);
    if (Unlikely(start + size > arena->cap)) {
        OS_Die(Str8Lit("arena out of reserve"));
    }
    arena->pos = start + size;
    return arena->base + start;
}

void *ArenaPush(Arena *arena, usize size) {
    return ArenaPushAligned(arena, size, 8);
}

void *ArenaPushZero(Arena *arena, usize size) {
    void *mem = ArenaPush(arena, size);
    MemZero(mem, size);
    return mem;
}

void ArenaPopTo(Arena *arena, usize pos) {
    Assert(pos <= arena->pos);
    arena->pos = pos;
}

void ArenaClear(Arena *arena) {
    arena->pos = 0;
}

usize ArenaPos(Arena *arena) {
    return arena->pos;
}

ArenaTemp ArenaTempBegin(Arena *arena) {
    ArenaTemp t = { arena, arena->pos };
    return t;
}

void ArenaTempEnd(ArenaTemp temp) {
    ArenaPopTo(temp.arena, temp.pos);
}

void ScratchThreadFree(void) {
    for (u32 i = 0; i < SCRATCH_COUNT; i++) {
        if (g_scratch[i]) { ArenaRelease(g_scratch[i]); g_scratch[i] = 0; }
    }
}

ArenaTemp ScratchGet(Arena **conflict, u32 count) {
    if (!g_scratch[0]) {
        for (u32 i = 0; i < SCRATCH_COUNT; i++) {
            g_scratch[i] = ArenaAlloc(SCRATCH_RESERVE);
        }
    }
    for (u32 i = 0; i < SCRATCH_COUNT; i++) {
        b32 blocked = b_false;
        for (u32 j = 0; j < count; j++) {
            if (conflict[j] == g_scratch[i]) { blocked = b_true; break; }
        }
        if (!blocked) return ArenaTempBegin(g_scratch[i]);
    }
    Assert(!"no free scratch arena");
    return ArenaTempBegin(g_scratch[0]);
}
