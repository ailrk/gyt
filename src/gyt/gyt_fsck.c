#include "gyt.h"

#include <setjmp.h>
#include <stdarg.h>
#include <stdio.h>   /* vsnprintf */
#include <stdlib.h>  /* qsort */

/*
 * fsck: check that the repository is whole.
 *
 *   gyt fsck [--deep] [--unreachable] [--no-dangling] [-q]
 *
 * 1. Every stored copy of every object, loose files and each pack entry, in
 *    parallel: the record decodes and hashes to its id. Each pack's index
 *    is checked too (sorted, fanout, entries inside the pack).
 * 2. From every root (refs, HEAD, the index, the reflogs, a merge or rebase
 *    in progress): each referenced object exists and has the right kind;
 *    trees agree with their manifests (size, content hash), manifests and
 *    chunk-tree nodes add up (sizes, counts, levels) and chunks have the
 *    sizes their manifests give. --deep also recomputes every file
 *    version's content hash from its chunks.
 * 3. Refs that don't parse, leftovers of interrupted writes (temporary
 *    files, lock files, a stale gc lock) are reported.
 *
 * Unreferenced commits are "dangling" (the tips of what is unreachable);
 * --unreachable lists every unreachable object. Exit status 1 if anything
 * is wrong; dangling objects and leftovers alone are not errors.
 */

internal char const *kind_name(ObjKind k) {
    switch (k) {
        case Obj_Commit:   return "commit";
        case Obj_Tree:     return "tree";
        case Obj_Manifest: return "manifest";
        case Obj_Node:     return "node";
        case Obj_Chunk:    return "chunk";
        default:           return "object";
    }
}

/* ------------------------------------------------------------------ */
/* 1: every stored object */

typedef enum { Chk_Ok, Chk_Unreadable, Chk_Malformed, Chk_Mismatch } ChkStatus;

typedef struct {
    Hash      id;
    String8   path;          /* loose: the file; packed: empty */
    u32       pack;          /* packed: index into the pack list */
    u64       entry;
    ObjKind   kind;
    u64       size;
    ChkStatus status;
} ObjCheck;

typedef struct {
    Repo     *r;
    PackInfo *packs;
    ObjCheck *v;
    u64       n, next;
} VerifyCtx;

internal void verify_worker(void *p) {
    VerifyCtx *x = (VerifyCtx*)p;
    for (;;) {
        u64 i = AtomicFetchAdd(&x->next, 1);
        if (i >= x->n) break;
        ObjCheck *c = &x->v[i];
        ArenaTemp t = ScratchGet(0, 0);
        String8 rec;
        Hash stored_as = c->id;
        if (c->path.size) {
            rec = OS_FileRead(t.arena, c->path);
            if (!rec.size) { c->status = Chk_Unreadable; ScratchRelease(t); continue; }
        } else if (!Pack_Entry(x->r, x->packs[c->pack].name, c->entry, &stored_as, &rec)) {
            c->status = Chk_Unreadable; ScratchRelease(t); continue;
        } else {
            c->id = stored_as;
        }
        String8 payload;
        if (!Store_DecodeRecord(t.arena, rec, &c->kind, &payload)) c->status = Chk_Malformed;
        else if (!HashMatch(Store_ObjId(c->kind, payload), stored_as)) c->status = Chk_Mismatch;
        else { c->status = Chk_Ok; c->size = payload.size; }
        ScratchRelease(t);
    }
}

typedef struct { Hash id; ObjKind kind; u64 size; } Known;

internal int known_cmp(void const *a, void const *b) { return MemCmp(((Known const*)a)->id.b, ((Known const*)b)->id.b, 32); }

internal Known *known_find(Known *v, u64 n, Hash id) {
    u64 lo = 0, hi = n;
    while (lo < hi) {
        u64 mid = lo + (hi - lo) / 2;
        i32 c = MemCmp(v[mid].id.b, id.b, 32);
        if (!c) return &v[mid];
        if (c < 0) lo = mid + 1; else hi = mid;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* 2: connectivity */

typedef struct {
    Hash    id;
    ObjKind want;
    Hash    from;            /* who refers to it (zero for a root) */
    String8 root;            /* for roots: where it came from */
    u32     level;           /* nodes: expected level */
    b32     check_size;      /* chunks and nodes: expected bytes; manifests: size and content from the tree or index */
    u64     size, chunks;
    Hash    content;
} WalkItem;

typedef struct {
    Arena    *arena;
    Repo     *r;
    Known    *known;
    u64       nknown;
    HashSet   seen;
    WalkItem *stack;
    u64       top, cap;
    u64       errors, promised;
    b32       deep;
    Out      *o;
} Fsck;

internal void push(Fsck *f, WalkItem it) {
    if (f->top == f->cap) {
        u64 cap = f->cap ? f->cap * 2 : 4096;
        WalkItem *n = PushArrayNoZero(f->arena, WalkItem, cap);
        if (f->top) MemCopy(n, f->stack, sizeof(WalkItem) * f->top);
        f->stack = n; f->cap = cap;
    }
    f->stack[f->top++] = it;
}

internal void report(Fsck *f, char const *fmt, ...) __attribute__((format(printf, 2, 3)));
internal void report(Fsck *f, char const *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    OutF(f->o, "%s\n", buf);
    f->errors++;
}

internal String8 who(Fsck *f, WalkItem *it) {
    if (it->root.size) return Str8F(f->arena, " (from %.*s)", Str8Expand(it->root));
    if (HashIsZero(it->from)) return Str8Lit("");
    return Str8F(f->arena, " (in %.*s)", Str8Expand(Hash_Short(f->arena, it->from)));
}

/* decoders die on malformed input; inside the walk a die comes back here */
global jmp_buf g_fsck_jmp;
global String8 g_fsck_die;
internal void fsck_die_hook(String8 msg) { g_fsck_die = msg; longjmp(g_fsck_jmp, 1); }


/* what a file entry (from a tree or the index) names: small files are their
 * one chunk, unless the object is a manifest from before that rule */
internal ObjKind file_want(Fsck *f, Hash id, u64 size) {
    if (size > f->r->whole_max) return Obj_Manifest;
    Known *k = known_find(f->known, f->nknown, id);
    return k && k->kind == Obj_Manifest ? Obj_Manifest : Obj_Chunk;
}

internal void visit(Fsck *f, WalkItem *it) {
    Arena *a = f->arena;
    String8 hex = HashToHex(a, it->id);
    Known *k = known_find(f->known, f->nknown, it->id);
    if (!k && it->want == Obj_Chunk && f->r->partial_remote.size) { f->promised++; return; }   /* left out by the clone's filter */
    if (!k) { report(f, "missing %s %.*s%.*s", kind_name(it->want), Str8Expand(hex), Str8Expand(who(f, it))); return; }
    if (k->kind != it->want) {
        report(f, "error: %.*s: a %s where a %s was expected%.*s", Str8Expand(hex), kind_name(k->kind), kind_name(it->want), Str8Expand(who(f, it)));
        return;
    }
    if (it->want == Obj_Chunk) {
        b32 file = !HashIsZero(it->content);         /* a small file's own chunk (named by a tree or the index) */
        if (it->check_size && k->size != it->size) {
            report(f, "error: chunk %.*s is %llu bytes, its %s says %llu%.*s", Str8Expand(hex),
                   (unsigned long long)k->size, file ? "entry" : "manifest", (unsigned long long)it->size, Str8Expand(who(f, it)));
        }
        if (file && f->deep && k->size == it->size) {   /* the content hash, from the bytes */
            ArenaTemp ct = ScratchGet(&a, 1);
            String8 data = Store_GetKind(ct.arena, f->r, it->id, Obj_Chunk);
            ContentCtx cc;
            ContentBegin(&cc, data.size);
            ContentUpdate(&cc, data);
            if (!HashMatch(ContentEnd(&cc), it->content)) report(f, "error: chunk %.*s: content hash doesn't match its entry%.*s", Str8Expand(hex), Str8Expand(who(f, it)));
            ScratchRelease(ct);
        }
        HashSetInsert(a, &f->seen, it->id);
        return;
    }
    b32 first = HashSetInsert(a, &f->seen, it->id);
    if (!first && it->want != Obj_Manifest) return;        /* manifests: each reference has its own size/content to check */

    ArenaTemp t = ScratchGet(&a, 1);
    ObjKind kind;
    String8 payload = Store_Get(t.arena, f->r, it->id, &kind);
    if (it->want == Obj_Commit) {
        Commit c = Commit_Decode(t.arena, payload);
        push(f, (WalkItem){ .id = c.tree, .want = Obj_Tree, .from = it->id });
        for (u32 i = 0; i < c.parent_count; i++) push(f, (WalkItem){ .id = c.parents[i], .want = Obj_Commit, .from = it->id });
    } else if (it->want == Obj_Tree) {
        Tree tr = Tree_DecodeRaw(t.arena, payload);
        String8 bad = {0};
        char const *why = Tree_Problem(&tr, &bad);
        if (why) {                                         /* checkout refuses it: so does fsck, without descending */
            report(f, "error: tree %.*s: %s '%.*s'%.*s", Str8Expand(hex), why, Str8Expand(Path_Quote(t.arena, bad)), Str8Expand(who(f, it)));
            tr.count = 0;
        }
        for (u64 i = 0; i < tr.count; i++) {
            TreeEntry *e = &tr.entries[i];
            if (e->kind == Entry_Dir) push(f, (WalkItem){ .id = e->id, .want = Obj_Tree, .from = it->id });
            else push(f, (WalkItem){ .id = e->id, .want = file_want(f, e->id, e->size), .from = it->id, .check_size = b_true, .size = e->size, .content = e->content });
        }
    } else if (it->want == Obj_Manifest) {
        Manifest m = Manifest_Decode(t.arena, payload);
        if (it->check_size && (m.size != it->size || !HashMatch(m.content, it->content))) {
            report(f, "error: manifest %.*s (%llu bytes) doesn't match its entry (%llu bytes)%.*s", Str8Expand(hex),
                   (unsigned long long)m.size, (unsigned long long)it->size, Str8Expand(who(f, it)));
        }
        if (first) {
            if (!m.depth) {
                u64 sum = 0;
                for (u64 i = 0; i < m.chunk_count; i++) {
                    sum += m.chunks[i].len;
                    push(f, (WalkItem){ .id = m.chunks[i].id, .want = Obj_Chunk, .from = it->id, .check_size = b_true, .size = m.chunks[i].len });
                }
                if (sum != m.size) report(f, "error: manifest %.*s: chunks add up to %llu bytes, not %llu", Str8Expand(hex), (unsigned long long)sum, (unsigned long long)m.size);
            } else {
                u64 sum = 0, cnt = 0;
                for (u64 i = 0; i < m.top_count; i++) {
                    sum += m.top[i].bytes; cnt += m.top[i].chunks;
                    push(f, (WalkItem){ .id = m.top[i].id, .want = Obj_Node, .from = it->id, .level = m.depth, .check_size = b_true,
                                        .size = m.top[i].bytes, .chunks = m.top[i].chunks });
                }
                if (sum != m.size || cnt != m.chunk_count) report(f, "error: manifest %.*s: its chunk tree doesn't add up", Str8Expand(hex));
            }
            if (f->deep) {                                  /* the content hash, from the bytes */
                Manifest full = Repo_ReadManifest(t.arena, f->r, it->id);
                b32 whole = b_true;
                for (u64 i = 0; i < full.chunk_count && whole; i++) whole = known_find(f->known, f->nknown, full.chunks[i].id) != 0;
                if (whole) {                                /* (missing chunks are reported on their own) */
                    ContentCtx cc;
                    ContentBegin(&cc, full.size);
                    for (u64 i = 0; i < full.chunk_count; i++) {
                        ArenaTemp ct = ScratchGet(&t.arena, 1);
                        ContentUpdate(&cc, Store_GetKind(ct.arena, f->r, full.chunks[i].id, Obj_Chunk));
                        ScratchRelease(ct);
                    }
                    if (!HashMatch(ContentEnd(&cc), full.content)) report(f, "error: manifest %.*s: content hash doesn't match its chunks", Str8Expand(hex));
                }
            }
        }
    } else if (it->want == Obj_Node) {
        Node nd = Node_Decode(t.arena, payload);
        if (nd.level != it->level) report(f, "error: node %.*s is level %u, expected %u", Str8Expand(hex), nd.level, it->level);
        u64 sum = 0, cnt = 0;
        for (u64 i = 0; i < nd.count; i++) {
            sum += nd.v[i].bytes; cnt += nd.v[i].chunks;
            if (nd.level == 1) push(f, (WalkItem){ .id = nd.v[i].id, .want = Obj_Chunk, .from = it->id, .check_size = b_true, .size = nd.v[i].bytes });
            else push(f, (WalkItem){ .id = nd.v[i].id, .want = Obj_Node, .from = it->id, .level = nd.level - 1u, .check_size = b_true,
                                     .size = nd.v[i].bytes, .chunks = nd.v[i].chunks });
        }
        if (it->check_size && (sum != it->size || cnt != it->chunks)) report(f, "error: node %.*s doesn't add up", Str8Expand(hex));
    }
    ScratchRelease(t);
}

/* one visit; a die inside it (a malformed object) is reported instead */
internal void visit_guarded(Fsck *f, WalkItem *it) {
    if (setjmp(g_fsck_jmp) == 0) visit(f, it);
    else report(f, "error: %s %.*s: %.*s", kind_name(it->want), Str8Expand(HashToHex(f->arena, it->id)), Str8Expand(g_fsck_die));
}

/* ------------------------------------------------------------------ */
/* roots and refs */

internal void ref_files(Arena *arena, String8 dir, String8 rel, String8List *out, String8List *locks) {
    OS_NameList names = OS_DirList(arena, Str8PathJoin(arena, dir, rel));
    for (u32 i = 0; i < names.count; i++) {
        String8 child = Str8PathJoin(arena, rel, names.names[i]);
        OS_Kind k = OS_StatPath(Str8PathJoin(arena, dir, child)).kind;
        if (k == OS_Kind_Dir) ref_files(arena, dir, child, out, locks);
        else if (Str8FindSubstr(names.names[i], Str8Lit(".lock")) != STR8_NOT_FOUND || Str8FindSubstr(names.names[i], Str8Lit(".tmp")) != STR8_NOT_FOUND) Str8ListPush(arena, locks, child);
        else if (k == OS_Kind_File) Str8ListPush(arena, out, child);
    }
}

internal void root(Fsck *f, Hash id, ObjKind want, String8 where) {
    if (HashIsZero(id)) return;
    push(f, (WalkItem){ .id = id, .want = want, .root = where });
}

/* ------------------------------------------------------------------ */
/* the command */

i32 Cmd_Fsck(Arena *arena, String8 *args, u32 count) {
    b32 deep = b_false, unreachable = b_false, dangling = b_true, quiet = b_false;
    for (u32 i = 0; i < count; i++) {
        String8 a = args[i];
        if (Arg_Is(a, "--deep")) deep = b_true;
        else if (Arg_Is(a, "--unreachable")) unreachable = b_true;
        else if (Arg_Is(a, "--no-dangling")) dangling = b_false;
        else if (Arg_Is(a, "--dangling") || Arg_Is(a, "--full")) {}
        else if (Arg_Is(a, "-q") || Arg_Is(a, "--quiet")) quiet = b_true;
        else OS_DieF("unknown option '%.*s'", Str8Expand(a));
    }
    Repo *r = Repo_Open(arena);
    r->no_lazy_fetch = b_true;                              /* check what is here */
    u64 t0 = OS_TimeNs();
    Out o = Out_Make(arena, r);
    o.color = b_false;
    Fsck f = { .arena = arena, .r = r, .deep = deep, .o = &o };
    String8List notices = {0};

    /* 1: list every stored copy, then check them all */
    u64 cap = 4096, n = 0;
    ObjCheck *v = PushArrayNoZero(arena, ObjCheck, cap);
    String8 objdir = Str8PathJoin(arena, r->dir, Str8Lit("objects"));
    for (u32 b = 0; b < 256; b++) {
        char sub2[3] = { "0123456789abcdef"[b >> 4], "0123456789abcdef"[b & 15], 0 };
        String8 sub = Str8PathJoin(arena, objdir, Str8C(sub2));
        OS_NameList names = OS_DirList(arena, sub);
        for (u32 i = 0; i < names.count; i++) {
            String8 nm = names.names[i];
            Hash id;
            if (nm.size != HASH_HEX_LEN - 2 || !HashFromHex(Str8Cat2(arena, Str8C(sub2), nm), &id)) {
                Str8ListPushF(arena, &notices, "notice: leftover file objects/%s/%.*s (an interrupted write)", sub2, Str8Expand(nm));
                continue;
            }
            if (n == cap) { ObjCheck *nv = PushArrayNoZero(arena, ObjCheck, cap * 2); MemCopy(nv, v, sizeof(ObjCheck) * n); v = nv; cap *= 2; }
            v[n++] = (ObjCheck){ .id = id, .path = Str8PathJoin(arena, sub, nm) };
        }
    }
    u64 nloose = n;
    PackInfo *packs = 0;
    u32 npacks = Pack_List(arena, r, &packs);
    for (u32 pi = 0; pi < npacks; pi++) {
        String8List perr = Pack_Verify(arena, r, packs[pi].name);
        for (String8Node *nd = perr.first; nd; nd = nd->next) report(&f, "error: %.*s", Str8Expand(nd->string));
        for (u64 k = 0; k < packs[pi].objects; k++) {
            if (n == cap) { ObjCheck *nv = PushArrayNoZero(arena, ObjCheck, cap * 2); MemCopy(nv, v, sizeof(ObjCheck) * n); v = nv; cap *= 2; }
            v[n++] = (ObjCheck){ .pack = pi, .entry = k };
        }
    }
    OS_NameList pdir = OS_DirList(arena, Str8PathJoin(arena, objdir, Str8Lit("pack")));
    for (u32 i = 0; i < pdir.count; i++) {
        String8 nm = pdir.names[i];
        if (Str8HasPrefix(nm, Str8Lit("tmp-")) || (Str8FindSubstr(nm, Str8Lit(".tmp")) != STR8_NOT_FOUND)) {
            Str8ListPushF(arena, &notices, "notice: leftover file objects/pack/%.*s (an interrupted write; gc removes it)", Str8Expand(nm));
            continue;
        }
        /* packs that didn't open (and so were left out above), and packs without an index */
        b32 idx = nm.size > 4 && Str8Match(Str8Skip(nm, nm.size - 4), Str8Lit(".idx"));
        b32 pk  = nm.size > 5 && Str8Match(Str8Skip(nm, nm.size - 5), Str8Lit(".pack"));
        if (!idx && !pk) continue;
        String8 base = Str8Prefix(nm, nm.size - (idx ? 4 : 5));
        b32 listed = b_false;
        for (u32 pi = 0; pi < npacks && !listed; pi++) listed = Str8Match(packs[pi].name, base);
        if (listed) continue;
        b32 has_idx = OS_StatPath(Str8F(arena, "%.*s/pack/%.*s.idx", Str8Expand(objdir), Str8Expand(base))).kind == OS_Kind_File;
        if (idx) report(&f, "error: %.*s: the pack or its index is damaged and can't be read", Str8Expand(base));
        else if (!has_idx) Str8ListPushF(arena, &notices, "notice: objects/pack/%.*s has no index (an interrupted write; its objects aren't used)", Str8Expand(nm));
    }
    VerifyCtx vx = { r, packs, v, n, 0 };
    OS_ParallelRun((u32)Clamp(1, Min((u64)r->threads, n), 64), verify_worker, &vx);

    Known *known = PushArrayNoZero(arena, Known, n + 1);
    u64 nknown = 0;
    for (u64 i = 0; i < n; i++) {
        ObjCheck *c = &v[i];
        String8 where = c->path.size ? Str8F(arena, "objects/%.2s/%.*s", (char*)HashToHex(arena, c->id).str, 62, (char*)HashToHex(arena, c->id).str + 2)
                                     : Str8F(arena, "%.*s entry %llu", Str8Expand(packs[c->pack].name), (unsigned long long)c->entry);
        switch (c->status) {
            case Chk_Ok:         known[nknown++] = (Known){ c->id, c->kind, c->size }; break;
            case Chk_Unreadable: report(&f, "error: %.*s: unreadable", Str8Expand(where)); break;
            case Chk_Malformed:  report(&f, "error: %.*s: object %.*s is malformed", Str8Expand(where), Str8Expand(HashToHex(arena, c->id))); break;
            case Chk_Mismatch:   report(&f, "error: %.*s: object %.*s is corrupt (hash mismatch)", Str8Expand(where), Str8Expand(HashToHex(arena, c->id))); break;
        }
    }
    qsort(known, nknown, sizeof(Known), known_cmp);
    u64 w = 0;                                              /* one entry per id (copies were each checked) */
    for (u64 i = 0; i < nknown; i++) if (!w || !HashMatch(known[w - 1].id, known[i].id)) known[w++] = known[i];
    nknown = w;
    f.known = known; f.nknown = nknown;
    f.seen = HashSetMake(arena, 1 << 16);

    /* 2: roots */
    String8List refs = {0}, locks = {0};
    ref_files(arena, Str8PathJoin(arena, r->dir, Str8Lit("refs")), Str8(0, 0), &refs, &locks);
    for (String8Node *nd = locks.first; nd; nd = nd->next) Str8ListPushF(arena, &notices, "notice: leftover file refs/%.*s (an interrupted ref update)", Str8Expand(nd->string));
    for (String8Node *nd = refs.first; nd; nd = nd->next) {
        String8 full = Str8Cat2(arena, Str8Lit("refs/"), nd->string);
        Hash id;
        String8 body = Str8Trim(OS_FileRead(arena, Str8PathJoin(arena, r->dir, full)));
        if (Str8HasPrefix(body, Str8Lit("ref: "))) {
            if (!Repo_ReadRef(r, full, &id)) report(&f, "error: %.*s: points at %.*s, which doesn't exist", Str8Expand(full), Str8Expand(Str8Skip(body, 5)));
            continue;
        }
        if (!HashFromHex(body, &id)) { report(&f, "error: %.*s: invalid ref (not an object id)", Str8Expand(full)); continue; }
        root(&f, id, Obj_Commit, full);
    }
    String8 head = Str8Trim(OS_FileRead(arena, Str8PathJoin(arena, r->dir, Str8Lit("HEAD"))));
    Hash hid;
    if (HashFromHex(head, &hid)) root(&f, hid, Obj_Commit, Str8Lit("HEAD"));
    else if (!Str8HasPrefix(head, Str8Lit("ref: refs/heads/"))) report(&f, "error: HEAD: invalid (neither a branch nor a commit id)");
    if (!r->bare && OS_StatPath(Str8PathJoin(arena, r->dir, Str8Lit("index"))).kind == OS_Kind_File) {
        Index_Load(r);
        for (u64 i = 0; i < r->index.count; i++) {
            FileRef *e = &r->index.v[i];
            if (HashIsZero(e->manifest)) continue;
            push(&f, (WalkItem){ .id = e->manifest, .want = file_want(&f, e->manifest, e->size), .root = Str8F(arena, "index: %.*s", Str8Expand(e->path)),
                                 .check_size = b_true, .size = e->size, .content = e->content });
        }
    }
    String8List logs = {0};
    ref_files(arena, Str8PathJoin(arena, r->dir, Str8Lit("logs")), Str8(0, 0), &logs, &locks);
    for (String8Node *nd = logs.first; nd; nd = nd->next) {
        ReflogEntry *e = 0;
        u64 ne = Repo_ReadReflog(arena, r, nd->string, &e);
        for (u64 k = 0; k < ne; k++) {
            Hash ids[2] = { e[k].old, e[k].neu };
            for (u32 q = 0; q < 2; q++) {
                if (HashIsZero(ids[q])) continue;
                if (!known_find(known, nknown, ids[q])) {
                    Str8ListPushF(arena, &notices, "notice: reflog %.*s names %.*s, which is gone", Str8Expand(nd->string), Str8Expand(Hash_Short(arena, ids[q])));
                    continue;
                }
                root(&f, ids[q], Obj_Commit, Str8F(arena, "reflog %.*s", Str8Expand(nd->string)));
            }
        }
    }
    char const *state[] = { "MERGE_HEAD", "rebase-merge/orig-head", "rebase-merge/onto" };
    for (u32 i = 0; i < ArrayCount(state); i++) {
        Hash id;
        if (HashFromHex(Str8Trim(OS_FileRead(arena, Str8PathJoin(arena, r->dir, Str8C(state[i])))), &id)) root(&f, id, Obj_Commit, Str8C(state[i]));
    }
    String8 gcpid = Str8Trim(OS_FileRead(arena, Str8PathJoin(arena, r->dir, Str8Lit("gc.pid"))));
    if (gcpid.size && !OS_ProcessAlive((i32)Str8ToU64(gcpid, 10))) Str8ListPush(arena, &notices, Str8Lit("notice: stale gc.pid (a gc that died; the next gc takes it over)"));

    /* the walk; a decoder that dies on a malformed object comes back here */
    OS_SetDieHook(fsck_die_hook);
    while (f.top) {
        WalkItem it = f.stack[--f.top];
        visit_guarded(&f, &it);
    }
    OS_SetDieHook(0);

    /* unreachable objects; dangling = unreachable commits no other unreachable commit has as parent */
    u64 nunreach = 0;
    HashSet parents = HashSetMake(arena, 1024);
    for (u64 i = 0; i < nknown; i++) {
        if (known[i].kind != Obj_Commit || HashSetHas(&f.seen, known[i].id)) continue;
        ArenaTemp t = ScratchGet(&arena, 1);
        Commit c = Repo_ReadCommit(t.arena, r, known[i].id);
        for (u32 k = 0; k < c.parent_count; k++) HashSetInsert(arena, &parents, c.parents[k]);
        ScratchRelease(t);
    }
    for (u64 i = 0; i < nknown; i++) {
        if (HashSetHas(&f.seen, known[i].id)) continue;
        nunreach++;
        String8 hx = HashToHex(arena, known[i].id);
        if (unreachable) OutF(&o, "unreachable %s %.*s\n", kind_name(known[i].kind), Str8Expand(hx));
        else if (dangling && known[i].kind == Obj_Commit && !HashSetHas(&parents, known[i].id)) OutF(&o, "dangling commit %.*s\n", Str8Expand(hx));
    }
    for (String8Node *nd = notices.first; nd; nd = nd->next) OutF(&o, "%.*s\n", Str8Expand(nd->string));
    Out_Flush(&o);
    if (!quiet) {
        f64 secs = (f64)(OS_TimeNs() - t0) / 1e9;
        String8 verdict = f.errors ? Str8F(arena, "%llu problem%s", (unsigned long long)f.errors, f.errors == 1 ? "" : "s") : Str8Lit("no problems");
        String8 promised = f.promised ? Str8F(arena, ", %llu chunks left out (partial clone)", (unsigned long long)f.promised) : Str8Lit("");
        OS_EPrintF("checked %llu objects (%llu loose, %llu in %u pack%s) in %.2f s: %llu reachable, %llu unreachable%.*s; %.*s\n",
                   (unsigned long long)n, (unsigned long long)nloose, (unsigned long long)(n - nloose), npacks, npacks == 1 ? "" : "s", secs,
                   (unsigned long long)f.seen.count, (unsigned long long)nunreach, Str8Expand(promised), Str8Expand(verdict));
    }
    return f.errors ? 1 : 0;
}
