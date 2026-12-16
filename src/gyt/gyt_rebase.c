#include "gyt.h"

/*
 * rebase: replay the current branch's commits on another base, like git's
 * default (non-interactive) rebase.
 *
 *   gyt rebase [--onto <newbase>] <upstream> [<branch>]
 *   gyt rebase --continue | --skip | --abort
 *
 * The commits are those in <upstream>..HEAD, oldest first, merge commits
 * left out (as git does). HEAD is detached at the new base and each commit
 * is picked with the three-way tree merge (base = the commit's parent,
 * ours = HEAD, theirs = the commit), keeping its author and message. A pick
 * that changes nothing (already upstream) is dropped. A conflict stops the
 * rebase like a merge does: fix, `gyt add`, `gyt rebase --continue`. At the
 * end the branch is moved to the result and checked out again.
 *
 * State lives in .gyt/rebase-merge: head-name, onto, orig-head, upstream
 * (for messages), todo (commits left, one per line) and stopped (the commit
 * whose pick stopped on a conflict).
 */

internal String8 rb_dir(Arena *arena, Repo *r) { return Str8PathJoin(arena, r->dir, Str8Lit("rebase-merge")); }
internal String8 rb_file(Arena *arena, Repo *r, char const *name) { return Str8PathJoin(arena, rb_dir(arena, r), Str8C(name)); }
internal b32 rb_active(Arena *arena, Repo *r) { return OS_StatPath(rb_file(arena, r, "head-name")).kind == OS_Kind_File; }

internal void rb_write(Arena *arena, Repo *r, char const *name, String8 text) {
    if (!OS_FileWriteAtomic(rb_file(arena, r, name), text, 0644)) OS_DieF("cannot write .gyt/rebase-merge/%s", name);
}
internal String8 rb_read(Arena *arena, Repo *r, char const *name) { return Str8Trim(OS_FileRead(arena, rb_file(arena, r, name))); }

internal Hash rb_hash(Arena *arena, Repo *r, char const *name) {
    Hash h = {0};
    if (!HashFromHex(rb_read(arena, r, name), &h)) OS_DieF("corrupt .gyt/rebase-merge/%s", name);
    return h;
}

internal void rb_clear(Arena *arena, Repo *r) {
    char const *files[] = { "head-name", "onto", "orig-head", "upstream", "todo", "stopped" };
    for (u32 i = 0; i < ArrayCount(files); i++) OS_FileDelete(rb_file(arena, r, files[i]));
    OS_RmDir(rb_dir(arena, r));
}

b32 Rebase_Status(Arena *arena, Repo *r, String8 *branch, String8 *onto, b32 *stopped) {
    if (!rb_active(arena, r)) return b_false;
    String8 hn = rb_read(arena, r, "head-name");
    *branch = Str8HasPrefix(hn, Str8Lit("refs/heads/")) ? Str8Skip(hn, 11) : hn;
    *onto = Str8Prefix(rb_read(arena, r, "onto"), 7);
    *stopped = OS_StatPath(rb_file(arena, r, "stopped")).kind == OS_Kind_File;
    return b_true;
}

/* ------------------------------------------------------------------ */
/* which commits */

/* <upstream>..<tip> without merges, parents before children */
internal Hash *commits_to_pick(Arena *arena, Repo *r, Hash upstream, Hash tip, u64 *out_n) {
    HashSet up = HashSetMake(arena, 1 << 12), seen = HashSetMake(arena, 1 << 12);
    u64 cap = 256, top = 0;
    Hash *stack = PushArrayNoZero(arena, Hash, cap);
    stack[top++] = upstream;
    while (top) {                                           /* everything upstream has */
        Hash id = stack[--top];
        if (!HashSetInsert(arena, &up, id)) continue;
        Commit c = Repo_ReadCommit(arena, r, id);
        for (u32 i = 0; i < c.parent_count; i++) {
            if (top == cap) { Hash *b = PushArrayNoZero(arena, Hash, cap * 2); MemCopy(b, stack, sizeof(Hash) * top); stack = b; cap *= 2; }
            stack[top++] = c.parents[i];
        }
    }
    /* post-order from tip over commits upstream lacks: parents come out first */
    typedef struct { Hash id; u32 next_parent; } WalkFrame;
    u64 fcap = 256, ftop = 0, n = 0, ocap = 256;
    WalkFrame *fs = PushArrayNoZero(arena, WalkFrame, fcap);
    Hash *order = PushArrayNoZero(arena, Hash, ocap);
    if (!HashSetHas(&up, tip)) { fs[ftop++] = (WalkFrame){ tip, 0 }; HashSetInsert(arena, &seen, tip); }
    while (ftop) {
        WalkFrame *f = &fs[ftop - 1];
        Commit c = Repo_ReadCommit(arena, r, f->id);
        if (f->next_parent < c.parent_count) {
            Hash p = c.parents[f->next_parent++];
            if (HashSetHas(&up, p) || !HashSetInsert(arena, &seen, p)) continue;
            if (ftop == fcap) { WalkFrame *b = PushArrayNoZero(arena, WalkFrame, fcap * 2); MemCopy(b, fs, sizeof(WalkFrame) * ftop); fs = b; fcap *= 2; }
            fs[ftop++] = (WalkFrame){ p, 0 };
            continue;
        }
        if (c.parent_count <= 1) {
            if (n == ocap) { Hash *b = PushArrayNoZero(arena, Hash, ocap * 2); MemCopy(b, order, sizeof(Hash) * n); order = b; ocap *= 2; }
            order[n++] = f->id;
        }
        ftop--;
    }
    *out_n = n;
    return order;
}

/* ------------------------------------------------------------------ */
/* picking */

internal Hash head_commit(Repo *r) { return Repo_Head(r).commit; }

/* commit the index on HEAD with c's author and message */
internal void commit_as(Arena *arena, Repo *r, Commit *orig, char const *why) {
    Head h = Repo_Head(r);
    Commit c = {0};
    c.tree = Repo_BuildTree(r, r->index);
    c.parents = &h.commit;
    c.parent_count = 1;
    c.author = orig->author;
    c.committer = Config_Ident(arena, r, b_true);
    c.message = orig->message;
    Hash id = Store_Put(r, Obj_Commit, Commit_Encode(arena, &c));
    Repo_SetReflogMsg(r, Str8F(arena, "rebase (%s): %.*s", why, Str8Expand(Message_Subject(orig->message))));
    Repo_SetHeadDetached(r, id);
}

internal b32 index_matches_head(Arena *arena, Repo *r) {
    Index_Load(r);
    FileList hf = Repo_CommitFiles(r, head_commit(r));
    return Changes_Compute(arena, hf, r->index, b_false, 0).count == 0;
}

/* pick one commit; false if it stopped on conflicts */
internal b32 pick(Arena *arena, Repo *r, Hash id, b32 quiet) {
    Commit c = Repo_ReadCommit(arena, r, id);
    FileList base = c.parent_count ? Repo_CommitFiles(r, c.parents[0]) : (FileList){0};
    FileList theirs = Repo_FlattenTree(r, c.tree);
    ScanOpts so = { .untracked = b_true };
    WorkState ws = Repo_State(r, so);
    String8 label = Str8F(arena, "%.*s (%.*s)", Str8Expand(Hash_Short(arena, id)), Str8Expand(Message_Subject(c.message)));
    MergeLabels lb = Merge_Labels(arena, r, Str8Lit("HEAD"), c.parent_count ? Hash_Short(arena, c.parents[0]) : Str8Lit("empty tree"), label);
    TreeMerge tm = Merge_Trees(arena, r, base, b_true, ws.head, theirs, &lb);
    if (!Merge_ApplyToWorktree(arena, r, &ws, &tm)) OS_Die(Str8Lit("rebase: local changes are in the way"));
    for (String8Node *nd = tm.report.first; nd; nd = nd->next) if (!quiet || Str8HasPrefix(nd->string, Str8Lit("CONFLICT"))) OS_PrintF("%.*s\n", Str8Expand(nd->string));
    if (tm.nconf) {
        rb_write(arena, r, "stopped", Str8F(arena, "%.*s\n", Str8Expand(HashToHex(arena, id))));
        OS_EPrintF("error: could not apply %.*s... %.*s\n", Str8Expand(Hash_Short(arena, id)), Str8Expand(Message_Subject(c.message)));
        OS_EPrintF("hint: Resolve all conflicts manually, mark them as resolved with\n"
                   "hint: \"gyt add/rm <conflicted_files>\", then run \"gyt rebase --continue\".\n"
                   "hint: You can instead skip this commit: run \"gyt rebase --skip\".\n"
                   "hint: To abort and get back to the state before \"gyt rebase\", run \"gyt rebase --abort\".\n");
        return b_false;
    }
    if (index_matches_head(arena, r)) return b_true;           /* nothing left to apply: already upstream */
    commit_as(arena, r, &c, "pick");
    return b_true;
}

internal i32 finish(Arena *arena, Repo *r, b32 quiet) {
    String8 head_name = rb_read(arena, r, "head-name");
    Hash onto = rb_hash(arena, r, "onto"), now = head_commit(r);
    if (Str8HasPrefix(head_name, Str8Lit("refs/heads/"))) {
        Repo_SetReflogMsg(r, Str8F(arena, "rebase (finish): %.*s onto %.*s", Str8Expand(head_name), Str8Expand(HashToHex(arena, onto))));
        Repo_WriteRef(r, head_name, now);
        Repo_SetReflogMsg(r, Str8F(arena, "rebase (finish): returning to %.*s", Str8Expand(head_name)));
        Repo_SetHeadBranch(r, Str8Skip(head_name, 11));
    }
    rb_clear(arena, r);
    if (!quiet) OS_EPrintF("Successfully rebased and updated %.*s.\n", Str8Expand(Str8HasPrefix(head_name, Str8Lit("refs/")) ? head_name : Str8Lit("detached HEAD")));
    return 0;
}

/* pick what's left in todo */
internal i32 run(Arena *arena, Repo *r, b32 quiet) {
    for (;;) {
        String8 todo = OS_FileRead(arena, rb_file(arena, r, "todo"));
        String8 line = Str8Trim(Str8Eat(&todo, '\n'));
        if (!line.size) return finish(arena, r, quiet);
        Hash id;
        if (!HashFromHex(line, &id)) OS_Die(Str8Lit("corrupt .gyt/rebase-merge/todo"));
        rb_write(arena, r, "todo", todo);                       /* done with it, whatever happens */
        if (!pick(arena, r, id, quiet)) return 1;
    }
}

/* ------------------------------------------------------------------ */
/* the command */

internal void require_clean(Arena *arena, Repo *r, char const *what) {
    ScanOpts so = { .untracked = b_false };
    WorkState ws = Repo_State(r, so);
    if (Changes_Compute(arena, ws.index, FileList_Tracked(arena, ws.work), b_false, 0).count) {
        OS_ErrorF("cannot %s: You have unstaged changes.", what);
        OS_Die(Str8Lit("Please commit or stash them."));
    }
    if (Changes_Compute(arena, ws.head, ws.index, b_false, 0).count) {
        OS_ErrorF("cannot %s: Your index contains uncommitted changes.", what);
        OS_Die(Str8Lit("Please commit or stash them."));
    }
}

i32 Cmd_Rebase(Arena *arena, String8 *args, u32 count) {
    b32 cont = b_false, skip = b_false, abort = b_false, quiet = b_false;
    String8 onto_arg = {0};
    String8 pos[2] = {0};
    u32 npos = 0;
    for (u32 i = 0; i < count; i++) {
        String8 a = args[i];
        if (Arg_Is(a, "--continue")) cont = b_true;
        else if (Arg_Is(a, "--skip")) skip = b_true;
        else if (Arg_Is(a, "--abort")) abort = b_true;
        else if (Arg_Is(a, "-q") || Arg_Is(a, "--quiet")) quiet = b_true;
        else if (Arg_Is(a, "--onto") && i + 1 < count) onto_arg = args[++i];
        else if (Str8HasPrefix(a, Str8Lit("--onto="))) onto_arg = Str8Skip(a, 7);
        else if (Arg_Is(a, "-i") || Arg_Is(a, "--interactive")) OS_Die(Str8Lit("interactive rebase is not supported yet"));
        else if (Arg_Is(a, "--merge") || Arg_Is(a, "-m")) {}
        else if (a.size > 1 && a.str[0] == '-') OS_DieF("unknown option '%.*s'", Str8Expand(a));
        else if (npos < 2) pos[npos++] = a;
        else OS_Die(Str8Lit("too many arguments"));
    }
    Repo *r = Repo_OpenWork(arena);
    b32 active = rb_active(arena, r);

    if (abort) {
        if (!active) OS_Die(Str8Lit("No rebase in progress?"));
        String8 head_name = rb_read(arena, r, "head-name");
        Hash orig = rb_hash(arena, r, "orig-head");
        ScanOpts so = { .untracked = b_true };
        WorkState ws = Repo_State(r, so);
        MergeState ms = Merge_Load(arena, r);
        for (u64 i = 0; i < ms.count; i++) if (!ms.v[i].ours) Worktree_Remove(r, ms.v[i].path);   /* their side left untracked */
        if (!Worktree_MoveTo(r, &ws, Repo_CommitFiles(r, orig), b_true, Move_Checkout)) OS_Die(Str8Lit("could not reset"));
        Merge_Clear(r);
        Repo_SetReflogMsg(r, Str8F(arena, "rebase (abort): returning to %.*s", Str8Expand(head_name)));
        if (Str8HasPrefix(head_name, Str8Lit("refs/heads/"))) Repo_SetHeadBranch(r, Str8Skip(head_name, 11));
        else Repo_SetHeadDetached(r, orig);
        rb_clear(arena, r);
        return 0;
    }
    if (skip) {
        if (!active) OS_Die(Str8Lit("No rebase in progress?"));
        ScanOpts so = { .untracked = b_true };
        WorkState ws = Repo_State(r, so);
        MergeState ms = Merge_Load(arena, r);
        for (u64 i = 0; i < ms.count; i++) if (!ms.v[i].ours) Worktree_Remove(r, ms.v[i].path);
        if (!Worktree_MoveTo(r, &ws, ws.head, b_true, Move_Checkout)) OS_Die(Str8Lit("could not reset"));
        Merge_Clear(r);
        OS_FileDelete(rb_file(arena, r, "stopped"));
        return run(arena, r, quiet);
    }
    if (cont) {
        if (!active) OS_Die(Str8Lit("No rebase in progress?"));
        MergeState ms = Merge_Load(arena, r);
        if (ms.count) {
            OS_ErrorF("you must edit all merge conflicts and then mark them as resolved using gyt add");
            for (u64 i = 0; i < ms.count; i++) OS_EPrintF("\t%.*s\n", Str8Expand(Path_Show(arena, r, ms.v[i].path)));
            return 1;
        }
        String8 stopped = rb_read(arena, r, "stopped");
        Hash sid;
        if (stopped.size && HashFromHex(stopped, &sid)) {
            ScanOpts so = { .untracked = b_false };
            WorkState ws = Repo_State(r, so);
            if (Changes_Compute(arena, ws.index, FileList_Tracked(arena, ws.work), b_false, 0).count) {
                OS_ErrorF("cannot continue: You have unstaged changes.");
                OS_Die(Str8Lit("Stage them with 'gyt add' (or discard them), then run 'gyt rebase --continue'."));
            }
            /* the resolution is what's staged; nothing staged means the
             * commit became empty (or was committed by hand already) */
            if (!index_matches_head(arena, r)) {
                Commit c = Repo_ReadCommit(arena, r, sid);
                commit_as(arena, r, &c, "continue");
            }
            OS_FileDelete(rb_file(arena, r, "stopped"));
        }
        Merge_Clear(r);
        return run(arena, r, quiet);
    }

    if (active) OS_Die(Str8Lit("It seems that there is already a rebase-merge directory, and you are in the middle\n"
                               "of another rebase. Use \"gyt rebase (--continue | --skip | --abort)\"."));
    MergeState ms = Merge_Load(arena, r);
    if (ms.active || ms.count) OS_Die(Str8Lit("cannot rebase: there is a merge in progress or unresolved conflicts"));
    if (!npos) {
        Head h = Repo_Head(r);
        String8 up;
        if (h.detached || !Config_Get(arena, r, Str8F(arena, "branch.%.*s.merge", Str8Expand(h.branch)), &up)) {
            OS_Die(Str8Lit("There is no tracking information for the current branch.\nPlease specify which branch you want to rebase against."));
        }
        String8 remote = Config_GetOr(arena, r, Str8F(arena, "branch.%.*s.remote", Str8Expand(h.branch)), Str8Lit("origin"));
        pos[npos++] = Str8F(arena, "refs/remotes/%.*s/%.*s", Str8Expand(remote), Str8Expand(Str8Skip(up, 11)));
    }
    if (npos == 2) {                                        /* rebase <upstream> <branch>: check it out first */
        String8 sw[2] = { Str8Lit("-q"), pos[1] };
        if (Cmd_Switch(arena, sw, 2)) return 1;
    }
    require_clean(arena, r, "rebase");
    Head h = Repo_Head(r);
    if (!h.has_commit) OS_Die(Str8Lit("cannot rebase: no commits yet"));
    Hash upstream = Repo_Resolve(r, pos[0]);
    Hash onto = onto_arg.size ? Repo_Resolve(r, onto_arg) : upstream;
    String8 head_name = h.detached ? Str8Lit("detached HEAD") : Str8F(arena, "refs/heads/%.*s", Str8Expand(h.branch));
    Hash mb;
    b32 has_mb = Repo_MergeBase(r, upstream, h.commit, &mb);
    if (has_mb && HashMatch(mb, onto) && HashMatch(onto, upstream) && !onto_arg.size) {
        if (!quiet) OS_PrintF("Current branch %.*s is up to date.\n", Str8Expand(h.detached ? Str8Lit("HEAD") : h.branch));
        return 0;
    }
    u64 n = 0;
    Hash *todo = commits_to_pick(arena, r, upstream, h.commit, &n);

    OS_MkDir(rb_dir(arena, r));
    rb_write(arena, r, "head-name", Str8F(arena, "%.*s\n", Str8Expand(head_name)));
    rb_write(arena, r, "onto", Str8F(arena, "%.*s\n", Str8Expand(HashToHex(arena, onto))));
    rb_write(arena, r, "orig-head", Str8F(arena, "%.*s\n", Str8Expand(HashToHex(arena, h.commit))));
    rb_write(arena, r, "upstream", Str8F(arena, "%.*s\n", Str8Expand(pos[0])));
    String8List tl = {0};
    for (u64 i = 0; i < n; i++) Str8ListPushF(arena, &tl, "%.*s\n", Str8Expand(HashToHex(arena, todo[i])));
    rb_write(arena, r, "todo", Str8ListJoin(arena, &tl, Str8Lit("")));

    /* start: HEAD detached at the new base */
    ScanOpts so = { .untracked = b_true };
    WorkState ws = Repo_State(r, so);
    if (!Worktree_MoveTo(r, &ws, Repo_CommitFiles(r, onto), b_false, Move_Checkout)) { rb_clear(arena, r); return 1; }
    Repo_SetReflogMsg(r, Str8F(arena, "rebase (start): checkout %.*s", Str8Expand(onto_arg.size ? onto_arg : pos[0])));
    Repo_SetHeadDetached(r, onto);
    return run(arena, r, quiet);
}
