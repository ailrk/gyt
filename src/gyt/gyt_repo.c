#include "gyt.h"

#include <stdlib.h>  /* qsort */

#define GYT_DIR        ".gyt"
#define CACHE_MAGIC    "gytcache1"
#define CDC_MIN        KB(16)
#define CDC_AVG        KB(64)
#define CDC_MAX        KB(256)
#define WHOLE_MAX      KB(64)
#define DEFAULT_CHUNKER "fastcdc-2p"
#define PAR_CHUNK_MIN  MB(16)   /* splittable chunkers use all threads above this */
#define RACY_NS        2000000000ull   /* don't trust mtimes this fresh */

struct StatCache {
    FileRef *v;
    u64      count;
};

/* ------------------------------------------------------------------ */
/* init / open */

void Repo_SetupParams(Repo *r) {
    String8 algo = OS_GetEnv(Str8Lit("GYT_CHUNKER"));
    if (!algo.size) algo = Str8Lit(DEFAULT_CHUNKER);
    r->chunker   = ChunkerMake(Str8CStr(r->arena, algo), (u32)CDC_MIN, (u32)CDC_AVG, (u32)CDC_MAX);
    if (!r->chunker.name) OS_DieF("GYT_CHUNKER=%.*s: unknown (try fastcdc, fastcdc-2p, ultracdc, ram, ae)", Str8Expand(algo));
    r->cdc_id    = Str8C(r->chunker.id);
    r->whole_max = WHOLE_MAX;
    /* adapt to the machine: CPU work uses every usable core; writes on a
     * spinning disk use 2 threads (more just seeks); batches stay within
     * a quarter of RAM so data read in one phase is still cached in the next */
    r->sys       = OS_GetSysInfo();
    r->storage   = r->root.size ? OS_StorageOf(r->root) : OS_Storage_Unknown;
    String8 t    = OS_GetEnv(Str8Lit("GYT_THREADS"));
    r->threads   = t.size ? (u32)Str8ToU64(t, 10) : r->sys.cores;
    r->threads   = Clamp(1, r->threads, 256);
    String8 io   = OS_GetEnv(Str8Lit("GYT_IO_THREADS"));
    r->io_threads = io.size ? (u32)Str8ToU64(io, 10)
                  : r->storage == OS_Storage_Rotational ? Min(2u, r->threads) : r->threads;
    r->io_threads = Clamp(1, r->io_threads, 256);
    u64 ram = r->sys.ram_total ? r->sys.ram_total : GB(4);
    r->batch_bytes = Clamp(MB(64), ram / 4, GB(4));
}

void Repo_Init(Arena *arena, String8 path) {
    String8 dir = Str8PathJoin(arena, path, Str8Lit(GYT_DIR));
    if (OS_StatPath(dir).kind != OS_Kind_None) {
        OS_DieF("%.*s already exists", Str8Expand(dir));
    }
    OS_MkDirP(path);
    OS_MkDir(dir);
    String8 objects = Str8PathJoin(arena, dir, Str8Lit("objects"));
    OS_MkDir(objects);
    for (u32 i = 0; i < 256; i++) OS_MkDir(Str8F(arena, "%.*s/%02x", Str8Expand(objects), i));
    OS_MkDirP(Str8PathJoin(arena, dir, Str8Lit("refs/heads")));
    if (!OS_FileWriteAtomic(Str8PathJoin(arena, dir, Str8Lit("HEAD")), Str8Lit("ref: main\n"), 0644)) {
        OS_DieF("cannot write HEAD in %.*s", Str8Expand(dir));
    }
}

Repo *Repo_Open(Arena *arena) {
    String8 cur = OS_GetCwd(arena);
    for (;;) {
        String8 dir = Str8PathJoin(arena, cur, Str8Lit(GYT_DIR));
        if (OS_StatPath(dir).kind == OS_Kind_Dir) {
            Repo *r  = PushStruct(arena, Repo);
            r->arena = arena;
            r->root  = cur;
            r->dir   = dir;
            Repo_SetupParams(r);
            return r;
        }
        if (cur.size <= 1) break;
        cur = Str8PathDir(cur);
        if (cur.size == 0) cur = Str8Lit("/");
    }
    OS_Die(Str8Lit("not a gyt repository (no .gyt found in any parent)"));
}

/* ------------------------------------------------------------------ */
/* refs */

internal String8 branch_path(Arena *arena, Repo *r, String8 name) {
    return Str8F(arena, "%.*s/refs/heads/%.*s", Str8Expand(r->dir), Str8Expand(name));
}

b32 Repo_ValidBranchName(String8 n) {
    if (n.size == 0 || n.str[0] == '-' || n.str[0] == '/' || n.str[n.size-1] == '/') return b_false;
    if (Str8Match(n, Str8Lit("HEAD"))) return b_false;
    if (Str8FindSubstr(n, Str8Lit("..")) != STR8_NOT_FOUND) return b_false;
    if (Str8FindSubstr(n, Str8Lit("//")) != STR8_NOT_FOUND) return b_false;
    for (usize i = 0; i < n.size; i++) {
        u8 c = n.str[i];
        if (c <= ' ' || c == '~' || c == '^' || c == ':' || c == '\\' || c == 127) return b_false;
    }
    return b_true;
}

b32 Repo_ReadBranch(Repo *r, String8 name, Hash *out) {
    ArenaTemp scratch = ScratchGet(0, 0);
    String8 s = Str8Trim(OS_FileRead(scratch.arena, branch_path(scratch.arena, r, name)));
    b32 ok = HashFromHex(s, out);
    ScratchRelease(scratch);
    return ok;
}

void Repo_WriteBranch(Repo *r, String8 name, Hash id) {
    ArenaTemp scratch = ScratchGet(0, 0);
    String8 path = branch_path(scratch.arena, r, name);
    OS_MkDirP(Str8PathDir(path));
    String8 body = Str8Cat2(scratch.arena, HashToHex(scratch.arena, id), Str8Lit("\n"));
    if (!OS_FileWriteAtomic(path, body, 0644)) OS_DieF("cannot write branch %.*s", Str8Expand(name));
    ScratchRelease(scratch);
}

Head Repo_Head(Repo *r) {
    Head h = {0};
    String8 s = Str8Trim(OS_FileRead(r->arena, Str8PathJoin(r->arena, r->dir, Str8Lit("HEAD"))));
    if (Str8HasPrefix(s, Str8Lit("ref: "))) {
        h.branch     = Str8Skip(s, 5);
        h.has_commit = Repo_ReadBranch(r, h.branch, &h.commit);
    } else if (HashFromHex(s, &h.commit)) {
        h.detached   = b_true;
        h.has_commit = b_true;
    } else {
        OS_Die(Str8Lit("HEAD is unreadable"));
    }
    return h;
}

void Repo_SetHeadBranch(Repo *r, String8 name) {
    ArenaTemp scratch = ScratchGet(0, 0);
    String8 body = Str8F(scratch.arena, "ref: %.*s\n", Str8Expand(name));
    OS_FileWriteAtomic(Str8PathJoin(scratch.arena, r->dir, Str8Lit("HEAD")), body, 0644);
    ScratchRelease(scratch);
}

void Repo_SetHeadDetached(Repo *r, Hash id) {
    ArenaTemp scratch = ScratchGet(0, 0);
    String8 body = Str8Cat2(scratch.arena, HashToHex(scratch.arena, id), Str8Lit("\n"));
    OS_FileWriteAtomic(Str8PathJoin(scratch.arena, r->dir, Str8Lit("HEAD")), body, 0644);
    ScratchRelease(scratch);
}

internal void branches_walk(Arena *arena, String8 base, String8 rel, String8List *out) {
    ArenaTemp scratch = ScratchGet(&arena, 1);
    OS_NameList names = OS_DirList(scratch.arena, Str8PathJoin(scratch.arena, base, rel));
    for (u32 i = 0; i < names.count; i++) {
        if (Str8FindSubstr(names.names[i], Str8Lit(".tmp")) != STR8_NOT_FOUND) continue;
        String8 child = Str8PathJoin(arena, rel, names.names[i]);
        OS_Kind k = OS_StatPath(Str8PathJoin(scratch.arena, base, child)).kind;
        if      (k == OS_Kind_Dir)  branches_walk(arena, base, child, out);
        else if (k == OS_Kind_File) Str8ListPush(arena, out, child);
    }
    ScratchRelease(scratch);
}

internal int str8_qsort_cmp(void const *a, void const *b) {
    return Str8Cmp(*(String8 const*)a, *(String8 const*)b);
}

String8List Repo_Branches(Arena *arena, Repo *r) {
    String8List unsorted = {0}, out = {0};
    ArenaTemp scratch = ScratchGet(&arena, 1);
    branches_walk(arena, Str8PathJoin(scratch.arena, r->dir, Str8Lit("refs/heads")), Str8(0, 0), &unsorted);
    String8 *v = PushArrayNoZero(scratch.arena, String8, unsorted.node_count);
    u64 n = 0;
    for (String8Node *it = unsorted.first; it; it = it->next) v[n++] = it->string;
    qsort(v, n, sizeof(String8), str8_qsort_cmp);
    for (u64 i = 0; i < n; i++) Str8ListPush(arena, &out, v[i]);
    ScratchRelease(scratch);
    return out;
}

/* ------------------------------------------------------------------ */
/* revisions: HEAD | <branch> | <hex or unique hex prefix>, each optionally ~N */

internal b32 resolve_prefix(Repo *r, String8 prefix, Hash *out) {
    if (prefix.size < 4 || prefix.size > HASH_HEX_LEN || !Str8IsHex(prefix)) return b_false;
    if (prefix.size == HASH_HEX_LEN) return HashFromHex(prefix, out);
    ArenaTemp scratch = ScratchGet(0, 0);
    String8 dir = Str8F(scratch.arena, "%.*s/objects/%.2s", Str8Expand(r->dir), (char*)prefix.str);
    String8 rest = Str8Skip(prefix, 2);
    OS_NameList names = OS_DirList(scratch.arena, dir);
    u32 found = 0;
    for (u32 i = 0; i < names.count; i++) {
        String8 name = names.names[i];
        if (name.size != HASH_HEX_LEN - 2 || !Str8HasPrefix(name, rest)) continue;
        Hash h;
        if (!HashFromHex(Str8Cat2(scratch.arena, Str8Prefix(prefix, 2), name), &h)) continue;
        ObjKind kind;
        ArenaTemp t = ArenaTempBegin(scratch.arena);
        Store_Get(scratch.arena, r, h, &kind);
        ArenaTempEnd(t);
        if (kind != Obj_Commit) continue;
        *out = h;
        found++;
    }
    ScratchRelease(scratch);
    if (found > 1) OS_DieF("ambiguous revision '%.*s'", Str8Expand(prefix));
    return found == 1;
}

Hash Repo_Resolve(Repo *r, String8 rev) {
    String8 base = rev;
    u64 back = 0;
    usize tilde = Str8FindByteRev(rev, '~');
    if (tilde != STR8_NOT_FOUND) {
        String8 num = Str8Skip(rev, tilde + 1);
        back = num.size ? Str8ToU64(num, 10) : 1;
        base = Str8Prefix(rev, tilde);
    }

    Hash id = {0};
    b32 ok = b_false;
    if (Str8Match(base, Str8Lit("HEAD"))) {
        Head h = Repo_Head(r);
        if (!h.has_commit) OS_Die(Str8Lit("HEAD has no commits yet"));
        id = h.commit; ok = b_true;
    }
    if (!ok && Repo_ValidBranchName(base)) ok = Repo_ReadBranch(r, base, &id);
    if (!ok) ok = resolve_prefix(r, base, &id);
    if (!ok) OS_DieF("unknown revision '%.*s'", Str8Expand(rev));

    ArenaTemp scratch = ScratchGet(0, 0);
    for (u64 i = 0; i < back; i++) {
        Commit c = Repo_ReadCommit(scratch.arena, r, id);
        if (c.parent_count == 0) OS_DieF("'%.*s' goes past the first commit", Str8Expand(rev));
        id = c.parents[0];
    }
    ScratchRelease(scratch);
    return id;
}

/* ------------------------------------------------------------------ */
/* FileList helpers */

internal int fileref_cmp(void const *a, void const *b) {
    return Str8Cmp(((FileRef const*)a)->path, ((FileRef const*)b)->path);
}

/* lists are produced in path order already; only sort if something odd
 * (a hand-edited cache file) broke that */
internal void filelist_ensure_sorted(FileList l) {
    for (u64 i = 1; i < l.count; i++) {
        if (Str8Cmp(l.v[i-1].path, l.v[i].path) > 0) {
            qsort(l.v, l.count, sizeof(FileRef), fileref_cmp);
            return;
        }
    }
}

FileRef *FileList_Find(FileList l, String8 path) {
    u64 lo = 0, hi = l.count;
    while (lo < hi) {
        u64 mid = lo + (hi - lo) / 2;
        i32 c = Str8Cmp(l.v[mid].path, path);
        if (c == 0) return &l.v[mid];
        if (c < 0) lo = mid + 1; else hi = mid;
    }
    return 0;
}

/* status hashes files but doesn't chunk them, so it learns content hashes
 * only. Where the content equals the base's, the base's manifest is the
 * manifest: keep it, so the stat cache can serve the next commit. */
void Repo_AdoptManifests(FileList work, FileList base) {
    for (u64 i = 0; i < work.count; i++) {
        FileRef *w = &work.v[i];
        if (!HashIsZero(w->manifest)) continue;
        FileRef *b = FileList_Find(base, w->path);
        if (b && HashMatch(b->content, w->content)) w->manifest = b->manifest;
    }
}

/* ------------------------------------------------------------------ */
/* stat cache: skip re-reading files whose (path, size, mtime) is unchanged
 *
 *   gytcache1 <chunker-id>\n
 *   <size> <mtime_ns> <exec> <manifest|0*64> <content> <path>\n
 */

internal String8 cache_path(Arena *arena, Repo *r) {
    return Str8PathJoin(arena, r->dir, Str8Lit("statcache"));
}

internal void cache_load(Repo *r) {
    r->cache = PushStruct(r->arena, StatCache);
    if (OS_GetEnv(Str8Lit("GYT_NO_CACHE")).size) return;
    String8 s = OS_FileRead(r->arena, cache_path(r->arena, r));
    String8 header = Str8Eat(&s, '\n');
    String8 want = Str8F(r->arena, CACHE_MAGIC " %.*s", Str8Expand(r->cdc_id));
    if (!Str8Match(header, want)) return;

    u64 lines = 0;
    for (usize i = 0; i < s.size; i++) lines += s.str[i] == '\n';
    r->cache->v = PushArray(r->arena, FileRef, lines);
    while (s.size) {
        String8 line = Str8Eat(&s, '\n');
        FileRef *f = &r->cache->v[r->cache->count];
        f->size     = Str8ToU64(Str8Eat(&line, ' '), 10);
        f->mtime_ns = Str8ToU64(Str8Eat(&line, ' '), 10);
        f->exec     = Str8ToU64(Str8Eat(&line, ' '), 10) != 0;
        String8 m   = Str8Eat(&line, ' ');
        String8 c   = Str8Eat(&line, ' ');
        if (!HashFromHex(c, &f->content)) continue;
        if (!HashFromHex(m, &f->manifest)) MemZero(&f->manifest, sizeof(Hash));
        f->path = line;
        r->cache->count++;
    }
    FileList cl = { r->cache->v, r->cache->count };
    filelist_ensure_sorted(cl);
}

void Repo_SaveCache(Repo *r, FileList files) {
    if (!r->cache_dirty || OS_GetEnv(Str8Lit("GYT_NO_CACHE")).size) return;
    ArenaTemp scratch = ScratchGet(0, 0);
    u64 now = OS_TimeUnixNs();
    String8 header = Str8F(scratch.arena, CACHE_MAGIC " %.*s\n", Str8Expand(r->cdc_id));
    usize cap = header.size;
    for (u64 i = 0; i < files.count; i++) cap += 20 + 1 + 20 + 1 + 2 + 2 * (HASH_HEX_LEN + 1) + files.v[i].path.size + 1;
    u8 *buf = (u8*)ArenaPushAligned(scratch.arena, cap, 1), *p = buf;
    MemCopy(p, header.str, header.size); p += header.size;
    for (u64 i = 0; i < files.count; i++) {
        FileRef *f = &files.v[i];
        if (f->mtime_ns + RACY_NS >= now) continue;  /* could still change within mtime granularity */
        p = PutU64(p, f->size);      *p++ = ' ';
        p = PutU64(p, f->mtime_ns);  *p++ = ' ';
        *p++ = f->exec ? '1' : '0';   *p++ = ' ';
        p = PutHashHex(p, f->manifest);  *p++ = ' ';
        p = PutHashHex(p, f->content);   *p++ = ' ';
        MemCopy(p, f->path.str, f->path.size); p += f->path.size;
        *p++ = '\n';
    }
    OS_FileWriteAtomic(cache_path(scratch.arena, r), Str8Range(buf, p), 0644);
    ScratchRelease(scratch);
}

/* ------------------------------------------------------------------ */
/* snapshot pipeline, run per batch of files:
 *
 *   A  parallel over files:  mmap, cut chunk boundaries
 *   B  parallel over pieces: hash 1 MiB content blocks; hash + store chunks
 *   C  serial:               combine content hash, store manifests, unmap
 *
 * Pieces of one big file spread over all threads, so a single 10 GB file
 * goes as fast as 10,000 small ones. Batches bound how many files are
 * mapped at once (vm.max_map_count) and how much address space is held.
 */

#define BATCH_FILES 2048

typedef struct {
    FileRef  *f;
    OS_Map    map;
    ChunkRef *chunks;
    u64       chunk_count;
    Hash     *blocks;
    u64       block_count;
    b32       deferred;    /* big file of a splittable chunker: cut after phase A */
} SnapFile;

typedef struct {
    u32 file;
    u32 is_chunk;
    u64 index;
    u64 offset;
    u64 len;
} SnapJob;

typedef struct {
    Repo     *r;
    SnapFile *files;
    u64       file_count;
    SnapJob  *jobs;
    u64       job_count;
    u64       next;        /* shared work counter */
    b32       write;
} SnapCtx;

internal void snap_map_worker(void *p) {
    SnapCtx *c = (SnapCtx*)p;
    Repo    *r = c->r;
    for (;;) {
        u64 i = AtomicFetchAdd(&c->next, 1);
        if (i >= c->file_count) break;
        SnapFile *sf = &c->files[i];

        ArenaTemp scratch = ScratchGet(0, 0);
        String8 abs = Str8PathJoin(scratch.arena, r->root, sf->f->path);
        sf->map = OS_FileMap(abs);
        if (!sf->map.ok) OS_DieF("cannot read %.*s", Str8Expand(abs));
        ScratchRelease(scratch);

        String8 d = sf->map.data;
        if (d.size != sf->f->size) {
            OS_DieF("%.*s changed while gyt was reading it", Str8Expand(sf->f->path));
        }
        sf->block_count = (d.size + CONTENT_BLOCK - 1) / CONTENT_BLOCK;
        if (!c->write) continue;

        if (d.size <= r->whole_max) {
            if (d.size) { sf->chunks[0].len = (u32)d.size; sf->chunk_count = 1; }
        } else if (r->chunker.splittable && d.size >= PAR_CHUNK_MIN) {
            sf->deferred = b_true;          /* cut later with every thread */
        } else {
            for (usize at = 0; at < d.size;) {
                usize n = ChunkerCut(&r->chunker, d.str + at, d.size - at);
                sf->chunks[sf->chunk_count++].len = (u32)n;
                at += n;
            }
        }
    }
}

internal void snap_hash_worker(void *p) {
    SnapCtx *c = (SnapCtx*)p;
    for (;;) {
        u64 i = AtomicFetchAdd(&c->next, 1);
        if (i >= c->job_count) break;
        SnapJob  *j  = &c->jobs[i];
        SnapFile *sf = &c->files[j->file];
        String8 piece = Str8(sf->map.data.str + j->offset, j->len);
        if (j->is_chunk) sf->chunks[j->index].id = Store_Put(c->r, Obj_Chunk, piece);
        else             sf->blocks[j->index]    = HashBytes(piece);
    }
}

internal void snapshot_batch(Repo *r, FileRef **files, u64 count, b32 write) {
    ArenaTemp temp = ArenaTempBegin(r->arena);
    SnapCtx c = {0};
    c.r          = r;
    c.write      = write;
    c.file_count = count;
    c.files      = PushArray(r->arena, SnapFile, count);
    for (u64 i = 0; i < count; i++) {
        SnapFile *sf = &c.files[i];
        u64 size   = files[i]->size;
        sf->f      = files[i];
        sf->blocks = PushArrayNoZero(r->arena, Hash, size / CONTENT_BLOCK + 1);
        if (write) sf->chunks = PushArray(r->arena, ChunkRef, size / r->chunker.min + 1);
    }

    /* A */
    u32 threads = (u32)Min((u64)r->threads, count);
    OS_ParallelRun(threads, snap_map_worker, &c);
    for (u64 i = 0; i < count; i++) {           /* A': big files, two-phase on all threads */
        SnapFile *sf = &c.files[i];
        if (!sf->deferred) continue;
        ArenaTemp t = ScratchGet(&r->arena, 1);
        ChunkLens lens = ChunkBuffer(t.arena, &r->chunker, sf->map.data, r->threads);
        for (u64 k = 0; k < lens.count; k++) sf->chunks[k].len = lens.v[k];
        sf->chunk_count = lens.count;
        ScratchRelease(t);
    }

    /* B: build the piece list, biggest work first is unnecessary since
     * pieces are all <= 1 MiB; order is just file order */
    u64 jobs = 0;
    for (u64 i = 0; i < count; i++) jobs += c.files[i].block_count + c.files[i].chunk_count;
    c.jobs = PushArrayNoZero(r->arena, SnapJob, jobs);
    for (u64 i = 0; i < count; i++) {
        SnapFile *sf = &c.files[i];
        u64 size = sf->map.data.size;
        for (u64 b = 0; b < sf->block_count; b++) {
            SnapJob *j = &c.jobs[c.job_count++];
            j->file = (u32)i; j->is_chunk = 0; j->index = b;
            j->offset = b * CONTENT_BLOCK;
            j->len    = Min(CONTENT_BLOCK, size - j->offset);
        }
        u64 at = 0;
        for (u64 k = 0; k < sf->chunk_count; k++) {
            SnapJob *j = &c.jobs[c.job_count++];
            j->file = (u32)i; j->is_chunk = 1; j->index = k;
            j->offset = at;
            j->len    = sf->chunks[k].len;
            at += j->len;
        }
    }
    c.next = 0;
    threads = (u32)Min((u64)(write ? r->io_threads : r->threads), c.job_count);
    OS_ParallelRun(threads ? threads : 1, snap_hash_worker, &c);

    /* C */
    for (u64 i = 0; i < count; i++) {
        SnapFile *sf = &c.files[i];
        FileRef  *f  = sf->f;
        f->content = ContentFromBlocks(sf->map.data.size, sf->blocks, sf->block_count);
        r->stats.files_hashed++;
        if (write) {
            ArenaTemp scratch = ScratchGet(&r->arena, 1);
            Manifest m = {0};
            m.chunker     = sf->map.data.size <= r->whole_max ? Str8Lit("whole") : r->cdc_id;
            m.content     = f->content;
            m.size        = sf->map.data.size;
            m.chunks      = sf->chunks;
            m.chunk_count = sf->chunk_count;
            f->manifest   = Repo_PutManifest(r, &m);
            r->stats.bytes_seen += m.size;
            ScratchRelease(scratch);
        }
        OS_FileUnmap(sf->map);
    }
    ArenaTempEnd(temp);
}

/* ------------------------------------------------------------------ */
/* working tree scan */

typedef struct WalkNode WalkNode;
struct WalkNode { WalkNode *next; FileRef f; };
typedef struct { WalkNode *first, *last; u64 count; b32 warned; } WalkList;

/* Directory entries are visited in the order their full paths sort in:
 * a directory sorts as "name/". That makes the walk's output sorted by
 * Str8Cmp(path) with no global sort ("a.txt" < "a/b" since '.' < '/'). */
typedef struct { String8 name; String8 key; OS_Stat st; } WalkEntry;

internal int walkentry_cmp(void const *a, void const *b) {
    return Str8Cmp(((WalkEntry const*)a)->key, ((WalkEntry const*)b)->key);
}

internal void worktree_walk(Repo *r, String8 rel, WalkList *out) {
    ArenaTemp scratch = ScratchGet(&r->arena, 1);
    String8 abs = Str8PathJoin(scratch.arena, r->root, rel);
    OS_NameList names = OS_DirList(scratch.arena, abs);
    WalkEntry *e = PushArrayNoZero(scratch.arena, WalkEntry, names.count);
    u32 n = 0;
    for (u32 i = 0; i < names.count; i++) {
        String8 name = names.names[i];
        if (rel.size == 0 && Str8Match(name, Str8Lit(GYT_DIR))) continue;
        if (Str8FindByte(name, '\n') != STR8_NOT_FOUND) {
            OS_PrintF("warning: skipping file with newline in name in '%.*s'\n", Str8Expand(rel));
            continue;
        }
        e[n].name = name;
        e[n].st   = OS_StatPath(Str8PathJoin(scratch.arena, abs, name));
        e[n].key  = e[n].st.kind == OS_Kind_Dir ? Str8Cat2(scratch.arena, name, Str8Lit("/")) : name;
        n++;
    }
    qsort(e, n, sizeof(WalkEntry), walkentry_cmp);   /* small: one directory */

    for (u32 i = 0; i < n; i++) {
        String8 child = Str8PathJoin(r->arena, rel, e[i].name);
        OS_Stat st = e[i].st;
        if (st.kind == OS_Kind_Dir) {
            worktree_walk(r, child, out);
        } else if (st.kind == OS_Kind_File) {
            WalkNode *wn = PushStruct(r->arena, WalkNode);
            wn->f.path     = child;
            wn->f.size     = st.size;
            wn->f.mtime_ns = st.mtime_ns;
            wn->f.exec     = (st.mode & 0100) != 0;
            SLLQueuePush(out->first, out->last, wn);
            out->count++;
        } else if (!out->warned) {
            OS_PrintF("warning: skipping '%.*s' (symlinks and special files are not tracked yet)\n",
                      Str8Expand(child));
            out->warned = b_true;
        }
    }
    ScratchRelease(scratch);
}

FileList Repo_ScanWorktree(Repo *r, b32 snapshot) {
    if (!r->cache) cache_load(r);
    WalkList walk = {0};
    worktree_walk(r, Str8(0, 0), &walk);

    FileList l = {0};
    l.v = PushArrayNoZero(r->arena, FileRef, walk.count);
    for (WalkNode *n = walk.first; n; n = n->next) l.v[l.count++] = n->f;
    filelist_ensure_sorted(l);

    FileList cache = { r->cache->v, r->cache->count };
    u64 cache_hits = 0;
    FileRef **todo = PushArrayNoZero(r->arena, FileRef*, l.count);
    u64 todo_count = 0;
    for (u64 i = 0; i < l.count; i++) {
        FileRef *f = &l.v[i];
        FileRef *c = FileList_Find(cache, f->path);
        if (c && c->size == f->size && c->mtime_ns == f->mtime_ns &&
            (!snapshot || !HashIsZero(c->manifest))) {
            f->content  = c->content;
            f->manifest = c->manifest;
            cache_hits++;
            continue;
        }
        todo[todo_count++] = f;
    }
    /* rewrite the cache only if it would change */
    if (todo_count || cache_hits != cache.count) r->cache_dirty = b_true;

    for (u64 lo = 0; lo < todo_count;) {
        u64 hi = lo, bytes = 0;
        while (hi < todo_count && hi - lo < BATCH_FILES && (hi == lo || bytes + todo[hi]->size <= r->batch_bytes)) {
            bytes += todo[hi]->size;
            hi++;
        }
        snapshot_batch(r, todo + lo, hi - lo, snapshot);
        lo = hi;
    }
    return l;
}

/* ------------------------------------------------------------------ */
/* trees <-> flat file lists */

/* files[lo..hi) all share the first `skip` bytes of path; sorted, so each
 * subdirectory's files are contiguous */
internal Hash build_tree(Repo *r, FileList files, u64 lo, u64 hi, usize skip) {
    ArenaTemp scratch = ScratchGet(&r->arena, 1);
    Tree t = {0};
    t.entries = PushArray(scratch.arena, TreeEntry, hi - lo);
    u64 i = lo;
    while (i < hi) {
        String8 rest  = Str8Skip(files.v[i].path, skip);
        usize   slash = Str8FindByte(rest, '/');
        TreeEntry *e  = &t.entries[t.count++];
        if (slash == STR8_NOT_FOUND) {
            FileRef *f = &files.v[i];
            e->kind    = f->exec ? Entry_Exec : Entry_File;
            e->id      = f->manifest;
            e->content = f->content;
            e->size    = f->size;
            e->name    = rest;
            i++;
        } else {
            String8 prefix = Str8Prefix(files.v[i].path, skip + slash + 1); /* "dir/.../name/" */
            u64 j = i;
            while (j < hi && Str8HasPrefix(files.v[j].path, prefix)) j++;
            e->kind = Entry_Dir;
            e->id   = build_tree(r, files, i, j, prefix.size);
            e->name = Str8Prefix(rest, slash);
            i = j;
        }
    }
    Hash id = Store_Put(r, Obj_Tree, Tree_Encode(scratch.arena, &t));
    ScratchRelease(scratch);
    return id;
}

Hash Repo_BuildTree(Repo *r, FileList files) {
    for (u64 i = 0; i < files.count; i++) {
        if (HashIsZero(files.v[i].manifest)) {
            OS_DieF("internal: %.*s was not snapshotted", Str8Expand(files.v[i].path));
        }
    }
    return build_tree(r, files, 0, files.count, 0);
}

internal void flatten_into(Repo *r, Hash tree, String8 prefix, WalkList *out) {
    Tree t = Repo_ReadTree(r->arena, r, tree);
    for (u64 i = 0; i < t.count; i++) {
        TreeEntry *e = &t.entries[i];
        String8 path = Str8PathJoin(r->arena, prefix, e->name);
        if (e->kind == Entry_Dir) {
            flatten_into(r, e->id, path, out);
        } else {
            WalkNode *n = PushStruct(r->arena, WalkNode);
            n->f.path     = path;
            n->f.manifest = e->id;
            n->f.content  = e->content;
            n->f.size     = e->size;
            n->f.exec     = e->kind == Entry_Exec;
            SLLQueuePush(out->first, out->last, n);
            out->count++;
        }
    }
}

FileList Repo_FlattenTree(Repo *r, Hash tree) {
    WalkList walk = {0};
    flatten_into(r, tree, Str8(0, 0), &walk);
    FileList l = {0};
    l.v = PushArrayNoZero(r->arena, FileRef, walk.count);
    for (WalkNode *n = walk.first; n; n = n->next) l.v[l.count++] = n->f;
    filelist_ensure_sorted(l);   /* trees are written in path order; no-op normally */
    return l;
}
