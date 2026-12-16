#ifndef BASE_LZ_H
#define BASE_LZ_H

#include "base_types.h"
#include "base_arena.h"
#include "base_string.h"

/*
 * A general-purpose compressor in the deflate family: LZ77 matches found
 * with hash chains (and one step of lazy matching), then Huffman coding.
 *
 * Stream: blocks, each starting with a byte (bit 0: last block, bits 1-2:
 * type). A stored block is a u32 length and the bytes. A Huffman block has
 * two canonical codes, sent as 4-bit code lengths: literals/lengths (256
 * literals, an end-of-block symbol, then length codes) and distances. A
 * length or distance value v is a code plus extra bits: v < 16 is its own
 * code; otherwise with b = floor(log2 v), the code is 16 + 2(b - 4) + the
 * bit below the top one, followed by the low b - 1 bits. Codes are at most
 * 15 bits; the decoder looks up 11 bits at a time and walks the rare longer
 * codes. Matches are at least 4 bytes and reach back up to 16 MiB.
 *
 * The decoder is safe on any input: it never reads or writes out of bounds
 * and returns false on a malformed or truncated stream (objects from the
 * network are decoded before they are verified).
 */

usize Lz_Bound(usize n);                                             /* worst case compressed size */
usize Lz_Compress(Arena *arena, u8 *dst, usize cap, String8 src, u32 level);   /* bytes written; 0 if it didn't fit in cap */
b32   Lz_Decompress(u8 *dst, usize n, String8 src);                 /* exactly n bytes out, or false */

#endif /* BASE_LZ_H */
