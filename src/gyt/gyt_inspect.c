#include "gyt.h"

/*
 * Commands that look at history and objects, plus repository setup:
 * init, config, log, show, rev-parse, cat-file, ls-files, ls-tree,
 * hash-object, check-ignore, check-attr.
 */

/* ------------------------------------------------------------------ */
/* init */

i32 Cmd_Init(Arena *arena, String8 *args, u32 count) {
    String8 dir = Str8Lit("."), branch = {0};
    b32 quiet = b_false, bare = b_false;
    for (u32 i = 0; i < count; i++) {
        String8 a = args[i];
        if ((Arg_Is(a, "-b") || Arg_Is(a, "--initial-branch")) && i + 1 < count) branch = args[++i];
        else if (Str8HasPrefix(a, Str8Lit("--initial-branch="))) branch = Str8Skip(a, 17);
        else if (Arg_Is(a, "-q") || Arg_Is(a, "--quiet")) quiet = b_true;
        else if (Arg_Is(a, "--bare")) bare = b_true;
        else if (a.size && a.str[0] == '-') OS_DieF("unknown option '%.*s'", Str8Expand(a));
        else dir = a;
    }
    if (!branch.size) branch = Config_GetOr(arena, 0, Str8Lit("init.defaultBranch"), Str8Lit("master"));
    if (!Repo_ValidRefName(branch)) OS_DieF("invalid initial branch name: '%.*s'", Str8Expand(branch));
    String8 abs = dir.size && dir.str[0] == '/' ? dir : Str8PathJoin(arena, OS_GetCwd(arena), dir);
    OS_MkDirP(abs);
    if (OS_ChDir(abs)) abs = OS_GetCwd(arena);          /* normalized, like git prints it */
    String8 gdir = bare ? abs : Str8PathJoin(arena, abs, Str8Lit(".gyt"));
    b32 existed = OS_StatPath(Str8PathJoin(arena, gdir, Str8Lit("HEAD"))).kind == OS_Kind_File;
    Repo_Init(arena, abs, branch, bare);
    if (!quiet) OS_PrintF("%s Gyt repository in %.*s/\n", existed ? "Reinitialized existing" : "Initialized empty", Str8Expand(gdir));
    return 0;
}

/* ------------------------------------------------------------------ */
/* config */

i32 Cmd_Config(Arena *arena, String8 *args, u32 count) {
    b32 use_global = b_false, local = b_false, list = b_false, unset = b_false, get = b_false;
    String8 *pos = PushArrayNoZero(arena, String8, count + 1);
    u32 npos = 0;
    for (u32 i = 0; i < count; i++) {
        String8 a = args[i];
        if (Arg_Is(a, "--global")) use_global = b_true;
        else if (Arg_Is(a, "--local")) local = b_true;
        else if (Arg_Is(a, "-l") || Arg_Is(a, "--list")) list = b_true;
        else if (Arg_Is(a, "--unset")) unset = b_true;
        else if (Arg_Is(a, "--get")) get = b_true;
        else if (a.size && a.str[0] == '-') OS_DieF("unknown option '%.*s'", Str8Expand(a));
        else pos[npos++] = a;
    }
    /* newer subcommand syntax: config get|set|unset|list */
    if (npos && (Arg_Is(pos[0], "get") || Arg_Is(pos[0], "set") || Arg_Is(pos[0], "unset") || Arg_Is(pos[0], "list"))) {
        if (Arg_Is(pos[0], "list")) list = b_true;
        if (Arg_Is(pos[0], "unset")) unset = b_true;
        if (Arg_Is(pos[0], "get")) get = b_true;
        pos++; npos--;
    }
    Repo *r = Repo_TryOpen(arena);
    if (list) {
        String8List l = Config_List(arena, r, use_global, local);
        for (String8Node *n = l.first; n; n = n->next) OS_PrintF("%.*s\n", Str8Expand(n->string));
        return 0;
    }
    if (!npos) OS_Die(Str8Lit("usage: gyt config [--use_global|--local] <name> [<value>] | --unset <name> | --list"));
    String8 path;
    if (use_global) path = Config_GlobalPath(arena);
    else {
        if (!r) OS_Die(Str8Lit("not in a gyt directory"));
        path = Str8PathJoin(arena, r->dir, Str8Lit("config"));
    }
    if (unset) {
        Config_Set(arena, path, pos[0], Str8(0, 0));
        return 0;
    }
    if (npos == 1 || get) {
        String8 v;
        if (use_global || local) {
            /* only that file */
            Repo *scope = local ? r : 0;
            if (use_global) { if (!Config_Get(arena, 0, pos[0], &v)) return 1; }
            else if (!Config_Get(arena, scope, pos[0], &v)) return 1;
        } else if (!Config_Get(arena, r, pos[0], &v)) {
            return 1;
        }
        OS_PrintF("%.*s\n", Str8Expand(v));
        return 0;
    }
    if (Str8FindByte(pos[0], '.') == STR8_NOT_FOUND) OS_DieF("key does not contain a section: %.*s", Str8Expand(pos[0]));
    if (!Config_Set(arena, path, pos[0], pos[1])) OS_DieF("invalid key: %.*s", Str8Expand(pos[0]));
    return 0;
}

/* ------------------------------------------------------------------ */
/* log */

typedef struct { Hash id; i64 time; } QItem;
typedef struct { QItem *v; u64 count, cap; } CommitQueue;   /* max-heap on committer time */

internal void q_push(Arena *arena, CommitQueue *q, Hash id, i64 time) {
    if (q->count == q->cap) {
        u64 cap = q->cap ? q->cap * 2 : 256;
        QItem *v = PushArrayNoZero(arena, QItem, cap);
        if (q->count) MemCopy(v, q->v, sizeof(QItem) * q->count);
        q->v = v; q->cap = cap;
    }
    u64 i = q->count++;
    q->v[i] = (QItem){ id, time };
    while (i && q->v[(i - 1) / 2].time < q->v[i].time) {
        QItem t = q->v[i]; q->v[i] = q->v[(i - 1) / 2]; q->v[(i - 1) / 2] = t;
        i = (i - 1) / 2;
    }
}

internal Hash q_pop(CommitQueue *q) {
    Hash top = q->v[0].id;
    q->v[0] = q->v[--q->count];
    for (u64 i = 0;;) {
        u64 l = 2 * i + 1, r = l + 1, m = i;
        if (l < q->count && q->v[l].time > q->v[m].time) m = l;
        if (r < q->count && q->v[r].time > q->v[m].time) m = r;
        if (m == i) break;
        QItem t = q->v[i]; q->v[i] = q->v[m]; q->v[m] = t;
        i = m;
    }
    return top;
}

/* "HEAD -> master, tag: v1, feature" for each commit a ref points at */
typedef struct { Hash id; String8 label; u32 kind; } Deco;   /* kind: 0 HEAD, 1 tag, 2 branch */
typedef struct { Deco *v; u64 count; } Decos;

internal Decos load_decorations(Arena *arena, Repo *r) {
    Decos d = {0};
    String8List heads = Repo_Refs(arena, r, Str8Lit("heads")), tags = Repo_Refs(arena, r, Str8Lit("tags"));
    d.v = PushArrayNoZero(arena, Deco, heads.node_count + tags.node_count + 2);
    Head h = Repo_Head(r);
    if (h.has_commit) d.v[d.count++] = (Deco){ h.commit, h.detached ? Str8Lit("HEAD") : Str8F(arena, "HEAD -> %.*s", Str8Expand(h.branch)), 0 };
    for (String8Node *n = tags.first; n; n = n->next) {
        Hash id;
        if (Repo_ReadRef(r, Str8Cat2(arena, Str8Lit("refs/tags/"), n->string), &id)) d.v[d.count++] = (Deco){ id, Str8F(arena, "tag: %.*s", Str8Expand(n->string)), 1 };
    }
    for (String8Node *n = heads.first; n; n = n->next) {
        if (!h.detached && Str8Match(n->string, h.branch)) continue;
        Hash id;
        if (Repo_ReadBranch(r, n->string, &id)) d.v[d.count++] = (Deco){ id, n->string, 2 };
    }
    return d;
}

internal String8 decorate(Out *o, Decos *d, Hash id) {
    String8List l = {0};
    for (u64 i = 0; i < d->count; i++) {
        if (!HashMatch(d->v[i].id, id)) continue;
        char const *c = d->v[i].kind == 0 ? C_BCYAN : d->v[i].kind == 1 ? C_BYELLOW : C_BGREEN;
        Str8ListPushF(o->arena, &l, "%s%.*s%s", Out_Col(o, c), Str8Expand(d->v[i].label), Out_Col(o, C_RESET));
    }
    if (!l.node_count) return Str8Lit("");
    String8 sep = Str8F(o->arena, "%s, %s", Out_Col(o, C_YELLOW), Out_Col(o, C_RESET));
    return Str8F(o->arena, " %s(%s%.*s%s)%s", Out_Col(o, C_YELLOW), Out_Col(o, C_RESET),
                 Str8Expand(Str8ListJoin(o->arena, &l, sep)), Out_Col(o, C_YELLOW), Out_Col(o, C_RESET));
}

typedef struct {
    b32 oneline, stat, name_only, name_status, patch, decorate;
} LogFmt;

internal void print_commit(Out *o, Repo *r, Hash id, Commit *c, Decos *d, LogFmt *f, b32 first) {
    Arena *arena = o->arena;
    String8 deco = f->decorate ? decorate(o, d, id) : Str8Lit("");
    if (f->oneline) {
        OutF(o, "%s%.*s%s%.*s %.*s\n", Out_Col(o, C_YELLOW), Str8Expand(Hash_Short(arena, id)), Out_Col(o, C_RESET),
             Str8Expand(deco), Str8Expand(Message_Subject(c->message)));
    } else {
        if (!first) OutF(o, "\n");
        OutF(o, "%scommit %.*s%s%.*s\n", Out_Col(o, C_YELLOW), Str8Expand(HashToHex(arena, id)), Out_Col(o, C_RESET), Str8Expand(deco));
        if (c->parent_count > 1) {
            OutF(o, "Merge:");
            for (u32 i = 0; i < c->parent_count; i++) OutF(o, " %.*s", Str8Expand(Hash_Short(arena, c->parents[i])));
            OutF(o, "\n");
        }
        OutF(o, "Author: %.*s <%.*s>\n", Str8Expand(c->author.name), Str8Expand(c->author.email));
        OutF(o, "Date:   %.*s\n\n", Str8Expand(Fmt_Date(arena, c->author.time, c->author.tz)));
        String8 msg = Str8Trim(c->message);
        while (msg.size) {
            String8 line = Str8Eat(&msg, '\n');
            OutF(o, line.size ? "    %.*s\n" : "\n", Str8Expand(line));
        }
    }
    if ((f->stat || f->name_only || f->name_status || f->patch) && c->parent_count <= 1) {
        /* only the files that differ (identical subtrees aren't read) */
        Hash parent_tree = {0};
        if (c->parent_count) parent_tree = Repo_ReadCommit(arena, r, c->parents[0]).tree;
        FileList before = {0}, after = {0};
        Repo_TreeDiffFiles(r, parent_tree, c->tree, &before, &after);
        DiffOpts opts = { .patch = f->patch, .stat = f->stat, .name_only = f->name_only, .name_status = f->name_status };
        Changes ch = Changes_Compute(arena, before, after, b_true, 0);
        Changes_Similar(arena, r, &ch, b_false, b_false);
        if (ch.count) {
            if (!f->oneline) OutF(o, "\n");
            Diff_Render(o, r, ch, &opts);
        }
    }
}

/* Commits touching any path in ps (compared with the first parent).
 * Compares the two trees directly: subtrees with the same id are skipped,
 * and so are directories nothing in ps can be under, so a long history is
 * cheap to filter (flattening both whole trees per commit took 0.5 s and
 * 500 MB for 1000 commits). */

/* tree entries are in path order: a directory sorts as if its name ended in '/' */
internal i32 entry_cmp(TreeEntry *a, TreeEntry *b) {
    usize n = Max(a->name.size, b->name.size) + 1;
    for (usize i = 0; i < n; i++) {
        i32 ca = i < a->name.size ? a->name.str[i] : i == a->name.size && a->kind == Entry_Dir ? '/' : -1;
        i32 cb = i < b->name.size ? b->name.str[i] : i == b->name.size && b->kind == Entry_Dir ? '/' : -1;
        if (ca != cb) return ca < cb ? -1 : 1;
        if (ca < 0) return 0;
    }
    return 0;
}

internal b32 any_match_under(Arena *arena, Repo *r, Hash tree, String8 prefix, Pathspec *ps) {
    if (!Pathspec_MayMatchUnder(ps, prefix)) return b_false;
    Tree t = Repo_TreeCached(r, tree)->tree;
    for (u64 i = 0; i < t.count; i++) {
        String8 path = Str8PathJoin(arena, prefix, t.entries[i].name);
        if (t.entries[i].kind == Entry_Dir ? any_match_under(arena, r, t.entries[i].id, path, ps) : Pathspec_Match(ps, path)) return b_true;
    }
    return b_false;
}

internal b32 trees_differ(Arena *arena, Repo *r, Hash a, Hash b, String8 prefix, Pathspec *ps) {
    if (HashMatch(a, b)) return b_false;
    if (prefix.size && !Pathspec_MayMatchUnder(ps, prefix)) return b_false;
    Tree ta = HashIsZero(a) ? (Tree){0} : Repo_TreeCached(r, a)->tree;
    Tree tb = HashIsZero(b) ? (Tree){0} : Repo_TreeCached(r, b)->tree;
    u64 i = 0, j = 0;
    while (i < ta.count || j < tb.count) {
        i32 c = i >= ta.count ? 1 : j >= tb.count ? -1 : entry_cmp(&ta.entries[i], &tb.entries[j]);
        TreeEntry *e = c <= 0 ? &ta.entries[i] : &tb.entries[j];
        String8 path = Str8PathJoin(arena, prefix, e->name);
        b32 hit;
        if (c == 0) {
            TreeEntry *f = &tb.entries[j];
            hit = HashMatch(e->id, f->id) && e->kind == f->kind ? b_false
                : e->kind == Entry_Dir ? trees_differ(arena, r, e->id, f->id, path, ps)
                : Pathspec_Match(ps, path);
            i++; j++;
        } else {
            hit = e->kind == Entry_Dir ? any_match_under(arena, r, e->id, path, ps) : Pathspec_Match(ps, path);
            if (c < 0) i++; else j++;
        }
        if (hit) return b_true;
    }
    return b_false;
}

internal b32 touches(Arena *arena, Repo *r, Commit *c, Pathspec *ps) {
    if (!ps->count) return b_true;
    ArenaTemp t = ScratchGet(&arena, 1);
    Hash before = {0};
    if (c->parent_count) before = Repo_ReadCommit(t.arena, r, c->parents[0]).tree;
    b32 yes = trees_differ(t.arena, r, before, c->tree, Str8(0, 0), ps);
    ScratchRelease(t);
    return yes;
}

i32 Cmd_Log(Arena *arena, String8 *args, u32 count) {
    LogFmt f = {0};
    u64 limit = ~0ull;
    b32 all = b_false, first_parent = b_false, reverse = b_false, deco_set = b_false;
    String8 *revs = PushArrayNoZero(arena, String8, count + 1);
    u32 nrevs = 0, first_path = count;
    for (u32 i = 0; i < count; i++) {
        String8 a = args[i];
        if (Arg_Is(a, "--")) { first_path = i + 1; break; }
        if ((Arg_Is(a, "-n") || Arg_Is(a, "--max-count")) && i + 1 < count) limit = Str8ToU64(args[++i], 10);
        else if (Str8HasPrefix(a, Str8Lit("--max-count="))) limit = Str8ToU64(Str8Skip(a, 12), 10);
        else if (a.size > 1 && a.str[0] == '-' && a.str[1] >= '0' && a.str[1] <= '9') limit = Str8ToU64(Str8Skip(a, 1), 10);
        else if (Str8HasPrefix(a, Str8Lit("-n")) && a.size > 2) limit = Str8ToU64(Str8Skip(a, 2), 10);
        else if (Arg_Is(a, "--oneline")) { f.oneline = b_true; if (!deco_set) f.decorate = OS_IsTerminal(OS_STDOUT); }
        else if (Arg_Is(a, "--stat")) f.stat = b_true;
        else if (Arg_Is(a, "--name-only")) f.name_only = b_true;
        else if (Arg_Is(a, "--name-status")) f.name_status = b_true;
        else if (Arg_Is(a, "-p") || Arg_Is(a, "--patch")) f.patch = b_true;
        else if (Arg_Is(a, "--all")) all = b_true;
        else if (Arg_Is(a, "--first-parent")) first_parent = b_true;
        else if (Arg_Is(a, "--reverse")) reverse = b_true;
        else if (Arg_Is(a, "--decorate")) { f.decorate = b_true; deco_set = b_true; }
        else if (Arg_Is(a, "--no-decorate")) { f.decorate = b_false; deco_set = b_true; }
        else if (a.size && a.str[0] == '-') OS_DieF("unrecognized argument: %.*s", Str8Expand(a));
        else revs[nrevs++] = a;
    }
    Repo *r = Repo_Open(arena);
    if (!deco_set) f.decorate = OS_IsTerminal(OS_STDOUT);
    Pathspec ps = Pathspec_Make(arena, r, args + first_path, count > first_path ? count - first_path : 0);
    Head h = Repo_Head(r);

    /* starting points and exclusions (^rev, a..b) */
    CommitQueue q = {0};
    HashSet seen = HashSetMake(arena, 4096), hidden = HashSetMake(arena, 4096);
    b32 any_start = b_false;
    for (u32 i = 0; i < nrevs; i++) {
        String8 rv = revs[i];
        usize dots = Str8FindSubstr(rv, Str8Lit(".."));
        String8 inc = rv, exc = {0};
        if (dots != STR8_NOT_FOUND) { exc = Str8Prefix(rv, dots); inc = Str8Skip(rv, dots + 2); if (!exc.size) exc = Str8Lit("HEAD"); if (!inc.size) inc = Str8Lit("HEAD"); }
        else if (rv.size > 1 && rv.str[0] == '^') { exc = Str8Skip(rv, 1); inc = Str8(0, 0); }
        if (exc.size) {
            /* hide everything reachable from exc */
            Hash x = Repo_Resolve(r, exc);
            CommitQueue hq = {0};
            q_push(arena, &hq, x, 0);
            while (hq.count) {
                Hash id = q_pop(&hq);
                if (!HashSetInsert(arena, &hidden, id)) continue;
                Commit c = Repo_ReadCommit(arena, r, id);
                for (u32 k = 0; k < c.parent_count; k++) q_push(arena, &hq, c.parents[k], 0);
            }
        }
        if (inc.size) {
            Hash id = Repo_Resolve(r, inc);
            q_push(arena, &q, id, Repo_ReadCommit(arena, r, id).committer.time);
            any_start = b_true;
        }
    }
    if (all) {
        String8List heads = Repo_Refs(arena, r, Str8Lit("heads")), tags = Repo_Refs(arena, r, Str8Lit("tags"));
        for (String8Node *n = heads.first; n; n = n->next) { Hash id; if (Repo_ReadBranch(r, n->string, &id)) { q_push(arena, &q, id, Repo_ReadCommit(arena, r, id).committer.time); any_start = b_true; } }
        for (String8Node *n = tags.first; n; n = n->next) { Hash id; if (Repo_ReadRef(r, Str8Cat2(arena, Str8Lit("refs/tags/"), n->string), &id)) { q_push(arena, &q, id, Repo_ReadCommit(arena, r, id).committer.time); any_start = b_true; } }
    }
    if (!any_start) {
        if (!h.has_commit) OS_DieF("your current branch '%.*s' does not have any commits yet", Str8Expand(h.branch));
        q_push(arena, &q, h.commit, Repo_ReadCommit(arena, r, h.commit).committer.time);
    }

    Decos d = load_decorations(arena, r);
    Out o = Out_Make(arena, r);
    Out_StartPager(arena, r);
    Hash *order = PushArrayNoZero(arena, Hash, 1);
    u64 norder = 0, cap = 1, shown = 0;
    while (q.count && shown < limit) {
        Hash id = q_pop(&q);
        if (!HashSetInsert(arena, &seen, id) || HashSetHas(&hidden, id)) continue;
        Commit c = Repo_ReadCommit(arena, r, id);
        for (u32 k = 0; k < (first_parent ? Min(1u, c.parent_count) : c.parent_count); k++) {
            q_push(arena, &q, c.parents[k], Repo_ReadCommit(arena, r, c.parents[k]).committer.time);
        }
        if (!touches(arena, r, &c, &ps)) continue;
        if (norder == cap) { Hash *v = PushArrayNoZero(arena, Hash, cap * 2); MemCopy(v, order, sizeof(Hash) * cap); order = v; cap *= 2; }
        order[norder++] = id;
        shown++;
    }
    for (u64 i = 0; i < norder; i++) {
        Hash id = order[reverse ? norder - 1 - i : i];
        Commit c = Repo_ReadCommit(arena, r, id);
        print_commit(&o, r, id, &c, &d, &f, i == 0);
    }
    Out_Flush(&o);
    return 0;
}

/* ------------------------------------------------------------------ */
/* show */

/* rev:path -> the file's FileRef in that commit */
internal b32 lookup_rev_path(Arena *arena, Repo *r, String8 spec, FileRef *out) {
    usize colon = Str8FindByte(spec, ':');
    if (colon == STR8_NOT_FOUND) return b_false;
    String8 rev = Str8Prefix(spec, colon), path = Str8Skip(spec, colon + 1);
    FileList files;
    if (!rev.size) { Index_Load(r); files = r->index; }       /* ":path" = the index */
    else files = Repo_CommitFiles(r, Repo_Resolve(r, rev));
    /* like git: relative to the root, unless it starts with ./ or ../ */
    b32 cwd_relative = Str8HasPrefix(path, Str8Lit("./")) || Str8HasPrefix(path, Str8Lit("../"));
    String8 rel = cwd_relative ? Repo_UserPath(arena, r, path) : Repo_RootPath(arena, r, path);
    FileRef *f = FileList_Find(files, rel);
    if (!f) OS_DieF("path '%.*s' does not exist in '%.*s'", Str8Expand(path), Str8Expand(rev.size ? rev : Str8Lit("the index")));
    *out = *f;
    return b_true;
}

/* stream a stored file to stdout chunk by chunk */
internal void print_file(Arena *arena, Repo *r, FileRef *f) {
    Manifest m = Repo_FileManifest(arena, r, f->manifest, f->size, f->content);
    for (u64 i = 0; i < m.chunk_count; i++) {
        ArenaTemp t = ScratchGet(&arena, 1);
        OS_Print(Store_GetKind(t.arena, r, m.chunks[i].id, Obj_Chunk));
        ScratchRelease(t);
    }
}

i32 Cmd_Show(Arena *arena, String8 *args, u32 count) {
    LogFmt f = { .patch = b_true };
    String8 *revs = PushArrayNoZero(arena, String8, count + 1);
    u32 nrevs = 0;
    b32 deco_set = b_false;
    for (u32 i = 0; i < count; i++) {
        String8 a = args[i];
        if (Arg_Is(a, "--stat")) { f.stat = b_true; f.patch = b_false; }
        else if (Arg_Is(a, "--name-only")) { f.name_only = b_true; f.patch = b_false; }
        else if (Arg_Is(a, "--name-status")) { f.name_status = b_true; f.patch = b_false; }
        else if (Arg_Is(a, "-s") || Arg_Is(a, "--no-patch")) f.patch = b_false;
        else if (Arg_Is(a, "--oneline")) f.oneline = b_true;
        else if (Arg_Is(a, "--decorate")) { f.decorate = b_true; deco_set = b_true; }
        else if (a.size && a.str[0] == '-') OS_DieF("unrecognized argument: %.*s", Str8Expand(a));
        else revs[nrevs++] = a;
    }
    Repo *r = Repo_Open(arena);
    if (!deco_set) f.decorate = OS_IsTerminal(OS_STDOUT);
    if (!nrevs) revs[nrevs++] = Str8Lit("HEAD");
    Decos d = load_decorations(arena, r);
    Out o = Out_Make(arena, r);
    Out_StartPager(arena, r);
    for (u32 i = 0; i < nrevs; i++) {
        FileRef fr;
        if (lookup_rev_path(arena, r, revs[i], &fr)) { Out_Flush(&o); print_file(arena, r, &fr); continue; }
        Hash id = Repo_Resolve(r, revs[i]);
        Commit c = Repo_ReadCommit(arena, r, id);
        print_commit(&o, r, id, &c, &d, &f, i == 0);
    }
    Out_Flush(&o);
    return 0;
}

/* ------------------------------------------------------------------ */
/* plumbing */

i32 Cmd_RevParse(Arena *arena, String8 *args, u32 count) {
    b32 abbrev_ref = b_false, verify = b_false, quiet = b_false;
    u32 short_len = 0;
    Repo *r = Repo_TryOpen(arena);
    for (u32 i = 0; i < count; i++) {
        String8 a = args[i];
        if (Arg_Is(a, "--is-inside-work-tree")) { OS_PrintF("%s\n", r ? "true" : "false"); if (!r) return 128; continue; }
        if (!r) OS_Die(Str8Lit("not a gyt repository (or any of the parent directories): .gyt"));
        if (Arg_Is(a, "--show-toplevel")) OS_PrintF("%.*s\n", Str8Expand(r->root));
        else if (Arg_Is(a, "--git-dir") || Arg_Is(a, "--gyt-dir")) OS_PrintF("%.*s\n", Str8Expand(r->prefix.size ? r->dir : Str8Lit(".gyt")));
        else if (Arg_Is(a, "--show-prefix")) OS_PrintF("%.*s%s\n", Str8Expand(r->prefix), r->prefix.size ? "/" : "");
        else if (Arg_Is(a, "--show-cdup")) { String8 up = Repo_ShowPath(arena, r, Str8Lit("")); OS_PrintF("%.*s\n", Str8Expand(Str8Match(up, Str8Lit(".")) ? Str8Lit("") : Str8Cat2(arena, up, Str8Lit("/")))); }
        else if (Arg_Is(a, "--abbrev-ref")) abbrev_ref = b_true;
        else if (Arg_Is(a, "--symbolic-full-name")) abbrev_ref = b_false;
        else if (Arg_Is(a, "--verify")) verify = b_true;
        else if (Arg_Is(a, "-q") || Arg_Is(a, "--quiet")) quiet = b_true;
        else if (Arg_Is(a, "--short")) short_len = 7;
        else if (Str8HasPrefix(a, Str8Lit("--short="))) short_len = (u32)Str8ToU64(Str8Skip(a, 8), 10);
        else if (a.size && a.str[0] == '-' && !Str8HasPrefix(a, Str8Lit("^"))) OS_DieF("unknown option '%.*s'", Str8Expand(a));
        else {
            if (abbrev_ref && (Str8Match(a, Str8Lit("HEAD")) || Str8Match(a, Str8Lit("@")))) {
                Head h = Repo_Head(r);
                OS_PrintF("%.*s\n", Str8Expand(h.detached ? Str8Lit("HEAD") : h.branch));
                continue;
            }
            Hash id;
            b32 neg = a.size > 1 && a.str[0] == '^';
            if (!Repo_TryResolve(r, neg ? Str8Skip(a, 1) : a, &id)) {
                if (verify) { if (!quiet) OS_Die(Str8Lit("Needed a single revision")); return 128; }
                Repo_Resolve(r, a);
            }
            String8 hex = HashToHex(arena, id);
            if (short_len) hex = Str8Prefix(hex, Max(4u, short_len));
            OS_PrintF("%s%.*s\n", neg ? "^" : "", Str8Expand(hex));
        }
    }
    return 0;
}

internal char const *kind_name(ObjKind k) {
    switch (k) {
        case Obj_Chunk: return "chunk";
        case Obj_Manifest: return "manifest";
        case Obj_Tree: return "tree";
        case Obj_Commit: return "commit";
        case Obj_Node: return "node";
        default: return "unknown";
    }
}

internal void print_node(Arena *arena, String8 payload) {
    Node n = Node_Decode(arena, payload);
    OS_PrintF("node level %u\n", n.level);
    for (u64 i = 0; i < n.count; i++) {
        String8 hex = HashToHex(arena, n.v[i].id);
        if (n.level == 1) OS_PrintF("%.*s %llu\n", Str8Expand(hex), (unsigned long long)n.v[i].bytes);
        else OS_PrintF("%.*s %llu %llu\n", Str8Expand(hex), (unsigned long long)n.v[i].bytes, (unsigned long long)n.v[i].chunks);
    }
}

i32 Cmd_CatFile(Arena *arena, String8 *args, u32 count) {
    char mode = 0;
    String8 spec = {0};
    for (u32 i = 0; i < count; i++) {
        String8 a = args[i];
        if (Arg_Is(a, "-t") || Arg_Is(a, "-s") || Arg_Is(a, "-p") || Arg_Is(a, "-e")) mode = (char)a.str[1];
        else if (a.size && a.str[0] == '-') OS_DieF("unknown option '%.*s'", Str8Expand(a));
        else spec = a;
    }
    if (!mode || !spec.size) OS_Die(Str8Lit("usage: gyt cat-file (-t | -s | -e | -p) <object>"));
    Repo *r = Repo_Open(arena);
    Hash id;
    FileRef fr;
    if (lookup_rev_path(arena, r, spec, &fr)) id = fr.manifest;
    else if (!Repo_TryResolve(r, spec, &id)) {
        if (mode == 'e') return 1;
        OS_DieF("Not a valid object name %.*s", Str8Expand(spec));
    }
    if (mode == 'e') return Store_Exists(r, id) ? 0 : 1;
    ObjKind kind;
    String8 payload = Store_Get(arena, r, id, &kind);
    if (mode == 't') OS_PrintF("%s\n", kind_name(kind));
    else if (mode == 's') OS_PrintF("%llu\n", (unsigned long long)payload.size);
    else if (kind == Obj_Node) print_node(arena, payload);
    else OS_Print(payload);
    return 0;
}

i32 Cmd_LsFiles(Arena *arena, String8 *args, u32 count) {
    b32 stage = b_false, modified = b_false, deleted = b_false, others = b_false, ignored = b_false, cached = b_false, exclude_std = b_false;
    u32 first_path = count;
    for (u32 i = 0; i < count; i++) {
        String8 a = args[i];
        if (Arg_Is(a, "--")) { first_path = i + 1; break; }
        if (Arg_Is(a, "-s") || Arg_Is(a, "--stage")) stage = b_true;
        else if (Arg_Is(a, "-m") || Arg_Is(a, "--modified")) modified = b_true;
        else if (Arg_Is(a, "-d") || Arg_Is(a, "--deleted")) deleted = b_true;
        else if (Arg_Is(a, "-o") || Arg_Is(a, "--others")) others = b_true;
        else if (Arg_Is(a, "-i") || Arg_Is(a, "--ignored")) ignored = b_true;
        else if (Arg_Is(a, "-c") || Arg_Is(a, "--cached")) cached = b_true;
        else if (Arg_Is(a, "--exclude-standard")) exclude_std = b_true;
        else if (a.size && a.str[0] == '-') OS_DieF("unknown option '%.*s'", Str8Expand(a));
        else { first_path = i; break; }
    }
    Unused(exclude_std);
    if (!modified && !deleted && !others) cached = b_true;
    Repo *r = Repo_OpenWork(arena);
    String8 here = Str8Lit(".");
    Pathspec ps = first_path < count ? Pathspec_Make(arena, r, args + first_path, count - first_path) : Pathspec_Make(arena, r, &here, 1);
    /* the working tree is only scanned when the question is about it */
    b32 scan = modified || deleted || others;
    WorkState ws = {0};
    if (scan) {
        ScanOpts so = { .untracked = others, .include_ignored = ignored, .ps = &ps };
        ws = Repo_State(r, so);
    } else {
        Index_Load(r);
        ws.index = r->index;
    }
    Out o = Out_Make(arena, r);
    o.color = b_false;
    for (u64 i = 0; i < ws.index.count && (cached || modified || deleted); i++) {
        FileRef *ix = &ws.index.v[i];
        if (!Pathspec_Match(&ps, ix->path)) continue;
        FileRef *w = scan ? FileList_Find(ws.work, ix->path) : ix;
        b32 is_del = !w, is_mod = w && !File_Same(w, ix);
        if (!(cached || (modified && (is_mod || is_del)) || (deleted && is_del))) continue;
        if (stage) OutF(&o, "%s %.*s 0\t", ix->exec ? "100755" : "100644", Str8Expand(HashToHex(arena, ix->manifest)));
        OutF(&o, "%.*s\n", Str8Expand(Path_Show(arena, r, ix->path)));
    }
    if (others) {
        for (u64 i = 0; i < ws.work.count; i++) {
            FileRef *w = &ws.work.v[i];
            if (w->tracked || (ignored ? !w->ignored : w->ignored)) continue;
            OutF(&o, "%.*s\n", Str8Expand(Path_Show(arena, r, w->path)));
        }
    }
    Out_Flush(&o);
    return 0;
}

i32 Cmd_LsTree(Arena *arena, String8 *args, u32 count) {
    b32 recursive = b_false, show_trees = b_false, dirs_only = b_false, name_only = b_false;
    String8 rev = {0};
    u32 first_path = count;
    for (u32 i = 0; i < count; i++) {
        String8 a = args[i];
        if (Arg_Is(a, "-r")) recursive = b_true;
        else if (Arg_Is(a, "-t")) show_trees = b_true;
        else if (Arg_Is(a, "-d")) dirs_only = b_true;
        else if (Arg_Is(a, "--name-only") || Arg_Is(a, "--name-status")) name_only = b_true;
        else if (a.size && a.str[0] == '-') OS_DieF("unknown option '%.*s'", Str8Expand(a));
        else if (!rev.size) rev = a;
        else { first_path = i; break; }
    }
    if (!rev.size) OS_Die(Str8Lit("usage: gyt ls-tree [-r] [-t] [-d] [--name-only] <tree-ish> [<path>...]"));
    Repo *r = Repo_Open(arena);
    Commit c = Repo_ReadCommit(arena, r, Repo_Resolve(r, rev));
    Pathspec ps = Pathspec_Make(arena, r, args + first_path, count - first_path);
    /* iterative walk over tree objects */
    typedef struct { Hash id; String8 prefix; } Pending;
    u64 cap = 256, top = 0;
    Pending *stack = PushArrayNoZero(arena, Pending, cap);
    stack[top++] = (Pending){ c.tree, Str8Lit("") };
    String8List lines = {0};
    while (top) {
        Pending p = stack[--top];
        Tree t = Repo_ReadTree(arena, r, p.id);
        for (u64 i = t.count; i > 0; i--) {   /* reversed so the stack pops in order */
            TreeEntry *e = &t.entries[i - 1];
            String8 path = Str8PathJoin(arena, p.prefix, e->name);
            b32 dir = e->kind == Entry_Dir;
            if (ps.count && !Pathspec_Match(&ps, path) && !(dir && Pathspec_MayMatchUnder(&ps, path))) continue;
            if (dir && recursive) {
                if (top == cap) {
                    Pending *bigger = PushArrayNoZero(arena, Pending, cap * 2);
                    MemCopy(bigger, stack, sizeof(Pending) * cap);
                    stack = bigger; cap *= 2;
                }
                stack[top++] = (Pending){ e->id, path };
            }
            if (dir && recursive && !show_trees) continue;
            if (dirs_only && !dir) continue;
            String8 line = name_only ? Path_Quote(arena, path)
                         : Str8F(arena, "%s %s %.*s\t%.*s", dir ? "040000" : e->kind == Entry_Exec ? "100755" : "100644",
                                 dir ? "tree" : "manifest", Str8Expand(HashToHex(arena, e->id)), Str8Expand(Path_Quote(arena, path)));
            Str8ListPush(arena, &lines, line);
        }
    }
    /* trees store entries in path order, so this depth-first walk is sorted;
     * buffered: a write per line was most of the time on big trees */
    Out o = Out_Make(arena, r);
    o.color = b_false;
    for (String8Node *nd = lines.first; nd; nd = nd->next) OutF(&o, "%.*s\n", Str8Expand(nd->string));
    Out_Flush(&o);
    return 0;
}

i32 Cmd_HashObject(Arena *arena, String8 *args, u32 count) {
    b32 write = b_false;
    Repo *r = Repo_Open(arena);
    for (u32 i = 0; i < count; i++) {
        String8 a = args[i];
        if (Arg_Is(a, "-w")) { write = b_true; continue; }
        if (a.size && a.str[0] == '-') OS_DieF("unknown option '%.*s'", Str8Expand(a));
        String8 rel = Repo_UserPath(arena, r, a);
        OS_Stat st = OS_StatPath(Str8PathJoin(arena, r->root, rel));
        if (st.kind != OS_Kind_File) OS_DieF("could not open '%.*s' for reading", Str8Expand(a));
        FileRef f = { .path = rel, .size = st.size, .exec = (st.mode & 0100) != 0 };
        FileRef *fp = &f;
        r->dry_store = !write;
        Repo_HashFiles(r, &fp, 1, b_true);
        r->dry_store = b_false;
        OS_PrintF("%.*s\n", Str8Expand(HashToHex(arena, f.manifest)));
    }
    return 0;
}

i32 Cmd_CheckIgnore(Arena *arena, String8 *args, u32 count) {
    b32 no_index = b_false, any = b_false;
    Repo *r = Repo_OpenWork(arena);
    Index_Load(r);
    for (u32 i = 0; i < count; i++) {
        String8 a = args[i];
        if (Arg_Is(a, "--no-index")) { no_index = b_true; continue; }
        if (Arg_Is(a, "-q") || Arg_Is(a, "--quiet") || Arg_Is(a, "--")) continue;
        if (a.size && a.str[0] == '-') OS_DieF("unknown option '%.*s'", Str8Expand(a));
        String8 rel = Repo_UserPath(arena, r, a);
        if (!no_index && FileList_Find(r->index, rel)) continue;     /* tracked files are never ignored */
        b32 is_dir = OS_StatPath(Str8PathJoin(arena, r->root, rel)).kind == OS_Kind_Dir || (a.size && a.str[a.size - 1] == '/');
        if (Ignore_Check(r, rel, is_dir)) { OS_PrintF("%.*s\n", Str8Expand(a)); any = b_true; }
    }
    return any ? 0 : 1;
}

i32 Cmd_CheckAttr(Arena *arena, String8 *args, u32 count) {
    u32 split = count;
    for (u32 i = 0; i < count; i++) if (Arg_Is(args[i], "--")) { split = i; break; }
    if (split == count) split = 1;                 /* check-attr <attr> <path>... */
    if (count < 2) OS_Die(Str8Lit("usage: gyt check-attr <attr>... [--] <path>..."));
    Repo *r = Repo_Open(arena);
    u32 first_path = split < count && Arg_Is(args[split], "--") ? split + 1 : split;
    for (u32 p = first_path; p < count; p++) {
        String8 rel = Repo_UserPath(arena, r, args[p]);
        for (u32 a = 0; a < split; a++) {
            AttrValue v = Attr_Get(r, rel, args[a]);
            String8 val = v.state == Attr_Set ? Str8Lit("set") : v.state == Attr_Unset ? Str8Lit("unset")
                        : v.state == Attr_Value ? v.value : Str8Lit("unspecified");
            OS_PrintF("%.*s: %.*s: %.*s\n", Str8Expand(args[p]), Str8Expand(args[a]), Str8Expand(val));
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* reflog [show] [<ref>]: where a ref has been, newest first, like git's
 * "<short> <ref>@{n}: <why>" */

i32 Cmd_Reflog(Arena *arena, String8 *args, u32 count) {
    u32 i = 0;
    if (i < count && Arg_Is(args[i], "show")) i++;
    else if (i < count && Arg_Is(args[i], "expire")) return Reflog_ExpireCmd(arena, Repo_Open(arena), args + 1, count - 1);
    if (i < count && Arg_Is(args[i], "exists")) {
        Repo *r = Repo_Open(arena);
        if (i + 1 >= count) OS_Die(Str8Lit("usage: gyt reflog exists <ref>"));
        String8 full = Repo_FullRefName(arena, r, args[i + 1]);
        return full.size && OS_StatPath(Repo_ReflogPath(arena, r, full)).kind == OS_Kind_File ? 0 : 1;
    }
    String8 name = i < count ? args[i] : Str8Lit("HEAD");
    if (i + 1 < count) OS_DieF("unknown argument '%.*s'", Str8Expand(args[i + 1]));
    Repo *r = Repo_Open(arena);
    String8 full = Repo_FullRefName(arena, r, name);
    if (!full.size) OS_DieF("ambiguous argument '%.*s': unknown revision or path not in the working tree.", Str8Expand(name));
    ReflogEntry *v = 0;
    u64 n = Repo_ReadReflog(arena, r, full, &v);
    String8 shown = Str8Match(full, Str8Lit("refs/stash")) ? Str8Lit("stash") : name;
    Out o = Out_Make(arena, r);
    Out_StartPager(arena, r);
    for (u64 k = 0; k < n; k++) {
        ReflogEntry *e = &v[n - 1 - k];
        OutF(&o, "%s%.*s%s %.*s@{%llu}: %.*s\n", Out_Col(&o, C_YELLOW), Str8Expand(Hash_Short(arena, e->neu)), Out_Col(&o, C_RESET),
             Str8Expand(shown), (unsigned long long)k, Str8Expand(e->msg));
    }
    Out_Flush(&o);
    return 0;
}
