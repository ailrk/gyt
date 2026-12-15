#include "gyt.h"

#include <stdlib.h>  /* qsort */

/*
 * The commands that change the index, working tree and HEAD, with git's
 * behaviour and messages: status, add, rm, mv, commit, restore, reset,
 * checkout, switch, branch, tag, merge.
 *
 * Two engines do the work:
 *   move_tree      HEAD -> another tree, git's two-way rule (checkout,
 *                  switch, reset --hard, merge)
 *   restore_paths  copy paths from the index or a tree into the index and/or
 *                  the working tree (restore, checkout -- paths, reset paths)
 */

internal String8 show(Arena *arena, Repo *r, String8 path) {
    return Path_Quote(arena, Repo_ShowPath(arena, r, path));
}

/* tracked files of a scan, as their own list (for index vs working tree) */
internal FileList tracked_only(Arena *arena, FileList work) {
    FileList l = {0};
    l.v = PushArrayNoZero(arena, FileRef, work.count + 1);
    for (u64 i = 0; i < work.count; i++) if (work.v[i].tracked) l.v[l.count++] = work.v[i];
    return l;
}

internal b32 same_opt(FileRef *a, FileRef *b) {
    if (!a || !b) return a == b;
    return File_Same(a, b);
}

/* fail like git if a pathspec matched nothing */
internal void require_used(Pathspec *ps, b32 fatal) {
    for (u32 i = 0; i < ps->count; i++) {
        if (ps->used[i]) continue;
        if (fatal) OS_DieF("pathspec '%.*s' did not match any files", Str8Expand(ps->orig[i]));
        OS_ErrorF("pathspec '%.*s' did not match any file(s) known to gyt", Str8Expand(ps->orig[i]));
        OS_Exit(1);
    }
}

internal b32 is_opt(String8 a, char const *s) { return Str8Match(a, Str8C(s)); }

/* ------------------------------------------------------------------ */
/* status */

typedef struct {
    Changes  staged, unstaged;
    String8 *untracked;      /* display paths (collapsed dirs end in '/') */
    u64      untracked_count;
} Status;

internal Status status_compute(Arena *arena, WorkState *ws, Pathspec *ps, b32 all_untracked) {
    Status st = {0};
    st.staged   = Changes_Compute(arena, ws->head, ws->index, b_true, ps);
    st.unstaged = Changes_Compute(arena, ws->index, tracked_only(arena, ws->work), b_false, ps);
    st.untracked = PushArrayNoZero(arena, String8, ws->work.count + 1);
    for (u64 i = 0; i < ws->work.count; i++) {
        FileRef *f = &ws->work.v[i];
        if (f->tracked || f->ignored) continue;
        String8 shown = f->path;
        if (!all_untracked) {
            /* the topmost directory with nothing tracked in it stands for its files */
            for (usize k = 0; k < f->path.size; k++) {
                if (f->path.str[k] != '/') continue;
                String8 dir = Str8Prefix(f->path, k + 1);
                if (!FileList_HasPrefix(ws->index, dir)) { shown = dir; break; }
            }
        }
        if (st.untracked_count && Str8Match(st.untracked[st.untracked_count - 1], shown)) continue;
        st.untracked[st.untracked_count++] = shown;
    }
    return st;
}

internal char const *staged_label(ChKind k) {
    switch (k) {
        case Ch_Add: return "new file:   ";
        case Ch_Del: return "deleted:    ";
        case Ch_Ren: return "renamed:    ";
        default:     return "modified:   ";
    }
}

internal String8 untracked_show(Arena *arena, Repo *r, String8 p) {
    b32 dir = p.size && p.str[p.size - 1] == '/';
    String8 s = show(arena, r, dir ? Str8Chop(p, 1) : p);
    return dir ? Str8Cat2(arena, s, Str8Lit("/")) : s;
}

internal void status_long(Out *o, Repo *r, Head h, Status *st, b32 for_commit) {
    Arena *arena = o->arena;
    if (h.detached) OutF(o, "%sHEAD detached at %.*s%s\n", Out_Col(o, C_RED), Str8Expand(Hash_Short(arena, h.commit)), Out_Col(o, C_RESET));
    else OutF(o, "On branch %.*s\n", Str8Expand(h.branch));
    if (!h.has_commit) OutF(o, "\nNo commits yet\n\n");

    if (st->staged.count) {
        OutF(o, "Changes to be committed:\n");
        if (!for_commit) OutF(o, h.has_commit ? "  (use \"gyt restore --staged <file>...\" to unstage)\n"
                                              : "  (use \"gyt rm --cached <file>...\" to unstage)\n");
        for (u64 i = 0; i < st->staged.count; i++) {
            Change *c = &st->staged.v[i];
            String8 p = c->kind == Ch_Ren ? Str8F(arena, "%.*s -> %.*s", Str8Expand(show(arena, r, c->a->path)), Str8Expand(show(arena, r, c->b->path)))
                                          : show(arena, r, Change_Path(c));
            OutF(o, "\t%s%s%.*s%s\n", Out_Col(o, C_GREEN), staged_label(c->kind), Str8Expand(p), Out_Col(o, C_RESET));
        }
        OutF(o, "\n");
    }
    if (st->unstaged.count) {
        b32 dels = b_false;
        for (u64 i = 0; i < st->unstaged.count; i++) dels |= st->unstaged.v[i].kind == Ch_Del;
        OutF(o, "Changes not staged for commit:\n");
        if (!for_commit) {
            OutF(o, dels ? "  (use \"gyt add/rm <file>...\" to update what will be committed)\n"
                         : "  (use \"gyt add <file>...\" to update what will be committed)\n");
            OutF(o, "  (use \"gyt restore <file>...\" to discard changes in working directory)\n");
        }
        for (u64 i = 0; i < st->unstaged.count; i++) {
            Change *c = &st->unstaged.v[i];
            OutF(o, "\t%s%s%.*s%s\n", Out_Col(o, C_RED), c->kind == Ch_Del ? "deleted:    " : "modified:   ",
                 Str8Expand(show(arena, r, Change_Path(c))), Out_Col(o, C_RESET));
        }
        OutF(o, "\n");
    }
    if (st->untracked_count) {
        OutF(o, "Untracked files:\n");
        if (!for_commit) OutF(o, "  (use \"gyt add <file>...\" to include in what will be committed)\n");
        for (u64 i = 0; i < st->untracked_count; i++) {
            OutF(o, "\t%s%.*s%s\n", Out_Col(o, C_RED), Str8Expand(untracked_show(arena, r, st->untracked[i])), Out_Col(o, C_RESET));
        }
        OutF(o, "\n");
    }
    if (st->staged.count) return;
    if (st->unstaged.count) OutF(o, "no changes added to commit (use \"gyt add\" and/or \"gyt commit -a\")\n");
    else if (st->untracked_count) OutF(o, "nothing added to commit but untracked files present (use \"gyt add\" to track)\n");
    else if (!h.has_commit) OutF(o, "nothing to commit (create/copy files and use \"gyt add\" to track)\n");
    else OutF(o, "nothing to commit, working tree clean\n");
}

/* "XY path" lines, sorted by path, untracked last */
internal String8 show_short(Arena *arena, Repo *r, String8 path) {
    return Path_QuoteEx(arena, Repo_ShowPath(arena, r, path), b_true);
}

internal String8 untracked_show_short(Arena *arena, Repo *r, String8 p) {
    b32 dir = p.size && p.str[p.size - 1] == '/';
    String8 shown = Repo_ShowPath(arena, r, dir ? Str8Chop(p, 1) : p);
    return Path_QuoteEx(arena, dir ? Str8Cat2(arena, shown, Str8Lit("/")) : shown, b_true);
}

internal void status_short(Out *o, Repo *r, Head h, Status *st, b32 porcelain, b32 branch) {
    Arena *arena = o->arena;
    if (branch) {
        if (h.detached) OutF(o, "## HEAD (no branch)\n");
        else if (!h.has_commit) OutF(o, "## No commits yet on %.*s\n", Str8Expand(h.branch));
        else OutF(o, "## %s%.*s%s\n", Out_Col(o, C_GREEN), Str8Expand(h.branch), Out_Col(o, C_RESET));
    }
    u64 i = 0, j = 0;
    while (i < st->staged.count || j < st->unstaged.count) {
        Change *a = i < st->staged.count ? &st->staged.v[i] : 0;
        Change *b = j < st->unstaged.count ? &st->unstaged.v[j] : 0;
        i32 c = !a ? 1 : !b ? -1 : Str8Cmp(Change_Path(a), Change_Path(b));
        char x = c <= 0 ? (char)a->kind : ' ', y = c >= 0 ? (char)b->kind : ' ';
        Change *any = c <= 0 ? a : b;
        String8 path = porcelain ? Path_QuoteEx(arena, Change_Path(any), b_true) : show_short(arena, r, Change_Path(any));
        if (c <= 0 && a->kind == Ch_Ren) {
            String8 from = porcelain ? Path_QuoteEx(arena, a->a->path, b_true) : show_short(arena, r, a->a->path);
            path = Str8F(arena, "%.*s -> %.*s", Str8Expand(from), Str8Expand(path));
        }
        OutF(o, "%s%c%s%s%c%s %.*s\n", Out_Col(o, C_GREEN), x, Out_Col(o, C_RESET), Out_Col(o, C_RED), y, Out_Col(o, C_RESET), Str8Expand(path));
        if (c <= 0) i++;
        if (c >= 0) j++;
    }
    for (u64 k = 0; k < st->untracked_count; k++) {
        String8 p = st->untracked[k];
        String8 shown = porcelain ? Path_QuoteEx(arena, p, b_true) : untracked_show_short(arena, r, p);
        OutF(o, "%s??%s %.*s\n", Out_Col(o, C_RED), Out_Col(o, C_RESET), Str8Expand(shown));
    }
}

i32 Cmd_Status(Arena *arena, String8 *args, u32 count) {
    b32 short_fmt = b_false, porcelain = b_false, branch = b_false, all_untracked = b_false, no_untracked = b_false;
    u32 first_path = count;
    for (u32 i = 0; i < count; i++) {
        String8 a = args[i];
        if (is_opt(a, "--")) { first_path = i + 1; break; }
        if (is_opt(a, "-s") || is_opt(a, "--short")) short_fmt = b_true;
        else if (is_opt(a, "--porcelain") || is_opt(a, "--porcelain=v1")) porcelain = b_true;
        else if (is_opt(a, "-b") || is_opt(a, "--branch")) branch = b_true;
        else if (is_opt(a, "-sb") || is_opt(a, "-bs")) short_fmt = branch = b_true;
        else if (is_opt(a, "-uall") || is_opt(a, "--untracked-files=all")) all_untracked = b_true;
        else if (is_opt(a, "-uno") || is_opt(a, "--untracked-files=no")) no_untracked = b_true;
        else if (is_opt(a, "-unormal") || is_opt(a, "--untracked-files=normal") || is_opt(a, "--long")) {}
        else if (a.size && a.str[0] == '-') OS_DieF("unknown option `%.*s'", Str8Expand(Str8Skip(a, a.size > 1 && a.str[1] == '-' ? 2 : 1)));
        else { first_path = i; break; }
    }
    Repo *r = Repo_Open(arena);
    Pathspec ps = Pathspec_Make(arena, r, args + first_path, count - first_path);
    ScanOpts so = { .untracked = !no_untracked, .ps = &ps };
    WorkState ws = Repo_State(r, so);
    Status st = status_compute(arena, &ws, &ps, all_untracked);
    Head h = Repo_Head(r);
    Out o = Out_Make(arena, r);
    if (porcelain) o.color = b_false;
    if (short_fmt || porcelain) status_short(&o, r, h, &st, porcelain, branch);
    else status_long(&o, r, h, &st, b_false);
    Out_Flush(&o);
    return 0;
}

/* ------------------------------------------------------------------ */
/* add */

i32 Cmd_Add(Arena *arena, String8 *args, u32 count) {
    b32 all = b_false, update = b_false, force = b_false, dry = b_false, verbose = b_false;
    u32 first_path = count;
    for (u32 i = 0; i < count; i++) {
        String8 a = args[i];
        if (is_opt(a, "--")) { first_path = i + 1; break; }
        if (is_opt(a, "-A") || is_opt(a, "--all")) all = b_true;
        else if (is_opt(a, "-u") || is_opt(a, "--update")) update = b_true;
        else if (is_opt(a, "-f") || is_opt(a, "--force")) force = b_true;
        else if (is_opt(a, "-n") || is_opt(a, "--dry-run")) dry = b_true;
        else if (is_opt(a, "-v") || is_opt(a, "--verbose")) verbose = b_true;
        else if (a.size && a.str[0] == '-') OS_DieF("unknown option '%.*s'", Str8Expand(a));
        else { first_path = i; break; }
    }
    u32 nps = count - first_path;
    if (!nps && !all && !update) {
        OS_EPrintF("Nothing specified, nothing added.\nhint: Maybe you wanted to say 'gyt add .'?\n");
        return 0;
    }
    Repo *r = Repo_Open(arena);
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
    require_used(&ps, b_true);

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
            ix->size = todo[i]->size; ix->mtime_ns = todo[i]->mtime_ns;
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
    if (ignored.node_count) {
        OS_EPrintF("The following paths are ignored by one of your .gitignore files:\n");
        for (String8Node *nd = ignored.first; nd; nd = nd->next) OS_EPrintF("%.*s\n", Str8Expand(show(arena, r, nd->string)));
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
        if (is_opt(a, "--")) { first_path = i + 1; break; }
        if (is_opt(a, "--cached")) cached = b_true;
        else if (is_opt(a, "-r")) recursive = b_true;
        else if (is_opt(a, "-f") || is_opt(a, "--force")) force = b_true;
        else if (is_opt(a, "-q") || is_opt(a, "--quiet")) quiet = b_true;
        else if (is_opt(a, "-n") || is_opt(a, "--dry-run")) dry = b_true;
        else if (a.size && a.str[0] == '-') OS_DieF("unknown option '%.*s'", Str8Expand(a));
        else { first_path = i; break; }
    }
    if (first_path >= count) OS_Die(Str8Lit("No pathspec was given. Which files should I remove?"));
    Repo *r = Repo_Open(arena);
    Pathspec ps = Pathspec_Make(arena, r, args + first_path, count - first_path);
    ScanOpts so = { .untracked = b_false, .ps = &ps };
    WorkState ws = Repo_State(r, so);
    MemZero(ps.used, sizeof(b32) * ps.count);

    String8 *victims = PushArrayNoZero(arena, String8, ws.index.count + 1);
    u64 nv = 0;
    for (u64 i = 0; i < ws.index.count; i++) if (Pathspec_Match(&ps, ws.index.v[i].path)) victims[nv++] = ws.index.v[i].path;
    require_used(&ps, b_true);
    if (!recursive) {
        for (u32 i = 0; i < ps.count; i++) {
            if (!FileList_Find(ws.index, ps.v[i])) OS_DieF("not removing '%.*s' recursively without -r", Str8Expand(Repo_ShowPath(arena, r, ps.v[i])));
        }
    }
    if (!force) {
        for (u64 k = 0; k < nv; k++) {
            FileRef *h = FileList_Find(ws.head, victims[k]), *ix = FileList_Find(ws.index, victims[k]);
            FileRef *w = FileList_Find(ws.work, victims[k]);
            b32 staged = !same_opt(ix, h), local = w && !File_Same(w, ix);
            char const *why = 0;
            if (staged && local) why = "has staged content different from both the\nfile and the HEAD:";
            else if (!cached && local) why = "has local modifications:";
            else if (!cached && staged) why = "has changes staged in the index:";
            if (why) {
                OS_ErrorF("the following file %s\n    %.*s\n%s", why, Str8Expand(show(arena, r, victims[k])),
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
    Index_Save(r);
    return 0;
}

/* ------------------------------------------------------------------ */
/* mv */

i32 Cmd_Mv(Arena *arena, String8 *args, u32 count) {
    b32 force = b_false, dry = b_false, skip_errors = b_false;
    String8 *paths = PushArrayNoZero(arena, String8, count + 1);
    u32 n = 0;
    for (u32 i = 0; i < count; i++) {
        if (is_opt(args[i], "-f") || is_opt(args[i], "--force")) force = b_true;
        else if (is_opt(args[i], "-n") || is_opt(args[i], "--dry-run")) dry = b_true;
        else if (is_opt(args[i], "-k")) skip_errors = b_true;
        else if (is_opt(args[i], "--")) {}
        else paths[n++] = args[i];
    }
    if (n < 2) OS_Die(Str8Lit("usage: gyt mv [<options>] <source>... <destination>"));
    Repo *r = Repo_Open(arena);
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
        if (!OS_Rename(Str8PathJoin(arena, r->root, src), to_abs)) OS_DieF("renaming '%.*s' failed", Str8Expand(src));
        /* move the index entries */
        for (u64 k = 0; k < r->index.count;) {
            FileRef f = r->index.v[k];
            b32 hit = Str8Match(f.path, src) || Str8HasPrefix(f.path, src_dir);
            if (!hit) { k++; continue; }
            Index_Remove(r, f.path);
            f.path = Str8Cat2(arena, to, Str8Skip(f.path, src.size));
            Index_Put(r, f);
            k = 0;                 /* the list shifted; restart (moves are small) */
        }
        /* like git mv, an emptied source directory stays */
    }
    Index_Save(r);
    return 0;
}

/* ------------------------------------------------------------------ */
/* commit */

internal String8 clean_message(Arena *arena, String8 msg, b32 strip_comments) {
    String8List lines = {0};
    String8 rest = msg;
    while (rest.size) {
        String8 line = Str8Eat(&rest, '\n');
        if (strip_comments && line.size && line.str[0] == '#') continue;
        /* trailing whitespace off each line */
        while (line.size && (line.str[line.size - 1] == ' ' || line.str[line.size - 1] == '\t' || line.str[line.size - 1] == '\r')) line = Str8Chop(line, 1);
        Str8ListPush(arena, &lines, line);
    }
    String8 out = Str8Trim(Str8ListJoin(arena, &lines, Str8Lit("\n")));
    return out.size ? Str8Cat2(arena, out, Str8Lit("\n")) : out;
}

internal String8 editor_message(Arena *arena, Repo *r, String8 template_text) {
    String8 path = Str8PathJoin(arena, r->dir, Str8Lit("COMMIT_EDITMSG"));
    OS_FileWriteAtomic(path, template_text, 0644);
    String8 ed = OS_GetEnv(Str8Lit("GYT_EDITOR"));
    if (!ed.size) ed = Config_GetOr(arena, r, Str8Lit("core.editor"), Str8Lit(""));
    if (!ed.size) ed = OS_GetEnv(Str8Lit("VISUAL"));
    if (!ed.size) ed = OS_GetEnv(Str8Lit("EDITOR"));
    if (!ed.size) {
        if (!OS_IsTerminal(OS_STDIN)) OS_Die(Str8Lit("no commit message given and no terminal for an editor; use -m <msg>"));
        ed = Str8Lit("vi");
    }
    if (OS_RunShell(ed, path) != 0) OS_DieF("there was a problem with the editor '%.*s'", Str8Expand(ed));
    return OS_FileRead(arena, path);
}

/* the summary after a commit: " 2 files changed, ..." plus create/delete lines */
internal void commit_summary(Out *o, Repo *r, FileList before, FileList after) {
    Arena *arena = o->arena;
    Changes ch = Changes_Compute(arena, before, after, b_true, 0);
    DiffOpts opts = {0};
    OutF(o, "%.*s\n", Str8Expand(Diff_TotalsLine(arena, Diff_Totals(arena, r, ch, &opts))));
    for (u64 i = 0; i < ch.count; i++) {
        Change *c = &ch.v[i];
        if (c->kind == Ch_Add) OutF(o, " create mode %s %.*s\n", c->b->exec ? "100755" : "100644", Str8Expand(Path_Quote(arena, c->b->path)));
        else if (c->kind == Ch_Del) OutF(o, " delete mode %s %.*s\n", c->a->exec ? "100755" : "100644", Str8Expand(Path_Quote(arena, c->a->path)));
        else if (c->kind == Ch_Ren) OutF(o, " rename %.*s => %.*s (100%%)\n", Str8Expand(c->a->path), Str8Expand(c->b->path));
        else if (c->a->exec != c->b->exec) OutF(o, " mode change %s => %s %.*s\n", c->a->exec ? "100755" : "100644", c->b->exec ? "100755" : "100644", Str8Expand(c->b->path));
    }
}

i32 Cmd_Commit(Arena *arena, String8 *args, u32 count) {
    String8List msgs = {0};
    String8 file = {0};
    b32 all = b_false, allow_empty = b_false, amend = b_false, quiet = b_false, allow_empty_msg = b_false, no_edit = b_false;
    for (u32 i = 0; i < count; i++) {
        String8 a = args[i];
        if ((is_opt(a, "-m") || is_opt(a, "--message")) && i + 1 < count) Str8ListPush(arena, &msgs, args[++i]);
        else if (Str8HasPrefix(a, Str8Lit("-m")) && a.size > 2) Str8ListPush(arena, &msgs, Str8Skip(a, 2));
        else if (Str8HasPrefix(a, Str8Lit("--message="))) Str8ListPush(arena, &msgs, Str8Skip(a, 10));
        else if ((is_opt(a, "-F") || is_opt(a, "--file")) && i + 1 < count) file = args[++i];
        else if (is_opt(a, "-a") || is_opt(a, "--all")) all = b_true;
        else if (is_opt(a, "--allow-empty")) allow_empty = b_true;
        else if (is_opt(a, "--allow-empty-message")) allow_empty_msg = b_true;
        else if (is_opt(a, "--amend")) amend = b_true;
        else if (is_opt(a, "--no-edit")) no_edit = b_true;
        else if (is_opt(a, "-q") || is_opt(a, "--quiet")) quiet = b_true;
        else OS_DieF("unknown option '%.*s'", Str8Expand(a));
    }
    Repo *r = Repo_Open(arena);
    Head h = Repo_Head(r);
    if (amend && !h.has_commit) OS_Die(Str8Lit("You have nothing to amend."));

    /* -a: stage changes to tracked files first */
    ScanOpts so = { .untracked = b_true };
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
    FileList before = {0};
    Hash base_commit = amend && parent.parent_count ? parent.parents[0] : h.commit;
    if (h.has_commit && !(amend && !parent.parent_count)) before = Repo_CommitFiles(r, base_commit);
    if (!amend && !allow_empty && h.has_commit && HashMatch(tree, parent.tree)) {
        Status st = status_compute(arena, &ws, 0, b_false);
        Out o = Out_Make(arena, r);
        status_long(&o, r, h, &st, b_false);
        Out_Flush(&o);
        return 1;
    }
    if (!amend && !allow_empty && !h.has_commit && r->index.count == 0) {
        Status st = status_compute(arena, &ws, 0, b_false);
        Out o = Out_Make(arena, r);
        status_long(&o, r, h, &st, b_false);
        Out_Flush(&o);
        return 1;
    }

    String8 msg;
    if (msgs.node_count) msg = clean_message(arena, Str8ListJoin(arena, &msgs, Str8Lit("\n\n")), b_false);
    else if (file.size) msg = clean_message(arena, Str8Match(file, Str8Lit("-")) ? Str8Lit("") : OS_FileRead(arena, Repo_UserPath(arena, r, file)), b_false);
    else if (amend && no_edit) msg = parent.message;
    else {
        Status st = status_compute(arena, &ws, 0, b_false);
        Out o = Out_Make(arena, r);
        o.color = b_false;
        status_long(&o, r, h, &st, b_true);
        String8 body = Str8ListJoin(arena, &o.list, Str8Lit(""));
        String8List tmpl = {0};
        Str8ListPushF(arena, &tmpl, "%.*s\n# Please enter the commit message for your changes. Lines starting\n"
                      "# with '#' will be ignored, and an empty message aborts the commit.\n#\n", Str8Expand(amend ? parent.message : Str8Lit("")));
        for (String8 rest = body; rest.size;) { String8 line = Str8Eat(&rest, '\n'); Str8ListPushF(arena, &tmpl, line.size ? "# %.*s\n" : "#\n", Str8Expand(line)); }
        msg = clean_message(arena, editor_message(arena, r, Str8ListJoin(arena, &tmpl, Str8Lit(""))), b_true);
    }
    if (!msg.size && !allow_empty_msg) { OS_EPrintF("Aborting commit due to empty commit message.\n"); return 1; }

    Commit c = {0};
    c.tree = tree;
    if (amend) { c.parents = parent.parents; c.parent_count = parent.parent_count; }
    else       { c.parents = &h.commit; c.parent_count = h.has_commit ? 1 : 0; }
    c.author    = amend ? parent.author : Config_Ident(arena, r, b_false);
    c.committer = Config_Ident(arena, r, b_true);
    c.message   = msg;
    Hash id = Store_Put(r, Obj_Commit, Commit_Encode(arena, &c));
    if (h.detached) Repo_SetHeadDetached(r, id);
    else Repo_WriteBranch(r, h.branch, id);
    Index_Save(r);

    if (quiet) return 0;
    Out o = Out_Make(arena, r);
    OutF(&o, "[%.*s%s %.*s] %.*s\n", Str8Expand(h.detached ? Str8Lit("detached HEAD") : h.branch),
         c.parent_count ? "" : " (root-commit)", Str8Expand(Hash_Short(arena, id)), Str8Expand(Message_Subject(msg)));
    commit_summary(&o, r, before, r->index);
    Out_Flush(&o);
    return 0;
}

/* ------------------------------------------------------------------ */
/* moving the working tree and index to another tree */

typedef enum { Move_Checkout, Move_Merge } MoveVerb;

/* untracked: 0 local changes, 1 untracked files overwritten, 2 untracked files removed */
internal void conflict_report(Arena *arena, Repo *r, String8List *list, u32 untracked, MoveVerb verb) {
    char const *what = verb == Move_Merge ? "merge" : "checkout";
    if (untracked) OS_ErrorF("The following untracked working tree files would be %s by %s:", untracked == 2 ? "removed" : "overwritten", what);
    else OS_ErrorF("Your local changes to the following files would be overwritten by %s:", what);
    for (String8Node *n = list->first; n; n = n->next) OS_EPrintF("\t%.*s\n", Str8Expand(show(arena, r, n->string)));
    if (untracked) OS_EPrintF("Please move or remove them before you %s.\n", verb == Move_Merge ? "merge" : "switch branches");
    else OS_EPrintF("Please commit your changes or stash them before you %s.\n", verb == Move_Merge ? "merge" : "switch branches");
    OS_EPrintF("Aborting\n");
}

/* every path in any of three sorted lists, sorted, once */
internal String8 *union_paths(Arena *arena, FileList a, FileList b, FileList c, u64 *out_n) {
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
 * discards local changes to tracked files everywhere. */
internal b32 move_tree(Repo *r, WorkState *ws, FileList target, b32 force, MoveVerb verb) {
    Arena *arena = r->arena;
    u64 n;
    String8 *paths = union_paths(arena, ws->head, target, ws->index, &n);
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
            if (same_opt(h, t)) continue;
            /* git's two-way merge: a staged change blocks unless the index
             * already has the target; an unstaged change blocks only if the
             * file exists (a deleted file has nothing to lose) */
            if (!same_opt(ix, h)) {
                if (!ix && w && !w->tracked && !w->ignored) Str8ListPush(arena, t ? &untracked : &untracked_removed, p);
                else if (!same_opt(ix, t)) Str8ListPush(arena, &conflicts, p);
                continue;
            }
            if (wt && !File_Same(wt, ix)) { Str8ListPush(arena, &conflicts, p); continue; }
            /* like git: an untracked (not ignored) file in the way blocks, whatever its content */
            if (t && w && !w->tracked && !w->ignored) { Str8ListPush(arena, &untracked, p); continue; }
        }
        if (t) {
            if (!(wt && File_Same(wt, t))) writes[nw++] = t;
            else if (!same_opt(ix, t)) { FileRef e = *t; e.size = wt->size; e.mtime_ns = wt->mtime_ns; Index_Put(r, e); }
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
    Index_Save(r);
    return b_true;
}

/* "M\tpath" for local changes that survived a switch, like git */
internal void print_local_changes(Arena *arena, Repo *r) {
    ScanOpts so = { .untracked = b_false };
    WorkState ws = Repo_State(r, so);
    Status st = status_compute(arena, &ws, 0, b_false);
    u64 i = 0, j = 0;
    while (i < st.staged.count || j < st.unstaged.count) {
        Change *a = i < st.staged.count ? &st.staged.v[i] : 0, *b = j < st.unstaged.count ? &st.unstaged.v[j] : 0;
        i32 c = !a ? 1 : !b ? -1 : Str8Cmp(Change_Path(a), Change_Path(b));
        Change *x = c <= 0 ? a : b;
        char k = (char)(c <= 0 && a->kind != Ch_Mod ? a->kind : c >= 0 ? b->kind : 'M');
        OS_PrintF("%c\t%.*s\n", k, Str8Expand(show(arena, r, Change_Path(x))));
        if (c <= 0) i++;
        if (c >= 0) j++;
    }
}

/* ------------------------------------------------------------------ */
/* restoring paths */

/* copy matching paths from `source` (or the index, if 0) into the index
 * and/or working tree; with a tree source, tracked paths it lacks are removed */
internal i32 restore_paths(Repo *r, Pathspec *ps, FileList *source, b32 to_index, b32 to_work) {
    Arena *arena = r->arena;
    ScanOpts so = { .untracked = b_false, .ps = ps };
    WorkState ws = Repo_State(r, so);
    MemZero(ps->used, sizeof(b32) * ps->count);
    FileList src = source ? *source : ws.index;
    for (u64 i = 0; i < src.count; i++) Pathspec_Match(ps, src.v[i].path);
    for (u64 i = 0; i < ws.index.count; i++) Pathspec_Match(ps, ws.index.v[i].path);
    require_used(ps, b_false);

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
            if (!Pathspec_Match(ps, src.v[i].path)) continue;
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
            if (ix && File_Same(ix, writes[i])) { ix->size = writes[i]->size; ix->mtime_ns = writes[i]->mtime_ns; r->index_dirty = b_true; }
        }
    }
    Index_Save(r);
    return 0;
}

i32 Cmd_Restore(Arena *arena, String8 *args, u32 count) {
    String8 source = {0};
    b32 staged = b_false, worktree = b_false;
    u32 first_path = count;
    for (u32 i = 0; i < count; i++) {
        String8 a = args[i];
        if (is_opt(a, "--")) { first_path = i + 1; break; }
        if ((is_opt(a, "-s") || is_opt(a, "--source")) && i + 1 < count) source = args[++i];
        else if (Str8HasPrefix(a, Str8Lit("--source="))) source = Str8Skip(a, 9);
        else if (is_opt(a, "-S") || is_opt(a, "--staged")) staged = b_true;
        else if (is_opt(a, "-W") || is_opt(a, "--worktree")) worktree = b_true;
        else if (a.size && a.str[0] == '-') OS_DieF("unknown option '%.*s'", Str8Expand(a));
        else { first_path = i; break; }
    }
    if (first_path >= count) OS_Die(Str8Lit("you must specify path(s) to restore"));
    if (!staged) worktree = b_true;
    Repo *r = Repo_Open(arena);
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
    if (worktree && !staged && !source.size) return restore_paths(r, &ps, 0, b_false, b_true);
    return restore_paths(r, &ps, have_src ? &src : 0, staged, worktree);
}

/* ------------------------------------------------------------------ */
/* reset */

internal void print_unstaged(Arena *arena, Repo *r) {
    ScanOpts so = { .untracked = b_false };
    WorkState ws = Repo_State(r, so);
    Changes ch = Changes_Compute(arena, ws.index, tracked_only(arena, ws.work), b_false, 0);
    if (!ch.count) return;
    OS_PrintF("Unstaged changes after reset:\n");
    for (u64 i = 0; i < ch.count; i++) OS_PrintF("%c\t%.*s\n", (char)ch.v[i].kind, Str8Expand(show(arena, r, Change_Path(&ch.v[i]))));
}

i32 Cmd_Reset(Arena *arena, String8 *args, u32 count) {
    enum { Soft, Mixed, Hard } mode = Mixed;
    b32 quiet = b_false, explicit_mode = b_false;
    String8 rev = {0};
    u32 first_path = count;
    for (u32 i = 0; i < count; i++) {
        String8 a = args[i];
        if (is_opt(a, "--")) { first_path = i + 1; break; }
        if (is_opt(a, "--soft")) { mode = Soft; explicit_mode = b_true; }
        else if (is_opt(a, "--mixed")) { mode = Mixed; explicit_mode = b_true; }
        else if (is_opt(a, "--hard")) { mode = Hard; explicit_mode = b_true; }
        else if (is_opt(a, "-q") || is_opt(a, "--quiet")) quiet = b_true;
        else if (a.size && a.str[0] == '-') OS_DieF("unknown option '%.*s'", Str8Expand(a));
        else if (!rev.size) rev = a;
        else { first_path = i; break; }
    }
    Repo *r = Repo_Open(arena);
    Head h = Repo_Head(r);
    Hash target = {0};
    b32 have_target = b_false;
    /* "gyt reset <path>" when <path> isn't a revision */
    if (rev.size && !Repo_TryResolve(r, rev, &target) && first_path == count) { first_path = count - 1; for (u32 i = 0; i < count; i++) if (Str8Match(args[i], rev)) first_path = i; rev = Str8(0, 0); }
    if (rev.size) { target = Repo_Resolve(r, rev); have_target = b_true; }
    else if (h.has_commit) { target = h.commit; have_target = b_true; }

    if (first_path < count) {                         /* reset [<rev>] -- paths: index only */
        if (explicit_mode && mode != Mixed) OS_Die(Str8Lit("Cannot do soft/hard reset with paths."));
        Pathspec ps = Pathspec_Make(arena, r, args + first_path, count - first_path);
        FileList src = have_target ? Repo_CommitFiles(r, target) : (FileList){0};
        restore_paths(r, &ps, &src, b_true, b_false);
        if (!quiet) print_unstaged(arena, r);
        return 0;
    }
    FileList tf = have_target ? Repo_CommitFiles(r, target) : (FileList){0};
    if (mode == Hard) {
        ScanOpts so = { .untracked = b_true };
        WorkState ws = Repo_State(r, so);
        move_tree(r, &ws, tf, b_true, Move_Checkout);
    } else if (mode == Mixed) {
        /* index := target tree, keeping stat info where content is unchanged */
        Index_Load(r);
        FileList old = r->index;
        r->index.v = PushArrayNoZero(arena, FileRef, tf.count + 1);
        r->index.count = 0;
        for (u64 i = 0; i < tf.count; i++) {
            FileRef e = tf.v[i];
            FileRef *o = FileList_Find(old, e.path);
            e.mtime_ns = 0;
            if (o && File_Same(o, &e)) { e.size = o->size; e.mtime_ns = o->mtime_ns; }
            Index_Put(r, e);
        }
        r->index_dirty = b_true;
        Index_Save(r);
    }
    if (have_target) {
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
            if (!quiet) { print_local_changes(arena, r); OS_EPrintF("Already on '%.*s'\n", Str8Expand(branch)); }
            return 0;
        }
    }
    if (have_target && (force || !(h.has_commit && HashMatch(target, h.commit)))) {
        ScanOpts so = { .untracked = b_true };
        WorkState ws = Repo_State(r, so);
        if (!move_tree(r, &ws, Repo_CommitFiles(r, target), force, Move_Checkout)) return 1;
    }
    if (h.detached && !detach && !quiet && !(have_target && HashMatch(h.commit, target))) {
        Commit pc = Repo_ReadCommit(arena, r, h.commit);
        OS_EPrintF("Previous HEAD position was %.*s %.*s\n", Str8Expand(Hash_Short(arena, h.commit)), Str8Expand(Message_Subject(pc.message)));
    }
    if (create) {
        if (have_target) Repo_WriteBranch(r, branch, target);
        Repo_SetHeadBranch(r, branch);
        if (!quiet) { print_local_changes(arena, r); OS_EPrintF(reset_existing ? "Switched to and reset branch '%.*s'\n" : "Switched to a new branch '%.*s'\n", Str8Expand(branch)); }
    } else if (detach) {
        Repo_SetHeadDetached(r, target);
        if (!quiet) { print_local_changes(arena, r); detached_advice(arena, r, start, target); }
    } else {
        Repo_SetHeadBranch(r, branch);
        if (!quiet) { print_local_changes(arena, r); OS_EPrintF("Switched to branch '%.*s'\n", Str8Expand(branch)); }
    }
    return 0;
}

i32 Cmd_Switch(Arena *arena, String8 *args, u32 count) {
    String8 newb = {0}, target = {0};
    b32 create = b_false, reset_b = b_false, detach = b_false, force = b_false, quiet = b_false;
    for (u32 i = 0; i < count; i++) {
        String8 a = args[i];
        if ((is_opt(a, "-c") || is_opt(a, "--create")) && i + 1 < count) { create = b_true; newb = args[++i]; }
        else if ((is_opt(a, "-C") || is_opt(a, "--force-create")) && i + 1 < count) { create = reset_b = b_true; newb = args[++i]; }
        else if (is_opt(a, "-d") || is_opt(a, "--detach")) detach = b_true;
        else if (is_opt(a, "-f") || is_opt(a, "--force") || is_opt(a, "--discard-changes")) force = b_true;
        else if (is_opt(a, "-q") || is_opt(a, "--quiet")) quiet = b_true;
        else if (a.size && a.str[0] == '-') OS_DieF("unknown option '%.*s'", Str8Expand(a));
        else target = a;
    }
    Repo *r = Repo_Open(arena);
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
        if (is_opt(a, "--")) { dashes = i; break; }
        if (is_opt(a, "-b") && i + 1 < count) { create = b_true; newb = args[++i]; }
        else if (is_opt(a, "-B") && i + 1 < count) { create = reset_b = b_true; newb = args[++i]; }
        else if (is_opt(a, "-f") || is_opt(a, "--force")) force = b_true;
        else if (is_opt(a, "-q") || is_opt(a, "--quiet")) quiet = b_true;
        else if (is_opt(a, "--detach")) detach = b_true;
        else if (a.size && a.str[0] == '-') OS_DieF("unknown option '%.*s'", Str8Expand(a));
        else pos[npos++] = a;
    }
    Repo *r = Repo_Open(arena);
    if (dashes < count) {                                   /* checkout [<tree-ish>] -- <paths> */
        Pathspec ps = Pathspec_Make(arena, r, args + dashes + 1, count - dashes - 1);
        if (npos == 0) return restore_paths(r, &ps, 0, b_false, b_true);
        FileList src = Repo_CommitFiles(r, Repo_Resolve(r, pos[0]));
        return restore_paths(r, &ps, &src, b_true, b_true);
    }
    if (create) return do_switch(arena, r, newb, b_true, reset_b, npos ? pos[0] : Str8(0, 0), b_false, force, quiet);
    if (!npos) OS_Die(Str8Lit("you must specify a branch or path to checkout"));
    Hash id;
    if (!detach && Repo_ReadBranch(r, pos[0], &id)) {
        if (npos > 1) {                                     /* checkout <branch> <paths> */
            Pathspec ps = Pathspec_Make(arena, r, pos + 1, npos - 1);
            FileList src = Repo_CommitFiles(r, id);
            return restore_paths(r, &ps, &src, b_true, b_true);
        }
        return do_switch(arena, r, pos[0], b_false, b_false, Str8(0, 0), b_false, force, quiet);
    }
    if (Repo_TryResolve(r, pos[0], &id)) {
        if (npos > 1) {
            Pathspec ps = Pathspec_Make(arena, r, pos + 1, npos - 1);
            FileList src = Repo_CommitFiles(r, id);
            return restore_paths(r, &ps, &src, b_true, b_true);
        }
        return do_switch(arena, r, Str8(0, 0), b_false, b_false, pos[0], b_true, force, quiet);
    }
    /* not a revision: paths, restored from the index */
    Pathspec ps = Pathspec_Make(arena, r, pos, npos);
    return restore_paths(r, &ps, 0, b_false, b_true);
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
        if (is_opt(a, "-d") || is_opt(a, "--delete")) op = Delete;
        else if (is_opt(a, "-D")) { op = Delete; force = b_true; }
        else if (is_opt(a, "-m") || is_opt(a, "--move")) op = Rename;
        else if (is_opt(a, "-M")) { op = Rename; force = b_true; }
        else if (is_opt(a, "-f") || is_opt(a, "--force")) force = b_true;
        else if (is_opt(a, "-v") || is_opt(a, "-vv") || is_opt(a, "--verbose")) verbose = b_true;
        else if (is_opt(a, "--show-current")) op = ShowCurrent;
        else if (is_opt(a, "-a") || is_opt(a, "--all") || is_opt(a, "-l") || is_opt(a, "--list") || is_opt(a, "-r")) {}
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
        if (is_opt(a, "-d") || is_opt(a, "--delete")) del = b_true;
        else if (is_opt(a, "-f") || is_opt(a, "--force")) force = b_true;
        else if (is_opt(a, "-l") || is_opt(a, "--list")) list = b_true;
        else if (is_opt(a, "-a") || is_opt(a, "-m") || is_opt(a, "-s")) OS_Die(Str8Lit("annotated tags are not supported yet; use a lightweight tag"));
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
        if (is_opt(a, "--ff-only")) ff_only = b_true;
        else if (is_opt(a, "--no-ff")) no_ff = b_true;
        else if (is_opt(a, "--ff") || is_opt(a, "--no-edit") || is_opt(a, "--edit")) {}
        else if (is_opt(a, "-m") && i + 1 < count) msg = args[++i];
        else if (a.size && a.str[0] == '-') OS_DieF("unknown option '%.*s'", Str8Expand(a));
        else other = a;
    }
    if (!other.size) OS_Die(Str8Lit("No remote for the current branch."));
    Repo *r = Repo_Open(arena);
    Head h = Repo_Head(r);
    Hash theirs = Repo_Resolve(r, other);
    if (!h.has_commit) OS_Die(Str8Lit("merging into an unborn branch is not supported"));
    if (Repo_IsAncestor(r, theirs, h.commit)) { OS_PrintF("Already up to date.\n"); return 0; }

    ScanOpts so = { .untracked = b_true };
    WorkState ws = Repo_State(r, so);
    Changes staged = Changes_Compute(arena, ws.head, ws.index, b_false, 0);
    if (staged.count) {
        OS_ErrorF("Your local changes to the following files would be overwritten by merge:");
        for (u64 i = 0; i < staged.count; i++) OS_EPrintF("\t%.*s\n", Str8Expand(show(arena, r, Change_Path(&staged.v[i]))));
        OS_EPrintF("Please commit your changes or stash them before you merge.\nAborting\n");
        return 2;
    }
    FileList tf = Repo_CommitFiles(r, theirs);
    Out o = Out_Make(arena, r);
    if (Repo_IsAncestor(r, h.commit, theirs) && !no_ff) {
        OutF(&o, "Updating %.*s..%.*s\nFast-forward\n", Str8Expand(Hash_Short(arena, h.commit)), Str8Expand(Hash_Short(arena, theirs)));
        if (!move_tree(r, &ws, tf, b_false, Move_Merge)) return 2;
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
    String8 *paths = union_paths(arena, base, ws.head, tf, &n);
    FileList merged = {0};
    merged.v = PushArrayNoZero(arena, FileRef, n + 1);
    String8List conflicts = {0};
    for (u64 k = 0; k < n; k++) {
        FileRef *b = FileList_Find(base, paths[k]), *ours = FileList_Find(ws.head, paths[k]), *th = FileList_Find(tf, paths[k]);
        FileRef *pick;
        if (same_opt(ours, th))     pick = ours;
        else if (same_opt(b, ours)) pick = th;
        else if (same_opt(b, th))   pick = ours;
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
    if (!move_tree(r, &ws, merged, b_false, Move_Merge)) return 2;
    Hash parents[2] = { h.commit, theirs };
    Commit c = {0};
    c.tree         = Repo_BuildTree(r, r->index);
    c.parents      = parents;
    c.parent_count = 2;
    c.author       = Config_Ident(arena, r, b_false);
    c.committer    = Config_Ident(arena, r, b_true);
    c.message      = msg.size ? clean_message(arena, msg, b_false)
                              : Str8F(arena, "Merge %s '%.*s'\n", Repo_ReadBranch(r, other, &base_id) ? "branch" : "commit", Str8Expand(other));
    Hash id = Store_Put(r, Obj_Commit, Commit_Encode(arena, &c));
    if (h.detached) Repo_SetHeadDetached(r, id); else Repo_WriteBranch(r, h.branch, id);
    OutF(&o, "Merge made by the 'gyt' strategy.\n");
    DiffOpts opts = { .stat = b_true };
    Diff_Render(&o, r, Changes_Compute(arena, ws.head, merged, b_true, 0), &opts);
    Out_Flush(&o);
    return 0;
}
