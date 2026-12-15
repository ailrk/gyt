#ifndef BASE_CDC_H
#define BASE_CDC_H

#include "base_types.h"
#include "base_string.h"

/*
 * Content-defined chunking, FastCDC style: a Gear rolling hash
 * (fp = (fp << 1) + gear[byte]) with normalized chunking: a stricter mask
 * before `avg`, a looser one after, so sizes cluster around avg.
 *
 * The cutter is a pure function over a byte range; callers feed it a mapped
 * file and slice chunks off the front. No buffering, no allocation.
 */

typedef struct {
    u32 min, avg, max;
    u64 mask_s;   /* used before avg: more bits -> harder to cut */
    u64 mask_l;   /* used after avg:  fewer bits -> easier to cut */
} CDC_Params;

CDC_Params CDC_MakeParams(u32 min, u32 avg, u32 max); /* avg must be a power of two */
usize      CDC_Cut(CDC_Params const *p, u8 const *data, usize len); /* length of next chunk */

/* ------------------------------------------------------------------ */
/*
 * Chunker: one interface over several content-defined chunking algorithms.
 *
 *   fastcdc     FastCDC with normalized chunking (above). The original format.
 *   fastcdc-2p  Same idea, made splittable: the gear hash at position i is
 *               the hash of the 64-byte window ending at i, and candidates
 *               are only tested >= min (>= 64) bytes into a chunk, so a
 *               candidate never depends on where its chunk started. Phase 1
 *               finds candidates in any byte range (threads), phase 2 picks
 *               cuts serially from the sorted candidate list.
 *   ultracdc    UltraCDC: Hamming distance between an 8-byte sliding window
 *               and a fixed pattern, plus a jump over low-entropy runs.
 *               Thresholds recalibrated for our sizes (the paper's masks
 *               are tuned for 8 KB chunks).
 *   ram         RAM (rapid asymmetric maximum), the algorithm VectorCDC
 *               vectorizes: max byte of a window at the chunk start, cut at
 *               the next byte >= it. Hashless, so SIMD does both steps.
 *   ae          AE (asymmetric extremum): cut `window` bytes after the
 *               running maximum. Hashless; scalar baseline.
 *
 * Every chunker has a serial ChunkerCut. Those with `splittable` also have
 * the two-phase API, whose result equals the serial one exactly.
 */

typedef enum {
    Chunk_FastCDC,
    Chunk_FastCDC2P,
    Chunk_UltraCDC,
    Chunk_RAM,
    Chunk_AE,
    Chunk_Count,
} ChunkAlgo;

typedef struct {
    ChunkAlgo   algo;
    char const *name;
    u32         min, avg, max;
    CDC_Params  gear;        /* fastcdc, fastcdc-2p */
    u32         window;      /* ram, ae */
    u32         t_s, t_l;    /* ultracdc: cut when distance <= t (before / after avg) */
    b32         splittable;
    char        id[96];      /* recorded in manifests, e.g. "fastcdc-2p:16384/65536/262144" */
} Chunker;

/* "" or unknown name -> .name == 0 */
Chunker     ChunkerMake(char const *name, u32 min, u32 avg, u32 max);
char const *ChunkerAlgoName(ChunkAlgo a);
usize       ChunkerCut(Chunker const *c, u8 const *data, usize len);

/* two-phase (splittable chunkers only). A candidate is a position i where
 * a chunk may end after byte i; strict ones qualify before avg. */
typedef struct { u64 pos; u32 strict; u32 _pad; } ChunkCand;
u64 ChunkerCandidates(Chunker const *c, u8 const *data, u64 len, u64 lo, u64 hi, ChunkCand *out, u64 cap);
u64 ChunkerCandidateCap(Chunker const *c, u64 bytes);       /* safe `cap` for a range */
u64 ChunkerSelect(Chunker const *c, u64 len, ChunkCand const *cands, u64 n, u32 *lens, u64 cap);

/* SIMD backends for the hashless chunkers, picked once like hash backends */
typedef struct {
    char const *name;
    b32       (*detect)(void);
    u8        (*max_u8)(u8 const *p, usize n);                 /* max byte */
    usize     (*find_ge)(u8 const *p, usize n, u8 v);          /* first i with p[i] >= v, or n */
} CDC_Backend;
u32                CDC_BackendCount(void);
CDC_Backend const *CDC_BackendAt(u32 i);
b32                CDC_BackendUsable(u32 i);
b32                CDC_UseBackend(char const *name);           /* 0 / "" = best */
char const        *CDC_BackendName(void);

#endif /* BASE_CDC_H */
