#ifndef BASE_MERGE_H
#define BASE_MERGE_H

#include "base_types.h"
#include "base_arena.h"
#include "base_string.h"

/*
 * Three-way merge of text, line by line (diff3).
 *
 * Diff base -> ours and base -> theirs. Walking the base, changes from one
 * side only are taken as they are. Changes from both sides that overlap,
 * or touch (no unchanged line between them), form one region: if both
 * sides turned it into the same lines that is taken once, otherwise it is
 * a conflict, written between markers:
 *
 *   <<<<<<< ours-label
 *   our lines
 *   ||||||| base-label      (diff3 style only)
 *   base lines
 *   =======
 *   their lines
 *   >>>>>>> theirs-label
 *
 * In the default style, lines both sides agree on at the start or end of a
 * conflict are moved out of it, so markers surround only what differs.
 * A side whose last line has no newline gets one before the next marker.
 */

typedef struct {
    String8 ours, base, theirs;   /* text after the markers ("HEAD", a branch name, ...) */
    b32     diff3;                /* include the base section */
} Merge3Opts;

typedef struct {
    String8 text;
    u64     conflicts;            /* conflict regions written */
} Merge3Result;

Merge3Result Merge3(Arena *arena, String8 base, String8 ours, String8 theirs, Merge3Opts *opts);

#endif /* BASE_MERGE_H */
