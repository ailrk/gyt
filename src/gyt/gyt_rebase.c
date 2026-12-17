#include "gyt.h"

/*
 * rebase: replay the current branch's commits on another base, like git's.
 *
 *   gyt rebase [-i] [--autosquash] [--onto <newbase>] <upstream> [<branch>]
 *   gyt rebase --continue | --skip | --abort | --edit-todo
 *
 * The commits are those in <upstream>..HEAD, oldest first, merge commits
 * left out (as git does). They become a todo list of commands, run with
 * HEAD detached at the new base:
 *
 *   pick <commit>     apply it: the three-way tree merge (base = its parent,
 *                     ours = HEAD, theirs = it), committed with its author
 *                     and message; dropped if that changes nothing (already
 *                     upstream)
 *   reword <commit>   the same, then edit the message
 *   edit <commit>     the same, then stop (amend; rebase --continue)
 *   squash <commit>   meld it into the commit before; a run of squashes and
 *                     fixups opens the editor once, on all their messages
 *   fixup <commit>    the same, keeping the earlier commit's message
 *   drop <commit>     leave it out
 *   exec <command>    run a shell command; stop if it fails
 *   break             stop here
 *
 * Without -i every commit is a pick; with -i the list goes to the sequence
 * editor first (--autosquash puts "fixup! x"/"squash! x" commits after x).
 * A conflict stops like a merge does: fix, `gyt add`, `--continue` commits
 * what is staged as the stopped command would have. At the end the branch is
 * moved to the result and checked out again.
 *
 * State lives in .gyt/rebase-merge: head-name, onto, orig-head, upstream
 * (for messages), todo (commands left, "<cmd> <arg>" with full ids), done
 * (commands done), stopped ("<cmd> <id>": a conflict to finish), edit (an
 * `edit` stop), squash-msgs (the messages of a squash run in progress) and
 * interactive.
 */

internal String8 rb_dir(Arena *arena, Repo *r) { return Str8PathJoin(arena, r->dir, Str8Lit("rebase-merge")); }
internal String8 rb_file(Arena *arena, Repo *r, char const *name) { return Str8PathJoin(arena, rb_dir(arena, r), Str8C(name)); }
internal b32 rb_active(Arena *arena, Repo *r) { return OS_StatPath(rb_file(arena, r, "head-name")).kind == OS_Kind_File; }
internal b32 rb_has(Arena *arena, Repo *r, char const *name) { return OS_StatPath(rb_file(arena, r, name)).kind == OS_Kind_File; }

internal void rb_write(Arena *arena, Repo *r, char const *name, String8 text) {
    if (!OS_FileWriteAtomic(rb_file(arena, r, name), text, 0644)) OS_DieF("cannot write .gyt/rebase-merge/%s", name);
}
internal String8 rb_read(Arena *arena, Repo *r, char const *name) { return Str8Trim(OS_FileRead(arena, rb_file(arena, r, name))); }
internal void rb_drop(Arena *arena, Repo *r, char const *name) { OS_FileDelete(rb_file(arena, r, name)); }

internal Hash rb_hash(Arena *arena, Repo *r, char const *name) {
    Hash h = {0};
    if (!HashFromHex(rb_read(arena, r, name), &h)) OS_DieF("corrupt .gyt/rebase-merge/%s", name);
    return h;
}

internal void rb_clear(Arena *arena, Repo *r) {
    char const *files[] = { "head-name", "onto", "orig-head", "upstream", "todo", "done", "stopped", "edit", "squash-msgs",
                            "interactive", "git-rebase-todo", "message" };
    for (u32 i = 0; i < ArrayCount(files); i++) rb_drop(arena, r, files[i]);
    OS_RmDir(rb_dir(arena, r));
}

/* ------------------------------------------------------------------ */
/* the todo list */

typedef enum { Todo_None, Todo_Pick, Todo_Reword, Todo_Edit, Todo_Squash, Todo_Fixup, Todo_Drop, Todo_Exec, Todo_Break } TodoCmd;
typedef struct { TodoCmd cmd; Hash id; String8 arg; } TodoItem;   /* arg: exec's command */
typedef struct { TodoItem *v; u64 count; } TodoList;

internal char const *todo_names[] = { "", "pick", "reword", "edit", "squash", "fixup", "drop", "exec", "break" };
internal char const  todo_short[] = { 0, 'p', 'r', 'e', 's', 'f', 'd', 'x', 'b' };

internal TodoCmd todo_cmd(String8 w) {
    for (u32 k = 1; k < ArrayCount(todo_names); k++) {
        if (Str8Match(w, Str8C(todo_names[k])) || (w.size == 1 && w.str[0] == todo_short[k])) return (TodoCmd)k;
    }
    return Todo_None;
}

internal b32 takes_commit(TodoCmd c) { return c != Todo_Exec && c != Todo_Break && c != Todo_None; }
internal b32 is_meld(TodoCmd c) { return c == Todo_Squash || c == Todo_Fixup; }

internal void todo_push(Arena *arena, TodoList *l, u64 *cap, TodoItem it) {
    if (l->count == *cap) {
        u64 nc = *cap ? *cap * 2 : 64;
        TodoItem *nv = PushArrayNoZero(arena, TodoItem, nc);
        if (l->count) MemCopy(nv, l->v, sizeof(TodoItem) * l->count);
        l->v = nv; *cap = nc;
    }
    l->v[l->count++] = it;
}

/* the internal file: "<cmd> <full id>" or "exec <command>" or "break" */
internal TodoList todo_load(Arena *arena, Repo *r, char const *name) {
    TodoList l = {0};
    u64 cap = 0;
    String8 text = OS_FileRead(arena, rb_file(arena, r, name));
    while (text.size) {
        String8 line = Str8Trim(Str8Eat(&text, '\n'));
        if (!line.size) continue;
        TodoItem it = {0};
        it.cmd = todo_cmd(Str8Eat(&line, ' '));
        if (takes_commit(it.cmd) && !HashFromHex(Str8Eat(&line, ' '), &it.id)) OS_DieF("corrupt .gyt/rebase-merge/%s", name);
        if (it.cmd == Todo_Exec) it.arg = line;
        if (it.cmd != Todo_None) todo_push(arena, &l, &cap, it);
    }
    return l;
}

internal String8 todo_render_internal(Arena *arena, TodoItem *v, u64 n) {
    String8List out = {0};
    for (u64 i = 0; i < n; i++) {
        TodoItem *it = &v[i];
        if (takes_commit(it->cmd)) Str8ListPushF(arena, &out, "%s %.*s\n", todo_names[it->cmd], Str8Expand(HashToHex(arena, it->id)));
        else if (it->cmd == Todo_Exec) Str8ListPushF(arena, &out, "exec %.*s\n", Str8Expand(it->arg));
        else Str8ListPush(arena, &out, Str8Lit("break\n"));
    }
    return Str8ListJoin(arena, &out, Str8Lit(""));
}

internal void todo_save(Arena *arena, Repo *r, char const *name, TodoItem *v, u64 n) { rb_write(arena, r, name, todo_render_internal(arena, v, n)); }

internal void done_append(Arena *arena, Repo *r, TodoItem *it) {
    String8 line = todo_render_internal(arena, it, 1);
    OS_FileAppend(rb_file(arena, r, "done"), line);
}

/* what the user edits: short ids and subjects, and the help */
internal String8 todo_render_user(Arena *arena, Repo *r, TodoList *l, String8 range, b32 with_help) {
    String8List out = {0};
    for (u64 i = 0; i < l->count; i++) {
        TodoItem *it = &l->v[i];
        if (takes_commit(it->cmd)) {
            Commit c = Repo_ReadCommit(arena, r, it->id);
            Str8ListPushF(arena, &out, "%s %.*s # %.*s\n", todo_names[it->cmd], Str8Expand(Hash_Short(arena, it->id)), Str8Expand(Message_Subject(c.message)));
        } else if (it->cmd == Todo_Exec) {
            Str8ListPushF(arena, &out, "exec %.*s\n", Str8Expand(it->arg));
        } else {
            Str8ListPush(arena, &out, Str8Lit("break\n"));
        }
    }
    if (with_help) {
        Str8ListPushF(arena, &out, "\n# Rebase %.*s (%llu command%s)\n", Str8Expand(range), (unsigned long long)l->count, l->count == 1 ? "" : "s");
        Str8ListPush(arena, &out, Str8Lit(
            "#\n"
            "# Commands:\n"
            "# p, pick <commit> = use commit\n"
            "# r, reword <commit> = use commit, but edit the commit message\n"
            "# e, edit <commit> = use commit, but stop for amending\n"
            "# s, squash <commit> = use commit, but meld into previous commit\n"
            "# f, fixup <commit> = like \"squash\" but keep only the previous commit's log message\n"
            "# x, exec <command> = run command (the rest of the line) using shell\n"
            "# b, break = stop here (continue rebase later with 'gyt rebase --continue')\n"
            "# d, drop <commit> = remove commit\n"
            "#\n"
            "# These lines can be re-ordered; they are executed from top to bottom.\n"
            "#\n"
            "# If you remove a line here THAT COMMIT WILL BE LOST.\n"
            "#\n"
            "# However, if you remove everything, the rebase will be aborted.\n"));
    }
    return Str8ListJoin(arena, &out, Str8Lit(""));
}

/* the edited list back; on a line it can't use, *err says why (and the list is empty) */
internal TodoList todo_parse_user(Arena *arena, Repo *r, String8 text, b32 first_needs_base, String8 *err) {
    TodoList l = {0};
    u64 cap = 0, lineno = 0;
    b32 have_commit = !first_needs_base;
    while (text.size) {
        String8 raw = Str8Eat(&text, '\n'), line = Str8Trim(raw);
        lineno++;
        if (!line.size || line.str[0] == '#') continue;
        String8 word = Str8Eat(&line, ' ');
        line = Str8Trim(line);
        TodoItem it = {0};
        it.cmd = todo_cmd(word);
        if (it.cmd == Todo_None) { *err = Str8F(arena, "invalid line %llu: %.*s (unknown command '%.*s')", (unsigned long long)lineno, Str8Expand(raw), Str8Expand(word)); return (TodoList){0}; }
        if (takes_commit(it.cmd)) {
            String8 rev = Str8Eat(&line, ' ');
            if (!rev.size || !Repo_TryResolve(r, rev, &it.id) || Store_KindOf(r, it.id) != Obj_Commit) {
                *err = Str8F(arena, "invalid line %llu: %.*s ('%.*s' is not a commit)", (unsigned long long)lineno, Str8Expand(raw), Str8Expand(rev));
                return (TodoList){0};
            }
            if (is_meld(it.cmd) && !have_commit) { *err = Str8F(arena, "cannot '%s' without a previous commit (line %llu)", todo_names[it.cmd], (unsigned long long)lineno); return (TodoList){0}; }
            if (it.cmd != Todo_Drop) have_commit = b_true;
        } else if (it.cmd == Todo_Exec) {
            if (!line.size) { *err = Str8F(arena, "invalid line %llu: exec needs a command", (unsigned long long)lineno); return (TodoList){0}; }
            it.arg = Str8Copy(arena, line);
        }
        todo_push(arena, &l, &cap, it);
    }
    return l;
}

/* --autosquash: "fixup! <subject>" / "squash! <subject>" right after the
 * commit with that subject (or id prefix), as fixup / squash */
internal void autosquash(Arena *arena, Repo *r, TodoList *l) {
    u64 n = l->count;
    String8 *subj = PushArrayNoZero(arena, String8, n + 1);
    for (u64 i = 0; i < n; i++) subj[i] = Message_Subject(Repo_ReadCommit(arena, r, l->v[i].id).message);
    i64 *target = PushArrayNoZero(arena, i64, n + 1);
    for (u64 i = 0; i < n; i++) {
        target[i] = -1;
        String8 s = subj[i];
        TodoCmd as = Todo_None;
        while (Str8HasPrefix(s, Str8Lit("fixup! ")) || Str8HasPrefix(s, Str8Lit("squash! "))) {
            if (as == Todo_None) as = s.str[0] == 'f' ? Todo_Fixup : Todo_Squash;
            s = Str8Skip(s, s.str[0] == 'f' ? 7 : 8);
        }
        if (as == Todo_None) continue;
        for (u64 j = 0; j < i && target[i] < 0; j++) {
            if (target[j] >= 0) continue;
            String8 hex = HashToHex(arena, l->v[j].id);
            if (Str8HasPrefix(subj[j], s) || (s.size >= 4 && Str8HasPrefix(hex, s))) { target[i] = (i64)j; l->v[i].cmd = as; }
        }
    }
    TodoItem *out = PushArrayNoZero(arena, TodoItem, n + 1);
    u64 k = 0;
    for (u64 j = 0; j < n; j++) {
        if (target[j] >= 0) continue;
        out[k++] = l->v[j];
        for (u64 i = j + 1; i < n; i++) if (target[i] == (i64)j) out[k++] = l->v[i];
    }
    l->v = out;
}

/* ------------------------------------------------------------------ */
/* commits */

internal Hash head_commit(Repo *r) { return Repo_Head(r).commit; }

internal Hash put_commit(Arena *arena, Repo *r, Hash parent, b32 has_parent, Ident author, String8 msg, String8 why) {
    Commit c = {0};
    c.tree = Repo_BuildTree(r, r->index);
    c.parents = &parent;
    c.parent_count = has_parent ? 1 : 0;
    c.author = author;
    c.committer = Config_Ident(arena, r, b_true);
    c.message = msg;
    Hash id = Store_Put(r, Obj_Commit, Commit_Encode(arena, &c));
    Repo_SetReflogMsg(r, why);
    Repo_SetHeadDetached(r, id);
    return id;
}

/* the index on HEAD, with this author and message */
internal void commit_on_head(Arena *arena, Repo *r, Ident author, String8 msg, char const *why) {
    put_commit(arena, r, head_commit(r), b_true, author, msg, Str8F(arena, "rebase (%s): %.*s", why, Str8Expand(Message_Subject(msg))));
}

/* replace HEAD by the index with this message (its parent and author stay) */
internal void amend_head(Arena *arena, Repo *r, String8 msg, char const *why) {
    Commit h = Repo_ReadCommit(arena, r, head_commit(r));
    put_commit(arena, r, h.parent_count ? h.parents[0] : (Hash){0}, h.parent_count > 0, h.author,
               msg.size ? msg : h.message, Str8F(arena, "rebase (%s): %.*s", why, Str8Expand(Message_Subject(msg.size ? msg : h.message))));
}

internal b32 index_matches_head(Arena *arena, Repo *r) {
    Index_Load(r);
    FileList hf = Repo_CommitFiles(r, head_commit(r));
    return Changes_Compute(arena, hf, r->index, b_false, 0).count == 0;
}

internal String8 edit_message(Arena *arena, Repo *r, String8 msg) {
    String8 text = Str8F(arena, "%.*s\n# Please enter the commit message for your changes. Lines starting\n"
                                "# with '#' will be ignored, and an empty message aborts the commit.\n", Str8Expand(msg));
    String8 out = Message_Clean(arena, Editor_Edit(arena, r, rb_file(arena, r, "message"), text, b_false), b_true);
    if (!out.size) OS_Die(Str8Lit("Aborting commit due to empty commit message."));
    return out;
}

/* a squash run: the messages so far, each after a line "\x01S" or "\x01F" */
internal void squash_note(Arena *arena, Repo *r, String8 msg, b32 fixup) {
    OS_FileAppend(rb_file(arena, r, "squash-msgs"), Str8F(arena, "\x01%c\n%.*s", fixup ? 'F' : 'S', Str8Expand(msg)));
}

/* meld the index into HEAD (squash/fixup) */
internal void meld(Arena *arena, Repo *r, Hash id, b32 fixup) {
    Commit h = Repo_ReadCommit(arena, r, head_commit(r)), c = Repo_ReadCommit(arena, r, id);
    if (!rb_has(arena, r, "squash-msgs")) squash_note(arena, r, h.message, b_false);   /* the run starts with HEAD's own */
    squash_note(arena, r, c.message, fixup);
    amend_head(arena, r, h.message, fixup ? "fixup" : "squash");
}

/* the end of a squash run: if anything was a squash, edit all the messages */
internal void squash_finish(Arena *arena, Repo *r) {
    if (!rb_has(arena, r, "squash-msgs")) return;
    String8 text = OS_FileRead(arena, rb_file(arena, r, "squash-msgs"));
    rb_drop(arena, r, "squash-msgs");
    String8List msgs = {0};
    u64 n = 0, nsquash = 0;
    b32 *fix = PushArrayNoZero(arena, b32, text.size + 1);
    for (String8 rest = text; rest.size;) {
        if (rest.str[0] != 1 || rest.size < 3) break;
        b32 f = rest.str[1] == 'F';
        rest = Str8Skip(rest, 3);
        usize next = Str8FindByte(rest, 1);
        String8 m = next == STR8_NOT_FOUND ? rest : Str8Prefix(rest, next);
        rest = Str8Skip(rest, m.size);
        Str8ListPush(arena, &msgs, m);
        fix[n] = f;
        nsquash += n > 0 && !f;
        n++;
    }
    if (!nsquash) return;                                   /* only fixups: the first message stands */
    String8List t = {0};
    Str8ListPushF(arena, &t, "# This is a combination of %llu commits.\n", (unsigned long long)n);
    u64 k = 0;
    static char const *ord[] = { "1st", "2nd", "3rd" };
    for (String8Node *nd = msgs.first; nd; nd = nd->next, k++) {
        if (fix[k]) {
            Str8ListPushF(arena, &t, "# The commit message #%llu will be skipped:\n\n", (unsigned long long)(k + 1));
            for (String8 rest = nd->string; rest.size;) Str8ListPushF(arena, &t, "# %.*s\n", Str8Expand(Str8Eat(&rest, '\n')));
            Str8ListPush(arena, &t, Str8Lit("\n"));
            continue;
        }
        if (k < 3) Str8ListPushF(arena, &t, "# This is the %s commit message:\n\n%.*s\n", k == 0 ? ord[0] : ord[k], Str8Expand(nd->string));
        else Str8ListPushF(arena, &t, "# This is the commit message #%llu:\n\n%.*s\n", (unsigned long long)(k + 1), Str8Expand(nd->string));
    }
    String8 out = Message_Clean(arena, Editor_Edit(arena, r, rb_file(arena, r, "message"), Str8ListJoin(arena, &t, Str8Lit("")), b_false), b_true);
    if (!out.size) OS_Die(Str8Lit("Aborting commit due to empty commit message."));
    amend_head(arena, r, out, "squash");
}

/* ------------------------------------------------------------------ */
/* running the list */

typedef enum { Step_Done, Step_Stop } StepResult;

/* apply commit id onto HEAD in the index and tree; false if it stopped on conflicts */
internal b32 apply(Arena *arena, Repo *r, TodoItem *it, b32 quiet) {
    Commit c = Repo_ReadCommit(arena, r, it->id);
    FileList base = c.parent_count ? Repo_CommitFiles(r, c.parents[0]) : (FileList){0};
    FileList theirs = Repo_FlattenTree(r, c.tree);
    ScanOpts so = { .untracked = b_true };
    WorkState ws = Repo_State(r, so);
    String8 label = Str8F(arena, "%.*s (%.*s)", Str8Expand(Hash_Short(arena, it->id)), Str8Expand(Message_Subject(c.message)));
    MergeLabels lb = Merge_Labels(arena, r, Str8Lit("HEAD"), c.parent_count ? Hash_Short(arena, c.parents[0]) : Str8Lit("empty tree"), label);
    TreeMerge tm = Merge_Trees(arena, r, base, b_true, ws.head, theirs, &lb);
    if (!Merge_ApplyToWorktree(arena, r, &ws, &tm)) OS_Die(Str8Lit("rebase: local changes are in the way"));
    for (String8Node *nd = tm.report.first; nd; nd = nd->next) if (!quiet || Str8HasPrefix(nd->string, Str8Lit("CONFLICT"))) OS_PrintF("%.*s\n", Str8Expand(nd->string));
    if (!tm.nconf) return b_true;
    rb_write(arena, r, "stopped", Str8F(arena, "%s %.*s\n", todo_names[it->cmd], Str8Expand(HashToHex(arena, it->id))));
    OS_EPrintF("error: could not apply %.*s... %.*s\n", Str8Expand(Hash_Short(arena, it->id)), Str8Expand(Message_Subject(c.message)));
    OS_EPrintF("hint: Resolve all conflicts manually, mark them as resolved with\n"
               "hint: \"gyt add/rm <conflicted_files>\", then run \"gyt rebase --continue\".\n"
               "hint: You can instead skip this commit: run \"gyt rebase --skip\".\n"
               "hint: To abort and get back to the state before \"gyt rebase\", run \"gyt rebase --abort\".\n");
    return b_false;
}

/* what a command does once its commit is applied (also after a conflict) */
internal StepResult finish_command(Arena *arena, Repo *r, TodoCmd cmd, Hash id) {
    Commit c = Repo_ReadCommit(arena, r, id);
    if (index_matches_head(arena, r)) return Step_Done;       /* nothing left to apply (already upstream): dropped, as git does */
    if (is_meld(cmd)) { meld(arena, r, id, cmd == Todo_Fixup); return Step_Done; }
    String8 msg = cmd == Todo_Reword ? edit_message(arena, r, c.message) : c.message;
    commit_on_head(arena, r, c.author, msg, todo_names[cmd]);
    if (cmd == Todo_Edit) {
        rb_write(arena, r, "edit", Str8F(arena, "%.*s\n", Str8Expand(HashToHex(arena, head_commit(r)))));
        OS_EPrintF("Stopped at %.*s...  %.*s\nYou can amend the commit now, with\n\n  gyt commit --amend\n\n"
                   "Once you are satisfied with your changes, run\n\n  gyt rebase --continue\n",
                   Str8Expand(Hash_Short(arena, head_commit(r))), Str8Expand(Message_Subject(msg)));
        return Step_Stop;
    }
    return Step_Done;
}

internal i32 finish(Arena *arena, Repo *r, b32 quiet) {
    squash_finish(arena, r);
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

internal i32 run(Arena *arena, Repo *r, b32 quiet);

/* The steps run as a sync batch (one flush at the end, not 8-10 per step).
 * It starts only here, once the state files (where the rebase started, the
 * todo list) and anything finished before have been flushed the normal way,
 * so a crash during the steps can't take away what --abort needs. */
internal i32 run_steps(Arena *arena, Repo *r, b32 quiet) {
    Repo_SyncBatchBegin(r);                       /* (main ends it) */
    return run(arena, r, quiet);
}

internal i32 run(Arena *arena, Repo *r, b32 quiet) {
    for (;;) {
        TodoList todo = todo_load(arena, r, "todo");
        /* a squash run ends when the next command isn't a squash or fixup */
        if (!todo.count || !is_meld(todo.v[0].cmd)) squash_finish(arena, r);
        if (!todo.count) return finish(arena, r, quiet);
        TodoItem it = todo.v[0];
        todo_save(arena, r, "todo", todo.v + 1, todo.count - 1);   /* done with it, whatever happens */
        done_append(arena, r, &it);
        switch (it.cmd) {
            case Todo_Drop: break;
            case Todo_Break:
                OS_EPrintF("Stopped at %.*s\n", Str8Expand(Hash_Short(arena, head_commit(r))));
                return 0;
            case Todo_Exec: {
                OS_EPrintF("Executing: %.*s\n", Str8Expand(it.arg));
                String8 argv[3] = { Str8Lit("/bin/sh"), Str8Lit("-c"), it.arg };
                Index_Save(r);                    /* the command may run gyt: hand it the index, */
                Index_Unlock(r);
                i64 pid = OS_SpawnWithStdio(argv, 3, OS_STDIN, OS_STDOUT);
                i32 code = pid ? OS_ChildWait(pid) : 127;
                Index_Reread(r);                  /* and read back whatever it did to it and to the refs */
                Repo_ForgetRefs(r);
                if (code) {
                    OS_EPrintF("warning: execution failed: %.*s\nYou can fix the problem, and then run\n\n  gyt rebase --continue\n\n", Str8Expand(it.arg));
                    return 1;
                }
                break;
            }
            default:
                if (!apply(arena, r, &it, quiet)) return 1;
                if (finish_command(arena, r, it.cmd, it.id) == Step_Stop) return 0;
        }
    }
}

/* ------------------------------------------------------------------ */
/* status */

b32 Rebase_Status(Arena *arena, Repo *r, String8 *branch, String8 *onto, b32 *stopped) {
    if (!rb_active(arena, r)) return b_false;
    String8 hn = rb_read(arena, r, "head-name");
    *branch = Str8HasPrefix(hn, Str8Lit("refs/heads/")) ? Str8Skip(hn, 11) : hn;
    *onto = Str8Prefix(rb_read(arena, r, "onto"), 7);
    *stopped = rb_has(arena, r, "stopped");
    return b_true;
}

b32 Rebase_Editing(Arena *arena, Repo *r) { return rb_active(arena, r) && rb_has(arena, r, "edit"); }

u64 Rebase_Remaining(Arena *arena, Repo *r) { return rb_active(arena, r) ? todo_load(arena, r, "todo").count : 0; }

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

internal b32 unstaged_changes(Arena *arena, Repo *r) {
    ScanOpts so = { .untracked = b_false };
    WorkState ws = Repo_State(r, so);
    return Changes_Compute(arena, ws.index, FileList_Tracked(arena, ws.work), b_false, 0).count > 0;
}

/* back to HEAD, dropping a stopped command's half-applied changes */
internal void reset_to_head(Arena *arena, Repo *r) {
    ScanOpts so = { .untracked = b_true };
    WorkState ws = Repo_State(r, so);
    MergeState ms = Merge_Load(arena, r);
    for (u64 i = 0; i < ms.count; i++) if (!ms.v[i].ours) Worktree_Remove(r, ms.v[i].path);   /* their side left untracked */
    if (!Worktree_MoveTo(r, &ws, ws.head, b_true, Move_Checkout)) OS_Die(Str8Lit("could not reset"));
    Merge_Clear(r);
}

i32 Cmd_Rebase(Arena *arena, String8 *args, u32 count) {
    b32 cont = b_false, skip = b_false, abort = b_false, quiet = b_false, interactive = b_false, autosq = b_false, edit_todo = b_false;
    String8 onto_arg = {0};
    String8 pos[2] = {0};
    u32 npos = 0;
    for (u32 i = 0; i < count; i++) {
        String8 a = args[i];
        if (Arg_Is(a, "--continue")) cont = b_true;
        else if (Arg_Is(a, "--skip")) skip = b_true;
        else if (Arg_Is(a, "--abort")) abort = b_true;
        else if (Arg_Is(a, "--edit-todo")) edit_todo = b_true;
        else if (Arg_Is(a, "-q") || Arg_Is(a, "--quiet")) quiet = b_true;
        else if (Arg_Is(a, "--onto") && i + 1 < count) onto_arg = args[++i];
        else if (Str8HasPrefix(a, Str8Lit("--onto="))) onto_arg = Str8Skip(a, 7);
        else if (Arg_Is(a, "-i") || Arg_Is(a, "--interactive")) interactive = b_true;
        else if (Arg_Is(a, "--autosquash")) autosq = b_true;
        else if (Arg_Is(a, "--no-autosquash")) autosq = b_false;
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
        for (u64 i = 0; i < ms.count; i++) if (!ms.v[i].ours) Worktree_Remove(r, ms.v[i].path);
        if (!Worktree_MoveTo(r, &ws, Repo_CommitFiles(r, orig), b_true, Move_Checkout)) OS_Die(Str8Lit("could not reset"));
        Merge_Clear(r);
        Repo_SetReflogMsg(r, Str8F(arena, "rebase (abort): returning to %.*s", Str8Expand(head_name)));
        if (Str8HasPrefix(head_name, Str8Lit("refs/heads/"))) Repo_SetHeadBranch(r, Str8Skip(head_name, 11));
        else Repo_SetHeadDetached(r, orig);
        rb_clear(arena, r);
        return 0;
    }
    if (edit_todo) {
        if (!active) OS_Die(Str8Lit("No rebase in progress?"));
        TodoList todo = todo_load(arena, r, "todo");
        String8 text = Editor_Edit(arena, r, rb_file(arena, r, "git-rebase-todo"),
                                   todo_render_user(arena, r, &todo, Str8Lit("(remaining)"), b_true), b_true);
        String8 err = {0};
        TodoList edited = todo_parse_user(arena, r, text, b_false, &err);
        if (err.size) OS_DieF("%.*s\nthe todo list is unchanged; run 'gyt rebase --edit-todo' again", Str8Expand(err));
        todo_save(arena, r, "todo", edited.v, edited.count);
        return 0;
    }
    if (skip) {
        if (!active) OS_Die(Str8Lit("No rebase in progress?"));
        reset_to_head(arena, r);
        rb_drop(arena, r, "stopped");
        rb_drop(arena, r, "edit");
        return run_steps(arena, r, quiet);
    }
    if (cont) {
        if (!active) OS_Die(Str8Lit("No rebase in progress?"));
        MergeState ms = Merge_Load(arena, r);
        if (ms.count) {
            OS_ErrorF("you must edit all merge conflicts and then mark them as resolved using gyt add");
            for (u64 i = 0; i < ms.count; i++) OS_EPrintF("\t%.*s\n", Str8Expand(Path_Show(arena, r, ms.v[i].path)));
            return 1;
        }
        if (unstaged_changes(arena, r)) {
            OS_ErrorF("cannot continue: You have unstaged changes.");
            OS_Die(Str8Lit("Stage them with 'gyt add' (or discard them), then run 'gyt rebase --continue'."));
        }
        String8 stopped = rb_read(arena, r, "stopped");
        if (stopped.size) {                     /* a conflict, resolved: finish what that command was doing */
            TodoCmd cmd = todo_cmd(Str8Eat(&stopped, ' '));
            Hash sid;
            if (!HashFromHex(Str8Trim(stopped), &sid)) OS_Die(Str8Lit("corrupt .gyt/rebase-merge/stopped"));
            rb_drop(arena, r, "stopped");
            Merge_Clear(r);
            if (finish_command(arena, r, cmd, sid) == Step_Stop) return 0;
        } else if (rb_has(arena, r, "edit")) {  /* an edit stop: what's staged goes into the commit */
            rb_drop(arena, r, "edit");
            if (!index_matches_head(arena, r)) amend_head(arena, r, Str8(0, 0), "edit");
        }
        Merge_Clear(r);
        return run_steps(arena, r, quiet);
    }

    if (active) OS_Die(Str8Lit("It seems that there is already a rebase-merge directory, and you are in the middle\n"
                               "of another rebase. Use \"gyt rebase (--continue | --skip | --abort | --edit-todo)\"."));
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
    if (!interactive && has_mb && HashMatch(mb, onto) && HashMatch(onto, upstream) && !onto_arg.size) {
        if (!quiet) OS_PrintF("Current branch %.*s is up to date.\n", Str8Expand(h.detached ? Str8Lit("HEAD") : h.branch));
        return 0;
    }
    u64 n = 0;
    Hash *ids = commits_to_pick(arena, r, upstream, h.commit, &n);
    TodoList todo = { PushArrayNoZero(arena, TodoItem, n + 1), 0 };
    for (u64 i = 0; i < n; i++) todo.v[todo.count++] = (TodoItem){ Todo_Pick, ids[i], {0} };

    OS_MkDir(rb_dir(arena, r));
    rb_write(arena, r, "head-name", Str8F(arena, "%.*s\n", Str8Expand(head_name)));
    rb_write(arena, r, "onto", Str8F(arena, "%.*s\n", Str8Expand(HashToHex(arena, onto))));
    rb_write(arena, r, "orig-head", Str8F(arena, "%.*s\n", Str8Expand(HashToHex(arena, h.commit))));
    rb_write(arena, r, "upstream", Str8F(arena, "%.*s\n", Str8Expand(pos[0])));
    if (interactive) {
        if (autosq) autosquash(arena, r, &todo);
        rb_write(arena, r, "interactive", Str8Lit(""));
        String8 range = Str8F(arena, "%.*s..%.*s onto %.*s", Str8Expand(Hash_Short(arena, upstream)), Str8Expand(Hash_Short(arena, h.commit)),
                              Str8Expand(Hash_Short(arena, onto)));
        String8 text = Editor_Edit(arena, r, rb_file(arena, r, "git-rebase-todo"), todo_render_user(arena, r, &todo, range, b_true), b_true);
        String8 err = {0};
        TodoList edited = todo_parse_user(arena, r, text, b_true, &err);
        if (err.size) { rb_clear(arena, r); OS_ErrorF("%.*s", Str8Expand(err)); OS_EPrintF("nothing was changed\n"); return 1; }   /* nothing has run yet */
        if (!edited.count) { rb_clear(arena, r); OS_ErrorF("nothing to do"); return 1; }
        todo = edited;
    }
    todo_save(arena, r, "todo", todo.v, todo.count);

    /* start: HEAD detached at the new base */
    if (!Worktree_MoveToCommit(r, onto, b_false, Move_Checkout, 0)) { rb_clear(arena, r); return 1; }
    Repo_SetReflogMsg(r, Str8F(arena, "rebase (start): checkout %.*s", Str8Expand(onto_arg.size ? onto_arg : pos[0])));
    Repo_SetHeadDetached(r, onto);
    return run_steps(arena, r, quiet);
}
