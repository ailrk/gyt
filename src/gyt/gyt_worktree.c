#include "gyt.h"

/*
 * Engines that change files in the working tree:
 *
 *   Worktree_Write          materialize files from the store, in parallel
 *   Worktree_MoveTo         HEAD -> another tree with git's two-way rule
 *   Worktree_MoveToCommit   the same, reading only the subtrees that differ
 *                           (checkout, switch, reset --hard, merge)
 *   Worktree_RestorePaths   copy paths from the index or a tree into the
 *                           index and/or working tree (restore, checkout --,
 *                           reset <paths>)
 */

/* ------------------------------------------------------------------ */
/* materializing files, in parallel:
 *
 *   per batch (bounded by open fds and bytes):
 *     serial    expand manifest, create tmp file next to the target, size it
 *     parallel  jobs of ~4 MiB of chunks: read (hash-verified), pwrite at offset
 *     parallel  hash the written tmp files in 1 MiB blocks -> content hash
 *     serial    compare content, chmod, rename into place
 */

#define OUT_BATCH_FILES 256
#define OUT_JOB_BYTES   MB(4)

typedef struct {
    FileRef  *f;
    String8   abs, tmp;
    i32       fd;
    Manifest  m;
    u64      *offs;
    OS_Map    map;      /* tmp file, mapped for verification */
    u32       mode;
    Hash     *blocks;
    b32       placed;   /* renamed into place */
} OutFile;

typedef struct { u32 file; u64 lo, hi; } OutJob;   /* chunk range, or block range */

typedef struct {
    Repo    *r;
    OutFile *files;
    OutJob  *jobs;
    u64      job_count;
    u64      next;
    u64      created;   /* tmp files made so far */
} OutCtx;

/* a batch that dies (a bad chunk, a full disk) leaves no tmp files behind;
 * files already renamed into place stay, as with git */
internal void out_cleanup(void *p) {
    OutCtx *c = (OutCtx*)p;
    for (u64 i = 0; i < c->created; i++) if (!c->files[i].placed) OS_FileDelete(c->files[i].tmp);
}

internal void out_write_worker(void *p) {
    OutCtx *c = (OutCtx*)p;
    for (;;) {
        u64 i = AtomicFetchAdd(&c->next, 1);
        if (i >= c->job_count) break;
        OutJob  *j = &c->jobs[i];
        OutFile *o = &c->files[j->file];
        for (u64 k = j->lo; k < j->hi; k++) {
            ArenaTemp t = ScratchGet(0, 0);
            String8 data = Store_GetKind(t.arena, c->r, o->m.chunks[k].id, Obj_Chunk);
            if (data.size != o->m.chunks[k].len) OS_DieF("chunk length mismatch in %.*s", Str8Expand(o->f->path));
            if (!OS_FileWriteAt(o->fd, data, o->offs[k])) OS_DieF("cannot write %.*s", Str8Expand(o->tmp));
            ScratchRelease(t);
        }
    }
}

internal void out_hash_worker(void *p) {
    OutCtx *c = (OutCtx*)p;
    for (;;) {
        u64 i = AtomicFetchAdd(&c->next, 1);
        if (i >= c->job_count) break;
        OutJob  *j = &c->jobs[i];
        OutFile *o = &c->files[j->file];
        String8 d = o->map.data;
        o->blocks[j->lo] = HashBytes(Str8Substr(d, j->lo * CONTENT_BLOCK, Min(d.size, (j->lo + 1) * CONTENT_BLOCK)));
    }
}

internal void materialize_batch(Repo *r, FileRef **files, u64 count) {
    /* batch-lifetime data lives on scratch: ba also holds lazily built
     * caches (ignore/attribute rules, index growth) that must outlive it */
    ArenaTemp temp = ScratchGet(&r->arena, 1);
    Arena *ba = temp.arena;
    OutCtx c = {0};
    c.r     = r;
    c.files = PushArray(ba, OutFile, count);

    u64 jobs = 0;
    String8 made = {0};                           /* files come sorted: their directory usually exists already */
    OS_OnExit(out_cleanup, &c);
    for (u64 i = 0; i < count; i++) {
        OutFile *o = &c.files[i];
        o->f    = files[i];
        o->m    = Repo_FileManifest(ba, r, o->f->manifest, o->f->size, o->f->content);
        o->abs  = Str8PathJoin(ba, r->root, o->f->path);
        o->tmp  = Str8F(ba, "%.*s.gyt-tmp%d", Str8Expand(o->abs), OS_GetPid());
        o->offs = PushArrayNoZero(ba, u64, o->m.chunk_count + 1);
        u64 at = 0;
        for (u64 k = 0; k < o->m.chunk_count; k++) { o->offs[k] = at; at += o->m.chunks[k].len; }
        o->offs[o->m.chunk_count] = at;
        if (at != o->m.size) OS_DieF("manifest of %.*s is inconsistent", Str8Expand(o->f->path));
        String8 dir = Str8PathDir(o->abs);
        if (dir.size && !Str8Match(dir, made)) { OS_MkDirP(dir); made = dir; }
        o->mode = Lock_FileMode(r, o->f->path, o->f->exec);    /* lockable files are read-only unless locked here */
        o->fd = OS_FileCreate(o->tmp, o->mode);
        if (o->fd < 0) OS_DieF("cannot write %.*s", Str8Expand(o->abs));
        c.created = i + 1;
        OS_FileResize(o->fd, o->m.size);
        jobs += at / OUT_JOB_BYTES + 1;
    }

    /* a partial clone fetches the batch's missing chunks in one go */
    if (r->partial_remote.size) {
        u64 nids = 0;
        for (u64 i = 0; i < count; i++) nids += c.files[i].m.chunk_count;
        Hash *ids = PushArrayNoZero(ba, Hash, nids + 1);
        u64 k = 0;
        for (u64 i = 0; i < count; i++) for (u64 j = 0; j < c.files[i].m.chunk_count; j++) ids[k++] = c.files[i].m.chunks[j].id;
        Store_Prefetch(r, ids, k);
    }

    /* write */
    c.jobs = PushArrayNoZero(ba, OutJob, jobs);
    for (u64 i = 0; i < count; i++) {
        OutFile *o = &c.files[i];
        for (u64 lo = 0; lo < o->m.chunk_count;) {
            u64 hi = lo, bytes = 0;
            while (hi < o->m.chunk_count && (hi == lo || bytes < OUT_JOB_BYTES)) bytes += o->m.chunks[hi++].len;
            c.jobs[c.job_count++] = (OutJob){ (u32)i, lo, hi };
            lo = hi;
        }
    }
    OS_ParallelRun((u32)Min((u64)r->io_threads, Max(c.job_count, 1ull)), out_write_worker, &c);

    /* verify: content hash of what landed on disk */
    u64 blocks = 0;
    for (u64 i = 0; i < count; i++) {
        OutFile *o = &c.files[i];
        OS_Close(o->fd);
        o->map = OS_FileMap(o->tmp);
        if (!o->map.ok) OS_DieF("cannot read back %.*s", Str8Expand(o->tmp));
        u64 nb = (o->m.size + CONTENT_BLOCK - 1) / CONTENT_BLOCK;
        o->blocks = PushArrayNoZero(ba, Hash, nb + 1);
        blocks += nb;
    }
    c.jobs = PushArrayNoZero(ba, OutJob, blocks + 1);
    c.job_count = 0;
    c.next = 0;
    for (u64 i = 0; i < count; i++) {
        u64 nb = (c.files[i].m.size + CONTENT_BLOCK - 1) / CONTENT_BLOCK;
        for (u64 b = 0; b < nb; b++) c.jobs[c.job_count++] = (OutJob){ (u32)i, b, b + 1 };
    }
    OS_ParallelRun((u32)Min((u64)r->threads, Max(c.job_count, 1ull)), out_hash_worker, &c);

    /* attribute files go in first: they decide the modes of the rest (a
     * lockable file is checked out read-only) */
    b32 attrs = b_false;
    for (u32 pass = 0; pass < 2; pass++) {
        for (u64 i = 0; i < count; i++) {
            OutFile *o = &c.files[i];
            usize sl = Str8FindByteRev(o->f->path, '/');
            String8 base = sl == STR8_NOT_FOUND ? o->f->path : Str8Skip(o->f->path, sl + 1);
            b32 is_attr = Str8Match(base, Str8Lit(".gitattributes")) || Str8Match(base, Str8Lit(".gytattributes"));
            if (is_attr != (pass == 0)) continue;
            Hash got = ContentFromBlocks(o->m.size, o->blocks, (o->m.size + CONTENT_BLOCK - 1) / CONTENT_BLOCK);
            OS_FileUnmap(o->map);
            if (!HashMatch(got, o->m.content)) {
                OS_FileDelete(o->tmp);
                OS_DieF("content hash mismatch rebuilding %.*s", Str8Expand(o->f->path));
            }
            if (pass == 1) o->mode = Lock_FileMode(r, o->f->path, o->f->exec);
            OS_Chmod(o->tmp, o->mode);
            /* remove, then rename, like git: renaming over an existing file
             * makes ext4 write the new file's data out with the next journal
             * commit, so the index flush that follows waited for a whole
             * 1 GiB file to reach the disk */
            OS_FileDelete(o->abs);
            if (!OS_Rename(o->tmp, o->abs)) OS_DieF("cannot replace %.*s", Str8Expand(o->abs));
            o->placed = b_true;
            OS_Stat st = OS_StatPath(o->abs);
            o->f->mtime_ns = st.mtime_ns;
            o->f->statfp = st.fp;
            attrs |= is_attr;
        }
        if (pass == 0 && attrs) r->rules = 0;          /* reread the rules */
    }
    OS_OnExitCancel(out_cleanup, &c);
    ScratchRelease(temp);
}

void Worktree_Write(Repo *r, FileRef **files, u64 count) {
    if (count) Index_Lock(r);                     /* the working tree is about to change */
    for (u64 lo = 0; lo < count;) {
        u64 hi = lo, bytes = 0;
        while (hi < count && hi - lo < OUT_BATCH_FILES && (hi == lo || bytes + files[hi]->size <= r->batch_bytes)) {
            bytes += files[hi]->size;
            hi++;
        }
        materialize_batch(r, files + lo, hi - lo);
        lo = hi;
    }
}

void Worktree_Remove(Repo *r, String8 rel) {
    Index_Lock(r);
    ArenaTemp scratch = ScratchGet(0, 0);
    OS_FileDelete(Str8PathJoin(scratch.arena, r->root, rel));
    for (String8 dir = Str8PathDir(rel); dir.size; dir = Str8PathDir(dir)) {
        if (!OS_RmDir(Str8PathJoin(scratch.arena, r->root, dir))) break;
    }
    ScratchRelease(scratch);
}

/* ------------------------------------------------------------------ */
/* moving the working tree and index to another tree */

/* untracked: 0 local changes, 1 untracked files overwritten, 2 untracked files removed */
internal void conflict_report(Arena *arena, Repo *r, String8List *list, u32 untracked, MoveVerb verb) {
    char const *what = verb == Move_Merge ? "merge" : "checkout";
    if (untracked) OS_ErrorF("The following untracked working tree files would be %s by %s:", untracked == 2 ? "removed" : "overwritten", what);
    else OS_ErrorF("Your local changes to the following files would be overwritten by %s:", what);
    for (String8Node *n = list->first; n; n = n->next) OS_EPrintF("\t%.*s\n", Str8Expand(Path_Show(arena, r, n->string)));
    if (untracked) OS_EPrintF("Please move or remove them before you %s.\n", verb == Move_Merge ? "merge" : "switch branches");
    else OS_EPrintF("Please commit your changes or stash them before you %s.\n", verb == Move_Merge ? "merge" : "switch branches");
    OS_EPrintF("Aborting\n");
}

/* every path in any of three sorted lists, sorted, once */
String8 *FileList_UnionPaths(Arena *arena, FileList a, FileList b, FileList c, u64 *out_n) {
    String8 *v = PushArrayNoZero(arena, String8, a.count + b.count + c.count + 1);
    u64 i = 0, j = 0, k = 0, n = 0;
    while (i < a.count || j < b.count || k < c.count) {
        String8 m = {0};
        b32 have = b_false;
        if (i < a.count) { m = a.v[i].path; have = b_true; }
        if (j < b.count && (!have || Str8Cmp(b.v[j].path, m) < 0)) { m = b.v[j].path; have = b_true; }
        if (k < c.count && (!have || Str8Cmp(c.v[k].path, m) < 0)) { m = c.v[k].path; have = b_true; }
        v[n++] = m;
        if (i < a.count && Str8Match(a.v[i].path, m)) i++;
        if (j < b.count && Str8Match(b.v[j].path, m)) j++;
        if (k < c.count && Str8Match(c.v[k].path, m)) k++;
    }
    *out_n = n;
    return v;
}

/* git's two-way rule from HEAD (ws->head) to `target`: paths that differ
 * between them are updated unless they carry local changes (then nothing is
 * touched and 0 is returned); local changes elsewhere are kept. `force`
 * discards local changes to tracked files everywhere. Without force a path
 * where HEAD and the target agree is skipped, so ws->head and `target` may
 * hold only the paths that differ (Worktree_MoveToCommit). */
internal b32 move_to(Repo *r, WorkState *ws, FileList target, b32 force, MoveVerb verb, Hash tree, WorkState *after);

b32 Worktree_MoveTo(Repo *r, WorkState *ws, FileList target, b32 force, MoveVerb verb) {
    return move_to(r, ws, target, force, verb, (Hash){0}, 0);
}

/* the state after a move, without scanning again: written paths are clean,
 * removed ones are gone, the rest is as it was */
internal void state_after(Repo *r, WorkState *ws, FileRef **writes, u64 nw, String8 *removes, u64 nr, Hash tree, WorkState *out) {
    Arena *arena = r->arena;
    FileList work = { PushArrayNoZero(arena, FileRef, ws->work.count + nw + 1), 0 };
    u64 a = 0, w = 0, d = 0;                 /* writes and removes are in path order */
    while (a < ws->work.count || w < nw) {
        FileRef *o = a < ws->work.count ? &ws->work.v[a] : 0;
        i32 c = !o ? 1 : w == nw ? -1 : Str8Cmp(o->path, writes[w]->path);
        if (c >= 0) {
            FileRef f = *writes[w++];
            f.tracked = b_true; f.ignored = b_false;
            work.v[work.count++] = f;
            if (c == 0) a++;
            continue;
        }
        while (d < nr && Str8Cmp(removes[d], o->path) < 0) d++;
        if (!(d < nr && Str8Match(removes[d], o->path))) work.v[work.count++] = *o;
        a++;
    }
    *out = (WorkState){ .r = r, .work = work, .index = r->index, .has_head = b_true };
    if (r->index_tree_ok && HashMatch(r->index_tree, tree)) {
        out->head.v = PushArrayNoZero(arena, FileRef, r->index.count + 1);
        for (u64 i = 0; i < r->index.count; i++) {
            FileRef f = r->index.v[i];
            f.mtime_ns = 0; f.tracked = b_false; f.ignored = b_false;
            out->head.v[out->head.count++] = f;
        }
    } else {
        out->head = Repo_FlattenTree(r, tree);
    }
}

/* `tree`, if known, is the target's tree id; with it, `after` (if given)
 * gets the state after the move (it isn't set under sparse checkout) */
internal b32 move_to(Repo *r, WorkState *ws, FileList target, b32 force, MoveVerb verb, Hash tree, WorkState *after) {
    Arena *arena = r->arena;
    u64 n;
    String8 *paths = FileList_UnionPaths(arena, ws->head, target, force ? ws->index : (FileList){0}, &n);
    FileRef **writes = PushArrayNoZero(arena, FileRef*, n + 1);
    String8 *removes = PushArrayNoZero(arena, String8, n + 1);
    u64 nw = 0, nr = 0;
    String8List conflicts = {0}, untracked = {0}, untracked_removed = {0};

    for (u64 k = 0; k < n; k++) {
        String8 p = paths[k];
        FileRef *h = FileList_Find(ws->head, p), *t = FileList_Find(target, p), *ix = FileList_Find(ws->index, p);
        FileRef *w = FileList_Find(ws->work, p);
        FileRef *wt = w && w->tracked ? w : 0;
        if (!force) {
            if (File_SameOpt(h, t)) continue;
            /* git's two-way merge: a staged change blocks unless the index
             * already has the target; an unstaged change blocks only if the
             * file exists (a deleted file has nothing to lose) */
            if (!File_SameOpt(ix, h)) {
                if (!ix && w && !w->tracked && !w->ignored) Str8ListPush(arena, t ? &untracked : &untracked_removed, p);
                else if (!File_SameOpt(ix, t)) Str8ListPush(arena, &conflicts, p);
                continue;
            }
            if (wt && !File_Same(wt, ix)) { Str8ListPush(arena, &conflicts, p); continue; }
            /* like git: an untracked (not ignored) file in the way blocks, whatever its content */
            if (t && w && !w->tracked && !w->ignored) { Str8ListPush(arena, &untracked, p); continue; }
        }
        if (t && !Sparse_Includes(r, p)) {                  /* sparse: the index moves, the tree doesn't */
            if (!File_SameOpt(ix, t)) { FileRef e = *t; e.mtime_ns = 0; Index_Put(r, e); }
        } else if (t) {
            if (!(wt && File_Same(wt, t))) writes[nw++] = t;
            else if (!File_SameOpt(ix, t)) { FileRef e = *t; e.size = wt->size; e.mtime_ns = wt->mtime_ns; e.statfp = wt->statfp; Index_Put(r, e); }
        } else if (ix || h) {
            removes[nr++] = p;
        }
    }
    /* a file where the target needs a directory, or untracked files where it needs a file */
    for (u64 k = 0; k < nw && !force; k++) {
        String8 p = writes[k]->path;
        for (usize i = 0; i < p.size; i++) {
            if (p.str[i] != '/') continue;
            FileRef *w = FileList_Find(ws->work, Str8Prefix(p, i));
            if (w && !w->tracked && !w->ignored) Str8ListPush(arena, &untracked, w->path);
        }
        String8 dir = Str8Cat2(arena, p, Str8Lit("/"));
        if (FileList_HasPrefix(ws->work, dir)) {
            for (u64 j = 0; j < ws->work.count; j++) {
                FileRef *w = &ws->work.v[j];
                if (!w->tracked && !w->ignored && Str8HasPrefix(w->path, dir)) Str8ListPush(arena, &untracked, w->path);
            }
        }
    }
    if (conflicts.node_count) { conflict_report(arena, r, &conflicts, 0, verb); return b_false; }
    if (untracked.node_count) { conflict_report(arena, r, &untracked, 1, verb); return b_false; }
    if (untracked_removed.node_count) { conflict_report(arena, r, &untracked_removed, 2, verb); return b_false; }

    for (u64 k = 0; k < nr; k++) {
        Worktree_Remove(r, removes[k]);      /* also prunes now-empty dirs, even if the file was already gone */
        Index_Remove(r, removes[k]);
    }
    Worktree_Write(r, writes, nw);
    for (u64 k = 0; k < nw; k++) Index_Put(r, *writes[k]);
    if (!HashIsZero(tree)) Index_PrimeTree(r, tree);
    Index_Save(r);
    if (after && !HashIsZero(tree) && !Sparse_On(r)) state_after(r, ws, writes, nw, removes, nr, tree, after);
    return b_true;
}

/* HEAD's commit -> the `target` commit. Without force only the paths that
 * differ matter, so only the subtrees whose ids differ are read. `after`,
 * if given, gets the state afterwards, or stays zero (r == 0) if unknown. */
b32 Worktree_MoveToCommit(Repo *r, Hash target, b32 force, MoveVerb verb, WorkState *after) {
    Head h = Repo_Head(r);
    ScanOpts so = { .untracked = b_true, .no_head = h.has_commit && !force };
    WorkState ws = Repo_State(r, so);
    ArenaTemp t = ScratchGet(&r->arena, 1);
    Hash tt = Repo_ReadCommit(t.arena, r, target).tree;
    Hash ht = so.no_head ? Repo_ReadCommit(t.arena, r, h.commit).tree : (Hash){0};
    ScratchRelease(t);
    FileList tl;
    if (so.no_head) Repo_TreeDiffFiles(r, ht, tt, &ws.head, &tl);
    else tl = Repo_FlattenTree(r, tt);
    return move_to(r, &ws, tl, force, verb, tt, after);
}

/* ------------------------------------------------------------------ */
/* restoring paths */

/* copy matching paths from `source` (or the index, if 0) into the index
 * and/or working tree; with a tree source, tracked paths it lacks are removed */
i32 Worktree_RestorePaths(Repo *r, Pathspec *ps, FileList *source, b32 to_index, b32 to_work) {
    Arena *arena = r->arena;
    ScanOpts so = { .untracked = b_false, .ps = ps };
    WorkState ws = Repo_State(r, so);
    MemZero(ps->used, sizeof(b32) * ps->count);
    FileList src = source ? *source : ws.index;
    for (u64 i = 0; i < src.count; i++) Pathspec_Match(ps, src.v[i].path);
    for (u64 i = 0; i < ws.index.count; i++) Pathspec_Match(ps, ws.index.v[i].path);
    Pathspec_RequireUsed(ps, b_false);

    if (to_index) {
        for (u64 i = 0; i < r->index.count;) {
            String8 p = r->index.v[i].path;
            if (Pathspec_Match(ps, p) && !FileList_Find(src, p)) { Index_Remove(r, p); continue; }
            i++;
        }
        for (u64 i = 0; i < src.count; i++) {
            if (!Pathspec_Match(ps, src.v[i].path)) continue;
            FileRef *ix = FileList_Find(r->index, src.v[i].path);
            if (ix && File_Same(ix, &src.v[i])) continue;
            FileRef e = src.v[i];
            e.mtime_ns = 0;
            Index_Put(r, e);
        }
    }
    if (to_work) {
        FileRef **writes = PushArrayNoZero(arena, FileRef*, src.count + 1);
        u64 nw = 0;
        for (u64 i = 0; i < src.count; i++) {
            if (!Pathspec_Match(ps, src.v[i].path) || !Sparse_Includes(r, src.v[i].path)) continue;
            FileRef *w = FileList_Find(ws.work, src.v[i].path);
            if (!(w && File_Same(w, &src.v[i]))) writes[nw++] = &src.v[i];
        }
        if (source) {
            for (u64 i = 0; i < ws.work.count; i++) {
                if (Pathspec_Match(ps, ws.work.v[i].path) && !FileList_Find(src, ws.work.v[i].path)) Worktree_Remove(r, ws.work.v[i].path);
            }
        }
        Worktree_Write(r, writes, nw);
        /* where the index has exactly what was written, take the new stat */
        for (u64 i = 0; i < nw; i++) {
            FileRef *ix = FileList_Find(r->index, writes[i]->path);
            if (ix && File_Same(ix, writes[i])) { ix->size = writes[i]->size; ix->mtime_ns = writes[i]->mtime_ns; ix->statfp = writes[i]->statfp; r->index_dirty = b_true; }
        }
    }
    Index_Save(r);
    return 0;
}

