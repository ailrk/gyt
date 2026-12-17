#include "gyt.h"

/*
 * Commands that change the index (and with it what the next commit holds):
 * add, rm, mv, commit, restore, reset.
 */

/* ------------------------------------------------------------------ */
/* add */

i32 Cmd_Add(Arena *arena, String8 *args, u32 count) {
    b32 all = b_false, update = b_false, force = b_false, dry = b_false, verbose = b_false;
    u32 first_path = count;
    for (u32 i = 0; i < count; i++) {
        String8 a = args[i];
        if (Arg_Is(a, "--")) { first_path = i + 1; break; }
        if (Arg_Is(a, "-A") || Arg_Is(a, "--all")) all = b_true;
        else if (Arg_Is(a, "-u") || Arg_Is(a, "--update")) update = b_true;
        else if (Arg_Is(a, "-f") || Arg_Is(a, "--force")) force = b_true;
        else if (Arg_Is(a, "-n") || Arg_Is(a, "--dry-run")) dry = b_true;
        else if (Arg_Is(a, "-v") || Arg_Is(a, "--verbose")) verbose = b_true;
        else if (a.size && a.str[0] == '-') OS_DieF("unknown option '%.*s'", Str8Expand(a));
        else { first_path = i; break; }
    }
    u32 nps = count - first_path;
    if (!nps && !all && !update) {
        OS_EPrintF("Nothing specified, nothing added.\nhint: Maybe you wanted to say 'gyt add .'?\n");
        return 0;
    }
    Repo *r = Repo_OpenWork(arena);
    Pathspec ps = Pathspec_Make(arena, r, args + first_path, nps);
    ScanOpts so = { .untracked = !update, .include_ignored = force, .ps = &ps };
    FileList work = Repo_ScanWorktree(r, so);
    for (u64 i = 0; i < r->index.count; i++) Pathspec_Match(&ps, r->index.v[i].path);   /* deletions count as matches */

    /* ignored paths named on the command line: git reports them and exits 1
     * (still staging any tracked file that matched). A path inside an ignored
     * directory reports that directory, even for tracked files. */
    String8List ignored = {0};
    for (u32 i = 0; i < ps.count && !force; i++) {
        String8 spec = ps.v[i];
        if (!spec.size) continue;
        ArenaTemp t = ScratchGet(&arena, 1);
        OS_Stat st = OS_StatPath(Str8PathJoin(t.arena, r->root, spec));
        ScratchRelease(t);
        String8 hit = {0};
        for (usize k = 0; k <= spec.size && !hit.size; k++) {
            b32 at_dir = (k < spec.size && spec.str[k] == '/') || (k == spec.size && st.kind == OS_Kind_Dir);
            if (at_dir && Ignore_Check(r, Str8Prefix(spec, k), b_true)) hit = Str8Prefix(spec, k);
        }
        if (!hit.size && st.kind == OS_Kind_File && !FileList_Find(r->index, spec) && Ignore_Check(r, spec, b_false)) hit = spec;
        if (!hit.size) continue;
        b32 dup = b_false;
        for (String8Node *nd = ignored.first; nd; nd = nd->next) dup |= Str8Match(nd->string, hit);
        if (!dup) Str8ListPush(arena, &ignored, hit);
        ps.used[i] = b_true;
    }
    /* like git, naming an existing directory is fine even if nothing in it is addable */
    for (u32 i = 0; i < ps.count; i++) {
        if (ps.used[i]) continue;
        ArenaTemp t = ScratchGet(&arena, 1);
        if (!ps.v[i].size || OS_StatPath(Str8PathJoin(t.arena, r->root, ps.v[i])).kind == OS_Kind_Dir) ps.used[i] = b_true;
        ScratchRelease(t);
    }
    Pathspec_RequireUsed(&ps, b_true);

    /* stage new and changed files */
    FileRef **todo = PushArrayNoZero(arena, FileRef*, work.count + 1);
    u64 n = 0;
    for (u64 i = 0; i < work.count; i++) {
        FileRef *w = &work.v[i];
        FileRef *ix = FileList_Find(r->index, w->path);
        if (ix && !HashIsZero(w->content) && File_Same(ix, w)) continue;     /* stat says unchanged */
        todo[n++] = w;
    }
    if (!dry) Repo_HashFiles(r, todo, n, b_true);
    for (u64 i = 0; i < n; i++) {
        FileRef *ix = FileList_Find(r->index, todo[i]->path);
        if (ix && !dry && File_Same(ix, todo[i])) {                          /* touched, not changed */
            ix->size = todo[i]->size; ix->mtime_ns = todo[i]->mtime_ns; ix->statfp = todo[i]->statfp;
            r->index_dirty = b_true;
            continue;
        }
        if (verbose || dry) OS_PrintF("add '%.*s'\n", Str8Expand(Path_Quote(arena, todo[i]->path)));
        if (!dry) Index_Put(r, *todo[i]);
    }
    /* stage removals of tracked files that are gone */
    for (u64 i = 0; i < r->index.count;) {
        FileRef *ix = &r->index.v[i];
        if (Pathspec_Match(&ps, ix->path) && !FileList_Find(work, ix->path)) {
            if (verbose || dry) OS_PrintF("remove '%.*s'\n", Str8Expand(Path_Quote(arena, ix->path)));
            if (!dry) { Index_Remove(r, ix->path); continue; }
        }
        i++;
    }
    Index_Save(r);
    if (!dry) Merge_Resolve(r, &ps);
    if (ignored.node_count) {
        OS_EPrintF("The following paths are ignored by one of your .gitignore files:\n");
        for (String8Node *nd = ignored.first; nd; nd = nd->next) OS_EPrintF("%.*s\n", Str8Expand(Path_Show(arena, r, nd->string)));
        OS_EPrintF("hint: Use -f if you really want to add them.\n");
        return 1;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* rm */

i32 Cmd_Rm(Arena *arena, String8 *args, u32 count) {
    b32 cached = b_false, recursive = b_false, force = b_false, quiet = b_false, dry = b_false;
    u32 first_path = count;
    for (u32 i = 0; i < count; i++) {
        String8 a = args[i];
        if (Arg_Is(a, "--")) { first_path = i + 1; break; }
        if (Arg_Is(a, "--cached")) cached = b_true;
        else if (Arg_Is(a, "-r")) recursive = b_true;
        else if (Arg_Is(a, "-f") || Arg_Is(a, "--force")) force = b_true;
        else if (Arg_Is(a, "-q") || Arg_Is(a, "--quiet")) quiet = b_true;
        else if (Arg_Is(a, "-n") || Arg_Is(a, "--dry-run")) dry = b_true;
        else if (a.size && a.str[0] == '-') OS_DieF("unknown option '%.*s'", Str8Expand(a));
        else { first_path = i; break; }
    }
    if (first_path >= count) OS_Die(Str8Lit("No pathspec was given. Which files should I remove?"));
    Repo *r = Repo_OpenWork(arena);
    Pathspec ps = Pathspec_Make(arena, r, args + first_path, count - first_path);
    ScanOpts so = { .untracked = b_false, .ps = &ps };
    WorkState ws = Repo_State(r, so);
    MemZero(ps.used, sizeof(b32) * ps.count);

    String8 *victims = PushArrayNoZero(arena, String8, ws.index.count + 1);
    u64 nv = 0;
    for (u64 i = 0; i < ws.index.count; i++) if (Pathspec_Match(&ps, ws.index.v[i].path)) victims[nv++] = ws.index.v[i].path;
    /* an unresolved conflict whose path isn't in the index (their version
     * left in the tree): rm removes it and resolves it, as with git */
    MergeState ms = Merge_Load(arena, r);
    String8 *loose_conf = PushArrayNoZero(arena, String8, ms.count + 1);
    u64 nlc = 0;
    for (u64 i = 0; i < ms.count; i++) {
        if (!FileList_Find(ws.index, ms.v[i].path) && Pathspec_Match(&ps, ms.v[i].path)) loose_conf[nlc++] = ms.v[i].path;
    }
    Pathspec_RequireUsed(&ps, b_true);
    if (!recursive) {
        for (u32 i = 0; i < ps.count; i++) {
            if (Glob_Has(ps.v[i])) continue;      /* a pattern matches whole paths, never as a directory */
            b32 conflict = b_false;
            for (u64 k = 0; k < nlc && !conflict; k++) conflict = Str8Match(loose_conf[k], ps.v[i]);
            if (!conflict && !FileList_Find(ws.index, ps.v[i])) OS_DieF("not removing '%.*s' recursively without -r", Str8Expand(Repo_ShowPath(arena, r, ps.v[i])));
        }
    }
    if (!force) {
        for (u64 k = 0; k < nv; k++) {
            FileRef *h = FileList_Find(ws.head, victims[k]), *ix = FileList_Find(ws.index, victims[k]);
            FileRef *w = FileList_Find(ws.work, victims[k]);
            b32 staged = !File_SameOpt(ix, h), local = w && !File_Same(w, ix);
            char const *why = 0;
            if (staged && local) why = "has staged content different from both the\nfile and the HEAD:";
            else if (!cached && local) why = "has local modifications:";
            else if (!cached && staged) why = "has changes staged in the index:";
            if (why) {
                OS_ErrorF("the following file %s\n    %.*s\n%s", why, Str8Expand(Path_Show(arena, r, victims[k])),
                          staged && local ? "(use -f to force removal)" : "(use --cached to keep the file, or -f to force removal)");
                return 1;
            }
        }
    }
    for (u64 k = 0; k < nv; k++) {
        if (!quiet) OS_PrintF("rm '%.*s'\n", Str8Expand(Path_Quote(arena, victims[k])));
        if (dry) continue;
        Index_Remove(r, victims[k]);
        if (!cached) Worktree_Remove(r, victims[k]);
    }
    for (u64 k = 0; k < nlc; k++) {
        if (!quiet) OS_PrintF("rm '%.*s'\n", Str8Expand(Path_Quote(arena, loose_conf[k])));
        if (!dry && !cached) Worktree_Remove(r, loose_conf[k]);
    }
    Index_Save(r);
    if (!dry) Merge_Resolve(r, &ps);
    return 0;
}

/* ------------------------------------------------------------------ */
/* mv */

i32 Cmd_Mv(Arena *arena, String8 *args, u32 count) {
    b32 force = b_false, dry = b_false, skip_errors = b_false;
    String8 *paths = PushArrayNoZero(arena, String8, count + 1);
    u32 n = 0;
    for (u32 i = 0; i < count; i++) {
        if (Arg_Is(args[i], "-f") || Arg_Is(args[i], "--force")) force = b_true;
        else if (Arg_Is(args[i], "-n") || Arg_Is(args[i], "--dry-run")) dry = b_true;
        else if (Arg_Is(args[i], "-k")) skip_errors = b_true;
        else if (Arg_Is(args[i], "--")) {}
        else paths[n++] = args[i];
    }
    if (n < 2) OS_Die(Str8Lit("usage: gyt mv [<options>] <source>... <destination>"));
    Repo *r = Repo_OpenWork(arena);
    Index_Load(r);
    String8 dst = Repo_UserPath(arena, r, paths[n - 1]);
    OS_Stat dst_st = OS_StatPath(Str8PathJoin(arena, r->root, dst));
    b32 into_dir = n > 2 || dst_st.kind == OS_Kind_Dir;
    if (n > 2 && dst_st.kind != OS_Kind_Dir) OS_DieF("destination '%.*s' is not a directory", Str8Expand(paths[n - 1]));

    for (u32 i = 0; i + 1 < n; i++) {
        String8 src = Repo_UserPath(arena, r, paths[i]);
        usize slash = Str8FindByteRev(src, '/');
        String8 to = into_dir ? Str8PathJoin(arena, dst, slash == STR8_NOT_FOUND ? src : Str8Skip(src, slash + 1)) : dst;
        String8 src_dir = Str8Cat2(arena, src, Str8Lit("/"));
        b32 is_file = FileList_Find(r->index, src) != 0, is_dir = FileList_HasPrefix(r->index, src_dir);
        char const *err = 0;
        if (!is_file && !is_dir) err = OS_StatPath(Str8PathJoin(arena, r->root, src)).kind == OS_Kind_None ? "bad source" : "not under version control";
        else if (OS_StatPath(Str8PathJoin(arena, r->root, to)).kind != OS_Kind_None && !force) err = "destination exists";
        else if (Str8HasPrefix(to, src_dir)) err = "can not move directory into itself";
        else if (Str8PathDir(to).size && OS_StatPath(Str8PathJoin(arena, r->root, Str8PathDir(to))).kind != OS_Kind_Dir) err = "destination directory does not exist";
        if (err) {
            if (skip_errors) continue;
            OS_DieF("%s, source=%.*s, destination=%.*s", err, Str8Expand(Repo_ShowPath(arena, r, src)), Str8Expand(Repo_ShowPath(arena, r, to)));
        }
        if (dry) { OS_PrintF("Renaming %.*s to %.*s\n", Str8Expand(src), Str8Expand(to)); continue; }
        String8 to_abs = Str8PathJoin(arena, r->root, to);
        Index_Lock(r);                            /* before the first file moves */
        if (!OS_Rename(Str8PathJoin(arena, r->root, src), to_abs)) OS_DieF("renaming '%.*s' failed", Str8Expand(src));
        /* move the index entries: collect first, the index reorders as we go */
        FileRef *moved = PushArrayNoZero(arena, FileRef, r->index.count + 1);
        u64 nm = 0;
        for (u64 k = 0; k < r->index.count; k++) {
            FileRef *f = &r->index.v[k];
            if (Str8Match(f->path, src) || Str8HasPrefix(f->path, src_dir)) moved[nm++] = *f;
        }
        for (u64 k = 0; k < nm; k++) {
            Index_Remove(r, moved[k].path);
            moved[k].path = Str8Cat2(arena, to, Str8Skip(moved[k].path, src.size));
            Index_Put(r, moved[k]);
        }
        /* like git mv, an emptied source directory stays */
    }
    Index_Save(r);
    return 0;
}

/* ------------------------------------------------------------------ */
/* commit */

String8 Message_Clean(Arena *arena, String8 msg, b32 strip_comments) {
    String8List lines = {0};
    String8 rest = msg;
    while (rest.size) {
        String8 line = Str8Eat(&rest, '\n');
        if (strip_comments && line.size && line.str[0] == '#') continue;
        /* trailing whitespace off each line */
        while (line.size && (line.str[line.size - 1] == ' ' || line.str[line.size - 1] == '\t' || line.str[line.size - 1] == '\r')) line = Str8Chop(line, 1);
        if (!line.size && lines.last && !lines.last->string.size) continue;   /* runs of blank lines become one, like git */
        Str8ListPush(arena, &lines, line);
    }
    String8 out = Str8Trim(Str8ListJoin(arena, &lines, Str8Lit("\n")));
    return out.size ? Str8Cat2(arena, out, Str8Lit("\n")) : out;
}

/* write text to path, let the user edit it, read it back. The editor:
 * for todo lists GYT_SEQUENCE_EDITOR or sequence.editor first, then
 * GYT_EDITOR, core.editor, VISUAL, EDITOR, vi (on a terminal) */
String8 Editor_Edit(Arena *arena, Repo *r, String8 path, String8 text, b32 sequence) {
    OS_FileWriteAtomic(path, text, 0644);
    String8 ed = {0};
    if (sequence) {
        ed = OS_GetEnv(Str8Lit("GYT_SEQUENCE_EDITOR"));
        if (!ed.size) ed = Config_GetOr(arena, r, Str8Lit("sequence.editor"), Str8Lit(""));
    }
    if (!ed.size) ed = OS_GetEnv(Str8Lit("GYT_EDITOR"));
    if (!ed.size) ed = Config_GetOr(arena, r, Str8Lit("core.editor"), Str8Lit(""));
    if (!ed.size) ed = OS_GetEnv(Str8Lit("VISUAL"));
    if (!ed.size) ed = OS_GetEnv(Str8Lit("EDITOR"));
    if (!ed.size) {
        if (!OS_IsTerminal(OS_STDIN)) OS_Die(Str8Lit("no editor (and no terminal to run vi in); set GYT_EDITOR or core.editor, or use -m <msg>"));
        ed = Str8Lit("vi");
    }
    if (OS_RunShell(ed, path) != 0) OS_DieF("there was a problem with the editor '%.*s'", Str8Expand(ed));
    return OS_FileRead(arena, path);
}

internal String8 editor_message(Arena *arena, Repo *r, String8 template_text) {
    return Editor_Edit(arena, r, Str8PathJoin(arena, r->dir, Str8Lit("COMMIT_EDITMSG")), template_text, b_false);
}

/* the summary after a commit: " 2 files changed, ..." plus create/delete lines */
internal void commit_summary(Out *o, Repo *r, FileList before, FileList after) {
    Arena *arena = o->arena;
    Changes ch = Changes_Compute(arena, before, after, b_true, 0);
    Changes_Similar(arena, r, &ch, b_false, b_false);
    DiffOpts opts = {0};
    OutF(o, "%.*s\n", Str8Expand(Diff_TotalsLine(arena, Diff_Totals(arena, r, ch, &opts))));
    for (u64 i = 0; i < ch.count; i++) {
        Change *c = &ch.v[i];
        if (c->kind == Ch_Add) OutF(o, " create mode %s %.*s\n", c->b->exec ? "100755" : "100644", Str8Expand(Path_Quote(arena, c->b->path)));
        else if (c->kind == Ch_Del) OutF(o, " delete mode %s %.*s\n", c->a->exec ? "100755" : "100644", Str8Expand(Path_Quote(arena, c->a->path)));
        else if (c->kind == Ch_Ren) OutF(o, " rename %.*s (%u%%)\n", Str8Expand(Diff_RenameName(arena, c->a->path, c->b->path)), Rename_Percent(c->score));
        else if (c->a->exec != c->b->exec) OutF(o, " mode change %s => %s %.*s\n", c->a->exec ? "100755" : "100644", c->b->exec ? "100755" : "100644", Str8Expand(c->b->path));
    }
}

i32 Cmd_Commit(Arena *arena, String8 *args, u32 count) {
    String8List msgs = {0};
    String8 file = {0};
    b32 all = b_false, allow_empty = b_false, amend = b_false, quiet = b_false, allow_empty_msg = b_false, no_edit = b_false;
    for (u32 i = 0; i < count; i++) {
        String8 a = args[i];
        if ((Arg_Is(a, "-m") || Arg_Is(a, "--message")) && i + 1 < count) Str8ListPush(arena, &msgs, args[++i]);
        else if (Str8HasPrefix(a, Str8Lit("-m")) && a.size > 2) Str8ListPush(arena, &msgs, Str8Skip(a, 2));
        else if (Str8HasPrefix(a, Str8Lit("--message="))) Str8ListPush(arena, &msgs, Str8Skip(a, 10));
        else if ((Arg_Is(a, "-F") || Arg_Is(a, "--file")) && i + 1 < count) file = args[++i];
        else if (Arg_Is(a, "-a") || Arg_Is(a, "--all")) all = b_true;
        else if (Arg_Is(a, "--allow-empty")) allow_empty = b_true;
        else if (Arg_Is(a, "--allow-empty-message")) allow_empty_msg = b_true;
        else if (Arg_Is(a, "--amend")) amend = b_true;
        else if (Arg_Is(a, "--no-edit")) no_edit = b_true;
        else if (Arg_Is(a, "-q") || Arg_Is(a, "--quiet")) quiet = b_true;
        else OS_DieF("unknown option '%.*s'", Str8Expand(a));
    }
    Repo *r = Repo_OpenWork(arena);
    Head h = Repo_Head(r);
    if (amend && !h.has_commit) OS_Die(Str8Lit("You have nothing to amend."));
    MergeState ms = Merge_Load(arena, r);
    if (ms.active && amend) OS_Die(Str8Lit("You are in the middle of a merge -- cannot amend."));
    if (ms.count && all) {                        /* like add -u: what's in the tree is the resolution (merge, pick, revert, rebase step) */
        Pathspec everything = {0};
        Merge_Resolve(r, &everything);
        ms = Merge_Load(arena, r);
    }
    if (ms.count) {
        OS_ErrorF("Committing is not possible because you have unmerged files.");
        for (u64 i = 0; i < ms.count; i++) OS_EPrintF("\t%.*s\n", Str8Expand(Path_Show(arena, r, ms.v[i].path)));
        OS_EPrintF("hint: Fix them up in the work tree, and then use 'gyt add/rm <file>'\n"
                   "hint: as appropriate to mark resolution and make a commit.\n");
        OS_Die(Str8Lit("Exiting because of an unresolved conflict."));
    }

    /* -a: stage changes to tracked files first. HEAD's file list is read
     * only if status is printed: the summary compares trees instead */
    ScanOpts so = { .untracked = b_true, .no_head = b_true };
    WorkState ws = Repo_State(r, so);
    if (all) {
        FileRef **todo = PushArrayNoZero(arena, FileRef*, ws.work.count + 1);
        u64 n = 0;
        for (u64 i = 0; i < ws.work.count; i++) {
            FileRef *w = &ws.work.v[i];
            FileRef *ix = FileList_Find(r->index, w->path);
            if (w->tracked && ix && !File_Same(ix, w)) todo[n++] = w;
        }
        Repo_HashFiles(r, todo, n, b_true);
        for (u64 i = 0; i < n; i++) Index_Put(r, *todo[i]);
        for (u64 i = 0; i < r->index.count;) {
            if (!FileList_Find(ws.work, r->index.v[i].path)) { Index_Remove(r, r->index.v[i].path); continue; }
            i++;
        }
        ws.index = r->index;
    }

    Commit parent = {0};
    if (h.has_commit) parent = Repo_ReadCommit(arena, r, h.commit);
    Hash tree = Repo_BuildTree(r, r->index);
    Hash base_tree = {0};                         /* what the summary compares against (zero: the empty tree) */
    Hash base_commit = amend && parent.parent_count ? parent.parents[0] : h.commit;
    if (h.has_commit && !(amend && !parent.parent_count)) base_tree = Repo_ReadCommit(arena, r, base_commit).tree;
    /* nothing staged: git prints the status and exits 1 */
    b32 unchanged = h.has_commit ? HashMatch(tree, parent.tree) : r->index.count == 0;
    if (unchanged && !amend && !allow_empty && !ms.active) {
        if (h.has_commit) ws.head = Repo_CommitFiles(r, h.commit);   /* status needs HEAD's files */
        Status st = Status_Compute(arena, &ws, 0, b_false);
        Status_AddMerge(arena, r, &st);
        Out o = Out_Make(arena, r);
        Status_PrintLong(&o, r, h, &st, b_false);
        Out_Flush(&o);
        return 1;
    }

    String8 msg;
    if (msgs.node_count) msg = Message_Clean(arena, Str8ListJoin(arena, &msgs, Str8Lit("\n\n")), b_false);
    else if (file.size) msg = Message_Clean(arena, Str8Match(file, Str8Lit("-")) ? Str8Lit("") : OS_FileRead(arena, Repo_UserPath(arena, r, file)), b_false);
    else if (amend && no_edit) msg = parent.message;
    else if (ms.active && no_edit) msg = Message_Clean(arena, ms.msg, b_true);
    else {
        if (h.has_commit) ws.head = Repo_CommitFiles(r, h.commit);   /* status needs HEAD's files */
        Status st = Status_Compute(arena, &ws, 0, b_false);
        Status_AddMerge(arena, r, &st);
        Out o = Out_Make(arena, r);
        o.color = b_false;
        Status_PrintLong(&o, r, h, &st, b_true);
        String8 body = Str8ListJoin(arena, &o.list, Str8Lit(""));
        String8List tmpl = {0};
        Str8ListPushF(arena, &tmpl, "%.*s\n# Please enter the commit message for your changes. Lines starting\n"
                      "# with '#' will be ignored, and an empty message aborts the commit.\n#\n", Str8Expand(amend ? parent.message : ms.active ? ms.msg : Str8Lit("")));
        for (String8 rest = body; rest.size;) { String8 line = Str8Eat(&rest, '\n'); Str8ListPushF(arena, &tmpl, line.size ? "# %.*s\n" : "#\n", Str8Expand(line)); }
        msg = Message_Clean(arena, editor_message(arena, r, Str8ListJoin(arena, &tmpl, Str8Lit(""))), b_true);
    }
    if (!msg.size && !allow_empty_msg) { OS_EPrintF("Aborting commit due to empty commit message.\n"); return 1; }

    Commit c = {0};
    c.tree = tree;
    Hash merge_parents[2] = { h.commit, ms.theirs };
    if (amend)          { c.parents = parent.parents; c.parent_count = parent.parent_count; }
    else if (ms.active) { c.parents = merge_parents; c.parent_count = 2; }
    else                { c.parents = &h.commit; c.parent_count = h.has_commit ? 1 : 0; }
    c.author    = amend ? parent.author : Config_Ident(arena, r, b_false);
    c.committer = Config_Ident(arena, r, b_true);
    c.message   = msg;
    Hash id = Store_Put(r, Obj_Commit, Commit_Encode(arena, &c));
    Repo_SetReflogMsg(r, Str8F(arena, "commit%s: %.*s", amend ? " (amend)" : ms.active ? " (merge)" : !h.has_commit ? " (initial)" : "",
                               Str8Expand(Message_Subject(msg))));
    if (h.detached) Repo_SetHeadDetached(r, id);
    else Repo_WriteBranch(r, h.branch, id);
    Index_Save(r);
    Merge_Clear(r);                               /* a merge concluded, or conflicts all resolved */

    Gc_Auto(r, quiet);
    if (quiet) return 0;
    Out o = Out_Make(arena, r);
    OutF(&o, "[%.*s%s %.*s] %.*s\n", Str8Expand(h.detached ? Str8Lit("detached HEAD") : h.branch),
         c.parent_count ? "" : " (root-commit)", Str8Expand(Hash_Short(arena, id)), Str8Expand(Message_Subject(msg)));
    FileList before, after;                       /* only what differs: unchanged subtrees aren't read */
    Repo_TreeDiffFiles(r, base_tree, tree, &before, &after);
    commit_summary(&o, r, before, after);
    Out_Flush(&o);
    return 0;
}

/* ------------------------------------------------------------------ */
/* restore */

i32 Cmd_Restore(Arena *arena, String8 *args, u32 count) {
    String8 source = {0};
    b32 staged = b_false, worktree = b_false;
    u32 first_path = count;
    for (u32 i = 0; i < count; i++) {
        String8 a = args[i];
        if (Arg_Is(a, "--")) { first_path = i + 1; break; }
        if ((Arg_Is(a, "-s") || Arg_Is(a, "--source")) && i + 1 < count) source = args[++i];
        else if (Str8HasPrefix(a, Str8Lit("--source="))) source = Str8Skip(a, 9);
        else if (Arg_Is(a, "-S") || Arg_Is(a, "--staged")) staged = b_true;
        else if (Arg_Is(a, "-W") || Arg_Is(a, "--worktree")) worktree = b_true;
        else if (a.size && a.str[0] == '-') OS_DieF("unknown option '%.*s'", Str8Expand(a));
        else { first_path = i; break; }
    }
    if (first_path >= count) OS_Die(Str8Lit("you must specify path(s) to restore"));
    if (!staged) worktree = b_true;
    Repo *r = Repo_OpenWork(arena);
    Pathspec ps = Pathspec_Make(arena, r, args + first_path, count - first_path);
    FileList src = {0};
    b32 have_src = source.size || staged;
    if (have_src) {
        Head h = Repo_Head(r);
        if (source.size) src = Repo_CommitFiles(r, Repo_Resolve(r, source));
        else if (h.has_commit) src = Repo_CommitFiles(r, h.commit);
        else OS_Die(Str8Lit("could not resolve 'HEAD'"));
    }
    /* --worktree alone restores from the index unless --source says otherwise */
    if (worktree && !staged && !source.size) return Worktree_RestorePaths(r, &ps, 0, b_false, b_true);
    return Worktree_RestorePaths(r, &ps, have_src ? &src : 0, staged, worktree);
}

/* ------------------------------------------------------------------ */
/* reset */

internal void print_unstaged(Arena *arena, Repo *r) {
    ScanOpts so = { .untracked = b_false };
    WorkState ws = Repo_State(r, so);
    Changes ch = Changes_Compute(arena, ws.index, FileList_Tracked(arena, ws.work), b_false, 0);
    if (!ch.count) return;
    OS_PrintF("Unstaged changes after reset:\n");
    for (u64 i = 0; i < ch.count; i++) OS_PrintF("%c\t%.*s\n", (char)ch.v[i].kind, Str8Expand(Path_Show(arena, r, Change_Path(&ch.v[i]))));
}

i32 Cmd_Reset(Arena *arena, String8 *args, u32 count) {
    enum { Soft, Mixed, Hard } mode = Mixed;
    b32 quiet = b_false, explicit_mode = b_false;
    String8 rev = {0};
    u32 first_path = count;
    for (u32 i = 0; i < count; i++) {
        String8 a = args[i];
        if (Arg_Is(a, "--")) { first_path = i + 1; break; }
        if (Arg_Is(a, "--soft")) { mode = Soft; explicit_mode = b_true; }
        else if (Arg_Is(a, "--mixed")) { mode = Mixed; explicit_mode = b_true; }
        else if (Arg_Is(a, "--hard")) { mode = Hard; explicit_mode = b_true; }
        else if (Arg_Is(a, "-q") || Arg_Is(a, "--quiet")) quiet = b_true;
        else if (a.size && a.str[0] == '-') OS_DieF("unknown option '%.*s'", Str8Expand(a));
        else if (!rev.size) rev = a;
        else { first_path = i; break; }
    }
    Repo *r = Repo_OpenWork(arena);
    Head h = Repo_Head(r);
    Hash target = {0};
    b32 have_target = b_false;
    /* "gyt reset <path>...": the first argument wasn't a revision, so it and
     * everything after it are paths */
    if (rev.size && first_path == count && !Repo_TryResolve(r, rev, &target)) {
        for (u32 i = 0; i < count; i++) if (args[i].str == rev.str) { first_path = i; break; }
        rev = Str8(0, 0);
    }
    if (rev.size) { target = Repo_Resolve(r, rev); have_target = b_true; }
    else if (h.has_commit) { target = h.commit; have_target = b_true; }

    if (first_path < count) {                         /* reset [<rev>] -- paths: index only */
        if (explicit_mode && mode != Mixed) OS_Die(Str8Lit("Cannot do soft/hard reset with paths."));
        Pathspec ps = Pathspec_Make(arena, r, args + first_path, count - first_path);
        FileList src = have_target ? Repo_CommitFiles(r, target) : (FileList){0};
        Worktree_RestorePaths(r, &ps, &src, b_true, b_false);
        if (!quiet) print_unstaged(arena, r);
        return 0;
    }
    FileList tf = have_target ? Repo_CommitFiles(r, target) : (FileList){0};
    if (mode == Hard) {                           /* their version of a path we deleted was left untracked */
        MergeState ms = Merge_Load(arena, r);
        for (u64 i = 0; i < ms.count; i++) if (!ms.v[i].ours && !FileList_Find(tf, ms.v[i].path)) Worktree_Remove(r, ms.v[i].path);
    }
    Merge_Clear(r);                               /* like git: a reset ends a merge in progress, */
    Pick_Clear(r);                                /* and a cherry-pick or revert */
    if (mode == Hard) {
        ScanOpts so = { .untracked = b_true };
        WorkState ws = Repo_State(r, so);
        Worktree_MoveTo(r, &ws, tf, b_true, Move_Checkout);
    } else if (mode == Mixed) {
        /* index := target tree, keeping stat info where content is unchanged */
        Index_Load(r);
        FileList old = r->index;
        r->index.v = PushArrayNoZero(arena, FileRef, tf.count + 1);
        r->index.count = 0;
        r->index_cap = tf.count + 1;              /* Index_Put grows from here */
        Index_ForgetTrees(r);
        for (u64 i = 0; i < tf.count; i++) {
            FileRef e = tf.v[i];
            FileRef *o = FileList_Find(old, e.path);
            e.mtime_ns = 0;
            if (o && File_Same(o, &e)) { e.size = o->size; e.mtime_ns = o->mtime_ns; e.statfp = o->statfp; }
            Index_Put(r, e);
        }
        r->index_dirty = b_true;
        Index_Save(r);
    }
    if (have_target) {
        Repo_SetReflogMsg(r, Str8F(arena, "reset: moving to %.*s", Str8Expand(rev.size ? rev : Str8Lit("HEAD"))));
        if (h.detached || !h.branch.size) Repo_SetHeadDetached(r, target);
        else Repo_WriteBranch(r, h.branch, target);
    }
    if (quiet) return 0;
    if (mode == Hard && have_target) {
        Commit c = Repo_ReadCommit(arena, r, target);
        OS_PrintF("HEAD is now at %.*s %.*s\n", Str8Expand(Hash_Short(arena, target)), Str8Expand(Message_Subject(c.message)));
    } else if (mode == Mixed) {
        print_unstaged(arena, r);
    }
    return 0;
}
