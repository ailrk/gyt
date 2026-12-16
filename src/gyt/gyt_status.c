#include "gyt.h"

/*
 * Status: HEAD vs index (staged), index vs working tree (unstaged), and
 * untracked files, printed in git's long, short and porcelain formats.
 */

/* ------------------------------------------------------------------ */
/* status */

Status Status_Compute(Arena *arena, WorkState *ws, Pathspec *ps, b32 all_untracked) {
    Status st = {0};
    st.staged   = Changes_Compute(arena, ws->head, ws->index, b_true, ps);
    st.unstaged = Changes_Compute(arena, ws->index, FileList_Tracked(arena, ws->work), b_false, ps);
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

typedef struct { Hash *v; u64 count, cap; } HashStack;

internal void hs_push(Arena *arena, HashStack *s, Hash h) {
    if (s->count == s->cap) {
        u64 cap = s->cap ? s->cap * 2 : 256;
        Hash *n = PushArrayNoZero(arena, Hash, cap);
        if (s->count) MemCopy(n, s->v, sizeof(Hash) * s->count);
        s->v = n; s->cap = cap;
    }
    s->v[s->count++] = h;
}

/* commits reachable from a but not from b */
internal u64 count_only_in(Repo *r, Hash a, Hash b) {
    ArenaTemp t = ScratchGet(0, 0);
    HashSet in_b = HashSetMake(t.arena, 1024), seen = HashSetMake(t.arena, 1024);
    HashStack st = {0};
    u64 n = 0;
    hs_push(t.arena, &st, b);
    while (st.count) {
        Hash id = st.v[--st.count];
        if (!HashSetInsert(t.arena, &in_b, id)) continue;
        Commit c = Repo_ReadCommit(t.arena, r, id);
        for (u32 k = 0; k < c.parent_count; k++) hs_push(t.arena, &st, c.parents[k]);
    }
    hs_push(t.arena, &st, a);
    while (st.count) {
        Hash id = st.v[--st.count];
        if (HashSetHas(&in_b, id) || !HashSetInsert(t.arena, &seen, id)) continue;
        n++;
        Commit c = Repo_ReadCommit(t.arena, r, id);
        for (u32 k = 0; k < c.parent_count; k++) hs_push(t.arena, &st, c.parents[k]);
    }
    ScratchRelease(t);
    return n;
}

/* "Your branch is ahead of 'origin/main' by 2 commits." and friends, like git */
internal void print_tracking(Out *o, Repo *r, Head h) {
    Arena *arena = o->arena;
    String8 remote, merge;
    if (!Config_Get(arena, r, Str8F(arena, "branch.%.*s.remote", Str8Expand(h.branch)), &remote)) return;
    if (!Config_Get(arena, r, Str8F(arena, "branch.%.*s.merge", Str8Expand(h.branch)), &merge) || !Str8HasPrefix(merge, Str8Lit("refs/heads/"))) return;
    String8 up = Str8F(arena, "%.*s/%.*s", Str8Expand(remote), Str8Expand(Str8Skip(merge, 11)));
    Hash tip;
    if (!Repo_ReadRef(r, Str8F(arena, "refs/remotes/%.*s", Str8Expand(up)), &tip)) {
        OutF(o, "Your branch is based on '%.*s', but the upstream is gone.\n  (use \"gyt branch --unset-upstream\" to fixup)\n\n", Str8Expand(up));
        return;
    }
    u64 ahead = count_only_in(r, h.commit, tip), behind = count_only_in(r, tip, h.commit);
    if (!ahead && !behind) OutF(o, "Your branch is up to date with '%.*s'.\n\n", Str8Expand(up));
    else if (!behind) OutF(o, "Your branch is ahead of '%.*s' by %llu commit%s.\n  (use \"gyt push\" to publish your local commits)\n\n",
                           Str8Expand(up), (unsigned long long)ahead, ahead == 1 ? "" : "s");
    else if (!ahead) OutF(o, "Your branch is behind '%.*s' by %llu commit%s, and can be fast-forwarded.\n  (use \"gyt pull\" to update your local branch)\n\n",
                          Str8Expand(up), (unsigned long long)behind, behind == 1 ? "" : "s");
    else OutF(o, "Your branch and '%.*s' have diverged,\nand have %llu and %llu different commits each, respectively.\n"
                 "  (use \"gyt pull\" if you want to integrate the remote branch with yours)\n\n",
              Str8Expand(up), (unsigned long long)ahead, (unsigned long long)behind);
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
    String8 s = Path_Show(arena, r, dir ? Str8Chop(p, 1) : p);
    return dir ? Str8Cat2(arena, s, Str8Lit("/")) : s;
}

void Status_PrintLong(Out *o, Repo *r, Head h, Status *st, b32 for_commit) {
    Arena *arena = o->arena;
    if (h.detached) OutF(o, "%sHEAD detached at %.*s%s\n", Out_Col(o, C_RED), Str8Expand(Hash_Short(arena, h.commit)), Out_Col(o, C_RESET));
    else OutF(o, "On branch %.*s\n", Str8Expand(h.branch));
    if (!h.detached && h.has_commit) print_tracking(o, r, h);
    if (!h.has_commit) OutF(o, "\nNo commits yet\n\n");

    if (st->staged.count) {
        OutF(o, "Changes to be committed:\n");
        if (!for_commit) OutF(o, h.has_commit ? "  (use \"gyt restore --staged <file>...\" to unstage)\n"
                                              : "  (use \"gyt rm --cached <file>...\" to unstage)\n");
        for (u64 i = 0; i < st->staged.count; i++) {
            Change *c = &st->staged.v[i];
            String8 p = c->kind == Ch_Ren ? Str8F(arena, "%.*s -> %.*s", Str8Expand(Path_Show(arena, r, c->a->path)), Str8Expand(Path_Show(arena, r, c->b->path)))
                                          : Path_Show(arena, r, Change_Path(c));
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
                 Str8Expand(Path_Show(arena, r, Change_Path(c))), Out_Col(o, C_RESET));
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
internal String8 Path_ShowShort(Arena *arena, Repo *r, String8 path) {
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
        String8 path = porcelain ? Path_QuoteEx(arena, Change_Path(any), b_true) : Path_ShowShort(arena, r, Change_Path(any));
        if (c <= 0 && a->kind == Ch_Ren) {
            String8 from = porcelain ? Path_QuoteEx(arena, a->a->path, b_true) : Path_ShowShort(arena, r, a->a->path);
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
        if (Arg_Is(a, "--")) { first_path = i + 1; break; }
        if (Arg_Is(a, "-s") || Arg_Is(a, "--short")) short_fmt = b_true;
        else if (Arg_Is(a, "--porcelain") || Arg_Is(a, "--porcelain=v1")) porcelain = b_true;
        else if (Arg_Is(a, "-b") || Arg_Is(a, "--branch")) branch = b_true;
        else if (Arg_Is(a, "-sb") || Arg_Is(a, "-bs")) short_fmt = branch = b_true;
        else if (Arg_Is(a, "-uall") || Arg_Is(a, "--untracked-files=all")) all_untracked = b_true;
        else if (Arg_Is(a, "-uno") || Arg_Is(a, "--untracked-files=no")) no_untracked = b_true;
        else if (Arg_Is(a, "-unormal") || Arg_Is(a, "--untracked-files=normal") || Arg_Is(a, "--long")) {}
        else if (a.size && a.str[0] == '-') OS_DieF("unknown option `%.*s'", Str8Expand(Str8Skip(a, a.size > 1 && a.str[1] == '-' ? 2 : 1)));
        else { first_path = i; break; }
    }
    Repo *r = Repo_OpenWork(arena);
    Pathspec ps = Pathspec_Make(arena, r, args + first_path, count - first_path);
    ScanOpts so = { .untracked = !no_untracked, .ps = &ps };
    WorkState ws = Repo_State(r, so);
    Status st = Status_Compute(arena, &ws, &ps, all_untracked);
    Head h = Repo_Head(r);
    Out o = Out_Make(arena, r);
    if (porcelain) o.color = b_false;
    if (short_fmt || porcelain) status_short(&o, r, h, &st, porcelain, branch);
    else Status_PrintLong(&o, r, h, &st, b_false);
    Out_Flush(&o);
    return 0;
}

/* "M\tpath" for local changes that survived a switch, like git */
void Status_PrintLocalChanges(Arena *arena, Repo *r) {
    ScanOpts so = { .untracked = b_false };
    WorkState ws = Repo_State(r, so);
    Status st = Status_Compute(arena, &ws, 0, b_false);
    u64 i = 0, j = 0;
    while (i < st.staged.count || j < st.unstaged.count) {
        Change *a = i < st.staged.count ? &st.staged.v[i] : 0, *b = j < st.unstaged.count ? &st.unstaged.v[j] : 0;
        i32 c = !a ? 1 : !b ? -1 : Str8Cmp(Change_Path(a), Change_Path(b));
        Change *x = c <= 0 ? a : b;
        char k = (char)(c <= 0 && a->kind != Ch_Mod ? a->kind : c >= 0 ? b->kind : 'M');
        OS_PrintF("%c\t%.*s\n", k, Str8Expand(Path_Show(arena, r, Change_Path(x))));
        if (c <= 0) i++;
        if (c >= 0) j++;
    }
}
