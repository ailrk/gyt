#include "gyt.h"

#include <stdlib.h>  /* qsort */

/*
 * gc: keep the object store compact.
 *
 *   gyt gc          everything reachable (refs, HEAD, the index) goes into
 *                   one new pack; old packs and loose objects are removed.
 *                   Unreachable objects younger than the grace period
 *                   (gc.pruneExpire, default 2 weeks; --prune=<when>) are
 *                   kept, packed too: an `add` running at the same moment
 *                   has written objects that no ref or index names yet.
 *
 *   gyt gc --auto   run after commit, fetch and push. Does nothing unless
 *                   there are more than gc.auto (6700) loose objects or
 *                   gc.autoPackLimit (50) packs. Then it merges the loose
 *                   objects and the small packs into one, geometrically:
 *                   a pack at least twice the size of everything smaller
 *                   stays, so a big repository is not rewritten for every
 *                   few commits. It copies, never prunes, so it needs no
 *                   reachability walk and can't lose anything.
 *
 * Order is what makes it safe to interrupt: the new pack is sealed (and
 * every object in it verified by hash on the way) before anything is
 * deleted. Only packs and loose objects listed at the start are deleted;
 * whatever other processes write meanwhile is left alone.
 */

#define GC_AUTO_LOOSE   6700
#define GC_AUTO_PACKS   50
#define DAY_NS          (86400ull * 1000000000ull)

internal b32 all_digits(String8 s) {
    if (!s.size) return b_false;
    for (usize i = 0; i < s.size; i++) if (s.str[i] < '0' || s.str[i] > '9') return b_false;
    return b_true;
}

/* hash set slots for about n entries: a power of two, chains of ~1 */
internal u64 set_slots(u64 n) {
    u64 s = 1 << 12;
    while (s < n && s < (1ull << 26)) s <<= 1;
    return s;
}

/* ------------------------------------------------------------------ */
/* lock: one gc at a time */

internal b32 gc_lock(Repo *r) {
    ArenaTemp t = ScratchGet(0, 0);
    String8 path = Str8PathJoin(t.arena, r->dir, Str8Lit("gc.pid"));
    b32 ok = b_false;
    for (u32 attempt = 0; attempt < 2 && !ok; attempt++) {
        i32 fd = OS_FileCreateExclusive(path, 0644);
        if (fd >= 0) {
            OS_WriteAll(fd, Str8F(t.arena, "%d\n", OS_GetPid()));
            OS_Close(fd);
            ok = b_true;
            break;
        }
        i32 pid = (i32)Str8ToU64(Str8Trim(OS_FileRead(t.arena, path)), 10);
        if (pid && OS_ProcessAlive(pid)) break;
        OS_FileDelete(path);                        /* left by a gc that died */
    }
    ScratchRelease(t);
    return ok;
}

internal void gc_unlock(Repo *r) {
    ArenaTemp t = ScratchGet(0, 0);
    OS_FileDelete(Str8PathJoin(t.arena, r->dir, Str8Lit("gc.pid")));
    ScratchRelease(t);
}

/* ------------------------------------------------------------------ */
/* loose objects */

typedef struct { Hash id; u64 mtime_ns; u64 size; } LooseObj;
typedef struct { LooseObj *v; u64 count; } LooseList;

/* every loose object; leftover tmp files of dead writers older than
 * `stale_before` are deleted on the way */
internal LooseList loose_list(Arena *arena, Repo *r, u64 stale_before) {
    LooseList l = {0};
    u64 cap = 1024;
    l.v = PushArrayNoZero(arena, LooseObj, cap);
    String8 objdir = Str8PathJoin(arena, r->dir, Str8Lit("objects"));
    for (u32 b = 0; b < 256; b++) {
        ArenaTemp t = ScratchGet(&arena, 1);
        char sub2[3] = { "0123456789abcdef"[b >> 4], "0123456789abcdef"[b & 15], 0 };
        String8 sub = Str8PathJoin(t.arena, objdir, Str8C(sub2));
        OS_NameList names = OS_DirList(t.arena, sub);
        for (u32 i = 0; i < names.count; i++) {
            String8 n = names.names[i];
            String8 path = Str8PathJoin(t.arena, sub, n);
            OS_Stat st = OS_StatPath(path);
            Hash id;
            if (n.size != HASH_HEX_LEN - 2 || !HashFromHex(Str8Cat2(t.arena, Str8C(sub2), n), &id)) {
                if (Str8FindSubstr(n, Str8Lit(".tmp")) != STR8_NOT_FOUND && st.mtime_ns < stale_before) OS_FileDelete(path);
                continue;
            }
            if (st.kind != OS_Kind_File) continue;
            if (l.count == cap) {
                LooseObj *bigger = PushArrayNoZero(arena, LooseObj, cap * 2);
                MemCopy(bigger, l.v, sizeof(LooseObj) * l.count);
                l.v = bigger; cap *= 2;
            }
            l.v[l.count++] = (LooseObj){ id, st.mtime_ns, st.size };
        }
        ScratchRelease(t);
    }
    return l;
}

/* like git: count one fan-out directory and scale */
internal u64 loose_estimate(Repo *r) {
    ArenaTemp t = ScratchGet(0, 0);
    OS_NameList names = OS_DirList(t.arena, Str8PathJoin(t.arena, r->dir, Str8Lit("objects/17")));
    u64 n = 0;
    for (u32 i = 0; i < names.count; i++) n += names.names[i].size == HASH_HEX_LEN - 2;
    ScratchRelease(t);
    return n * 256;
}

internal void loose_delete(Repo *r, Hash id) {
    ArenaTemp t = ScratchGet(0, 0);
    OS_FileDelete(Store_ObjPath(t.arena, r, id));
    ScratchRelease(t);
}

/* ------------------------------------------------------------------ */
/* reachability */

internal void walk_push(Arena *arena, Hash **stack, u64 *top, u64 *cap, Hash h) {
    if (*top == *cap) {
        Hash *bigger = PushArrayNoZero(arena, Hash, *cap * 2);
        MemCopy(bigger, *stack, sizeof(Hash) * *top);
        *stack = bigger; *cap *= 2;
    }
    (*stack)[(*top)++] = h;
}

/* files under dir, as "<prefix>/<name>" paths */
internal void log_files(Arena *arena, String8 dir, String8 prefix, String8List *out) {
    OS_NameList names = OS_DirList(arena, dir);
    for (u32 i = 0; i < names.count; i++) {
        String8 p = Str8PathJoin(arena, dir, names.names[i]), rel = Str8PathJoin(arena, prefix, names.names[i]);
        OS_Kind k = OS_StatPath(p).kind;
        if (k == OS_Kind_Dir) log_files(arena, p, rel, out);
        else if (k == OS_Kind_File) Str8ListPush(arena, out, rel);
    }
}

/* drop reflog entries from before the cutoff (gc: gc.reflogExpire, 90 days) */
internal void reflogs_expire(Arena *arena, Repo *r, u64 cutoff_unix) {
    String8List logs = {0};
    String8 logdir = Str8PathJoin(arena, r->dir, Str8Lit("logs"));
    Str8ListPush(arena, &logs, Str8Lit("HEAD"));
    log_files(arena, Str8PathJoin(arena, logdir, Str8Lit("refs")), Str8Lit("refs"), &logs);
    for (String8Node *n = logs.first; n; n = n->next) {
        if (Str8Match(n->string, Str8Lit("refs/stash"))) continue;          /* stashes stay until dropped */
        ReflogEntry *v = 0;
        u64 cnt = Repo_ReadReflog(arena, r, n->string, &v), keep = 0;
        for (u64 k = 0; k < cnt; k++) if ((u64)v[k].who.time > cutoff_unix) v[keep++] = v[k];
        if (keep != cnt) Repo_WriteReflog(r, n->string, v, keep);
    }
}

/* every object reachable from refs, HEAD and the index. Commits, trees,
 * manifests and nodes are read; chunks are leaves and only marked. Dies
 * if something reachable is missing, before gc has deleted anything. */
/* Everything reachable is read once, on several threads (a history has
 * thousands of trees; one thread made gc take half a second on 1000
 * commits). The seen set and the stack are shared under the lock and live
 * on the caller's arena, which must not be a scratch arena (workers
 * allocate on it while the calling thread uses its scratch); objects are
 * read outside the lock. */
typedef struct {
    Repo    *r;
    Arena   *arena;
    HashSet *seen;
    Hash    *stack;
    u64      top, cap;
    u32      active, waiting;
    OS_Sync *sync;
} ReachCtx;

internal void reach_worker(void *p) {
    ReachCtx *x = (ReachCtx*)p;
    Repo *r = x->r;
    for (;;) {
        OS_SyncLock(x->sync);
        Hash id;
        for (;;) {
            while (!x->top && x->active) { x->waiting++; OS_SyncWait(x->sync); x->waiting--; }
            if (!x->top) { OS_SyncWakeAll(x->sync); OS_SyncUnlock(x->sync); return; }
            id = x->stack[--x->top];
            if (HashSetInsert(x->arena, x->seen, id)) break;     /* new: read it */
        }
        x->active++;
        OS_SyncUnlock(x->sync);

        ArenaTemp t = ScratchGet(0, 0);
        ObjKind kind;
        String8 payload = Store_Get(t.arena, r, id, &kind);
        /* children: pushed (to read) or only marked (chunks, small files' own chunks) */
        Hash *push = 0, *mark = 0;
        u64 npush = 0, nmark = 0;
        if (kind == Obj_Commit) {
            Commit c = Commit_Decode(t.arena, payload);
            push = PushArrayNoZero(t.arena, Hash, c.parent_count + 1);
            push[npush++] = c.tree;
            for (u32 i = 0; i < c.parent_count; i++) push[npush++] = c.parents[i];
        } else if (kind == Obj_Tree) {
            Tree tr = Tree_Decode(t.arena, payload);
            push = PushArrayNoZero(t.arena, Hash, tr.count + 1);
            mark = PushArrayNoZero(t.arena, Hash, tr.count + 1);
            for (u64 i = 0; i < tr.count; i++) {
                TreeEntry *e = &tr.entries[i];
                /* a small file's own chunk: kept, not read (a partial clone may not have it) */
                if (e->kind != Entry_Dir && Repo_IsWholeFile(r, e->id, e->size)) mark[nmark++] = e->id;
                else push[npush++] = e->id;
            }
        } else if (kind == Obj_Manifest) {
            Manifest m = Manifest_Decode(t.arena, payload);
            if (m.depth) { push = PushArrayNoZero(t.arena, Hash, m.top_count + 1); for (u64 i = 0; i < m.top_count; i++) push[npush++] = m.top[i].id; }
            else         { mark = PushArrayNoZero(t.arena, Hash, m.chunk_count + 1); for (u64 i = 0; i < m.chunk_count; i++) mark[nmark++] = m.chunks[i].id; }
        } else if (kind == Obj_Node) {
            Node nd = Node_Decode(t.arena, payload);
            Hash *dst = PushArrayNoZero(t.arena, Hash, nd.count + 1);
            for (u64 i = 0; i < nd.count; i++) dst[i] = nd.v[i].id;
            if (nd.level == 1) { mark = dst; nmark = nd.count; } else { push = dst; npush = nd.count; }
        }

        OS_SyncLock(x->sync);
        for (u64 i = 0; i < nmark; i++) HashSetInsert(x->arena, x->seen, mark[i]);
        for (u64 i = 0; i < npush; i++) walk_push(x->arena, &x->stack, &x->top, &x->cap, push[i]);
        x->active--;
        if ((npush && x->waiting) || (!x->top && !x->active)) OS_SyncWakeAll(x->sync);
        OS_SyncUnlock(x->sync);
        ScratchRelease(t);
    }
}

internal HashSet reachable(Arena *arena, Repo *r, u64 *roots_out) {
    HashSet seen = HashSetMake(arena, set_slots(Pack_Stats(r).objects + loose_estimate(r)));
    u64 cap = 4096, top = 0, roots = 0;
    Hash *stack = PushArrayNoZero(arena, Hash, cap);

    String8List refs = Repo_Refs(arena, r, Str8Lit(""));
    for (String8Node *n = refs.first; n; n = n->next) {
        Hash id;
        if (Repo_ReadRef(r, Str8Cat2(arena, Str8Lit("refs/"), n->string), &id)) { walk_push(arena, &stack, &top, &cap, id); roots++; }
    }
    Head h = Repo_Head(r);
    if (h.has_commit) { walk_push(arena, &stack, &top, &cap, h.commit); roots++; }
    /* everything a reflog remembers (HEAD@{n}, stash@{n}) stays: that's the
     * safety net after a reset or a rebase */
    String8List logs = {0};
    String8 logdir = Str8PathJoin(arena, r->dir, Str8Lit("logs"));
    if (OS_StatPath(Str8PathJoin(arena, logdir, Str8Lit("HEAD"))).kind == OS_Kind_File) Str8ListPush(arena, &logs, Str8Lit("HEAD"));
    String8List logrefs = {0};
    log_files(arena, Str8PathJoin(arena, logdir, Str8Lit("refs")), Str8Lit("refs"), &logrefs);
    for (String8Node *n = logrefs.first; n; n = n->next) Str8ListPush(arena, &logs, n->string);
    for (String8Node *n = logs.first; n; n = n->next) {
        ReflogEntry *v = 0;
        u64 cnt = Repo_ReadReflog(arena, r, n->string, &v);
        for (u64 k = 0; k < cnt; k++) {
            Hash ids[2] = { v[k].old, v[k].neu };
            for (u32 q = 0; q < 2; q++) {
                if (HashIsZero(ids[q]) || !Store_Exists(r, ids[q])) continue;
                walk_push(arena, &stack, &top, &cap, ids[q]); roots++;
            }
        }
    }
    if (!r->bare) {
        Index_Load(r);
        for (u64 i = 0; i < r->index.count; i++) {
            FileRef *e = &r->index.v[i];
            if (HashIsZero(e->manifest)) continue;
            if (Repo_IsWholeFile(r, e->manifest, e->size)) HashSetInsert(arena, &seen, e->manifest);
            else walk_push(arena, &stack, &top, &cap, e->manifest);
            roots++;
        }
        /* and the trees it remembers, which the next commit reuses (as git keeps the cache-tree's) */
        if (r->index_tree_ok && Store_Exists(r, r->index_tree)) { walk_push(arena, &stack, &top, &cap, r->index_tree); roots++; }
        for (u64 i = 0; i < r->index_dir_count; i++) {
            Hash d = r->index_dirs[i].id;
            if (!HashIsZero(d) && Store_Exists(r, d)) { walk_push(arena, &stack, &top, &cap, d); roots++; }
        }
    }

    ReachCtx x = { .r = r, .arena = arena, .seen = &seen, .stack = stack, .top = top, .cap = cap };
    x.sync = OS_SyncAlloc();
    OS_ParallelRun((u32)Clamp(1, (u64)r->threads, 8), reach_worker, &x);
    OS_SyncFree(x.sync);
    *roots_out = roots;
    return seen;
}

/* ------------------------------------------------------------------ */
/* copying into a new pack */

typedef struct {
    Repo *r;
    Hash *ids;
    u64   count;
    u64   next;
} CopyCtx;

internal void copy_worker(void *p) {
    CopyCtx *c = (CopyCtx*)p;
    for (;;) {
        u64 i = AtomicFetchAdd(&c->next, 1);
        if (i >= c->count) break;
        if (c->r->partial_remote.size && !Store_Exists(c->r, c->ids[i])) continue;   /* promised, not here */
        ArenaTemp t = ScratchGet(0, 0);
        String8 rec = Store_GetRecord(t.arena, c->r, c->ids[i], 0);   /* checked; copied as stored */
        Pack_Put(c->r, c->ids[i], rec);
        ScratchRelease(t);
    }
}

/* the objects into one new pack; its name, empty if there were none */
internal String8 repack(Repo *r, Hash *ids, u64 count) {
    if (!count) return Str8(0, 0);
    if (!Pack_Begin(r)) OS_Die(Str8Lit("gc: cannot create a pack"));
    CopyCtx c = { r, ids, count, 0 };
    OS_ParallelRun((u32)Min((u64)r->io_threads, count), copy_worker, &c);
    return Pack_End(r);
}

/* ------------------------------------------------------------------ */
/* --prune=<when> */

/* "now", "never", "<n>.<unit>[.ago]" with unit minutes/hours/days/weeks;
 * returns the cutoff: unreachable objects older than it are removed */
internal u64 parse_expire(String8 s, u64 now) {
    if (Str8Match(s, Str8Lit("now")))   return now;
    if (Str8Match(s, Str8Lit("never"))) return 0;
    String8 rest = s;
    String8 num = Str8Eat(&rest, '.');
    String8 unit = Str8Eat(&rest, '.');
    if (rest.size && !Str8Match(rest, Str8Lit("ago"))) unit = Str8(0, 0);
    u64 n = Str8ToU64(num, 10), per = 0;
    if      (Str8HasPrefix(unit, Str8Lit("minute"))) per = 60ull * 1000000000ull;
    else if (Str8HasPrefix(unit, Str8Lit("hour")))   per = 3600ull * 1000000000ull;
    else if (Str8HasPrefix(unit, Str8Lit("day")))    per = DAY_NS;
    else if (Str8HasPrefix(unit, Str8Lit("week")))   per = 7 * DAY_NS;
    if (!per || !num.size || !all_digits(num)) OS_DieF("gc: invalid --prune value '%.*s' (try now, never, 2.weeks.ago)", Str8Expand(s));
    return n * per > now ? 0 : now - n * per;
}

/* ------------------------------------------------------------------ */
/* full gc */

internal void gc_full(Arena *arena, Repo *r, u64 expire, b32 quiet) {
    u64 now = OS_TimeUnixNs();
    Pack_RemoveStale(r, now - DAY_NS);
    String8 rexp = Config_GetOr(arena, r, Str8Lit("gc.reflogexpire"), Str8Lit("90.days.ago"));
    u64 rcut = parse_expire(rexp, now);
    if (rcut) reflogs_expire(arena, r, rcut / 1000000000ull);
    u64 roots = 0;
    HashSet keep = reachable(arena, r, &roots);
    u64 reachable_count = keep.count;

    /* what is stored now: these, and only these, get deleted at the end */
    PackInfo *packs = 0;
    u32 npacks = Pack_List(arena, r, &packs);
    LooseList loose = loose_list(arena, r, now - DAY_NS);
    u64 before = 0;
    for (u32 i = 0; i < npacks; i++) before += packs[i].bytes;
    for (u64 i = 0; i < loose.count; i++) before += loose.v[i].size;

    /* recent unreachable objects stay */
    u64 recent = 0;
    for (u64 i = 0; i < loose.count; i++) {
        if (loose.v[i].mtime_ns >= expire && HashSetInsert(arena, &keep, loose.v[i].id)) recent++;
    }
    for (u32 i = 0; i < npacks; i++) {
        if (packs[i].mtime_ns < expire) continue;
        Hash *ids = 0;
        u64 n = Pack_Ids(arena, r, packs[i].name, &ids);
        for (u64 k = 0; k < n; k++) recent += HashSetInsert(arena, &keep, ids[k]);
    }

    Hash *ids = PushArrayNoZero(arena, Hash, keep.count + 1);
    u64 n = 0;
    for (u64 s = 0; s < keep.slot_count; s++) for (HashSetNode *nd = keep.slots[s]; nd; nd = nd->next) {
        if (r->partial_remote.size && !Store_Exists(r, nd->h)) continue;   /* a partial clone's promised objects */
        ids[n++] = nd->h;
    }
    /* already one pack holding exactly what's kept (everything kept is
     * stored, so equal counts mean equal sets) */
    if (npacks == 1 && !loose.count && packs[0].objects == n) {
        if (!quiet) OS_EPrintF("Reachable: %llu objects; already packed, nothing to do\n", (unsigned long long)reachable_count);
        return;
    }

    String8 sealed = repack(r, ids, n);

    /* everything listed at the start is now either in the new pack or
     * expired -- unless a write freshened it since (an add found it already
     * stored and pointed the index at it after the walk): look at the
     * mtimes again, as git's prune does, and keep what's recent now */
    u64 removed_packs = 0, removed_loose = 0;
    String8 pdir = Str8PathJoin(arena, r->dir, Str8Lit("objects/pack"));
    for (u32 i = 0; i < npacks; i++) {
        if (Str8Match(packs[i].name, sealed)) continue;     /* identical contents: it is the new pack */
        b32 was_old = packs[i].mtime_ns < expire;           /* then its unreachable objects weren't kept */
        if (was_old && OS_StatPath(Str8F(arena, "%.*s/%.*s.pack", Str8Expand(pdir), Str8Expand(packs[i].name))).mtime_ns >= expire) continue;
        Pack_Delete(r, packs[i].name);
        removed_packs++;
    }
    for (u64 i = 0; i < loose.count; i++) {
        if (!HashSetHas(&keep, loose.v[i].id) && OS_StatPath(Store_ObjPath(arena, r, loose.v[i].id)).mtime_ns >= expire) continue;
        loose_delete(r, loose.v[i].id);
        removed_loose++;
    }

    PackStats after = Pack_Stats(r);
    if (quiet) return;
    OS_EPrintF("Reachable: %llu objects from %llu roots; kept %llu recent unreachable\n",
               (unsigned long long)reachable_count, (unsigned long long)roots, (unsigned long long)recent);
    if (sealed.size) OS_EPrintF("Packed %llu objects into %.*s\n", (unsigned long long)n, Str8Expand(sealed));
    OS_EPrintF("Removed %llu pack%s and %llu loose object%s; %.*s -> %.*s\n",
               (unsigned long long)removed_packs, removed_packs == 1 ? "" : "s",
               (unsigned long long)removed_loose, removed_loose == 1 ? "" : "s",
               Str8Expand(Fmt_Bytes(arena, before)), Str8Expand(Fmt_Bytes(arena, after.bytes)));
}

/* ------------------------------------------------------------------ */
/* auto gc */

internal int pack_info_cmp(void const *a, void const *b) {
    u64 x = ((PackInfo const*)a)->objects, y = ((PackInfo const*)b)->objects;
    return x < y ? -1 : x > y;
}

internal u64 config_u64(Arena *arena, Repo *r, char const *key, u64 def) {
    String8 v;
    if (!Config_Get(arena, r, Str8C(key), &v) || !all_digits(Str8Trim(v))) return def;
    return Str8ToU64(Str8Trim(v), 10);
}

/* geometric merge of loose objects and small packs; true if it did anything */
internal b32 gc_auto_run(Arena *arena, Repo *r, b32 quiet) {
    u64 loose_limit = config_u64(arena, r, "gc.auto", GC_AUTO_LOOSE);
    u64 pack_limit  = config_u64(arena, r, "gc.autopacklimit", GC_AUTO_PACKS);
    if (loose_limit == 0) return b_false;
    PackInfo *packs = 0;
    u32 npacks = Pack_List(arena, r, &packs);
    if (loose_estimate(r) <= loose_limit && (pack_limit == 0 || npacks <= pack_limit)) return b_false;

    u64 now = OS_TimeUnixNs();
    Pack_RemoveStale(r, now - DAY_NS);
    LooseList loose = loose_list(arena, r, now - DAY_NS);
    qsort(packs, npacks, sizeof(PackInfo), pack_info_cmp);   /* smallest first */
    /* merge from the small end while the next pack is less than twice what
     * is merged so far; always at least the smallest pack when packs are
     * the reason we're here */
    b32 too_many_packs = pack_limit && npacks > pack_limit;
    u64 merged = loose.count;
    u32 take = 0;
    while (take < npacks) {
        b32 small  = packs[take].objects < 2 * merged;
        b32 forced = too_many_packs && take < 2;
        if (!small && !forced) break;
        merged += packs[take].objects;
        take++;
    }
    if (take <= 1 && !loose.count) return b_false;           /* rewriting one pack as itself */

    if (!quiet) OS_EPrintF("Auto packing the repository for optimum performance.\n");
    HashSet set = HashSetMake(arena, set_slots(merged));
    for (u64 i = 0; i < loose.count; i++) HashSetInsert(arena, &set, loose.v[i].id);
    for (u32 i = 0; i < take; i++) {
        Hash *ids = 0;
        u64 n = Pack_Ids(arena, r, packs[i].name, &ids);
        for (u64 k = 0; k < n; k++) HashSetInsert(arena, &set, ids[k]);
    }
    Hash *ids = PushArrayNoZero(arena, Hash, set.count + 1);
    u64 n = 0;
    for (u64 s = 0; s < set.slot_count; s++) for (HashSetNode *nd = set.slots[s]; nd; nd = nd->next) ids[n++] = nd->h;
    String8 sealed = repack(r, ids, n);
    for (u32 i = 0; i < take; i++) if (!Str8Match(packs[i].name, sealed)) Pack_Delete(r, packs[i].name);
    for (u64 i = 0; i < loose.count; i++) loose_delete(r, loose.v[i].id);
    return b_true;
}

void Gc_Auto(Repo *r, b32 quiet) {
    if (r->dry_store || !gc_lock(r)) return;
    ArenaTemp t = ScratchGet(&r->arena, 1);
    gc_auto_run(t.arena, r, quiet);
    ScratchRelease(t);
    gc_unlock(r);
}

/* ------------------------------------------------------------------ */
/* the command */

i32 Cmd_Gc(Arena *arena, String8 *args, u32 count) {
    b32 autom = b_false, quiet = b_false;
    String8 prune = {0};
    for (u32 i = 0; i < count; i++) {
        String8 a = args[i];
        if (Arg_Is(a, "--auto")) autom = b_true;
        else if (Arg_Is(a, "-q") || Arg_Is(a, "--quiet")) quiet = b_true;
        else if (Arg_Is(a, "--no-prune")) prune = Str8Lit("never");
        else if (Arg_Is(a, "--prune")) prune = Str8Lit("2.weeks.ago");
        else if (Str8HasPrefix(a, Str8Lit("--prune="))) prune = Str8Skip(a, 8);
        else OS_DieF("unknown option '%.*s'", Str8Expand(a));
    }
    Repo *r = Repo_Open(arena);
    r->no_lazy_fetch = b_true;                    /* gc works with what is here */
    if (!gc_lock(r)) {
        if (!quiet) OS_EPrintF("gc is already running in this repository\n");
        return autom ? 0 : 1;
    }
    if (autom) {
        gc_auto_run(arena, r, quiet);
    } else {
        if (!prune.size) prune = Config_GetOr(arena, r, Str8Lit("gc.pruneexpire"), Str8Lit("2.weeks.ago"));
        gc_full(arena, r, parse_expire(prune, OS_TimeUnixNs()), quiet);
    }
    gc_unlock(r);
    return 0;
}

/* reflog expire [--expire=<when>] [--all | <ref>...]: what gc does to old
 * entries, now (--expire=now empties them, so gc can prune) */
i32 Reflog_ExpireCmd(Arena *arena, Repo *r, String8 *args, u32 count) {
    String8 when = Config_GetOr(arena, r, Str8Lit("gc.reflogexpire"), Str8Lit("90.days.ago"));
    b32 all = b_false;
    String8List refs = {0};
    for (u32 i = 0; i < count; i++) {
        if (Str8HasPrefix(args[i], Str8Lit("--expire="))) when = Str8Skip(args[i], 9);
        else if (Arg_Is(args[i], "--all")) all = b_true;
        else if (args[i].size && args[i].str[0] == '-') OS_DieF("unknown option '%.*s'", Str8Expand(args[i]));
        else Str8ListPush(arena, &refs, args[i]);
    }
    u64 cut = parse_expire(when, OS_TimeUnixNs());
    if (!cut) return 0;
    if (all) { reflogs_expire(arena, r, cut / 1000000000ull); return 0; }
    for (String8Node *n = refs.first; n; n = n->next) {
        String8 full = Repo_FullRefName(arena, r, n->string);
        if (!full.size) OS_DieF("'%.*s' is not a ref", Str8Expand(n->string));
        ReflogEntry *v = 0;
        u64 cnt = Repo_ReadReflog(arena, r, full, &v), keep = 0;
        for (u64 k = 0; k < cnt; k++) if ((u64)v[k].who.time > cut / 1000000000ull) v[keep++] = v[k];
        if (keep != cnt) Repo_WriteReflog(r, full, v, keep);
    }
    return 0;
}
