#ifndef BASE_HASH_H
#define BASE_HASH_H

#include "base_types.h"
#include "base_string.h"

/* SHA-256. Content address for every object. Swappable later (BLAKE3) since
 * all callers go through Hash / HashCtx. */

typedef struct { u8 b[32]; } Hash;

typedef struct {
    u32 state[8];
    u64 total;
    u8  buf[64];
    u32 buf_len;
} HashCtx;

/* backends: hardware-specific block functions behind one interface */
typedef void HashBlocksFn(u32 *state, u8 const *p, usize nblocks);
typedef struct {
    char const   *name;      /* "sha-ni", "armv8", "portable" */
    char const   *desc;
    b32         (*detect)(void);
    HashBlocksFn *blocks;
} HashBackend;

u32                HashBackendCount(void);
HashBackend const *HashBackendAt(u32 i);
b32                HashBackendUsable(u32 i);   /* CPU has it and it passes a self-test */
b32                HashUse(String8 name);      /* "" = best usable; false if not usable */
void               HashInit(b32 allow_hw);     /* best usable (or portable); call once from main */
char const        *HashImplName(void);
void    HashBegin(HashCtx *ctx);
void    HashUpdate(HashCtx *ctx, String8 data);
Hash    HashEnd(HashCtx *ctx);
Hash    HashBytes(String8 data);

#define HASH_HEX_LEN 64
String8 HashToHex(Arena *arena, Hash h);
u8     *PutHashHex(u8 *p, Hash h);              /* writes 64 bytes */
b32     HashFromHex(String8 hex, Hash *out);   /* needs exactly 64 lowercase hex */
b32     HashMatch(Hash a, Hash b);
b32     HashIsZero(Hash h);

/* arena-backed hash set, fixed bucket count, chained */
typedef struct HashSetNode HashSetNode;
struct HashSetNode { HashSetNode *next; Hash h; };
typedef struct { HashSetNode **slots; u64 slot_count; u64 count; } HashSet;

HashSet HashSetMake(Arena *arena, u64 slot_count);
b32     HashSetInsert(Arena *arena, HashSet *set, Hash h);  /* true if newly added */
b32     HashSetHas(HashSet *set, Hash h);

#endif /* BASE_HASH_H */
