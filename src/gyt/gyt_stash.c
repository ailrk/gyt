#include "gyt.h"

/*
 * stash: put local changes aside, like git's.
 *
 * A stash is a commit W ("WIP on <branch>: ...") whose tree is the working
 * tree's tracked files, with parents HEAD and I, a commit of the index;
 * with -u a third parent U holds the untracked files. refs/stash points at
 * the newest W and its reflog is the stack: stash@{n} is entry n.
 *
 *   gyt stash [push] [-m <msg>] [-u]   save, then reset to HEAD
 *   gyt stash list | show [-p] [<stash>]
 *   gyt stash apply [--index] [<stash>] | pop [--index] [<stash>]
 *   gyt stash drop [<stash>] | clear
 *
 * apply merges the stash's changes (W^1 -> W) into the current index and
 * working tree with the merge machinery, so it works on top of other
 * commits and reports conflicts the same way. Without --index the changes
 * come back unstaged (new files staged), as with git.
 */

internal String8 stash_path(Arena *arena, Repo *r) { return Str8PathJoin(arena, r->dir, Str8Lit("refs/stash")); }

/* the stack, newest first */
typedef struct { ReflogEntry *v; u64 count; } StashList;

internal StashList stash_list(Arena *arena, Repo *r) {
    StashList l = {0};
    ReflogEntry *v = 0;
    u64 n = Repo_ReadReflog(arena, r, Str8Lit("refs/stash"), &v);
    l.v = PushArrayNoZero(arena, ReflogEntry, n + 1);
    for (u64 i = 0; i < n; i++) l.v[i] = v[n - 1 - i];
    l.count = n;
    return l;
}

/* "stash@{2}" or "2" -> 2; none -> 0 */
internal u64 stash_index(StashList *l, String8 arg) {
    if (!l->count) OS_Die(Str8Lit("No stash entries found."));
    if (!arg.size) return 0;
    String8 s = arg;
    if (Str8HasPrefix(s, Str8Lit("stash@{")) && s.str[s.size - 1] == '}') s = Str8Substr(s, 7, s.size - 1);
    for (usize i = 0; i < s.size; i++) if (s.str[i] < '0' || s.str[i] > '9') OS_DieF("'%.*s' is not a stash-like commit", Str8Expand(arg));
    u64 n = Str8ToU64(s, 10);
    if (!s.size || n >= l->count) OS_DieF("stash@{%llu} is not a valid reference", (unsigned long long)n);
    return n;
}

/* refs/stash and its log after removing entry k (newest-first index) */
internal void stash_remove(Arena *arena, Repo *r, StashList *l, u64 k) {
    u64 n = l->count;
    ReflogEntry *oldest_first = PushArrayNoZero(arena, ReflogEntry, n + 1);
    u64 m = 0;
    for (u64 i = n; i-- > 0;) if (i != k) oldest_first[m++] = l->v[i];
    if (!m) {
        OS_FileDelete(stash_path(arena, r));
        Repo_WriteReflog(r, Str8Lit("refs/stash"), 0, 0);
        return;
    }
    Repo_WriteReflog(r, Str8Lit("refs/stash"), oldest_first, m);
    /* the ref follows the newest entry; written directly, it isn't a new move */
    if (!OS_FileWriteAtomic(stash_path(arena, r), Str8F(arena, "%.*s\n", Str8Expand(HashToHex(arena, oldest_first[m - 1].neu))), 0644)) {
        OS_Die(Str8Lit("cannot write refs/stash"));
    }
}

internal Hash put_commit(Arena *arena, Repo *r, Hash tree, Hash *parents, u32 np, String8 msg) {
    Commit c = {0};
    c.tree = tree;
    c.parents = parents;
    c.parent_count = np;
    c.author = Config_Ident(arena, r, b_false);
    c.committer = Config_Ident(arena, r, b_true);
    c.message = msg;
    return Store_Put(r, Obj_Commit, Commit_Encode(arena, &c));
}

/* ------------------------------------------------------------------ */
/* push */

internal i32 stash_push(Arena *arena, Repo *r, String8 msg, b32 untracked, b32 quiet) {
    Head h = Repo_Head(r);
    if (!h.has_commit) OS_Die(Str8Lit("You do not have the initial commit yet"));
    MergeState ms = Merge_Load(arena, r);
    if (ms.active || ms.count) OS_Die(Str8Lit("could not save the current state: there are unmerged paths (finish or abort the merge first)"));
    ScanOpts so = { .untracked = untracked };
    WorkState ws = Repo_State(r, so);
    Changes staged = Changes_Compute(arena, ws.head, ws.index, b_false, 0);
    Changes unstaged = Changes_Compute(arena, ws.index, FileList_Tracked(arena, ws.work), b_false, 0);
    u64 nun = 0;
    for (u64 i = 0; i < ws.work.count; i++) nun += !ws.work.v[i].tracked && !ws.work.v[i].ignored;
    if (!staged.count && !unstaged.count && !(untracked && nun)) {
        if (!quiet) OS_PrintF("No local changes to save\n");
        return 0;
    }

    /* W's files: the index with the working tree's versions of tracked files */
    FileRef **todo = PushArrayNoZero(arena, FileRef*, ws.work.count + 1);
    u64 nt = 0;
    for (u64 i = 0; i < ws.work.count; i++) {
        FileRef *w = &ws.work.v[i];
        FileRef *ix = FileList_Find(ws.index, w->path);
        if ((w->tracked && ix && !File_Same(w, ix)) || (untracked && !w->tracked && !w->ignored)) todo[nt++] = w;
    }
    Repo_HashFiles(r, todo, nt, b_true);
    FileList wl = {0}, ul = {0};
    wl.v = PushArrayNoZero(arena, FileRef, ws.index.count + 1);
    ul.v = PushArrayNoZero(arena, FileRef, ws.work.count + 1);
    for (u64 i = 0; i < ws.index.count; i++) {
        FileRef *ix = &ws.index.v[i], *w = FileList_Find(ws.work, ix->path);
        if (!w) continue;                                       /* deleted in the tree */
        wl.v[wl.count++] = File_Same(w, ix) ? *ix : *w;
    }
    for (u64 i = 0; i < ws.work.count; i++) {
        FileRef *w = &ws.work.v[i];
        if (untracked && !w->tracked && !w->ignored) ul.v[ul.count++] = *w;
    }

    Commit hc = Repo_ReadCommit(arena, r, h.commit);
    String8 where = h.detached ? Str8Lit("(no branch)") : h.branch;
    String8 on = Str8F(arena, "%.*s: %.*s %.*s", Str8Expand(where), Str8Expand(Hash_Short(arena, h.commit)), Str8Expand(Message_Subject(hc.message)));
    Hash parents[3];
    MemZero(parents, sizeof(parents));
    parents[0] = h.commit;
    parents[1] = put_commit(arena, r, Repo_BuildTree(r, ws.index), &h.commit, 1, Str8F(arena, "index on %.*s\n", Str8Expand(on)));
    u32 np = 2;
    if (untracked && ul.count) parents[np++] = put_commit(arena, r, Repo_BuildTree(r, ul), 0, 0, Str8F(arena, "untracked files on %.*s\n", Str8Expand(on)));
    String8 subject = msg.size ? Str8F(arena, "On %.*s: %.*s", Str8Expand(where), Str8Expand(Message_Subject(msg))) : Str8F(arena, "WIP on %.*s", Str8Expand(on));
    Hash w = put_commit(arena, r, Repo_BuildTree(r, wl), parents, np, Str8F(arena, "%.*s\n", Str8Expand(subject)));
    Repo_SetReflogMsg(r, subject);
    Repo_WriteRef(r, Str8Lit("refs/stash"), w);

    /* back to HEAD (and the stashed untracked files go) */
    if (!Worktree_MoveTo(r, &ws, ws.head, b_true, Move_Checkout)) OS_Die(Str8Lit("could not reset the working tree"));
    for (u64 i = 0; i < ul.count; i++) Worktree_Remove(r, ul.v[i].path);
    if (!quiet) OS_PrintF("Saved working directory and index state %.*s\n", Str8Expand(subject));
    return 0;
}

/* ------------------------------------------------------------------ */
/* apply */

internal i32 stash_apply(Arena *arena, Repo *r, Hash w, b32 restore_index, b32 quiet) {
    MergeState ms = Merge_Load(arena, r);
    if (ms.active || ms.count) OS_Die(Str8Lit("you have unmerged paths; resolve them before applying a stash"));
    Commit wc = Repo_ReadCommit(arena, r, w);
    if (wc.parent_count < 2) OS_DieF("'%.*s' is not a stash-like commit", Str8Expand(Hash_Short(arena, w)));
    FileList base = Repo_CommitFiles(r, wc.parents[0]), theirs = Repo_FlattenTree(r, wc.tree);
    FileList itree = Repo_CommitFiles(r, wc.parents[1]);
    FileList utree = wc.parent_count > 2 ? Repo_CommitFiles(r, wc.parents[2]) : (FileList){0};
    ScanOpts so = { .untracked = b_true };
    WorkState ws = Repo_State(r, so);

    /* stashed untracked files must not overwrite files that are there now */
    for (u64 i = 0; i < utree.count; i++) {
        if (FileList_Find(ws.work, utree.v[i].path)) {
            OS_ErrorF("%.*s already exists, no checkout", Str8Expand(Path_Show(arena, r, utree.v[i].path)));
            OS_Die(Str8Lit("could not restore untracked files from stash"));
        }
    }
    TreeMerge ti = {0};
    if (restore_index) {
        MergeLabels lbi = Merge_Labels(arena, r, Str8Lit("Updated upstream"), Str8Lit("Stash base"), Str8Lit("Stashed changes"));
        ti = Merge_Trees(arena, r, base, b_true, ws.index, itree, &lbi);
        if (ti.nconf) OS_Die(Str8Lit("Conflicts in index. Try without --index."));
    }
    /* the stash's changes go onto the index as it is now (staged changes
     * stay), checked against the working tree with the two-way rule */
    MergeLabels lb = Merge_Labels(arena, r, Str8Lit("Updated upstream"), Str8Lit("Stash base"), Str8Lit("Stashed changes"));
    TreeMerge tm = Merge_Trees(arena, r, base, b_true, ws.index, theirs, &lb);
    /* the index as it was: ws.index shares its array with the live index,
     * which applying changes (so the copy is also what the two-way rule
     * compares against) */
    FileList head = ws.head;
    FileList before = { PushArrayNoZero(arena, FileRef, ws.index.count + 1), ws.index.count };
    MemCopy(before.v, ws.index.v, sizeof(FileRef) * ws.index.count);
    WorkState wsi = ws;
    wsi.head = before;
    if (!Merge_ApplyToWorktree(arena, r, &wsi, &tm)) return 1;
    for (String8Node *nd = tm.report.first; nd; nd = nd->next) if (!quiet) OS_PrintF("%.*s\n", Str8Expand(nd->string));

    /* the index: by default the changes come back unstaged, except new
     * files; with --index, the stashed index */
    Index_Load(r);
    if (restore_index) {
        for (u64 i = 0; i < r->index.count;) {
            if (!FileList_Find(ti.merged, r->index.v[i].path)) { Index_Remove(r, r->index.v[i].path); continue; }
            i++;
        }
        for (u64 i = 0; i < ti.merged.count; i++) {
            FileRef *ix = FileList_Find(r->index, ti.merged.v[i].path);
            if (ix && File_Same(ix, &ti.merged.v[i])) continue;
            FileRef e = ti.merged.v[i]; e.mtime_ns = 0;
            Index_Put(r, e);
        }
    } else {
        for (u64 i = 0; i < tm.merged.count; i++) {
            FileRef *m = &tm.merged.v[i], *hf = FileList_Find(head, m->path), *was = FileList_Find(before, m->path);
            b32 conflicted = b_false;
            for (u64 k = 0; k < tm.nconf && !conflicted; k++) conflicted = Str8Match(tm.conf[k].path, m->path);
            if (conflicted || File_SameOpt(was, m)) continue;   /* untouched by the stash */
            if (hf) { FileRef e = *hf; e.mtime_ns = 0; Index_Put(r, e); }
        }
        for (u64 i = 0; i < before.count; i++) {                /* deleted by the stash: the deletion stays unstaged */
            FileRef *was = &before.v[i];
            if (FileList_Find(tm.merged, was->path)) continue;
            FileRef e = *was; e.mtime_ns = 0;
            Index_Put(r, e);
        }
    }
    r->index_dirty = b_true;
    Index_Save(r);

    for (u64 i = 0; i < utree.count; i++) utree.v[i].mtime_ns = 0;
    FileRef **uw = PushArrayNoZero(arena, FileRef*, utree.count + 1);
    for (u64 i = 0; i < utree.count; i++) uw[i] = &utree.v[i];
    Worktree_Write(r, uw, utree.count);

    if (!quiet) {
        ScanOpts so2 = { .untracked = b_true };
        WorkState after = Repo_State(r, so2);
        Status st = Status_Compute(arena, &after, 0, b_false);
        Status_AddMerge(arena, r, &st);
        Out o = Out_Make(arena, r);
        Status_PrintLong(&o, r, Repo_Head(r), &st, b_false);
        Out_Flush(&o);
    }
    return tm.nconf ? 1 : 0;
}

/* ------------------------------------------------------------------ */
/* the command */

i32 Cmd_Stash(Arena *arena, String8 *args, u32 count) {
    String8 sub = Str8Lit("push");
    u32 i = 0;
    if (count && args[0].size && args[0].str[0] != '-') { sub = args[0]; i = 1; }
    if (Str8Match(sub, Str8Lit("save"))) sub = Str8Lit("push");
    b32 quiet = b_false, untracked = b_false, index = b_false, patch = b_false;
    String8 msg = {0}, which = {0};
    String8List words = {0};
    for (; i < count; i++) {
        String8 a = args[i];
        if (Arg_Is(a, "-q") || Arg_Is(a, "--quiet")) quiet = b_true;
        else if (Arg_Is(a, "-u") || Arg_Is(a, "--include-untracked")) untracked = b_true;
        else if (Arg_Is(a, "--index")) index = b_true;
        else if (Arg_Is(a, "-p") || Arg_Is(a, "--patch")) patch = b_true;
        else if ((Arg_Is(a, "-m") || Arg_Is(a, "--message")) && i + 1 < count) msg = args[++i];
        else if (Str8HasPrefix(a, Str8Lit("--message="))) msg = Str8Skip(a, 10);
        else if (Arg_Is(a, "--stat")) {}
        else if (a.size > 1 && a.str[0] == '-') OS_DieF("unknown option '%.*s'", Str8Expand(a));
        else Str8ListPush(arena, &words, a);
    }
    if (words.first) which = words.first->string;
    Repo *r = Repo_OpenWork(arena);

    if (Str8Match(sub, Str8Lit("push"))) {
        if (!msg.size && words.node_count && Str8Match(args[0], Str8Lit("save"))) msg = Str8ListJoin(arena, &words, Str8Lit(" "));   /* old "stash save <msg>" */
        else if (words.node_count) OS_Die(Str8Lit("stash push with paths is not supported yet"));
        return stash_push(arena, r, msg, untracked, quiet);
    }
    StashList l = stash_list(arena, r);
    if (Str8Match(sub, Str8Lit("list"))) {
        Out o = Out_Make(arena, r);
        for (u64 k = 0; k < l.count; k++) OutF(&o, "stash@{%llu}: %.*s\n", (unsigned long long)k, Str8Expand(l.v[k].msg));
        Out_Flush(&o);
        return 0;
    }
    if (Str8Match(sub, Str8Lit("clear"))) {
        OS_FileDelete(stash_path(arena, r));
        Repo_WriteReflog(r, Str8Lit("refs/stash"), 0, 0);
        return 0;
    }
    u64 k = stash_index(&l, which);
    Hash w = l.v[k].neu;
    if (Str8Match(sub, Str8Lit("show"))) {
        Commit wc = Repo_ReadCommit(arena, r, w);
        FileList a = wc.parent_count ? Repo_CommitFiles(r, wc.parents[0]) : (FileList){0}, b = Repo_FlattenTree(r, wc.tree);
        Changes ch = Changes_Compute(arena, a, b, b_true, 0);
        Changes_Similar(arena, r, &ch, b_false, b_false);
        DiffOpts opts = { .stat = !patch, .patch = patch };
        Out o = Out_Make(arena, r);
        if (patch) Out_StartPager(arena, r);
        Diff_Render(&o, r, ch, &opts);
        Out_Flush(&o);
        return 0;
    }
    if (Str8Match(sub, Str8Lit("drop"))) {
        stash_remove(arena, r, &l, k);
        if (!quiet) OS_PrintF("Dropped refs/stash@{%llu} (%.*s)\n", (unsigned long long)k, Str8Expand(HashToHex(arena, w)));
        return 0;
    }
    if (Str8Match(sub, Str8Lit("apply")) || Str8Match(sub, Str8Lit("pop"))) {
        i32 rc = stash_apply(arena, r, w, index, quiet);
        if (Str8Match(sub, Str8Lit("pop"))) {
            if (rc) { OS_PrintF("The stash entry is kept in case you need it again.\n"); return rc; }
            stash_remove(arena, r, &l, k);
            if (!quiet) OS_PrintF("Dropped refs/stash@{%llu} (%.*s)\n", (unsigned long long)k, Str8Expand(HashToHex(arena, w)));
        }
        return rc;
    }
    OS_DieF("unknown subcommand: %.*s", Str8Expand(sub));
}
