#ifndef BASE_CDC_H
#define BASE_CDC_H

#include "base_types.h"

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

#endif /* BASE_CDC_H */
