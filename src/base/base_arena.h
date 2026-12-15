#ifndef BASE_ARENA_H
#define BASE_ARENA_H

#include "base_types.h"

/*
 * Linear allocator over one big virtual reservation. The OS only backs pages
 * that are touched, so reserve generously and never think about growth.
 * Lifetimes are expressed by which arena you push onto, and by Temp scopes:
 *
 *     ArenaTemp t = ScratchGet(&out, 1);   // scratch that isn't `out`
 *     ... push freely onto t.arena ...
 *     ScratchRelease(t);                   // everything above is gone
 */

typedef struct Arena     Arena;
typedef struct ArenaTemp ArenaTemp;

struct Arena {
    u8    *base;
    usize  pos;
    usize  cap;
};

struct ArenaTemp {
    Arena *arena;
    usize  pos;
};

Arena    *ArenaAlloc(usize cap);
void      ArenaRelease(Arena *arena);
void     *ArenaPushAligned(Arena *arena, usize size, usize align); /* not zeroed */
void     *ArenaPush(Arena *arena, usize size);                     /* 8-aligned, not zeroed */
void     *ArenaPushZero(Arena *arena, usize size);                 /* 8-aligned, zeroed */
void      ArenaPopTo(Arena *arena, usize pos);
void      ArenaClear(Arena *arena);
usize     ArenaPos(Arena *arena);

ArenaTemp ArenaTempBegin(Arena *arena);
void      ArenaTempEnd(ArenaTemp temp);

/* per-thread scratch arenas; pass the arenas you're returning results on
 * as `conflict` so scratch never aliases them */
ArenaTemp ScratchGet(Arena **conflict, u32 count);
#define   ScratchRelease(s) ArenaTempEnd(s)
void      ScratchThreadFree(void);   /* call before a worker thread exits */

#define PushArray(a,T,n)        ((T*)ArenaPushZero((a), sizeof(T)*(n)))
#define PushArrayNoZero(a,T,n)  ((T*)ArenaPush((a), sizeof(T)*(n)))
#define PushStruct(a,T)         ((T*)ArenaPushZero((a), sizeof(T)))

#endif /* BASE_ARENA_H */
