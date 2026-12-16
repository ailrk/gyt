#include "gyt.h"

/*
 * Commands that move HEAD between commits and manage refs:
 * checkout, switch, branch, tag, merge.
 */

/* ------------------------------------------------------------------ */
/* checkout / switch */

internal void detached_advice(Arena *arena, Repo *r, String8 what, Hash id) {
    Commit c = Repo_ReadCommit(arena, r, id);
    if (Config_Bool(arena, r, Str8Lit("advice.detachedHead"), b_true)) {
        OS_EPrintF("Note: switching to '%.*s'.\n\n"
                   "You are in 'detached HEAD' state. You can look around, make experimental\n"
                   "changes and commit them, and you can discard any commits you make in this\n"
                   "state without impacting any branches by switching back to a branch.\n\n"
                   "If you want to create a new branch to retain commits you create, you may\n"
                   "do so (now or later) by using -c with the switch command. Example:\n\n"
                   "  gyt switch -c <new-branch-name>\n\n"
                   "Turn off this advice by setting config variable advice.detachedHead to false\n\n", Str8Expand(what));
    }
    OS_EPrintF("HEAD is now at %.*s %.*s\n", Str8Expand(Hash_Short(arena, id)), Str8Expand(Message_Subject(c.message)));
}

/* switch HEAD to a branch (existing or new) or detach at a commit */
internal i32 do_switch(Arena *arena, Repo *r, String8 branch, b32 create, b32 reset_existing, String8 start, b32 detach, b32 force, b32 quiet) {
    Head h = Repo_Head(r);
    Hash target = h.commit;
    b32 have_target = h.has_commit;
    if (create) {
        if (!Repo_ValidRefName(branch)) OS_DieF("'%.*s' is not a valid branch name", Str8Expand(branch));
        Hash existing;
        if (Repo_ReadBranch(r, branch, &existing) && !reset_existing) OS_DieF("a branch named '%.*s' already exists", Str8Expand(branch));
        if (start.size) { target = Repo_Resolve(r, start); have_target = b_true; }
    } else if (detach) {
        target = Repo_Resolve(r, start);
        have_target = b_true;
    } else {
        if (!Repo_ReadBranch(r, branch, &target)) OS_DieF("invalid reference: %.*s", Str8Expand(branch));
        have_target = b_true;
        if (!h.detached && Str8Match(h.branch, branch) && !force) {
            if (!quiet) { Status_PrintLocalChanges(arena, r); OS_EPrintF("Already on '%.*s'\n", Str8Expand(branch)); }
            return 0;
        }
    }
    if (have_target && (force || !(h.has_commit && HashMatch(target, h.commit)))) {
        ScanOpts so = { .untracked = b_true };
        WorkState ws = Repo_State(r, so);
        if (!Worktree_MoveTo(r, &ws, Repo_CommitFiles(r, target), force, Move_Checkout)) return 1;
    }
    if (h.detached && !detach && !quiet && !(have_target && HashMatch(h.commit, target))) {
        Commit pc = Repo_ReadCommit(arena, r, h.commit);
        OS_EPrintF("Previous HEAD position was %.*s %.*s\n", Str8Expand(Hash_Short(arena, h.commit)), Str8Expand(Message_Subject(pc.message)));
    }
    if (create) {
        if (have_target) Repo_WriteBranch(r, branch, target);
        Repo_SetHeadBranch(r, branch);
        if (!quiet) { Status_PrintLocalChanges(arena, r); OS_EPrintF(reset_existing ? "Switched to and reset branch '%.*s'\n" : "Switched to a new branch '%.*s'\n", Str8Expand(branch)); }
    } else if (detach) {
        Repo_SetHeadDetached(r, target);
        if (!quiet) { Status_PrintLocalChanges(arena, r); detached_advice(arena, r, start, target); }
    } else {
        Repo_SetHeadBranch(r, branch);
        if (!quiet) { Status_PrintLocalChanges(arena, r); OS_EPrintF("Switched to branch '%.*s'\n", Str8Expand(branch)); }
    }
    return 0;
}

i32 Cmd_Switch(Arena *arena, String8 *args, u32 count) {
    String8 newb = {0}, target = {0};
    b32 create = b_false, reset_b = b_false, detach = b_false, force = b_false, quiet = b_false;
    for (u32 i = 0; i < count; i++) {
        String8 a = args[i];
        if ((Arg_Is(a, "-c") || Arg_Is(a, "--create")) && i + 1 < count) { create = b_true; newb = args[++i]; }
        else if ((Arg_Is(a, "-C") || Arg_Is(a, "--force-create")) && i + 1 < count) { create = reset_b = b_true; newb = args[++i]; }
        else if (Arg_Is(a, "-d") || Arg_Is(a, "--detach")) detach = b_true;
        else if (Arg_Is(a, "-f") || Arg_Is(a, "--force") || Arg_Is(a, "--discard-changes")) force = b_true;
        else if (Arg_Is(a, "-q") || Arg_Is(a, "--quiet")) quiet = b_true;
        else if (a.size && a.str[0] == '-') OS_DieF("unknown option '%.*s'", Str8Expand(a));
        else target = a;
    }
    Repo *r = Repo_OpenWork(arena);
    if (create) return do_switch(arena, r, newb, b_true, reset_b, target, b_false, force, quiet);
    if (!target.size && !detach) OS_Die(Str8Lit("missing branch or commit argument"));
    if (detach) return do_switch(arena, r, Str8(0, 0), b_false, b_false, target.size ? target : Str8Lit("HEAD"), b_true, force, quiet);
    Hash tmp;
    if (!Repo_ReadBranch(r, target, &tmp)) {
        if (Repo_TryResolve(r, target, &tmp)) OS_DieF("a branch is expected, got '%.*s'", Str8Expand(target));
        OS_DieF("invalid reference: %.*s", Str8Expand(target));
    }
    return do_switch(arena, r, target, b_false, b_false, Str8(0, 0), b_false, force, quiet);
}

i32 Cmd_Checkout(Arena *arena, String8 *args, u32 count) {
    String8 newb = {0};
    b32 create = b_false, reset_b = b_false, force = b_false, quiet = b_false, detach = b_false;
    String8 *pos = PushArrayNoZero(arena, String8, count + 1);
    u32 npos = 0, dashes = count;
    for (u32 i = 0; i < count; i++) {
        String8 a = args[i];
        if (Arg_Is(a, "--")) { dashes = i; break; }
        if (Arg_Is(a, "-b") && i + 1 < count) { create = b_true; newb = args[++i]; }
        else if (Arg_Is(a, "-B") && i + 1 < count) { create = reset_b = b_true; newb = args[++i]; }
        else if (Arg_Is(a, "-f") || Arg_Is(a, "--force")) force = b_true;
        else if (Arg_Is(a, "-q") || Arg_Is(a, "--quiet")) quiet = b_true;
        else if (Arg_Is(a, "--detach")) detach = b_true;
        else if (a.size && a.str[0] == '-') OS_DieF("unknown option '%.*s'", Str8Expand(a));
        else pos[npos++] = a;
    }
    Repo *r = Repo_OpenWork(arena);
    if (dashes < count) {                                   /* checkout [<tree-ish>] -- <paths> */
        Pathspec ps = Pathspec_Make(arena, r, args + dashes + 1, count - dashes - 1);
        if (npos == 0) return Worktree_RestorePaths(r, &ps, 0, b_false, b_true);
        FileList src = Repo_CommitFiles(r, Repo_Resolve(r, pos[0]));
        return Worktree_RestorePaths(r, &ps, &src, b_true, b_true);
    }
    if (create) return do_switch(arena, r, newb, b_true, reset_b, npos ? pos[0] : Str8(0, 0), b_false, force, quiet);
    if (!npos) OS_Die(Str8Lit("you must specify a branch or path to checkout"));
    Hash id;
    b32 is_branch = !detach && Repo_ReadBranch(r, pos[0], &id);
    if (is_branch || Repo_TryResolve(r, pos[0], &id)) {
        if (npos > 1) {                                     /* checkout <rev> <paths> */
            Pathspec ps = Pathspec_Make(arena, r, pos + 1, npos - 1);
            FileList src = Repo_CommitFiles(r, id);
            return Worktree_RestorePaths(r, &ps, &src, b_true, b_true);
        }
        if (is_branch) return do_switch(arena, r, pos[0], b_false, b_false, Str8(0, 0), b_false, force, quiet);
        return do_switch(arena, r, Str8(0, 0), b_false, b_false, pos[0], b_true, force, quiet);
    }
    /* not a revision: paths, restored from the index */
    Pathspec ps = Pathspec_Make(arena, r, pos, npos);
    return Worktree_RestorePaths(r, &ps, 0, b_false, b_true);
}

/* ------------------------------------------------------------------ */
/* branch */

i32 Cmd_Branch(Arena *arena, String8 *args, u32 count) {
    enum { List, Create, Delete, Rename, ShowCurrent } op = List;
    b32 force = b_false, verbose = b_false;
    String8 *pos = PushArrayNoZero(arena, String8, count + 1);
    u32 npos = 0;
    for (u32 i = 0; i < count; i++) {
        String8 a = args[i];
        if (Arg_Is(a, "-d") || Arg_Is(a, "--delete")) op = Delete;
        else if (Arg_Is(a, "-D")) { op = Delete; force = b_true; }
        else if (Arg_Is(a, "-m") || Arg_Is(a, "--move")) op = Rename;
        else if (Arg_Is(a, "-M")) { op = Rename; force = b_true; }
        else if (Arg_Is(a, "-f") || Arg_Is(a, "--force")) force = b_true;
        else if (Arg_Is(a, "-v") || Arg_Is(a, "-vv") || Arg_Is(a, "--verbose")) verbose = b_true;
        else if (Arg_Is(a, "--show-current")) op = ShowCurrent;
        else if (Arg_Is(a, "-a") || Arg_Is(a, "--all") || Arg_Is(a, "-l") || Arg_Is(a, "--list") || Arg_Is(a, "-r")) {}
        else if (a.size && a.str[0] == '-') OS_DieF("unknown option '%.*s'", Str8Expand(a));
        else pos[npos++] = a;
    }
    if (op == List && npos) op = Create;
    Repo *r = Repo_Open(arena);
    Head h = Repo_Head(r);

    if (op == ShowCurrent) { if (!h.detached) OS_PrintF("%.*s\n", Str8Expand(h.branch)); return 0; }
    if (op == List) {
        Out o = Out_Make(arena, r);
        String8List names = Repo_Refs(arena, r, Str8Lit("heads"));
        u64 w = 0;
        for (String8Node *n = names.first; n; n = n->next) w = Max(w, n->string.size);
        if (h.detached) {
            String8 label = Str8F(arena, "(HEAD detached at %.*s)", Str8Expand(Hash_Short(arena, h.commit)));
            OutF(&o, "* %s%.*s%s\n", Out_Col(&o, C_GREEN), Str8Expand(label), Out_Col(&o, C_RESET));
        }
        for (String8Node *n = names.first; n; n = n->next) {
            b32 cur = !h.detached && Str8Match(n->string, h.branch);
            OutF(&o, "%s %s%-*.*s%s", cur ? "*" : " ", cur ? Out_Col(&o, C_GREEN) : "", verbose ? (int)w : 0, Str8Expand(n->string), cur ? Out_Col(&o, C_RESET) : "");
            if (verbose) {
                Hash id;
                Repo_ReadBranch(r, n->string, &id);
                Commit c = Repo_ReadCommit(arena, r, id);
                OutF(&o, " %.*s %.*s", Str8Expand(Hash_Short(arena, id)), Str8Expand(Message_Subject(c.message)));
            }
            OutF(&o, "\n");
        }
        Out_Flush(&o);
        return 0;
    }
    if (op == Create) {
        String8 name = pos[0];
        if (!Repo_ValidRefName(name)) OS_DieF("'%.*s' is not a valid branch name", Str8Expand(name));
        Hash existing;
        if (Repo_ReadBranch(r, name, &existing) && !force) OS_DieF("a branch named '%.*s' already exists", Str8Expand(name));
        if (npos < 2 && !h.has_commit) OS_DieF("not a valid object name: '%.*s'", Str8Expand(h.branch));
        Hash at = npos >= 2 ? Repo_Resolve(r, pos[1]) : h.commit;
        Repo_WriteBranch(r, name, at);
        return 0;
    }
    if (op == Delete) {
        if (!npos) OS_Die(Str8Lit("branch name required"));
        i32 rc = 0;
        for (u32 i = 0; i < npos; i++) {
            Hash id;
            if (!Repo_ReadBranch(r, pos[i], &id)) { OS_ErrorF("branch '%.*s' not found", Str8Expand(pos[i])); rc = 1; continue; }
            if (!h.detached && Str8Match(h.branch, pos[i])) {
                OS_ErrorF("cannot delete branch '%.*s' used by worktree at '%.*s'", Str8Expand(pos[i]), Str8Expand(r->root));
                rc = 1; continue;
            }
            if (!force && h.has_commit && !Repo_IsAncestor(r, id, h.commit)) {
                OS_ErrorF("the branch '%.*s' is not fully merged", Str8Expand(pos[i]));
                OS_EPrintF("hint: If you are sure you want to delete it, run 'gyt branch -D %.*s'\n", Str8Expand(pos[i]));
                rc = 1; continue;
            }
            Repo_DeleteRef(r, Str8Cat2(arena, Str8Lit("refs/heads/"), pos[i]));
            OS_PrintF("Deleted branch %.*s (was %.*s).\n", Str8Expand(pos[i]), Str8Expand(Hash_Short(arena, id)));
        }
        return rc;
    }
    /* rename: -m [<old>] <new> */
    if (!npos || npos > 2) OS_Die(Str8Lit("branch name required"));
    String8 old = npos == 2 ? pos[0] : h.branch, neu = pos[npos - 1];
    Hash id, tmp;
    if (!Repo_ReadBranch(r, old, &id)) {
        if (!h.detached && Str8Match(old, h.branch) && !h.has_commit) { Repo_SetHeadBranch(r, neu); return 0; }
        OS_DieF("no branch named '%.*s'", Str8Expand(old));
    }
    if (!Repo_ValidRefName(neu)) OS_DieF("'%.*s' is not a valid branch name", Str8Expand(neu));
    if (Repo_ReadBranch(r, neu, &tmp) && !force && !Str8Match(old, neu)) OS_DieF("a branch named '%.*s' already exists", Str8Expand(neu));
    Repo_DeleteRef(r, Str8Cat2(arena, Str8Lit("refs/heads/"), old));
    Repo_WriteBranch(r, neu, id);
    if (!h.detached && Str8Match(h.branch, old)) Repo_SetHeadBranch(r, neu);
    return 0;
}

/* ------------------------------------------------------------------ */
/* tag (lightweight) */

i32 Cmd_Tag(Arena *arena, String8 *args, u32 count) {
    b32 del = b_false, force = b_false, list = b_false;
    String8 *pos = PushArrayNoZero(arena, String8, count + 1);
    u32 npos = 0;
    for (u32 i = 0; i < count; i++) {
        String8 a = args[i];
        if (Arg_Is(a, "-d") || Arg_Is(a, "--delete")) del = b_true;
        else if (Arg_Is(a, "-f") || Arg_Is(a, "--force")) force = b_true;
        else if (Arg_Is(a, "-l") || Arg_Is(a, "--list")) list = b_true;
        else if (Arg_Is(a, "-a") || Arg_Is(a, "-m") || Arg_Is(a, "-s")) OS_Die(Str8Lit("annotated tags are not supported yet; use a lightweight tag"));
        else if (a.size && a.str[0] == '-') OS_DieF("unknown option '%.*s'", Str8Expand(a));
        else pos[npos++] = a;
    }
    Repo *r = Repo_Open(arena);
    if (!npos || list) {
        String8List tags = Repo_Refs(arena, r, Str8Lit("tags"));
        for (String8Node *n = tags.first; n; n = n->next) {
            if (npos && !Glob_Match(pos[0], n->string, b_false)) continue;
            OS_PrintF("%.*s\n", Str8Expand(n->string));
        }
        return 0;
    }
    if (del) {
        i32 rc = 0;
        for (u32 i = 0; i < npos; i++) {
            String8 ref = Str8Cat2(arena, Str8Lit("refs/tags/"), pos[i]);
            Hash id;
            if (!Repo_ReadRef(r, ref, &id)) { OS_ErrorF("tag '%.*s' not found.", Str8Expand(pos[i])); rc = 1; continue; }
            Repo_DeleteRef(r, ref);
            OS_PrintF("Deleted tag '%.*s' (was %.*s)\n", Str8Expand(pos[i]), Str8Expand(Hash_Short(arena, id)));
        }
        return rc;
    }
    if (!Repo_ValidRefName(pos[0])) OS_DieF("'%.*s' is not a valid tag name.", Str8Expand(pos[0]));
    String8 ref = Str8Cat2(arena, Str8Lit("refs/tags/"), pos[0]);
    Hash id;
    if (Repo_ReadRef(r, ref, &id) && !force) OS_DieF("tag '%.*s' already exists", Str8Expand(pos[0]));
    Repo_WriteRef(r, ref, Repo_Resolve(r, npos > 1 ? pos[1] : Str8Lit("HEAD")));
    return 0;
}

/* ------------------------------------------------------------------ */
/* merge: fast-forward, or a three-way merge at file level */

i32 Cmd_Merge(Arena *arena, String8 *args, u32 count) {
    b32 ff_only = b_false, no_ff = b_false;
    String8 msg = {0}, other = {0};
    for (u32 i = 0; i < count; i++) {
        String8 a = args[i];
        if (Arg_Is(a, "--ff-only")) ff_only = b_true;
        else if (Arg_Is(a, "--no-ff")) no_ff = b_true;
        else if (Arg_Is(a, "--ff") || Arg_Is(a, "--no-edit") || Arg_Is(a, "--edit")) {}
        else if (Arg_Is(a, "-m") && i + 1 < count) msg = args[++i];
        else if (a.size && a.str[0] == '-') OS_DieF("unknown option '%.*s'", Str8Expand(a));
        else other = a;
    }
    if (!other.size) OS_Die(Str8Lit("No remote for the current branch."));
    Repo *r = Repo_OpenWork(arena);
    Head h = Repo_Head(r);
    Hash theirs = Repo_Resolve(r, other);
    if (!h.has_commit) OS_Die(Str8Lit("merging into an unborn branch is not supported"));
    if (Repo_IsAncestor(r, theirs, h.commit)) { OS_PrintF("Already up to date.\n"); return 0; }

    ScanOpts so = { .untracked = b_true };
    WorkState ws = Repo_State(r, so);
    Changes staged = Changes_Compute(arena, ws.head, ws.index, b_false, 0);
    if (staged.count) {
        OS_ErrorF("Your local changes to the following files would be overwritten by merge:");
        for (u64 i = 0; i < staged.count; i++) OS_EPrintF("\t%.*s\n", Str8Expand(Path_Show(arena, r, Change_Path(&staged.v[i]))));
        OS_EPrintF("Please commit your changes or stash them before you merge.\nAborting\n");
        return 2;
    }
    FileList tf = Repo_CommitFiles(r, theirs);
    Out o = Out_Make(arena, r);
    if (Repo_IsAncestor(r, h.commit, theirs) && !no_ff) {
        OutF(&o, "Updating %.*s..%.*s\nFast-forward\n", Str8Expand(Hash_Short(arena, h.commit)), Str8Expand(Hash_Short(arena, theirs)));
        if (!Worktree_MoveTo(r, &ws, tf, b_false, Move_Merge)) return 2;
        if (h.detached) Repo_SetHeadDetached(r, theirs); else Repo_WriteBranch(r, h.branch, theirs);
        DiffOpts opts = { .stat = b_true };
        Diff_Render(&o, r, Changes_Compute(arena, ws.head, tf, b_true, 0), &opts);
        Out_Flush(&o);
        return 0;
    }
    if (ff_only) OS_Die(Str8Lit("Not possible to fast-forward, aborting."));

    Hash base_id;
    FileList base = {0};
    if (Repo_MergeBase(r, h.commit, theirs, &base_id)) base = Repo_CommitFiles(r, base_id);
    u64 n;
    String8 *paths = FileList_UnionPaths(arena, base, ws.head, tf, &n);
    FileList merged = {0};
    merged.v = PushArrayNoZero(arena, FileRef, n + 1);
    String8List conflicts = {0};
    for (u64 k = 0; k < n; k++) {
        FileRef *b = FileList_Find(base, paths[k]), *ours = FileList_Find(ws.head, paths[k]), *th = FileList_Find(tf, paths[k]);
        FileRef *pick;
        if (File_SameOpt(ours, th))     pick = ours;
        else if (File_SameOpt(b, ours)) pick = th;
        else if (File_SameOpt(b, th))   pick = ours;
        else {
            char const *kind = (!ours || !th) ? "modify/delete" : (!b ? "add/add" : "content");
            Str8ListPushF(arena, &conflicts, "CONFLICT (%s): Merge conflict in %.*s", kind, Str8Expand(paths[k]));
            continue;
        }
        if (pick) merged.v[merged.count++] = *pick;
    }
    if (conflicts.node_count) {
        for (String8Node *nd = conflicts.first; nd; nd = nd->next) OS_PrintF("%.*s\n", Str8Expand(nd->string));
        OS_Die(Str8Lit("these files changed on both sides; gyt can't merge file contents yet, so nothing was changed.\n"
                       "Make the same change on one side (or pick a side with 'gyt checkout <branch> -- <file>'), commit, and merge again."));
    }
    if (!Worktree_MoveTo(r, &ws, merged, b_false, Move_Merge)) return 2;
    Hash parents[2] = { h.commit, theirs };
    Commit c = {0};
    c.tree         = Repo_BuildTree(r, r->index);
    c.parents      = parents;
    c.parent_count = 2;
    c.author       = Config_Ident(arena, r, b_false);
    c.committer    = Config_Ident(arena, r, b_true);
    c.message      = msg.size ? Message_Clean(arena, msg, b_false)
                              : Str8F(arena, "Merge %s '%.*s'\n", Repo_ReadBranch(r, other, &base_id) ? "branch" : "commit", Str8Expand(other));
    Hash id = Store_Put(r, Obj_Commit, Commit_Encode(arena, &c));
    if (h.detached) Repo_SetHeadDetached(r, id); else Repo_WriteBranch(r, h.branch, id);
    OutF(&o, "Merge made by the 'gyt' strategy.\n");
    DiffOpts opts = { .stat = b_true };
    Diff_Render(&o, r, Changes_Compute(arena, ws.head, merged, b_true, 0), &opts);
    Out_Flush(&o);
    return 0;
}
