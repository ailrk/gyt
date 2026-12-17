#ifndef BASE_TYPES_H
#define BASE_TYPES_H

#include <stdint.h>
#include <stddef.h>

typedef uint8_t  u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int8_t   i8;
typedef int16_t  i16;
typedef int32_t  i32;
typedef int64_t  i64;
typedef float    f32;
typedef double   f64;
typedef u64      usize;
typedef i64      isize;
typedef i32      b32;

#define b_true  1
#define b_false 0
#define null    ((void*)0)

#define internal static
#define global   static

#define ArrayCount(a)     (sizeof(a)/sizeof((a)[0]))
#define Min(a,b)          ((a)<(b)?(a):(b))
#define Max(a,b)          ((a)>(b)?(a):(b))
#define Clamp(lo,x,hi)    (Min(Max((lo),(x)),(hi)))
#define AlignUpPow2(x,p)  (((x)+((p)-1))&~((usize)(p)-1))
#define IsPow2(x)         ((x)!=0 && ((x)&((x)-1))==0)

#define KB(n) ((u64)(n)*1024ULL)
#define MB(n) ((u64)(n)*1024ULL*1024ULL)
#define GB(n) ((u64)(n)*1024ULL*1024ULL*1024ULL)

#define Assert(c)           do { if(!(c)) __builtin_trap(); } while(0)
#define StaticAssert(c,n)   typedef char static_assert_##n[(c)?1:-1]
#define Unused(x)           ((void)(x))
#define Likely(x)           __builtin_expect(!!(x),1)
#define Unlikely(x)         __builtin_expect(!!(x),0)

#define MemZero(p,n)        __builtin_memset((p),0,(n))
#define MemSet(p,v,n)       __builtin_memset((p),(v),(n))
#define MemCopy(d,s,n)      __builtin_memcpy((d),(s),(n))
#define MemMove(d,s,n)      __builtin_memmove((d),(s),(n))
#define MemMatch(a,b,n)     (__builtin_memcmp((a),(b),(n))==0)
#define MemCmp(a,b,n)       __builtin_memcmp((a),(b),(n))

/* atomics (relaxed: used for work counters and stats) */
#define AtomicFetchAdd(p,v) __atomic_fetch_add((p),(v),__ATOMIC_RELAXED)

/* intrusive singly linked queue: first/last pointers, node->next */
#define SLLQueuePush(f,l,n) ((f)==0 ? ((f)=(l)=(n), (n)->next=0) \
                                    : ((l)->next=(n), (l)=(n), (n)->next=0))


/* little-endian integers of n bytes (the on-disk formats) */
static inline void PutLE(u8 *p, u64 v, u32 n) { for (u32 i = 0; i < n; i++) p[i] = (u8)(v >> (8*i)); }
static inline u64  GetLE(u8 const *p, u32 n) { u64 v = 0; for (u32 i = 0; i < n; i++) v |= (u64)p[i] << (8*i); return v; }

/* a spinlock for a few instructions' worth of work: never hold one across
 * a syscall that can block (use OS_Sync) */
static inline void SpinLock(u32 *l) {
    while (__atomic_exchange_n(l, 1, __ATOMIC_ACQUIRE)) {
        while (__atomic_load_n(l, __ATOMIC_RELAXED)) {}
    }
}
static inline void SpinUnlock(u32 *l) { __atomic_store_n(l, 0, __ATOMIC_RELEASE); }

#endif /* BASE_TYPES_H */
