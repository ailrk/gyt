#include "gyt.h"

/*
 * cherry-pick and revert, like git's.
 *
 *   gyt cherry-pick [-n] [-x] [-e] [--allow-empty] <commit>...   (or A..B)
 *   gyt revert [-n] [-e | --no-edit] <commit>...
 *   gyt cherry-pick|revert --continue | --skip | --abort | --quit
 *
 * Both are the three-way tree merge onto the current branch (HEAD stays
 * attached): cherry-picking C merges (C's parent, HEAD, C) and commits with
 * C's author and message (-x adds "(cherry picked from commit ...)");
 * reverting C merges (C, HEAD, C's parent) and commits as you, with git's
 * message 'Revert "<subject>"' / 'This reverts commit <id>.' (edited when run
 * from a terminal, as git does). Ranges A..B are cherry-picked oldest first
 * and reverted newest first. -n leaves the changes in the index and working
 * tree without committing.
 *
 * A conflict stops like a merge: fix, `gyt add`, `--continue` (or `gyt
 * commit`, then `--continue`). A pick that ends up changing nothing stops
 * too, as in git, unless --allow-empty; `--skip` drops it. The sequencer
 * state is .gyt/sequencer: todo ("pick <id>" / "revert <id>" lines), head
 * (where it started, for --abort), opts, stopped.
 */

typedef enum { Seq_Pick = 1, Seq_Revert = 2 } SeqCmd;
typedef struct { b32 no_commit, x, edit, allow_empty; } SeqOpts;

internal char const *seq_word(SeqCmd c) { return c == Seq_Revert ? "revert" : "pick"; }
internal char const *seq_cmd_name(SeqCmd c) { return c == Seq_Revert ? "revert" : "cherry-pick"; }

internal String8 sq_file(Arena *arena, Repo *r, char const *name) { return Str8F(arena, "%.*s/sequencer/%s", Str8Expand(r->dir), name); }
internal b32 sq_active(Arena *arena, Repo *r) { return OS_StatPath(sq_file(arena, r, "head")).kind == OS_Kind_File; }
internal String8 sq_read(Arena *arena, Repo *r, char const *name) { return Str8Trim(OS_FileRead(arena, sq_file(arena, r, name))); }
internal void sq_write(Arena *arena, Repo *r, char const *name, String8 text) {
    if (!OS_FileWriteAtomic(sq_file(arena, r, name), text, 0644)) OS_DieF("cannot write .gyt/sequencer/%s", name);
}
internal void sq_clear(Arena *arena, Repo *r) {
    char const *files[] = { "todo", "head", "opts", "stopped", "message" };
    for (u32 i = 0; i < ArrayCount(files); i++) OS_FileDelete(sq_file(arena, r, files[i]));
    OS_RmDir(Str8PathJoin(arena, r->dir, Str8Lit("sequencer")));
}

internal SeqOpts sq_opts_load(Arena *arena, Repo *r) {
    String8 t = OS_FileRead(arena, sq_file(arena, r, "opts"));
    SeqOpts o = {0};
    o.no_commit   = Str8FindSubstr(t, Str8Lit("no-commit")) != STR8_NOT_FOUND;
    o.x           = Str8FindSubstr(t, Str8Lit("\nx\n")) != STR8_NOT_FOUND || Str8HasPrefix(t, Str8Lit("x\n"));
    o.edit        = Str8FindSubstr(t, Str8Lit("edit")) != STR8_NOT_FOUND;
    o.allow_empty = Str8FindSubstr(t, Str8Lit("allow-empty")) != STR8_NOT_FOUND;
    return o;
}

/* ------------------------------------------------------------------ */
/* one commit */

internal Hash head_now(Repo *r) { return Repo_Head(r).commit; }

internal b32 index_is_head(Arena *arena, Repo *r) {
    Index_Load(r);
    Head h = Repo_Head(r);
    FileList hf = h.has_commit ? Repo_CommitFiles(r, h.commit) : (FileList){0};
    return Changes_Compute(arena, hf, r->index, b_false, 0).count == 0;
}

internal String8 seq_message(Arena *arena, SeqCmd cmd, Hash id, Commit *c, SeqOpts *o) {
    String8 hex = HashToHex(arena, id);
    if (cmd == Seq_Revert) return Str8F(arena, "Revert \"%.*s\"\n\nThis reverts commit %.*s.\n", Str8Expand(Message_Subject(c->message)), Str8Expand(hex));
    if (!o->x) return c->message;
    /* like git: a blank line first, unless the message already ends in a
     * trailer block ("Signed-off-by: ...", an earlier "(cherry picked ...)") */
    String8 m = Str8Trim(c->message);
    usize nl = Str8FindByteRev(m, '\n');
    String8 last = nl == STR8_NOT_FOUND ? m : Str8Skip(m, nl + 1);
    b32 trailer = nl != STR8_NOT_FOUND && (Str8HasPrefix(last, Str8Lit("(cherry picked from commit ")) ||
                  (Str8FindSubstr(last, Str8Lit(": ")) != STR8_NOT_FOUND && Str8FindByte(Str8Prefix(last, Str8FindSubstr(last, Str8Lit(": "))), ' ') == STR8_NOT_FOUND));
    return Str8F(arena, "%.*s\n%s(cherry picked from commit %.*s)\n", Str8Expand(m), trailer ? "" : "\n", Str8Expand(hex));
}

/* the index as a commit on the current branch */
internal void seq_commit(Arena *arena, Repo *r, SeqCmd cmd, Hash id, SeqOpts *o) {
    Commit c = Repo_ReadCommit(arena, r, id);
    String8 msg = seq_message(arena, cmd, id, &c, o);
    if (o->edit) {
        String8 text = Str8F(arena, "%.*s\n# Please enter the commit message for your changes. Lines starting\n"
                                    "# with '#' will be ignored, and an empty message aborts the commit.\n", Str8Expand(msg));
        msg = Message_Clean(arena, Editor_Edit(arena, r, sq_file(arena, r, "message"), text, b_false), b_true);
        if (!msg.size) OS_Die(Str8Lit("Aborting commit due to empty commit message."));
    }
    Head h = Repo_Head(r);
    FileList before = Repo_CommitFiles(r, h.commit);
    Commit n = {0};
    n.tree = Repo_BuildTree(r, r->index);
    n.parents = &h.commit;
    n.parent_count = 1;
    n.author = cmd == Seq_Pick ? c.author : Config_Ident(arena, r, b_false);
    n.committer = Config_Ident(arena, r, b_true);
    n.message = msg;
    Hash nid = Store_Put(r, Obj_Commit, Commit_Encode(arena, &n));
    Repo_SetReflogMsg(r, Str8F(arena, "%s: %.*s", seq_cmd_name(cmd), Str8Expand(Message_Subject(msg))));
    if (h.detached) Repo_SetHeadDetached(r, nid); else Repo_WriteBranch(r, h.branch, nid);
    Changes ch = Changes_Compute(arena, before, r->index, b_true, 0);
    Changes_Similar(arena, r, &ch, b_false, b_false);
    DiffOpts dopt = {0};
    OS_PrintF("[%.*s %.*s] %.*s\n%.*s\n", Str8Expand(h.detached ? Str8Lit("detached HEAD") : h.branch), Str8Expand(Hash_Short(arena, nid)),
              Str8Expand(Message_Subject(msg)), Str8Expand(Diff_TotalsLine(arena, Diff_Totals(arena, r, ch, &dopt))));
}

internal void empty_message(Arena *arena, Repo *r, SeqCmd cmd) {
    OS_EPrintF("The previous %s is now empty, possibly due to conflict resolution.\n"
               "If you wish to commit it anyway, use:\n\n    gyt commit --allow-empty\n\n"
               "Otherwise, please use 'gyt %s --skip'\n", seq_cmd_name(cmd), seq_cmd_name(cmd));
    ScanOpts so = { .untracked = b_true };              /* and the status, as git shows */
    WorkState ws = Repo_State(r, so);
    Status st = Status_Compute(arena, &ws, 0, b_false);
    Status_AddMerge(arena, r, &st);
    Out o = Out_Make(arena, r);
    Status_PrintLong(&o, r, Repo_Head(r), &st, b_false);
    Out_Flush(&o);
}

typedef enum { Apply_Done, Apply_Conflict, Apply_Empty } ApplyResult;

internal ApplyResult apply_one(Arena *arena, Repo *r, SeqCmd cmd, Hash id, SeqOpts *o) {
    Commit c = Repo_ReadCommit(arena, r, id);
    FileList parent = c.parent_count ? Repo_CommitFiles(r, c.parents[0]) : (FileList){0};
    FileList self = Repo_FlattenTree(r, c.tree);
    ScanOpts so = { .untracked = b_true };
    WorkState ws = Repo_State(r, so);
    FileList cur = { PushArrayNoZero(arena, FileRef, ws.index.count + 1), ws.index.count };   /* not the live array */
    MemCopy(cur.v, ws.index.v, sizeof(FileRef) * ws.index.count);
    String8 subject = Message_Subject(c.message), sh = Hash_Short(arena, id);
    MergeLabels lb = cmd == Seq_Pick
        ? Merge_Labels(arena, r, Str8Lit("HEAD"), c.parent_count ? Hash_Short(arena, c.parents[0]) : Str8Lit("empty tree"),
                       Str8F(arena, "%.*s (%.*s)", Str8Expand(sh), Str8Expand(subject)))
        : Merge_Labels(arena, r, Str8Lit("HEAD"), Str8F(arena, "%.*s (%.*s)", Str8Expand(sh), Str8Expand(subject)),
                       Str8F(arena, "parent of %.*s (%.*s)", Str8Expand(sh), Str8Expand(subject)));
    TreeMerge tm = cmd == Seq_Pick ? Merge_Trees(arena, r, parent, b_true, cur, self, &lb)
                                   : Merge_Trees(arena, r, self, b_true, cur, parent, &lb);
    WorkState wsi = ws;
    wsi.head = cur;
    if (!Merge_ApplyToWorktree(arena, r, &wsi, &tm)) OS_DieF("%s failed: local changes would be overwritten", seq_cmd_name(cmd));
    for (String8Node *nd = tm.report.first; nd; nd = nd->next) OS_PrintF("%.*s\n", Str8Expand(nd->string));
    if (tm.nconf) {
        OS_EPrintF("error: could not %s %.*s... %.*s\n", cmd == Seq_Revert ? "revert" : "apply", Str8Expand(sh), Str8Expand(subject));
        OS_EPrintF("hint: After resolving the conflicts, mark them with\nhint: \"gyt add/rm <pathspec>\", then run\nhint: \"gyt %s --continue\".\n"
                   "hint: You can instead skip this commit with \"gyt %s --skip\".\n"
                   "hint: To abort and get back to the state before \"gyt %s\",\nhint: run \"gyt %s --abort\".\n",
                   seq_cmd_name(cmd), seq_cmd_name(cmd), seq_cmd_name(cmd), seq_cmd_name(cmd));
        return Apply_Conflict;
    }
    if (o->no_commit) return Apply_Done;
    if (index_is_head(arena, r) && !o->allow_empty) {
        sq_write(arena, r, "stopped", Str8F(arena, "%s %.*s %.*s\n", seq_word(cmd), Str8Expand(HashToHex(arena, id)), Str8Expand(HashToHex(arena, head_now(r)))));
        empty_message(arena, r, cmd);                   /* (stopped first, so status says what's going on) */
        return Apply_Empty;
    }
    seq_commit(arena, r, cmd, id, o);
    return Apply_Done;
}

/* ------------------------------------------------------------------ */
/* the list */

/* The commits run as a sync batch (one flush at the end, not one per
 * commit). It starts only here, after the state files (where it started,
 * the list) and anything finished before were flushed the normal way, so a
 * crash during the commits can't take away what --abort needs. */
internal i32 seq_run(Arena *arena, Repo *r, SeqOpts *o) {
    Repo_SyncBatchBegin(r);                       /* (main ends it) */
    for (;;) {
        String8 todo = OS_FileRead(arena, sq_file(arena, r, "todo"));
        String8 line = Str8Trim(Str8Eat(&todo, '\n'));
        if (!line.size) { sq_clear(arena, r); return 0; }
        sq_write(arena, r, "todo", todo);
        String8 word = Str8Eat(&line, ' ');
        SeqCmd cmd = Str8Match(word, Str8Lit("revert")) ? Seq_Revert : Seq_Pick;
        Hash id;
        if (!HashFromHex(Str8Trim(line), &id)) OS_Die(Str8Lit("corrupt .gyt/sequencer/todo"));
        ApplyResult ar = apply_one(arena, r, cmd, id, o);
        if (ar != Apply_Done) {
            sq_write(arena, r, "stopped", Str8F(arena, "%s %.*s %.*s\n", seq_word(cmd), Str8Expand(HashToHex(arena, id)),
                                                Str8Expand(HashToHex(arena, head_now(r)))));
            return 1;
        }
    }
}

b32 Pick_Status(Arena *arena, Repo *r, b32 *revert, Hash *id) {
    String8 s = sq_read(arena, r, "stopped");
    if (!s.size) return b_false;
    *revert = Str8HasPrefix(s, Str8Lit("revert "));
    Str8Eat(&s, ' ');
    return HashFromHex(Str8Eat(&s, ' '), id);
}

/* the commits named: single revisions, and A..B ranges (oldest first) */
internal u64 seq_expand(Arena *arena, Repo *r, String8List *revs, Hash **out) {
    u64 cap = 64, n = 0;
    Hash *v = PushArrayNoZero(arena, Hash, cap);
    for (String8Node *nd = revs->first; nd; nd = nd->next) {
        usize dots = Str8FindSubstr(nd->string, Str8Lit(".."));
        if (dots == STR8_NOT_FOUND) {
            if (n == cap) { Hash *b = PushArrayNoZero(arena, Hash, cap * 2); MemCopy(b, v, sizeof(Hash) * n); v = b; cap *= 2; }
            v[n++] = Repo_Resolve(r, nd->string);
            continue;
        }
        String8 a = Str8Prefix(nd->string, dots), b = Str8Skip(nd->string, dots + 2);
        Hash from = Repo_Resolve(r, a.size ? a : Str8Lit("HEAD")), to = Repo_Resolve(r, b.size ? b : Str8Lit("HEAD"));
        /* commits reachable from `to` but not `from`, in history order */
        HashSet hidden = HashSetMake(arena, 1024), seen = HashSetMake(arena, 1024);
        u64 scap = 256, top = 0;
        Hash *stack = PushArrayNoZero(arena, Hash, scap);
        stack[top++] = from;
        while (top) {
            Hash id = stack[--top];
            if (!HashSetInsert(arena, &hidden, id)) continue;
            Commit c = Repo_ReadCommit(arena, r, id);
            for (u32 k = 0; k < c.parent_count; k++) {
                if (top == scap) { Hash *nb = PushArrayNoZero(arena, Hash, scap * 2); MemCopy(nb, stack, sizeof(Hash) * top); stack = nb; scap *= 2; }
                stack[top++] = c.parents[k];
            }
        }
        /* first-parent chain from `to` back, then reversed: oldest first */
        u64 first = n;
        for (Hash id = to; !HashSetHas(&hidden, id) && HashSetInsert(arena, &seen, id);) {
            if (n == cap) { Hash *nb = PushArrayNoZero(arena, Hash, cap * 2); MemCopy(nb, v, sizeof(Hash) * n); v = nb; cap *= 2; }
            v[n++] = id;
            Commit c = Repo_ReadCommit(arena, r, id);
            if (!c.parent_count) break;
            id = c.parents[0];
        }
        for (u64 i = first, j = n; i + 1 < j; i++, j--) { Hash t = v[i]; v[i] = v[j - 1]; v[j - 1] = t; }
    }
    *out = v;
    return n;
}

internal void reset_to_head(Arena *arena, Repo *r) {
    ScanOpts so = { .untracked = b_true };
    WorkState ws = Repo_State(r, so);
    MergeState ms = Merge_Load(arena, r);
    for (u64 i = 0; i < ms.count; i++) if (!ms.v[i].ours) Worktree_Remove(r, ms.v[i].path);
    if (!Worktree_MoveTo(r, &ws, ws.head, b_true, Move_Checkout)) OS_Die(Str8Lit("could not reset"));
    Merge_Clear(r);
}

internal i32 seq_command(Arena *arena, String8 *args, u32 count, SeqCmd cmd) {
    b32 cont = b_false, skip = b_false, abort = b_false, quit = b_false;
    i32 edit = -1;
    SeqOpts o = {0};
    String8List revs = {0};
    for (u32 i = 0; i < count; i++) {
        String8 a = args[i];
        if (Arg_Is(a, "--continue")) cont = b_true;
        else if (Arg_Is(a, "--skip")) skip = b_true;
        else if (Arg_Is(a, "--abort")) abort = b_true;
        else if (Arg_Is(a, "--quit")) quit = b_true;
        else if (Arg_Is(a, "-n") || Arg_Is(a, "--no-commit")) o.no_commit = b_true;
        else if (Arg_Is(a, "-x") && cmd == Seq_Pick) o.x = b_true;
        else if (Arg_Is(a, "-e") || Arg_Is(a, "--edit")) edit = 1;
        else if (Arg_Is(a, "--no-edit")) edit = 0;
        else if (Arg_Is(a, "--allow-empty") || Arg_Is(a, "--keep-redundant-commits")) o.allow_empty = b_true;
        else if (a.size > 1 && a.str[0] == '-') OS_DieF("unknown option '%.*s'", Str8Expand(a));
        else Str8ListPush(arena, &revs, a);
    }
    Repo *r = Repo_OpenWork(arena);
    char const *name = seq_cmd_name(cmd);
    b32 active = sq_active(arena, r);

    if (abort || quit || skip || cont) {
        if (!active) OS_DieF("no %s in progress", name);
        if (quit) { sq_clear(arena, r); return 0; }
        SeqOpts so_ = sq_opts_load(arena, r);
        if (abort) {
            Hash head;
            if (!HashFromHex(sq_read(arena, r, "head"), &head)) OS_Die(Str8Lit("corrupt .gyt/sequencer/head"));
            ScanOpts so = { .untracked = b_true };
            WorkState ws = Repo_State(r, so);
            MergeState ms = Merge_Load(arena, r);
            for (u64 i = 0; i < ms.count; i++) if (!ms.v[i].ours) Worktree_Remove(r, ms.v[i].path);
            if (!Worktree_MoveTo(r, &ws, Repo_CommitFiles(r, head), b_true, Move_Checkout)) OS_Die(Str8Lit("could not reset"));
            Merge_Clear(r);
            Head h = Repo_Head(r);
            Repo_SetReflogMsg(r, Str8F(arena, "%s: abort", name));
            if (h.detached) Repo_SetHeadDetached(r, head); else Repo_WriteBranch(r, h.branch, head);
            sq_clear(arena, r);
            return 0;
        }
        String8 stopped = sq_read(arena, r, "stopped");
        if (skip) {
            reset_to_head(arena, r);
            OS_FileDelete(sq_file(arena, r, "stopped"));
            return seq_run(arena, r, &so_);
        }
        /* --continue: commit what was resolved */
        MergeState ms = Merge_Load(arena, r);
        if (ms.count) {
            OS_ErrorF("you need to resolve your current index first");
            for (u64 i = 0; i < ms.count; i++) OS_EPrintF("\t%.*s\n", Str8Expand(Path_Show(arena, r, ms.v[i].path)));
            return 1;
        }
        if (stopped.size) {
            String8 rest = stopped;
            SeqCmd scmd = Str8Match(Str8Eat(&rest, ' '), Str8Lit("revert")) ? Seq_Revert : Seq_Pick;
            Hash sid, at;
            HashFromHex(Str8Eat(&rest, ' '), &sid);
            b32 had_at = HashFromHex(Str8Trim(rest), &at);
            if (!so_.no_commit) {
                b32 moved = had_at && !HashMatch(at, head_now(r));      /* committed by hand already */
                if (index_is_head(arena, r) && !moved && !so_.allow_empty) { empty_message(arena, r, scmd); return 1; }
                if (!moved) seq_commit(arena, r, scmd, sid, &so_);
            }
            OS_FileDelete(sq_file(arena, r, "stopped"));
            Merge_Clear(r);
        }
        return seq_run(arena, r, &so_);
    }

    if (active) OS_DieF("a cherry-pick or revert is already in progress\nhint: try \"gyt %s (--continue | --skip | --abort | --quit)\"", name);
    if (!revs.first) OS_DieF("usage: gyt %s [<options>] <commit>...", name);
    MergeState ms = Merge_Load(arena, r);
    if (ms.active || ms.count) OS_DieF("%s is not possible because you have unmerged files", name);
    String8 rb, ro;
    b32 rs;
    if (Rebase_Status(arena, r, &rb, &ro, &rs) && rs) OS_DieF("%s is not possible during a stopped rebase; finish it first", name);
    Head h = Repo_Head(r);
    if (!h.has_commit) OS_DieF("can't %s into an empty head", name);
    if (!o.no_commit && !index_is_head(arena, r)) {
        OS_ErrorF("your local changes would be overwritten by %s.", name);
        OS_Die(Str8Lit("commit your changes or stash them to proceed."));
    }
    o.edit = edit >= 0 ? edit : (cmd == Seq_Revert && OS_IsTerminal(OS_STDIN) && OS_IsTerminal(OS_STDOUT));
    Hash *ids = 0;
    u64 n = seq_expand(arena, r, &revs, &ids);
    if (!n) OS_Die(Str8Lit("empty commit set passed"));
    for (u64 i = 0; i < n; i++) {
        if (Repo_ReadCommit(arena, r, ids[i]).parent_count > 1) {
            OS_DieF("commit %.*s is a merge but no -m option was given.", Str8Expand(HashToHex(arena, ids[i])));
        }
    }
    b32 range = b_false;
    for (String8Node *nd = revs.first; nd; nd = nd->next) range |= Str8FindSubstr(nd->string, Str8Lit("..")) != STR8_NOT_FOUND;
    String8List todo = {0};
    for (u64 k = 0; k < n; k++) {
        u64 i = cmd == Seq_Revert && range ? n - 1 - k : k;      /* a reverted range goes newest first, as in git */
        Str8ListPushF(arena, &todo, "%s %.*s\n", seq_word(cmd), Str8Expand(HashToHex(arena, ids[i])));
    }
    OS_MkDir(Str8PathJoin(arena, r->dir, Str8Lit("sequencer")));
    sq_write(arena, r, "head", Str8F(arena, "%.*s\n", Str8Expand(HashToHex(arena, h.commit))));
    sq_write(arena, r, "opts", Str8F(arena, "%s%s%s%s", o.no_commit ? "no-commit\n" : "", o.x ? "x\n" : "", o.edit ? "edit\n" : "", o.allow_empty ? "allow-empty\n" : ""));
    sq_write(arena, r, "todo", Str8ListJoin(arena, &todo, Str8Lit("")));
    return seq_run(arena, r, &o);
}

i32 Cmd_CherryPick(Arena *arena, String8 *args, u32 count) { return seq_command(arena, args, count, Seq_Pick); }
i32 Cmd_Revert(Arena *arena, String8 *args, u32 count)     { return seq_command(arena, args, count, Seq_Revert); }

/* reset ends a cherry-pick or revert in progress, as in git */
void Pick_Clear(Repo *r) {
    ArenaTemp t = ScratchGet(0, 0);
    if (sq_active(t.arena, r)) sq_clear(t.arena, r);
    ScratchRelease(t);
}
