#include "gyt.h"

/*
 * Sparse checkout, like git's cone mode: only some directories are in the
 * working tree. With a partial clone, only their contents are downloaded.
 *
 *   gyt sparse-checkout set <dir>...    exactly these (and the top level)
 *   gyt sparse-checkout add <dir>...
 *   gyt sparse-checkout list | disable
 *   gyt clone --sparse ...              start with the top level only
 *
 * The set is .gyt/info/sparse-checkout, one directory per line; it applies
 * while core.sparsecheckout is true. Included: files at the top level, every
 * file under a listed directory, and the files directly inside the parents
 * of a listed directory (so "a/b" brings a's own files too, as in git).
 *
 * Files outside the set stay in the index and in commits; they just aren't
 * written out. Everything that compares the index with the working tree
 * sees them as present and unchanged (Repo_State fills them in), so they
 * never show as deleted, and checkouts update them in the index only.
 */

typedef struct SparseSet { String8 *dirs; u64 count; b32 on; } SparseSet;

internal String8 sparse_file(Arena *arena, Repo *r) { return Str8PathJoin(arena, r->dir, Str8Lit("info/sparse-checkout")); }

internal SparseSet *sparse_load(Repo *r) {
    if (r->sparse) return r->sparse;
    SparseSet *s = PushStruct(r->arena, SparseSet);
    s->on = Config_Bool(r->arena, r, Str8Lit("core.sparsecheckout"), b_false);
    if (s->on) {
        String8 text = OS_FileRead(r->arena, sparse_file(r->arena, r));
        u64 lines = 1;
        for (usize i = 0; i < text.size; i++) lines += text.str[i] == '\n';
        s->dirs = PushArrayNoZero(r->arena, String8, lines);
        while (text.size) {
            String8 d = Str8Trim(Str8Eat(&text, '\n'));
            while (d.size && d.str[0] == '/') d = Str8Skip(d, 1);
            while (d.size && d.str[d.size - 1] == '/') d = Str8Chop(d, 1);
            if (d.size && d.str[0] != '#') s->dirs[s->count++] = d;
        }
    }
    r->sparse = s;
    return s;
}

b32 Sparse_On(Repo *r) { return sparse_load(r)->on; }

b32 Sparse_Includes(Repo *r, String8 path) {
    SparseSet *s = sparse_load(r);
    if (!s->on) return b_true;
    usize slash = Str8FindByteRev(path, '/');
    if (slash == STR8_NOT_FOUND) return b_true;                       /* top level */
    String8 parent = Str8Prefix(path, slash);
    for (u64 i = 0; i < s->count; i++) {
        String8 d = s->dirs[i];
        if (Str8HasPrefix(path, d) && path.size > d.size && path.str[d.size] == '/') return b_true;   /* under d */
        if (Str8HasPrefix(d, parent) && d.size > parent.size && d.str[parent.size] == '/') return b_true;   /* in a parent of d */
    }
    return b_false;
}

/* bring the working tree in line with the set: write what's now included
 * (from the index), remove what's now excluded if it has no local changes */
internal i32 sparse_reapply(Arena *arena, Repo *r) {
    r->sparse = 0;                                  /* reload */
    ScanOpts so = { .untracked = b_false };
    WorkState ws = Repo_State(r, so);
    FileRef **writes = PushArrayNoZero(arena, FileRef*, ws.index.count + 1);
    u64 nw = 0, kept = 0;
    for (u64 i = 0; i < ws.index.count; i++) {
        FileRef *ix = &ws.index.v[i];
        String8 abs = Str8PathJoin(arena, r->root, ix->path);
        b32 on_disk = OS_StatPath(abs).kind == OS_Kind_File;
        if (Sparse_Includes(r, ix->path)) {
            if (!on_disk) { FileRef *c = PushStruct(arena, FileRef); *c = *ix; writes[nw++] = c; }
        } else if (on_disk) {
            FileRef *w = FileList_Find(ws.work, ix->path);
            if (w && File_Same(w, ix)) Worktree_Remove(r, ix->path);
            else { kept++; OS_EPrintF("warning: %.*s has local changes; left in place\n", Str8Expand(Path_Show(arena, r, ix->path))); }
        }
    }
    Worktree_Write(r, writes, nw);
    Index_Load(r);
    for (u64 i = 0; i < nw; i++) {                  /* fresh stat info for what was written */
        FileRef *ix = FileList_Find(r->index, writes[i]->path);
        if (ix && File_Same(ix, writes[i])) { ix->size = writes[i]->size; ix->mtime_ns = writes[i]->mtime_ns; ix->statfp = writes[i]->statfp; r->index_dirty = b_true; }
    }
    Index_Save(r);
    return kept ? 1 : 0;
}

internal void sparse_write(Arena *arena, Repo *r, String8List *dirs, b32 on) {
    String8List l = {0};
    for (String8Node *n = dirs->first; n; n = n->next) Str8ListPushF(arena, &l, "%.*s\n", Str8Expand(n->string));
    OS_MkDirP(Str8PathJoin(arena, r->dir, Str8Lit("info")));
    if (!OS_FileWriteAtomic(sparse_file(arena, r), Str8ListJoin(arena, &l, Str8Lit("")), 0644)) OS_Die(Str8Lit("cannot write .gyt/info/sparse-checkout"));
    Config_Set(arena, Str8PathJoin(arena, r->dir, Str8Lit("config")), Str8Lit("core.sparsecheckout"), on ? Str8Lit("true") : Str8Lit("false"));
}

/* for clone --sparse: on, with the top level only, before the first checkout */
void Sparse_Init(Arena *arena, Repo *r) {
    String8List none = {0};
    sparse_write(arena, r, &none, b_true);
    r->sparse = 0;
}

internal String8 sparse_dir_arg(Arena *arena, Repo *r, String8 a) {
    String8 d = Repo_UserPath(arena, r, a);
    while (d.size && d.str[d.size - 1] == '/') d = Str8Chop(d, 1);
    return d;
}

i32 Cmd_SparseCheckout(Arena *arena, String8 *args, u32 count) {
    if (!count) OS_Die(Str8Lit("usage: gyt sparse-checkout (set | add | list | init | disable) [<dir>...]"));
    String8 sub = args[0];
    Repo *r = Repo_OpenWork(arena);
    SparseSet *cur = sparse_load(r);
    if (Arg_Is(sub, "list")) {
        if (!cur->on) OS_Die(Str8Lit("this worktree is not sparse"));
        for (u64 i = 0; i < cur->count; i++) OS_PrintF("%.*s\n", Str8Expand(cur->dirs[i]));
        return 0;
    }
    if (Arg_Is(sub, "disable")) {
        String8List keep = {0};
        for (u64 i = 0; i < cur->count; i++) Str8ListPush(arena, &keep, cur->dirs[i]);
        sparse_write(arena, r, &keep, b_false);
        return sparse_reapply(arena, r);
    }
    String8List dirs = {0};
    if (Arg_Is(sub, "add")) for (u64 i = 0; i < cur->count; i++) Str8ListPush(arena, &dirs, cur->dirs[i]);
    else if (!Arg_Is(sub, "set") && !Arg_Is(sub, "init")) OS_DieF("unknown subcommand: %.*s", Str8Expand(sub));
    for (u32 i = 1; i < count; i++) {
        if (args[i].size && args[i].str[0] == '-') { if (Arg_Is(args[i], "--cone")) continue; OS_DieF("unknown option '%.*s'", Str8Expand(args[i])); }
        String8 d = sparse_dir_arg(arena, r, args[i]);
        b32 dup = b_false;
        for (String8Node *n = dirs.first; n; n = n->next) dup |= Str8Match(n->string, d);
        if (d.size && !dup) Str8ListPush(arena, &dirs, d);
    }
    sparse_write(arena, r, &dirs, b_true);
    return sparse_reapply(arena, r);
}

/* status: "You are in a sparse checkout with 12% of tracked files present." */
u32 Sparse_PercentPresent(Repo *r, FileList index) {
    if (!Sparse_On(r) || !index.count) return 100;
    u64 in = 0;
    for (u64 i = 0; i < index.count; i++) in += Sparse_Includes(r, index.v[i].path);
    return (u32)(in * 100 / index.count);
}
