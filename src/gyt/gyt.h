#ifndef GYT_H
#define GYT_H

#include "../base/base_types.h"
#include "../base/base_arena.h"
#include "../base/base_string.h"
#include "../base/base_hash.h"
#include "../base/base_cdc.h"
#include "../base/base_diff.h"
#include "../base/base_merge.h"
#include "../base/base_lz.h"
#include "../os/os.h"

/*
 * gyt: git's model and interface, for repositories full of big binary files.
 *
 * Data model (git's DAG, with files split into content-defined chunks):
 *
 *   ref -> Commit -> Tree -> { Tree | Manifest | Chunk } ; Manifest -> [Node] -> [Chunk]
 *
 * A file of at most WHOLE_MAX bytes (64 KiB) is its one chunk: the tree
 * entry (and the index) names the chunk itself, as git's names a blob.
 * Bigger files have a manifest. The size decides, so nothing records which;
 * repositories from before have manifests for small files too, which the
 * readers recognise by the object's kind.
 *
 * Every object is stored once, keyed by SHA-256(kind_byte || payload):
 * loose under .gyt/objects/ab/cdef..., or in .gyt/objects/pack/ when one
 * operation writes many. Manifests, trees and commits are text
 * (`gyt cat-file -p` shows them); chunk-tree nodes are binary.
 *
 * Modules, lowest first (each section below names its file):
 *
 *   gyt_store     objects on disk, codecs, chunk-tree manifests
 *   gyt_pack      many objects in one file (for operations that write a lot)
 *   gyt_gc        repacking and pruning (gc, and gc --auto after commit/fetch/push)
 *   gyt_fsck      checking every object, pack and ref
 *   gyt_chunk     chunking a buffer (two-phase on all threads when possible)
 *   gyt_repo      init/open, refs, revisions, ancestry, hashing pipeline, trees
 *   gyt_config    git-style config files, identities
 *   gyt_index     paths, pathspecs, ignore + attribute rules, index, worktree scan
 *   gyt_worktree  writing files, moving to another tree, restoring paths
 *   gyt_diff      changes between file lists, text diff, binary change report
 *   gyt_status    status computation and printing
 *   gyt_proto     wire protocol: frames, what a peer needs, sending/receiving objects
 *   gyt_http      the protocol over HTTP, client side (curl for https)
 *   gyt_remote    remotes and URLs: clone, fetch, pull, push, remote, ls-remote
 *   gyt_serve     the server side: serve (stdio, for ssh and local), daemon (TCP,
 *                 or plain HTTP with --http), http-backend (CGI)
 *   gyt_out       buffered/colored output, formatting helpers, pager
 *   gyt_merge     merge: three-way per path, line merges, conflict state
 *   gyt_stash     stash (commits of the index and working tree; refs/stash's reflog)
 *   gyt_sparse    sparse checkout
 *   gyt_lock      file locking (lock, unlock, locks; push checks)
 *   gyt_rebase    rebase (replaying commits with the tree merge)
 *   gyt_pick      cherry-pick and revert
 *   commands      gyt_stage (add rm mv commit restore reset), gyt_branch
 *                 (checkout switch branch tag), gyt_inspect (init config
 *                 log show and plumbing), gyt_diff (diff), gyt_extras (stats
 *                 chunk sysinfo)
 *
 * Memory: a command runs on one arena (repo->arena) plus per-thread scratch.
 * Nothing is freed individually; the process exits. Lazily built caches
 * (ignore/attribute rules, index growth) live on repo->arena, so never open
 * an ArenaTemp on it: batch-scoped work goes on scratch.
 */

/* ------------------------------------------------------------------ */
/* objects */

typedef enum {
    Obj_Chunk    = 'C',
    Obj_Manifest = 'M',
    Obj_Tree     = 'T',
    Obj_Commit   = 'K',
    Obj_Node     = 'N',    /* chunk-tree node inside a big manifest (binary) */
} ObjKind;

typedef struct { Hash id; u32 len; } ChunkRef;

/* reference to a chunk-tree node: what's under it (in a level-1 node, the
 * entries are chunks: bytes = chunk length, chunks = 1) */
typedef struct { Hash id; u64 bytes; u64 chunks; } NodeRef;
typedef struct { u32 level; NodeRef *v; u64 count; } Node;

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
typedef struct TreeCache TreeCache;
typedef struct TreeCacheNode TreeCacheNode;

/* who and when, as in git: "Name <email> <unix-time> <+hhmm>" */
typedef struct {
    String8 name, email;
    i64     time;
    i32     tz;            /* minutes east of UTC */
} Ident;

typedef struct {
    Hash    tree;
    Hash   *parents;
    u32     parent_count;
    Ident   author, committer;
    String8 message;
} Commit;

/* Whole-file content hash, independent of chunking:
 *   H("gyt-content-1" || u64le size || H(block0) || H(block1) || ...)
 * over 1 MiB blocks, so one huge file still hashes on every core. */
#define CONTENT_BLOCK MB(1)
typedef struct {
    HashCtx outer;
    HashCtx block;
    u64     in_block;
} ContentCtx;

/* ------------------------------------------------------------------ */
/* files and the repository */

/* a file as seen in a flattened tree, the index, or the working directory */
typedef struct {
    String8 path;          /* repo-relative, '/'-separated */
    Hash    manifest;      /* zero if not known (working dir, not snapshotted) */
    Hash    content;       /* zero if not known (working dir, not hashed yet) */
    u64     size;
    u64     mtime_ns;      /* working dir / index stat info (0 = don't trust) */
    u32     statfp;        /* stat info too: ctime and inode (OS_Stat.fp); 0 = unknown, not compared */
    b32     exec;
    b32     tracked;       /* working dir: has an index entry */
    b32     ignored;       /* working dir: untracked and ignored */
} FileRef;

typedef struct { FileRef *v; u64 count; } FileList;   /* sorted by path */
typedef struct { String8 prefix; Hash id; } IndexDir; /* cache-tree: "dir/" and its tree (zero: changed) */
struct TreeCacheNode { TreeCacheNode *next; Hash id; Tree tree; FileList flat; b32 has_flat; };

typedef struct {
    u64 chunks_new;        /* chunk objects written */
    u64 objects_new;       /* objects of any kind written */
} SnapStats;

/* packs: objects appended to one file plus a sorted index (gyt_pack.c).
 * Zero-initialized with the Repo; everything inside is guarded by `lock`
 * or published with atomics, so packs work from any thread. */
typedef struct PackFile   PackFile;
typedef struct PackWriter PackWriter;
typedef struct {
    u32         lock;       /* spinlock */
    b32         loaded;     /* the pack directory has been read */
    Arena      *arena;      /* pack list and names (not the per-command arena: any thread may reload) */
    PackFile   *list;       /* sealed packs; grows by publishing a new array */
    u32         count;
    PackWriter *w;          /* the pack being written, or 0 */
} PackState;

typedef struct {
    Arena     *arena;
    String8    root;       /* working tree (bare: same as dir) */
    String8    dir;        /* root/.gyt, or the repository itself when bare */
    b32        bare;       /* no working tree (servers) */
    String8    prefix;     /* cwd relative to root ("" at the root) */

    Chunker    chunker;    /* default for new manifests (GYT_CHUNKER) */
    String8    cdc_id;     /* chunker.id */
    u64        whole_max;  /* files <= this are a single chunk */

    FileList   index;      /* the staging area */
    u64        index_cap;
    b32        index_loaded, index_dirty;
    b32        index_modified; /* entries changed (not just stat info or cached trees): a save must not be dropped */
    b32        index_locked;   /* this process holds .gyt/index.lock */
    Hash       index_sum;      /* identity of the index file as read or last written (its trailer) */
    Hash       index_tree;     /* the tree the index equals, if index_tree_ok (saved in the index header) */
    b32        index_tree_ok;
    IndexDir  *index_dirs;     /* the same per directory, sorted by prefix (git's cache-tree) */
    u64        index_dir_count, index_dir_cap;
    struct RuleCache *rules;   /* ignore/attribute files, parsed on demand */

    /* machine profile */
    u32        threads;    /* worker threads for CPU work (hashing) */
    u32        io_threads; /* worker threads that write files */
    u64        batch_bytes;/* max bytes mapped/in flight per batch */
    OS_SysInfo sys;
    OS_StorageKind storage;

    b32        dry_store;     /* Store_Put computes ids but writes nothing (hash-object) */
    i32        pack_mode;     /* GYT_PACK: -1 never, 0 by size, 1 always */
    u32        compress;      /* level for new objects, 0 = off (core.compression, GYT_COMPRESS) */
    u64        big_file;      /* bigger files are diffed and merged as binary (core.bigFileThreshold, 512 MiB) */
    String8    partial_remote;/* a partial clone: the remote that has what's left out (extensions.partialclone) */
    struct SparseSet *sparse; /* sparse checkout, loaded on demand (gyt_sparse.c) */
    struct TreeCache *tree_cache; /* decoded trees and flattened file lists by tree id (main thread) */
    b32        no_lazy_fetch; /* don't fetch missing objects on demand (fsck, gc) */
    struct OS_Sync *lazy_sync; /* one on-demand fetch at a time (a mutex: it waits on the network) */
    PackState  packs;
    String8    reflog_msg;    /* why refs are moving, for the reflog (Repo_SetReflogMsg) */
    struct RefSeen *refs_seen[64]; /* refs as this process read them: writes refuse if someone moved one since */
    /* loose objects written but not yet flushed (Store_Durable) */
    u32        dur_lock;
    u64        dur_count, dur_cap;
    Hash      *dur_ids;       /* grows in dur_arena (any thread, under dur_lock) */
    Arena     *dur_arena;
    b32        no_stat_cache; /* GYT_NO_CACHE: re-hash tracked files instead of trusting stat info */
    b32        check_stat_minimal; /* core.checkStat=minimal: size and mtime only (unstable inodes) */
    SnapStats  stats;         /* updated atomically */
} Repo;

typedef struct {
    b32     detached;
    String8 branch;        /* when !detached */
    b32     has_commit;    /* false on an unborn branch */
    Hash    commit;
} Head;

typedef struct {
    String8 *v;            /* repo-relative; may contain glob characters */
    String8 *orig;         /* as the user typed it, for messages */
    b32     *used;
    u32      count;        /* 0 = everything */
} Pathspec;

/* ------------------------------------------------------------------ */
/* store (gyt_store.c) */

Hash     Store_Put(Repo *r, ObjKind kind, String8 payload);       /* thread-safe */
String8  Store_Get(Arena *arena, Repo *r, Hash id, ObjKind *out_kind); /* dies if missing/corrupt */
String8  Store_GetKind(Arena *arena, Repo *r, Hash id, ObjKind want);
b32      Store_Exists(Repo *r, Hash id);
String8  Store_ObjPath(Arena *arena, Repo *r, Hash id);
Hash     Store_ChunkId(String8 data);                            /* id a chunk with these bytes has */
Hash     Store_ObjId(ObjKind kind, String8 payload);             /* id of any object */
ObjKind  Store_KindOf(Repo *r, Hash id);                         /* 0 if missing */
/* records: an object as stored ("gy1" kind payload, or "gyz" compressed) */
String8  Store_EncodeRecord(Arena *arena, Repo *r, ObjKind kind, String8 payload);   /* compressed if worth it */
b32      Store_DecodeRecord(Arena *arena, String8 rec, ObjKind *kind, String8 *payload);
b32      Store_RecordIsCompressed(String8 rec);
String8  Store_GetRecord(Arena *arena, Repo *r, Hash id, ObjKind *kind);   /* checked, as stored */
String8  Store_GetRecordUnchecked(Arena *arena, Repo *r, Hash id, ObjKind *kind);   /* as stored; the receiver checks */
Hash     Store_PutRecord(Repo *r, String8 rec);              /* checked, stored as is; zero id if malformed */
void     Store_Durable(Repo *r);       /* loose objects written so far reach the disk; before refs/index point at them */
void     Repo_SyncBatchBegin(Repo *r);   /* rebase etc.: one flush at the end, not per step (main ends it) */
/* partial clones: fetch whichever of these are missing, in one request
 * (before checking out or reading many objects); single misses are
 * fetched on demand by the readers too */
void     Store_Prefetch(Repo *r, Hash *ids, u64 n);
void     Promisor_Fetch(Repo *r, Hash *ids, u64 n);         /* gyt_remote.c */
u64      Store_FindPrefix(Arena *arena, Repo *r, String8 hex, Hash **out);  /* loose and packed ids starting with hex */

/* packs (gyt_pack.c). An operation that writes many objects brackets its
 * writes with Pack_Begin/Pack_End; Store_Put then appends to one pack file
 * instead of creating a file per object. Everything else is loose, as before. */
#define PACK_MIN_OBJECTS 1024     /* fewer new objects than this: loose files */
#define PACK_MIN_OBJECTS_FSYNC 16 /* ... or this many when objects are flushed (core.fsync) */
typedef struct { u64 packs, objects, bytes; } PackStats;
b32       Pack_Wanted(Repo *r, u64 objects);    /* by GYT_PACK and size */
b32       Pack_Begin(Repo *r);                  /* false if one is already open */
String8   Pack_End(Repo *r);                    /* seal it, make it visible; its name ("pack-<hex>"), empty if nothing was written */
b32       Pack_Has(Repo *r, Hash id);           /* sealed packs and the open one */
void      Pack_Freshen(Repo *r, Hash id, u64 older_than_ns);   /* touch the pack holding id if older (gc's grace period) */
i32       Pack_Put(Repo *r, Hash id, String8 record);  /* 1 written, 0 already there, -1 no open pack */
b32       Pack_ReadRaw(Arena *arena, Repo *r, Hash id, String8 *out, u64 max); /* "gy1"+kind+payload, first `max` bytes */
void      Pack_Reload(Repo *r);                 /* pick up packs other processes sealed */
u64       Pack_FindPrefix(Arena *arena, Repo *r, String8 hex, Hash **out);
PackStats Pack_Stats(Repo *r);
typedef struct { String8 name; u64 objects, bytes, mtime_ns; } PackInfo;
u32       Pack_List(Arena *arena, Repo *r, PackInfo **out);  /* sealed packs, rescanned */
u64       Pack_Ids(Arena *arena, Repo *r, String8 name, Hash **out);
void      Pack_Delete(Repo *r, String8 name);
void      Pack_RemoveStale(Repo *r, u64 older_than_ns);      /* dead writers' tmp files */
b32       Pack_Entry(Repo *r, String8 name, u64 k, Hash *id, String8 *rec);   /* fsck: entry k, as stored */
String8List Pack_Verify(Arena *arena, Repo *r, String8 name);  /* fsck: structural problems */

/* gc (gyt_gc.c) */
void      Gc_Auto(Repo *r, b32 quiet);          /* cheap repack when there are many loose objects or packs */
i32       Reflog_ExpireCmd(Arena *arena, Repo *r, String8 *args, u32 count);   /* reflog expire */

/* rebase in progress (gyt_rebase.c): its branch, short onto, stopped on a conflict */
b32       Rebase_Status(Arena *arena, Repo *r, String8 *branch, String8 *onto, b32 *stopped);
b32       Rebase_Editing(Arena *arena, Repo *r);       /* stopped by an `edit` command */
u64       Rebase_Remaining(Arena *arena, Repo *r);     /* commands left in the todo list */
b32       Pick_Status(Arena *arena, Repo *r, b32 *revert, Hash *id);   /* a cherry-pick or revert stopped (gyt_pick.c) */
void      Pick_Clear(Repo *r);                                          /* reset ends it */

String8  Manifest_Encode(Arena *arena, Manifest *m);
Manifest Manifest_Decode(Arena *arena, String8 s);
String8  Tree_Encode(Arena *arena, Tree *t);
Tree     Tree_Decode(Arena *arena, String8 s);                 /* dies on a bad entry (Tree_Problem) */
Tree     Tree_DecodeRaw(Arena *arena, String8 s);              /* unchecked: fsck reports what's wrong */
char const *Tree_Problem(Tree *t, String8 *name);              /* unsafe/duplicate name, bad kind; 0 if fine */
String8  Commit_Encode(Arena *arena, Commit *c);
Commit   Commit_Decode(Arena *arena, String8 s);
String8  Ident_Format(Arena *arena, Ident id);                   /* "Name <email> 123 +0100" */

Node     Node_Decode(Arena *arena, String8 payload);           /* dies if malformed */
Manifest Repo_ReadManifest(Arena *arena, Repo *r, Hash id);   /* expands the tree; a chunk id gives a one-chunk manifest */
/* the manifest of a file entry (id, size and content from a tree or the
 * index): for small files, made up from the entry without reading data */
Manifest Repo_FileManifest(Arena *arena, Repo *r, Hash id, u64 size, Hash content);
b32      Repo_IsWholeFile(Repo *r, Hash id, u64 size);         /* the entry names a chunk, not a manifest */
Hash     Repo_PutManifest(Repo *r, Manifest *m);               /* builds the tree; uses chunks */
Tree     Repo_ReadTree(Arena *arena, Repo *r, Hash id);
TreeCacheNode *Repo_TreeCached(Repo *r, Hash id);   /* decoded once per process; read-only */
Commit   Repo_ReadCommit(Arena *arena, Repo *r, Hash id);

void     ContentBegin(ContentCtx *c, u64 size);
void     ContentUpdate(ContentCtx *c, String8 data);
Hash     ContentEnd(ContentCtx *c);
Hash     ContentFromBlocks(u64 size, Hash *blocks, u64 count);

/* ------------------------------------------------------------------ */
/* chunking a buffer (gyt_chunk.c) */

typedef struct { u32 *v; u64 count; } ChunkLens;
ChunkLens ChunkBuffer(Arena *arena, Chunker const *c, String8 data, u32 threads);

/* ------------------------------------------------------------------ */
/* repository: init/open, refs, revisions, ancestry, trees (gyt_repo.c) */

void     Repo_Init(Arena *arena, String8 path, String8 branch, b32 bare);   /* safe to rerun, like git init */
Repo    *Repo_Open(Arena *arena);            /* discovers .gyt (or a bare repo) upward from cwd; dies if none */
Repo    *Repo_OpenWork(Arena *arena);        /* same, but needs a working tree */
Repo    *Repo_TryOpen(Arena *arena);         /* 0 if not in a repository */
Repo    *Repo_OpenAt(Arena *arena, String8 path);   /* exactly this repository (bare or not), 0 if none */
void     Repo_SetupParams(Repo *r);          /* chunker and machine profile; for tests */

Head     Repo_Head(Repo *r);
void     Repo_SetHeadBranch(Repo *r, String8 name);
void     Repo_SetHeadDetached(Repo *r, Hash id);
b32      Repo_ValidRefName(String8 name);
String8List Repo_Refs(Arena *arena, Repo *r, String8 kind);   /* "heads", "tags", "remotes/origin": short names, sorted */
b32      Repo_ReadRef(Repo *r, String8 full, Hash *out);     /* e.g. "refs/tags/v1"; follows "ref: " */
void     Repo_WriteRef(Repo *r, String8 full, Hash id);
b32      Repo_DeleteRef(Repo *r, String8 full);
void     Repo_WriteSymref(Repo *r, String8 full, String8 target);
/* compare-and-swap with a lock file, for concurrent pushes: succeeds only if
 * the ref currently has `old` (zero = must not exist); zero `neu` deletes */
b32      Repo_UpdateRef(Repo *r, String8 full, Hash old, Hash neu, String8 *why);
b32      Repo_ReadBranch(Repo *r, String8 name, Hash *out);  /* refs/heads/<name> */

/* reflogs (.gyt/logs/<ref>), like git's: every move of HEAD, a branch, a
 * remote-tracking ref or refs/stash, with who, when and why. The ref
 * writers above append to them; commands say why first. */
typedef struct { Hash old, neu; Ident who; String8 msg; } ReflogEntry;
void     Repo_SetReflogMsg(Repo *r, String8 msg);            /* first line; until changed */
void     Repo_SetReflogDefault(String8 cmd);                 /* when a command sets none (main) */
u64      Repo_ReadReflog(Arena *arena, Repo *r, String8 full, ReflogEntry **out);   /* oldest first */
void     Repo_WriteReflog(Repo *r, String8 full, ReflogEntry *v, u64 n);           /* replace it (stash drop) */
void     Repo_AppendReflog(Repo *r, String8 full, Hash old, Hash neu);
String8  Repo_ReflogPath(Arena *arena, Repo *r, String8 full);
String8  Repo_PreviousBranch(Arena *arena, Repo *r, u64 n);    /* @{-n}: from HEAD's reflog, empty if none */
String8  Repo_FullRefName(Arena *arena, Repo *r, String8 name);  /* "master" -> "refs/heads/master", like revision lookup; empty if none */
void     Repo_WriteBranch(Repo *r, String8 name, Hash id);

b32      Repo_TryResolve(Repo *r, String8 rev, Hash *out);   /* HEAD, @, refs, hex prefix, ~N, ^N */
Hash     Repo_Resolve(Repo *r, String8 rev);                 /* dies like git if not found */
b32      Repo_IsAncestor(Repo *r, Hash ancestor, Hash of);
b32      Repo_MergeBase(Repo *r, Hash a, Hash b, Hash *out);

void     Repo_HashFiles(Repo *r, FileRef **files, u64 count, b32 store); /* fill content (+ manifest if store) */
FileRef  Repo_StoreBytes(Repo *r, String8 path, String8 data, b32 exec); /* bytes in memory, stored as that file */
FileList Repo_FlattenTree(Repo *r, Hash tree);
FileList Repo_CommitFiles(Repo *r, Hash commit);             /* flattened tree of a commit */
/* the files that differ between two trees (zero id: the empty tree), as two
 * sorted lists; subtrees with the same id on both sides aren't read */
void     Repo_TreeDiffFiles(Repo *r, Hash a, Hash b, FileList *out_a, FileList *out_b);
Hash     Repo_BuildTree(Repo *r, FileList files);
/* A stack of work items shared by several threads (object walks). Items
 * are fixed-size and live on `arena`, which must not be a scratch arena:
 * workers push under the lock while the calling thread, working too, uses
 * its scratch. A worker:
 *     while (WorkStack_Pop(ws, &item)) {       // waits; false when all is done
 *         ...read the object, outside the lock...
 *         WorkStack_Lock(ws);
 *         ...WorkStack_Push children (and anything else shared)...
 *         WorkStack_Finish(ws);                // unlock, wake who can go on
 *     }
 * Done means: nothing queued and nobody working (who might push more). */
typedef struct {
    Arena   *arena;
    OS_Sync *sync;
    u8      *v;
    u64      count, cap, pushed_since;
    u32      item, active, waiting;
} WorkStack;
void WorkStack_Init(WorkStack *ws, Arena *arena, u32 item_size);
void WorkStack_Push(WorkStack *ws, void const *item);   /* with the lock held, or before the workers start */
void WorkStack_Run(WorkStack *ws, u32 threads, OS_ThreadFn *worker, void *ctx);
b32  WorkStack_Pop(WorkStack *ws, void *out);
void WorkStack_Lock(WorkStack *ws);
void WorkStack_Finish(WorkStack *ws);

FileRef *FileList_Find(FileList l, String8 path);

/* ------------------------------------------------------------------ */
/* config (gyt_config.c) */

void     Config_AddOverride(Arena *arena, String8 kv);       /* -c key=value */
String8  Config_GlobalPath(Arena *arena);
b32      Config_Get(Arena *arena, Repo *r, String8 key, String8 *out);   /* r may be 0 */
String8  Config_GetOr(Arena *arena, Repo *r, String8 key, String8 def);
b32      Config_Bool(Arena *arena, Repo *r, String8 key, b32 def);
b32      Config_Set(Arena *arena, String8 path, String8 key, String8 value); /* value.str == 0: unset */
String8List Config_List(Arena *arena, Repo *r, b32 global_only, b32 local_only);
Ident    Config_Ident(Arena *arena, Repo *r, b32 committer); /* dies like git if unknown */
Ident    Config_IdentSoft(Arena *arena, Repo *r);             /* never dies (reflogs) */

/* ------------------------------------------------------------------ */
/* paths, pathspecs, ignore and attribute rules, index, scan (gyt_index.c) */

String8  Repo_UserPath(Arena *arena, Repo *r, String8 user);  /* cwd-relative -> repo-relative */
String8  Repo_RootPath(Arena *arena, Repo *r, String8 path);  /* root-relative, normalized */
String8  Repo_ShowPath(Arena *arena, Repo *r, String8 path);  /* repo-relative -> cwd-relative */
String8  Path_Quote(Arena *arena, String8 path);              /* git's C-style quoting when needed */
String8  Path_QuoteEx(Arena *arena, String8 path, b32 quote_space);
String8  Path_Show(Arena *arena, Repo *r, String8 path);      /* cwd-relative and quoted, for messages */
b32      Glob_Match(String8 pattern, String8 text, b32 pathname); /* wildmatch: *, ?, [..], ** */
b32      Glob_Has(String8 s);                                  /* has glob characters (a pathspec that matches by pattern) */

Pathspec Pathspec_Make(Arena *arena, Repo *r, String8 *args, u32 n);
b32      Pathspec_Match(Pathspec *ps, String8 path);          /* marks the matching spec used */
b32      Pathspec_MayMatchUnder(Pathspec *ps, String8 dir);   /* could something under dir match */
void     Pathspec_RequireUsed(Pathspec *ps, b32 fatal);       /* fail like git if a spec matched nothing */

b32      Ignore_Check(Repo *r, String8 path, b32 is_dir);     /* .gitignore/.gytignore, exclude files */

typedef enum { Attr_Unspecified, Attr_Set, Attr_Unset, Attr_Value } AttrState;
typedef struct { AttrState state; String8 value; } AttrValue;
AttrValue Attr_Get(Repo *r, String8 path, String8 name);     /* .gitattributes/.gytattributes */
Chunker  Repo_ChunkerFor(Repo *r, String8 path);             /* default or gyt-chunker/gyt-chunk-size attrs */

void     Index_Load(Repo *r);
void     Index_Save(Repo *r);                                  /* if dirty */
void     Index_ForgetTrees(Repo *r);                          /* the entries were replaced wholesale */
/* .gyt/index.lock, like git's. Commands take it before they change the
 * working tree (Worktree_Write/Remove do), and die then, before touching
 * anything, if another process changed the index since it was read. A save
 * takes it too: a save of stat info only is skipped when the index changed
 * meanwhile or is locked; a save of real changes dies instead. */
void     Index_Lock(Repo *r);
void     Index_HoldForCommand(void);                         /* main: this command changes the index; lock from its first read on */
void     Index_Unlock(Repo *r);                               /* release without saving (before running a child) */
void     Index_Reread(Repo *r);                               /* a child may have changed it: load again when needed */
void     Repo_ForgetRefs(Repo *r);                            /* the same for refs (rebase's exec) */
b32      Index_DirTree(Repo *r, String8 prefix, Hash *out);   /* cached tree of "dir/", if unchanged */
u64      Index_DirsUnder(Repo *r, String8 prefix, IndexDir **first);   /* cached dirs under it, itself included */
void     Index_Put(Repo *r, FileRef f);                        /* add or replace */
void     Index_Remove(Repo *r, String8 path);
b32      FileList_HasPrefix(FileList l, String8 dir_slash);    /* any path starting with "dir/" */
FileList FileList_Tracked(Arena *arena, FileList work);       /* the tracked files of a scan */

typedef struct {
    b32       include_ignored;    /* also list untracked ignored files */
    b32       untracked;          /* list untracked files at all */
    Pathspec *ps;                 /* limit to these paths (0 = all) */
    b32       no_head;            /* Repo_State: leave ws.head empty (the caller reads it if it needs it) */
} ScanOpts;
FileList Repo_ScanWorktree(Repo *r, ScanOpts opts);           /* stat only; content from index if clean */

/* HEAD tree, index and working tree, with tracked files hashed where stat
 * says they may have changed (and the index refreshed when they hadn't) */
typedef struct { FileList head, index, work; b32 has_head; Repo *r; } WorkState;
WorkState Repo_State(Repo *r, ScanOpts opts);

/* ------------------------------------------------------------------ */
/* working tree engines (gyt_worktree.c) */

typedef enum { Move_Checkout, Move_Merge } MoveVerb;          /* only changes the messages */
void     Worktree_Write(Repo *r, FileRef **files, u64 count);  /* materialize, sets mtime_ns */
void     Worktree_Remove(Repo *r, String8 path);              /* delete file, prune empty dirs */
b32      Worktree_MoveTo(Repo *r, WorkState *ws, FileList target, b32 force, MoveVerb verb);
b32      Worktree_MoveToCommit(Repo *r, Hash target, b32 force, MoveVerb verb, WorkState *after);
void     Index_PrimeTree(Repo *r, Hash tree);                 /* the index now equals `tree`? remember it */
i32      Worktree_RestorePaths(Repo *r, Pathspec *ps, FileList *source, b32 to_index, b32 to_work);
String8 *FileList_UnionPaths(Arena *arena, FileList a, FileList b, FileList c, u64 *out_n);

/* ------------------------------------------------------------------ */
/* wire protocol (gyt_proto.c) */

enum { F_MSG = 'M', F_IDS = 'I', F_BITS = 'B', F_OBJ = 'O', F_ZOBJ = 'Z', F_DONE = 'D', F_ERR = 'E' };
typedef struct { u8 type; String8 payload; } Frame;
/* how much of the incoming bytes form the stream: everything until EOF
 * (pipes, sockets, a close-delimited HTTP body), a length, or HTTP chunks */
typedef enum { Body_Raw, Body_Length, Body_Chunked } ConnBody;
typedef struct {
    i32 rfd, wfd;
    u8 *rbuf; usize rpos, rlen;
    u8 *wbuf; usize wlen;
    u64 bytes_in, bytes_out;
    ConnBody in_mode;
    u64 in_left;           /* Length: bytes left; Chunked: bytes left in this chunk */
    b32 in_eof, in_started;
    b32 chunked_out;       /* writes go out as HTTP chunks (Conn_EndBody ends them) */
} Conn;
Conn  *Conn_Open(Arena *arena, i32 rfd, i32 wfd);
void   Conn_Send(Conn *c, u8 type, String8 a, String8 b, String8 d);   /* payload = a ++ b ++ d */
void   Conn_SendMsg(Conn *c, String8 text);
void   Conn_SendDone(Conn *c);
void   Conn_SendError(Conn *c, String8 msg);
void   Conn_Flush(Conn *c);
Frame  Conn_Recv(Arena *arena, Conn *c);        /* flushes first; dies on EOF or an 'E' frame */
void   Conn_EndBody(Conn *c);                   /* flush, and end a chunked body */
void   Conn_SetBody(Conn *c, ConnBody mode, u64 length);
i32    Conn_RawByte(Conn *c);                   /* HTTP headers: -1 at EOF */
usize  Conn_ReadSome(Conn *c, u8 *dst, usize n);   /* stream bytes, 0 at its end */
String8 Conn_RawLine(Arena *arena, Conn *c, usize max);   /* without the CRLF; empty at EOF */
Frame  Conn_Expect(Arena *arena, Conn *c, u8 type);
b32    Conn_AtEOF(Conn *c);                     /* peer closed (nothing buffered either) */

typedef struct { Hash id; ObjKind kind; } ObjRef;
typedef struct { ObjRef *v; u64 count; } ObjList;
typedef struct { u64 objects, bytes; } TransferStats;
/* objects reachable from tips but not from haves, bottom-up (chunks first,
 * commits last, oldest first): what a peer that has `haves` may lack */
ObjList Proto_Needed(Arena *arena, Repo *r, Hash *tips, u64 ntips, Hash *haves, u64 nhaves);
/* everything reachable from tips is present (haves: known-complete commits) */
b32     Proto_Connected(Repo *r, Hash *tips, u64 ntips, Hash *haves, u64 nhaves);   /* in a partial clone, chunks may be missing */
/* partial clones: the same walk leaving out chunks of files bigger than
 * chunk_limit (0: all chunks); objects by id */
ObjList Proto_NeededFiltered(Arena *arena, Repo *r, Hash *tips, u64 ntips, Hash *haves, u64 nhaves, u64 chunk_limit);
b32     Proto_ParseFilter(String8 spec, u64 *chunk_limit);
void    Proto_ServeObjects(Conn *c, Repo *r, b32 lz);   /* server: after an "objects" message */
void    Proto_RequestObjects(Conn *c, Hash *ids, u64 n);   /* client: then Proto_RecvStream */
/* lz: the receiver takes compressed records ('Z' frames), as it said with "caps lz" */
TransferStats Proto_SendObjects(Conn *c, Repo *r, ObjList objs, b32 lz, char const *progress_label);
TransferStats Proto_RecvObjects(Conn *c, Repo *r, char const *progress_label);
/* the same three steps one at a time, for transports without a two-way
 * stream (HTTP: each step is its own request) */
void          Proto_SendOffer(Conn *c, ObjList objs);                                       /* I... D */
u8           *Proto_RecvBitmap(Arena *arena, Conn *c, u64 count, u64 *nwant);              /* B... D, a byte per object */
TransferStats Proto_SendWanted(Conn *c, Repo *r, ObjList objs, u8 *want, u64 nwant, b32 lz, char const *progress_label);  /* O/Z... D */
u8           *Proto_RecvOfferMissing(Arena *arena, Conn *c, Repo *r, u64 *offered, u64 *nwant);  /* bits of the missing */
void          Proto_SendBitmap(Conn *c, u8 *bits, u64 count);
TransferStats Proto_RecvStream(Conn *c, Repo *r, u64 nwant, char const *progress_label);  /* O... D */

typedef struct {
    String8 *names; Hash *ids; u64 count;   /* "refs/heads/main" etc */
    String8  head_target;                    /* "refs/heads/main" unless detached */
    Hash     head_detached;
    b32      caps_lz;                        /* takes compressed records */
    b32      caps_filter, caps_objects;      /* partial clones: filtered fetch, objects by id */
} RefAd;
String8 Proto_Advertise(Arena *arena, Repo *r);
RefAd   Proto_ParseAdvert(Arena *arena, String8 text);
b32     RefAd_Find(RefAd *ad, String8 name, Hash *out);

/* the protocol over HTTP, client side (gyt_http.c) */
b32           Http_IsUrl(String8 url);           /* http:// or https:// */
String8       Url_Redact(Arena *arena, String8 url);   /* without "user:password@", for printing */
RefAd         Http_Advert(Arena *arena, String8 url);
TransferStats Http_Fetch(Arena *arena, Repo *r, String8 url, String8 fetch_msg, char const *progress_label);
String8       Http_Request(Arena *arena, String8 url, String8 msg, char const *op);   /* one message each way */
void          Http_Objects(Arena *arena, Repo *r, String8 url, Hash *ids, u64 n, char const *progress_label);
String8       Http_Push(Arena *arena, Repo *r, String8 url, String8 updates, ObjList objs, b32 lz, char const *progress_label);  /* the status lines */

/* ------------------------------------------------------------------ */
/* output (gyt_out.c) */

typedef struct { Arena *arena; String8List list; b32 color, utf8; } Out;
Out         Out_Make(Arena *arena, Repo *r);         /* r may be 0 */
void        Out_Flush(Out *o);
char const *Out_Col(Out *o, char const *code);       /* code if color is on, else "" */
void        Out_StartPager(Arena *arena, Repo *r);
#define OutF(o, ...) Str8ListPushF((o)->arena, &(o)->list, __VA_ARGS__)
#define C_RESET   "\x1b[0m"
#define C_BOLD    "\x1b[1m"
#define C_DIM     "\x1b[2m"
#define C_RED     "\x1b[31m"
#define C_GREEN   "\x1b[32m"
#define C_YELLOW  "\x1b[33m"
#define C_CYAN    "\x1b[36m"
#define C_BGREEN  "\x1b[1;32m"
#define C_BYELLOW "\x1b[1;33m"
#define C_BCYAN   "\x1b[1;36m"
String8 Fmt_Bytes(Arena *arena, u64 n);
String8 Fmt_Date(Arena *arena, i64 unix_time, i32 tz_minutes);  /* git's default format */
String8 Hash_Short(Arena *arena, Hash h);                     /* 7 hex digits, like git */
String8 Message_Subject(String8 msg);
b32     Arg_Is(String8 arg, char const *s);

/* ------------------------------------------------------------------ */
/* diff (gyt_diff.c) */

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
Blob    Blob_FromFile(Arena *arena, Repo *r, FileRef *f);       /* a stored file (manifest or whole chunk) */
String8 Blob_Read(Arena *arena, Repo *r, Blob *b, u64 lo, u64 hi);
b32     Diff_IsText(Arena *arena, Repo *r, String8 path, Blob *a, Blob *b);   /* attributes, then a NUL sniff */
BinDiff BinDiff_Compute(Arena *arena, Repo *r, Blob *a, Blob *b);

/* changes between two file lists. With `renames`, exact renames (same
 * content, non-empty) are found; Changes_Similar then finds renames by
 * similarity among what's left, as git does */
typedef enum { Ch_Add = 'A', Ch_Mod = 'M', Ch_Del = 'D', Ch_Ren = 'R' } ChKind;
#define RENAME_MAX_SCORE 60000                     /* git's scale: 100% */
typedef struct { ChKind kind; FileRef *a, *b; u32 score; } Change;   /* a: old side, b: new side; score: renames */
typedef struct { Change *v; u64 count; } Changes;
Changes Changes_Compute(Arena *arena, FileList a, FileList b, b32 renames, Pathspec *ps);
void    Changes_Similar(Arena *arena, Repo *r, Changes *ch, b32 a_work, b32 b_work);   /* renames >= 50% similar */
u32     Rename_Percent(u32 score);                 /* git's similarity index */
String8 Diff_RenameName(Arena *arena, String8 a, String8 b);   /* "dir/{a => b}" */
b32     File_Same(FileRef *a, FileRef *b);                 /* content and mode */
b32     File_SameOpt(FileRef *a, FileRef *b);              /* same, or both absent */
String8 Change_Path(Change *c);                            /* new path, or old for deletions */

typedef struct {
    b32 patch, stat, name_only, name_status, hex;
    b32 force_binary;      /* binary report even for text (--summary) */
    b32 a_work, b_work;    /* side's bytes come from the working tree (else the store) */
} DiffOpts;
typedef struct { u64 files, ins, del; } DiffTotals;
void       Diff_Render(Out *o, Repo *r, Changes ch, DiffOpts *opts);
DiffTotals Diff_Totals(Arena *arena, Repo *r, Changes ch, DiffOpts *opts);   /* text lines; binary counts 0 */
String8    Diff_TotalsLine(Arena *arena, DiffTotals t);                     /* " 2 files changed, ..." */

/* ------------------------------------------------------------------ */
/* status (gyt_status.c) */

typedef struct {
    Changes  staged, unstaged;
    String8 *untracked;      /* display paths (collapsed dirs end in '/') */
    u64      untracked_count;
    b32      merging;        /* a merge stopped on conflicts and isn't committed yet */
    String8 *unmerged;       /* its unresolved paths ... */
    char   (*unmerged_xy)[2];/* ... and their short codes: UU AA UD DU */
    u64      unmerged_count;
} Status;
Status   Status_Compute(Arena *arena, WorkState *ws, Pathspec *ps, b32 all_untracked);
void     Status_PrintLong(Out *o, Repo *r, Head h, Status *st, b32 for_commit);
void     Status_PrintLocalChanges(Arena *arena, Repo *r, WorkState *ws);   /* "M\tpath" after a switch; ws 0 (or unset) = scan */
void     Status_AddMerge(Arena *arena, Repo *r, Status *st);  /* unmerged paths move out of the other lists */

/* sparse checkout (gyt_sparse.c): which tracked files are in the working tree */
b32      Sparse_On(Repo *r);
b32      Sparse_Includes(Repo *r, String8 path);             /* always true when not sparse */
void     Sparse_Init(Arena *arena, Repo *r);                  /* clone --sparse: top level only */
u32      Sparse_PercentPresent(Repo *r, FileList index);

/* file locking (gyt_lock.c) */
String8  Locks_Serve(Arena *arena, Repo *r, String8 msg, String8 auth_user, b32 may_write);   /* server: a "locks" request -> reply */
String8  Locks_CheckPush(Arena *arena, Repo *r, Hash neu, Hash *have, u64 nhave, String8 pusher_key);   /* why not, or empty */
b32      Lock_HeldHere(Repo *r, String8 path);              /* this clone holds the lock */
u32      Lock_FileMode(Repo *r, String8 path, b32 exec);     /* lockable files: read-only unless held */
/* a one-message request to a remote ("locks"): its reply text (gyt_remote.c) */
String8  Remote_Request(Arena *arena, Repo *r, String8 url, String8 msg, char const *http_op);

/* ------------------------------------------------------------------ */
/* merge state (gyt_merge.c): a merge that stopped on conflicts. Files in
 * .gyt: MERGE_HEAD (their commit), MERGE_MSG (the commit message to use),
 * MERGE_CONFLICTS (each unresolved path with its base/ours/theirs version). */

typedef struct { String8 path; FileRef *base, *ours, *theirs; } MergeConflict;
typedef struct {
    b32            active;
    Hash           theirs;
    String8        msg;
    MergeConflict *v;
    u64            count;          /* unresolved */
} MergeState;
MergeState Merge_Load(Arena *arena, Repo *r);
void       Merge_Resolve(Repo *r, Pathspec *ps);   /* add/rm: matching conflicts count as resolved */
void       Merge_Clear(Repo *r);                   /* the merge is committed or abandoned */
i32        Merge_CheckoutSide(Repo *r, Pathspec *ps, b32 theirs);   /* checkout --ours/--theirs */

/* the three-way merge of trees (merge, stash apply, rebase's picks): per
 * path, line merges for text, renames followed, conflicts collected */
typedef struct { String8 ours_label, base_label, theirs_label; b32 diff3; } MergeLabels;
typedef struct { String8 path; String8 text; b32 exec; } MarkerFile;
typedef struct {
    FileList       merged;         /* the index after the merge (ours at conflicts) */
    MergeConflict *conf;    u64 nconf;
    MarkerFile    *markers; u64 nmark;       /* conflicted text, with markers */
    FileRef      **left_theirs; u64 nleft;   /* deleted by us: their version goes in the tree */
    String8List    report;         /* "Auto-merging x", "CONFLICT (...)" lines */
} TreeMerge;
MergeLabels Merge_Labels(Arena *arena, Repo *r, String8 ours, String8 base, String8 theirs);   /* + merge.conflictStyle */
TreeMerge   Merge_Trees(Arena *arena, Repo *r, FileList base, b32 has_base, FileList ours, FileList theirs, MergeLabels *lb);
b32         Merge_ApplyToWorktree(Arena *arena, Repo *r, WorkState *ws, TreeMerge *tm);    /* records conflicts too */

/* ------------------------------------------------------------------ */
/* commands */

String8  Message_Clean(Arena *arena, String8 msg, b32 strip_comments);   /* gyt_stage.c */
String8  Editor_Edit(Arena *arena, Repo *r, String8 path, String8 text, b32 sequence);   /* the user edits it */

typedef i32 CmdFn(Arena *arena, String8 *args, u32 count);
CmdFn Cmd_Init, Cmd_Add, Cmd_Rm, Cmd_Mv, Cmd_Commit, Cmd_Status, Cmd_Restore, Cmd_Reset,
      Cmd_Checkout, Cmd_Switch, Cmd_Branch, Cmd_Tag, Cmd_Log, Cmd_Show, Cmd_Diff, Cmd_Merge,
      Cmd_Config, Cmd_RevParse, Cmd_CatFile, Cmd_LsFiles, Cmd_LsTree, Cmd_HashObject,
      Cmd_CheckIgnore, Cmd_CheckAttr,
      Cmd_Clone, Cmd_Fetch, Cmd_Pull, Cmd_Push, Cmd_Remote, Cmd_LsRemote, Cmd_Serve, Cmd_Daemon, Cmd_HttpBackend,
      Cmd_Stats, Cmd_Chunk, Cmd_Sysinfo, Cmd_Gc, Cmd_Reflog, Cmd_Stash, Cmd_Rebase, Cmd_Fsck, Cmd_SparseCheckout,
      Cmd_Lock, Cmd_Unlock, Cmd_Locks, Cmd_CherryPick, Cmd_Revert;

#endif /* GYT_H */
