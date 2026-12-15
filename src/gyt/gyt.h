#ifndef GYT_H
#define GYT_H

#include "../base/base_types.h"
#include "../base/base_arena.h"
#include "../base/base_string.h"
#include "../base/base_hash.h"
#include "../base/base_cdc.h"
#include "../base/base_diff.h"
#include "../os/os.h"

/*
 * Data model (git's DAG, with files split into chunks):
 *
 *   ref -> Commit -> Tree -> { Tree | Manifest } ; Manifest -> [Chunk]
 *
 * Every object is stored once under .gyt/objects/ab/cdef..., keyed by
 * SHA-256(kind_byte || payload). Manifests/trees/commits are line-based
 * text so they're inspectable with `gyt cat`.
 *
 * Memory: a command runs on one permanent arena (repo->arena) and per-file
 * scratch. Nothing is freed individually; the process exits.
 */

typedef enum {
    Obj_Chunk    = 'C',
    Obj_Manifest = 'M',
    Obj_Tree     = 'T',
    Obj_Commit   = 'K',
    Obj_Node     = 'N',    /* chunk-tree node inside a big manifest (binary) */
} ObjKind;

typedef struct { Hash id; u32 len; } ChunkRef;

/* reference to a chunk-tree node: what's under it */
typedef struct { Hash id; u64 bytes; u64 chunks; } NodeRef;

/*
 * A file's chunk list. Big lists are stored as a content-defined tree
 * ("prolly tree"): chunk refs are grouped into nodes, a group ending after
 * any entry whose id is 0 mod 64 (max 256 per node); nodes are grouped the
 * same way until <= 64 remain, and those go in the manifest. An edit
 * rewrites one node per level instead of the whole list.
 *
 *   depth 0: the manifest lists chunks directly (small files)
 *   depth d: the manifest lists level-d nodes; a level-1 node lists chunks,
 *            a level-k node lists level-(k-1) nodes
 */
typedef struct {
    String8   chunker;     /* id of the chunker that cut it, e.g. "whole" */
    Hash      content;     /* hash of the whole file, chunker-independent */
    u64       size;
    u32       depth;
    NodeRef  *top;         /* depth > 0: the manifest's own entries */
    u64       top_count;
    ChunkRef *chunks;      /* the full chunk list (expanded by Repo_ReadManifest) */
    u64       chunk_count;
} Manifest;

typedef enum {
    Entry_File = 'f',
    Entry_Exec = 'x',
    Entry_Dir  = 'd',
} EntryKind;

typedef struct {
    EntryKind kind;
    Hash      id;          /* manifest (files) or tree (dirs) */
    Hash      content;     /* zero for dirs */
    u64       size;        /* zero for dirs */
    String8   name;
} TreeEntry;

typedef struct { TreeEntry *entries; u64 count; } Tree;

typedef struct {
    Hash    tree;
    Hash   *parents;
    u32     parent_count;
    String8 author;
    i64     time;
    String8 message;
} Commit;

/* a file as seen in a flattened tree or the working directory */
typedef struct {
    String8 path;          /* repo-relative, '/'-separated */
    Hash    manifest;      /* zero if not known (working dir, not snapshotted) */
    Hash    content;
    u64     size;
    u64     mtime_ns;      /* working dir only */
    b32     exec;
} FileRef;

typedef struct { FileRef *v; u64 count; } FileList;

typedef struct {
    u64 files_hashed;      /* files we had to read (stat cache misses) */
    u64 chunks_new;
    u64 bytes_new;         /* stored payload bytes added */
    u64 bytes_seen;        /* logical bytes chunked */
    u64 objects_new;
} SnapStats;

typedef struct StatCache StatCache;

/* Whole-file content hash, independent of chunking:
 *   H("gyt-content-1" || u64le size || H(block0) || H(block1) || ...)
 * over 1 MiB blocks, so one huge file still hashes on every core. */
#define CONTENT_BLOCK MB(1)
typedef struct {
    HashCtx outer;
    HashCtx block;
    u64     in_block;
} ContentCtx;

void ContentBegin(ContentCtx *c, u64 size);
void ContentUpdate(ContentCtx *c, String8 data);
Hash ContentEnd(ContentCtx *c);
Hash ContentFromBlocks(u64 size, Hash *blocks, u64 count);

typedef struct {
    Arena     *arena;
    String8    root;       /* working tree */
    String8    dir;        /* root/.gyt */
    Chunker    chunker;    /* for new manifests (GYT_CHUNKER) */
    String8    cdc_id;     /* chunker.id */
    u64        whole_max;  /* files <= this are a single chunk */
    StatCache *cache;
    b32        cache_dirty; /* worktree differs from what statcache holds */
    u32        threads;    /* worker threads for CPU work (hashing) */
    u32        io_threads; /* worker threads that write files */
    u64        batch_bytes;/* max bytes mapped/in flight per batch */
    OS_SysInfo sys;
    OS_StorageKind storage;
    SnapStats  stats;      /* updated atomically */
} Repo;

typedef struct {
    b32     detached;
    String8 branch;        /* when !detached */
    b32     has_commit;    /* false on an unborn branch */
    Hash    commit;
} Head;

/* ---- store (gyt_store.c) ---- */
b32      Store_Has(Repo *r, ObjKind kind, String8 payload, Hash *out_id);
Hash     Store_Put(Repo *r, ObjKind kind, String8 payload);
String8  Store_Get(Arena *arena, Repo *r, Hash id, ObjKind *out_kind); /* dies if missing/corrupt */
String8  Store_GetKind(Arena *arena, Repo *r, Hash id, ObjKind want);
b32      Store_Exists(Repo *r, Hash id);
String8  Store_ObjPath(Arena *arena, Repo *r, Hash id);

String8  Manifest_Encode(Arena *arena, Manifest *m);
Manifest Manifest_Decode(Arena *arena, String8 s);
String8  Tree_Encode(Arena *arena, Tree *t);
Tree     Tree_Decode(Arena *arena, String8 s);
String8  Commit_Encode(Arena *arena, Commit *c);
Commit   Commit_Decode(Arena *arena, String8 s);

Manifest Repo_ReadManifest(Arena *arena, Repo *r, Hash id);   /* expands the tree */
Hash     Repo_PutManifest(Repo *r, Manifest *m);               /* builds the tree; uses chunks */
Tree     Repo_ReadTree(Arena *arena, Repo *r, Hash id);
Commit   Repo_ReadCommit(Arena *arena, Repo *r, Hash id);

Hash     Store_ChunkId(String8 data);         /* id a chunk with these bytes has */

/* ---- chunking a buffer (gyt_chunk.c) ---- */
typedef struct { u32 *v; u64 count; } ChunkLens;
ChunkLens ChunkBuffer(Arena *arena, Chunker const *c, String8 data, u32 threads);

/* ---- diff (gyt_diff.c) ---- */

/* one side of a file diff: bytes in memory/mapped, or a stored manifest */
typedef struct {
    b32      present;
    b32      exec;
    u64      size;
    String8  data;         /* valid when !stored */
    b32      stored;
    Manifest m;            /* stored: full chunk list */
    u64     *offs;         /* stored: chunk start offsets, chunk_count + 1 */
} Blob;

/* replace a[a_off, +a_len) with b[b_off, +b_len) */
typedef struct { u64 a_off, a_len, b_off, b_len; } ByteHunk;

typedef struct {
    ByteHunk *v;
    u64       count;
    b32       exact;        /* every hunk refined to byte precision */
    u64       ins, del;     /* sums of b_len, a_len */
    u64       new_chunk_bytes;   /* bytes of b's chunks that a doesn't have */
    u64       new_chunks;
} BinDiff;

Blob    Blob_FromBytes(String8 data);
Blob    Blob_FromManifest(Arena *arena, Repo *r, Hash manifest);
String8 Blob_Read(Arena *arena, Repo *r, Blob *b, u64 lo, u64 hi);
BinDiff BinDiff_Compute(Arena *arena, Repo *r, Blob *a, Blob *b);

/* ---- repo (gyt_repo.c) ---- */
void     Repo_Init(Arena *arena, String8 path);
Repo    *Repo_Open(Arena *arena);            /* discovers .gyt upward from cwd; dies if none */

Head     Repo_Head(Repo *r);
b32      Repo_ReadBranch(Repo *r, String8 name, Hash *out);
void     Repo_WriteBranch(Repo *r, String8 name, Hash id);
void     Repo_SetHeadBranch(Repo *r, String8 name);
void     Repo_SetHeadDetached(Repo *r, Hash id);
b32      Repo_ValidBranchName(String8 name);
String8List Repo_Branches(Arena *arena, Repo *r);
Hash     Repo_Resolve(Repo *r, String8 rev);  /* dies if not found */

FileList Repo_ScanWorktree(Repo *r, b32 snapshot); /* snapshot: also store chunks/manifests */
FileList Repo_FlattenTree(Repo *r, Hash tree);
Hash     Repo_BuildTree(Repo *r, FileList files);
void     Repo_SaveCache(Repo *r, FileList files);
FileRef *FileList_Find(FileList l, String8 path);
void     Repo_AdoptManifests(FileList work, FileList base);
void     Repo_SetupParams(Repo *r);           /* chunker params etc.; for tests */

/* ---- commands (gyt_cmd.c) ---- */
i32 Cmd_Init(Arena *arena, String8 *args, u32 count);
i32 Cmd_Commit(Arena *arena, String8 *args, u32 count);
i32 Cmd_Status(Arena *arena, String8 *args, u32 count);
i32 Cmd_Log(Arena *arena, String8 *args, u32 count);
i32 Cmd_Branch(Arena *arena, String8 *args, u32 count);
i32 Cmd_Checkout(Arena *arena, String8 *args, u32 count);
i32 Cmd_Stats(Arena *arena, String8 *args, u32 count);
i32 Cmd_Cat(Arena *arena, String8 *args, u32 count);
i32 Cmd_Chunk(Arena *arena, String8 *args, u32 count);
i32 Cmd_Diff(Arena *arena, String8 *args, u32 count);
i32 Cmd_Sysinfo(Arena *arena, String8 *args, u32 count);

#endif /* GYT_H */
