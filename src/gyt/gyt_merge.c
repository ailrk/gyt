#include "gyt.h"

#include <stdlib.h>  /* qsort */

/*
 * merge: fast-forward, or a three-way merge.
 *
 * Per path, with base = the merge base's version:
 *   one side changed it        take that side
 *   both made the same change  take it
 *   both changed a text file   merge the lines (Merge3); overlapping
 *                              edits become a conflict with markers
 *   both changed a binary file conflict: ours stays in the working tree
 *   one changed, one deleted   conflict: the changed version stays
 *
 * Without conflicts the merge commit is made right away. With conflicts
 * the clean part is staged, conflicted files are left in the working tree
 * (with markers where possible), and the state is saved in .gyt:
 *
 *   MERGE_HEAD        their commit (the second parent)
 *   MERGE_MSG         the message `gyt commit` will use
 *   MERGE_CONFLICTS   per unresolved path, base/ours/theirs versions:
 *                     "<side> <side> <side> <path>", a side being "-" or
 *                     "<f|x>:<manifest>:<content>:<size>"
 *
 * `gyt add`/`rm` mark paths resolved, `gyt commit` concludes once none are
 * left, `gyt merge --abort` puts everything back the way it was.
 */

/* ------------------------------------------------------------------ */
/* state files */

internal String8 state_path(Arena *arena, Repo *r, char const *name) { return Str8PathJoin(arena, r->dir, Str8C(name)); }

internal String8 side_encode(Arena *arena, FileRef *f) {
    if (!f) return Str8Lit("-");
    return Str8F(arena, "%c:%.*s:%.*s:%llu", f->exec ? 'x' : 'f', Str8Expand(HashToHex(arena, f->manifest)),
                 Str8Expand(HashToHex(arena, f->content)), (unsigned long long)f->size);
}

internal FileRef *side_decode(Arena *arena, String8 s, String8 path) {
    if (Str8Match(s, Str8Lit("-"))) return 0;
    FileRef *f = PushStruct(arena, FileRef);
    String8 mode = Str8Eat(&s, ':');
    f->exec = Str8Match(mode, Str8Lit("x"));
    if (!HashFromHex(Str8Eat(&s, ':'), &f->manifest) || !HashFromHex(Str8Eat(&s, ':'), &f->content)) {
        OS_Die(Str8Lit("corrupt .gyt/MERGE_CONFLICTS"));
    }
    f->size = Str8ToU64(s, 10);
    f->path = path;
    return f;
}

MergeState Merge_Load(Arena *arena, Repo *r) {
    MergeState ms = {0};
    String8 head = Str8Trim(OS_FileRead(arena, state_path(arena, r, "MERGE_HEAD")));
    ms.active = head.size && HashFromHex(head, &ms.theirs);
    if (ms.active) ms.msg = OS_FileRead(arena, state_path(arena, r, "MERGE_MSG"));
    /* conflicts can also come from stash apply or a rebase step (no MERGE_HEAD) */
    String8 text = OS_FileRead(arena, state_path(arena, r, "MERGE_CONFLICTS"));
    u64 lines = 0;
    for (usize i = 0; i < text.size; i++) lines += text.str[i] == '\n';
    ms.v = PushArray(arena, MergeConflict, lines + 1);
    while (text.size) {
        String8 line = Str8Eat(&text, '\n');
        String8 b = Str8Eat(&line, ' '), o = Str8Eat(&line, ' '), t = Str8Eat(&line, ' ');
        if (!line.size) continue;
        MergeConflict *c = &ms.v[ms.count++];
        c->path   = Str8Copy(arena, line);
        c->base   = side_decode(arena, b, c->path);
        c->ours   = side_decode(arena, o, c->path);
        c->theirs = side_decode(arena, t, c->path);
    }
    return ms;
}

internal void conflicts_save(Repo *r, MergeConflict *v, u64 n) {
    ArenaTemp t = ScratchGet(0, 0);
    String8List l = {0};
    for (u64 i = 0; i < n; i++) {
        Str8ListPushF(t.arena, &l, "%.*s %.*s %.*s %.*s\n", Str8Expand(side_encode(t.arena, v[i].base)),
                      Str8Expand(side_encode(t.arena, v[i].ours)), Str8Expand(side_encode(t.arena, v[i].theirs)), Str8Expand(v[i].path));
    }
    if (!OS_FileWriteAtomic(state_path(t.arena, r, "MERGE_CONFLICTS"), Str8ListJoin(t.arena, &l, Str8Lit("")), 0644)) {
        OS_Die(Str8Lit("cannot write .gyt/MERGE_CONFLICTS"));
    }
    ScratchRelease(t);
}

void Merge_Resolve(Repo *r, Pathspec *ps) {
    ArenaTemp t = ScratchGet(0, 0);
    MergeState ms = Merge_Load(t.arena, r);
    if (ms.count) {                               /* a merge's, or a rebase step's or stash apply's */
        u64 keep = 0;
        for (u64 i = 0; i < ms.count; i++) if (!Pathspec_Match(ps, ms.v[i].path)) ms.v[keep++] = ms.v[i];
        if (keep != ms.count) conflicts_save(r, ms.v, keep);
    }
    ScratchRelease(t);
}

void Merge_Clear(Repo *r) {
    ArenaTemp t = ScratchGet(0, 0);
    OS_FileDelete(state_path(t.arena, r, "MERGE_HEAD"));
    OS_FileDelete(state_path(t.arena, r, "MERGE_MSG"));
    OS_FileDelete(state_path(t.arena, r, "MERGE_CONFLICTS"));
    ScratchRelease(t);
}

/* ------------------------------------------------------------------ */
/* checkout --ours / --theirs: one side's version into the working tree */

i32 Merge_CheckoutSide(Repo *r, Pathspec *ps, b32 theirs) {
    Arena *arena = r->arena;
    MergeState ms = Merge_Load(arena, r);
    FileRef **writes = PushArrayNoZero(arena, FileRef*, ms.count + 1);
    u64 nw = 0, matched = 0;
    i32 rc = 0;
    for (u64 i = 0; i < ms.count; i++) {
        MergeConflict *c = &ms.v[i];
        if (!Pathspec_Match(ps, c->path)) continue;
        matched++;
        FileRef *side = theirs ? c->theirs : c->ours;
        if (!side) {
            OS_ErrorF("path '%.*s' does not have %s version", Str8Expand(Path_Show(arena, r, c->path)), theirs ? "their" : "our");
            rc = 1;
            continue;
        }
        writes[nw++] = side;
    }
    if (!matched) OS_Die(Str8Lit(ms.active ? "no conflicted path matches; --ours/--theirs only apply to unmerged paths"
                                           : "there is no merge in progress"));
    Worktree_Write(r, writes, nw);
    return rc;
}

/* ------------------------------------------------------------------ */
/* --abort: back to HEAD, keeping unrelated local changes */

internal i32 merge_abort(Arena *arena, Repo *r, MergeState *ms) {
    ScanOpts so = { .untracked = b_false };
    WorkState ws = Repo_State(r, so);
    u64 n;
    String8 *paths = FileList_UnionPaths(arena, ws.head, ws.index, (FileList){0}, &n);
    FileRef **writes = PushArrayNoZero(arena, FileRef*, n + ms->count + 1);
    String8 *removes = PushArrayNoZero(arena, String8, n + ms->count + 1);
    u64 nw = 0, nr = 0;
    String8List blocked = {0};
    for (u64 k = 0; k < n; k++) {
        String8 p = paths[k];
        FileRef *h = FileList_Find(ws.head, p), *ix = FileList_Find(ws.index, p), *w = FileList_Find(ws.work, p);
        b32 conflicted = b_false;
        for (u64 i = 0; i < ms->count && !conflicted; i++) conflicted = Str8Match(ms->v[i].path, p);
        if (File_SameOpt(ix, h) && !conflicted) continue;
        /* the merge staged this path; an unstaged edit on top would be lost */
        if (!conflicted && w && w->tracked && ix && !File_Same(w, ix)) { Str8ListPush(arena, &blocked, p); continue; }
        if (h) { FileRef *c = PushStruct(arena, FileRef); *c = *h; writes[nw++] = c; }
        else removes[nr++] = p;
    }
    /* deleted by us, changed by them: their version was left untracked */
    for (u64 i = 0; i < ms->count; i++) {
        if (!ms->v[i].ours && !FileList_Find(ws.head, ms->v[i].path)) removes[nr++] = ms->v[i].path;
    }
    if (blocked.node_count) {
        OS_ErrorF("Your local changes to the following files would be overwritten by merge --abort:");
        for (String8Node *nd = blocked.first; nd; nd = nd->next) OS_EPrintF("\t%.*s\n", Str8Expand(Path_Show(arena, r, nd->string)));
        OS_EPrintF("Please commit your changes or stash them first.\nAborting\n");
        return 128;
    }
    for (u64 k = 0; k < nr; k++) { Worktree_Remove(r, removes[k]); Index_Remove(r, removes[k]); }
    Worktree_Write(r, writes, nw);
    for (u64 k = 0; k < nw; k++) Index_Put(r, *writes[k]);
    r->index_dirty = b_true;
    Index_Save(r);
    Merge_Clear(r);
    return 0;
}

/* ------------------------------------------------------------------ */
/* content merge of one path */


typedef enum { Text_No, Text_Yes, Text_Sniff } TextRule;

/* the merge attribute decides first (-merge / merge=binary: never,
 * merge / merge=text: always), then diff's text detection */
internal TextRule merge_rule(Repo *r, String8 path) {
    AttrValue mv = Attr_Get(r, path, Str8Lit("merge"));
    if (mv.state == Attr_Unset || (mv.state == Attr_Value && Str8Match(mv.value, Str8Lit("binary")))) return Text_No;
    if (mv.state == Attr_Set || (mv.state == Attr_Value && Str8Match(mv.value, Str8Lit("text")))) return Text_Yes;
    return Text_Sniff;
}

/* merged bytes of a path both sides changed; false if it isn't text */
internal b32 merge_text(Arena *arena, Repo *r, String8 path, FileRef *b, FileRef *o, FileRef *t, MergeLabels *lb, Merge3Result *out) {
    TextRule rule = merge_rule(r, path);
    if (rule == Text_No) return b_false;
    Blob bb = b ? Blob_FromManifest(arena, r, b->manifest) : Blob_FromBytes(Str8(0, 0));
    Blob bo = Blob_FromManifest(arena, r, o->manifest), bt = Blob_FromManifest(arena, r, t->manifest);
    if (rule == Text_Sniff && !(Diff_IsText(arena, r, path, &bo, &bt) && Diff_IsText(arena, r, path, &bb, &bb))) return b_false;
    Merge3Opts opts = { lb->ours_label, lb->base_label, lb->theirs_label, lb->diff3 };
    *out = Merge3(arena, Blob_Read(arena, r, &bb, 0, bb.size), Blob_Read(arena, r, &bo, 0, bo.size),
                  Blob_Read(arena, r, &bt, 0, bt.size), &opts);
    return b_true;
}

/* ------------------------------------------------------------------ */
/* renames: a file renamed on one side and edited on the other merges at
 * the new name. Both sides' renames are found against the base (exact and
 * by similarity, as in diff); then the base and the other side are moved
 * to the new names before the per-path merge. Two cases can't be lined up
 * and are conflicts, as in git: renamed on one side and deleted on the
 * other (rename/delete), and renamed to two different names (rename/rename). */

typedef struct { String8 from, to; } RenPair;
typedef struct { RenPair *v; u64 count; } RenList;

internal int renpair_cmp(void const *x, void const *y) { return Str8Cmp(((RenPair const*)x)->from, ((RenPair const*)y)->from); }
internal int fileref_path_cmp(void const *x, void const *y) { return Str8Cmp(((FileRef const*)x)->path, ((FileRef const*)y)->path); }

internal RenList renames_from(Arena *arena, Repo *r, FileList base, FileList side) {
    Changes ch = Changes_Compute(arena, base, side, b_true, 0);
    Changes_Similar(arena, r, &ch, b_false, b_false);
    RenList l = {0};
    l.v = PushArrayNoZero(arena, RenPair, ch.count + 1);
    for (u64 i = 0; i < ch.count; i++) if (ch.v[i].kind == Ch_Ren) l.v[l.count++] = (RenPair){ ch.v[i].a->path, ch.v[i].b->path };
    qsort(l.v, l.count, sizeof(RenPair), renpair_cmp);
    return l;
}

internal String8 ren_target(RenList *l, String8 from) {
    u64 lo = 0, hi = l->count;
    while (lo < hi) {
        u64 mid = lo + (hi - lo) / 2;
        i32 c = Str8Cmp(l->v[mid].from, from);
        if (!c) return l->v[mid].to;
        if (c < 0) lo = mid + 1; else hi = mid;
    }
    return Str8(0, 0);
}

/* a list with entries moved: `moves` maps old path -> new path ("" drops it) */
typedef struct { String8 from, to; } Move;
internal FileList list_moved(Arena *arena, FileList l, Move *moves, u64 nmoves) {
    if (!nmoves) return l;
    FileList out = {0};
    out.v = PushArrayNoZero(arena, FileRef, l.count + 1);
    for (u64 i = 0; i < l.count; i++) {
        FileRef f = l.v[i];
        b32 dropped = b_false;
        for (u64 k = 0; k < nmoves; k++) {
            if (!Str8Match(moves[k].from, f.path)) continue;
            if (!moves[k].to.size) dropped = b_true; else f.path = moves[k].to;
            break;
        }
        if (!dropped) out.v[out.count++] = f;
    }
    qsort(out.v, out.count, sizeof(FileRef), fileref_path_cmp);
    return out;
}

typedef struct { String8 path; FileRef *base, *ours, *theirs; String8 report; } Forced;

/* ------------------------------------------------------------------ */
/* the three-way merge of trees, shared by merge, stash apply and rebase */

MergeLabels Merge_Labels(Arena *arena, Repo *r, String8 ours, String8 base, String8 theirs) {
    String8 style = Config_GetOr(arena, r, Str8Lit("merge.conflictstyle"), Str8Lit("merge"));
    MergeLabels lb = { ours, base, theirs, Str8Match(style, Str8Lit("diff3")) || Str8Match(style, Str8Lit("zdiff3")) };
    return lb;
}

TreeMerge Merge_Trees(Arena *arena, Repo *r, FileList base, b32 has_base, FileList ours_in, FileList theirs_in, MergeLabels *lb) {
    /* line renames up: move base and the other side to the renamed paths */
    FileList ours_l = ours_in, tf = theirs_in;
    Forced *forced = 0;
    u64 nforced = 0;
    if (has_base) {
        RenList ro = renames_from(arena, r, base, ours_in), rt = renames_from(arena, r, base, tf);
        Move *mb = PushArrayNoZero(arena, Move, ro.count + rt.count + 1);
        Move *mo = PushArrayNoZero(arena, Move, rt.count + 1), *mt = PushArrayNoZero(arena, Move, ro.count + 1);
        forced = PushArrayNoZero(arena, Forced, ro.count + rt.count + 1);
        u64 nb = 0, no = 0, nt = 0;
        for (u64 i = 0; i < base.count; i++) {
            String8 p = base.v[i].path, to_o = ren_target(&ro, p), to_t = ren_target(&rt, p);
            if (!to_o.size && !to_t.size) continue;
            FileRef *bf = &base.v[i];
            if (to_o.size && to_t.size) {
                if (Str8Match(to_o, to_t)) { mb[nb++] = (Move){ p, to_o }; continue; }
                mb[nb++] = (Move){ p, Str8Lit("") };
                String8 rep = Str8F(arena, "CONFLICT (rename/rename): %.*s renamed to %.*s in %.*s and to %.*s in %.*s.",
                                    Str8Expand(p), Str8Expand(to_o), Str8Expand(lb->ours_label), Str8Expand(to_t), Str8Expand(lb->theirs_label));
                forced[nforced++] = (Forced){ to_o, 0, FileList_Find(ours_in, to_o), 0, rep };     /* "added by us" */
                forced[nforced++] = (Forced){ to_t, 0, 0, FileList_Find(tf, to_t), Str8(0, 0) };   /* "added by them" */
                continue;
            }
            b32 by_ours = to_o.size != 0;
            String8 to = by_ours ? to_o : to_t;
            FileList other_side = by_ours ? tf : ours_in;
            if (!FileList_Find(other_side, p)) {               /* deleted there */
                mb[nb++] = (Move){ p, Str8Lit("") };
                String8 rep = by_ours ? Str8F(arena, "CONFLICT (rename/delete): %.*s renamed to %.*s in %.*s, but deleted in %.*s.",
                                              Str8Expand(p), Str8Expand(to), Str8Expand(lb->ours_label), Str8Expand(lb->theirs_label))
                                      : Str8F(arena, "CONFLICT (rename/delete): %.*s renamed to %.*s in %.*s, but deleted in %.*s.",
                                              Str8Expand(p), Str8Expand(to), Str8Expand(lb->theirs_label), Str8Expand(lb->ours_label));
                forced[nforced++] = (Forced){ to, bf, by_ours ? FileList_Find(ours_in, to) : 0, by_ours ? 0 : FileList_Find(tf, to), rep };
                continue;
            }
            if (FileList_Find(other_side, to)) continue;       /* the other side has its own file there: no lining up */
            mb[nb++] = (Move){ p, to };
            if (by_ours) mt[nt++] = (Move){ p, to }; else mo[no++] = (Move){ p, to };
        }
        base   = list_moved(arena, base, mb, nb);
        ours_l = list_moved(arena, ours_in, mo, no);
        tf     = list_moved(arena, tf, mt, nt);
    }

    u64 n;
    String8 *paths = FileList_UnionPaths(arena, base, ours_l, tf, &n);
    FileList merged = {0};
    merged.v = PushArrayNoZero(arena, FileRef, n + 1);
    MergeConflict *conf = PushArrayNoZero(arena, MergeConflict, n + 1);
    MarkerFile *markers = PushArrayNoZero(arena, MarkerFile, n + 1);
    FileRef **left_theirs = PushArrayNoZero(arena, FileRef*, n + 1);   /* deleted by us: their version goes in the tree */
    u64 nconf = 0, nmark = 0, nleft = 0;
    String8List report = {0};
    for (u64 k = 0; k < n; k++) {
        String8 p = paths[k];
        FileRef *b = FileList_Find(base, p), *ours = FileList_Find(ours_l, p), *th = FileList_Find(tf, p);
        Forced *fc = 0;
        for (u64 q = 0; q < nforced && !fc; q++) if (Str8Match(forced[q].path, p)) fc = &forced[q];
        if (fc) {                                               /* a rename conflict decided above */
            if (fc->report.size) Str8ListPush(arena, &report, fc->report);
            if (fc->ours) merged.v[merged.count++] = *fc->ours;
            else if (fc->theirs) left_theirs[nleft++] = fc->theirs;
            conf[nconf++] = (MergeConflict){ p, fc->base, fc->ours, fc->theirs };
            continue;
        }
        if (File_SameOpt(ours, th))   { if (ours) merged.v[merged.count++] = *ours; continue; }
        if (File_SameOpt(b, ours))    { if (th)   merged.v[merged.count++] = *th;   continue; }
        if (File_SameOpt(b, th))      { if (ours) merged.v[merged.count++] = *ours; continue; }

        String8 shown = Path_Quote(arena, p);
        if (ours && th) {
            /* the exec bit merges on its own: whoever changed it wins */
            b32 base_exec = b ? b->exec : ours->exec;
            b32 exec = ours->exec != base_exec ? ours->exec : th->exec;
            if (HashMatch(ours->content, th->content)) {        /* same bytes, only the mode differed */
                FileRef f = *ours; f.exec = exec;
                merged.v[merged.count++] = f;
                continue;
            }
            Merge3Result mr;
            if (merge_text(arena, r, p, b, ours, th, lb, &mr)) {
                Str8ListPushF(arena, &report, "Auto-merging %.*s", Str8Expand(shown));
                if (!mr.conflicts) {
                    merged.v[merged.count++] = Repo_StoreBytes(r, p, mr.text, exec);
                    continue;
                }
                Str8ListPushF(arena, &report, "CONFLICT (%s): Merge conflict in %.*s", b ? "content" : "add/add", Str8Expand(shown));
                markers[nmark++] = (MarkerFile){ p, mr.text, exec };
            } else {
                Str8ListPushF(arena, &report, "warning: Cannot merge binary files: %.*s (%.*s vs. %.*s)", Str8Expand(shown), Str8Expand(lb->ours_label), Str8Expand(lb->theirs_label));
                Str8ListPushF(arena, &report, "Auto-merging %.*s", Str8Expand(shown));
                Str8ListPushF(arena, &report, "CONFLICT (%s): Merge conflict in %.*s", b ? "content" : "add/add", Str8Expand(shown));
            }
        } else if (ours) {
            Str8ListPushF(arena, &report, "CONFLICT (modify/delete): %.*s deleted in %.*s and modified in %.*s.  Version %.*s of %.*s left in tree.",
                          Str8Expand(shown), Str8Expand(lb->theirs_label), Str8Expand(lb->ours_label), Str8Expand(lb->ours_label), Str8Expand(shown));
        } else {
            Str8ListPushF(arena, &report, "CONFLICT (modify/delete): %.*s deleted in %.*s and modified in %.*s.  Version %.*s of %.*s left in tree.",
                          Str8Expand(shown), Str8Expand(lb->ours_label), Str8Expand(lb->theirs_label), Str8Expand(lb->theirs_label), Str8Expand(shown));
            left_theirs[nleft++] = th;
        }
        /* the index keeps ours for now; the conflict remembers all three */
        if (ours) merged.v[merged.count++] = *ours;
        conf[nconf++] = (MergeConflict){ p, b, ours, th };
    }

    TreeMerge tm = { merged, conf, nconf, markers, nmark, left_theirs, nleft, report };
    return tm;
}

/* puts a merge result in the index and working tree: ws->head is what the
 * index and tree are taken to hold now (HEAD, or the index for stash
 * apply). False, with nothing touched, if local changes are in the way. */
b32 Merge_ApplyToWorktree(Arena *arena, Repo *r, WorkState *ws, TreeMerge *tm) {
    MergeConflict *conf = tm->conf;
    u64 nconf = tm->nconf;
    /* conflicted files get rewritten: they must not carry local edits */
    String8List blocked = {0}, untracked = {0};
    for (u64 i = 0; i < nconf; i++) {
        FileRef *w = FileList_Find(ws->work, conf[i].path), *ix = FileList_Find(ws->index, conf[i].path);
        if (conf[i].ours && w && w->tracked && ix && !File_Same(w, ix)) Str8ListPush(arena, &blocked, conf[i].path);
        if (!conf[i].ours && w && !w->tracked && !w->ignored) Str8ListPush(arena, &untracked, conf[i].path);
    }
    if (blocked.node_count || untracked.node_count) {
        if (blocked.node_count) OS_ErrorF("Your local changes to the following files would be overwritten by merge:");
        else OS_ErrorF("The following untracked working tree files would be overwritten by merge:");
        for (String8Node *nd = (blocked.node_count ? blocked : untracked).first; nd; nd = nd->next) {
            OS_EPrintF("\t%.*s\n", Str8Expand(Path_Show(arena, r, nd->string)));
        }
        OS_EPrintF(blocked.node_count ? "Please commit your changes or stash them before you merge.\nAborting\n"
                                      : "Please move or remove them before you merge.\nAborting\n");
        return b_false;
    }
    if (!Worktree_MoveTo(r, ws, tm->merged, b_false, Move_Merge)) return b_false;
    for (u64 i = 0; i < tm->nmark; i++) {
        String8 abs = Str8PathJoin(arena, r->root, tm->markers[i].path);
        if (!OS_FileWriteAtomic(abs, tm->markers[i].text, tm->markers[i].exec ? 0755 : 0644)) OS_DieF("cannot write %.*s", Str8Expand(abs));
    }
    Worktree_Write(r, tm->left_theirs, tm->nleft);
    if (tm->nconf) conflicts_save(r, tm->conf, tm->nconf);
    return b_true;
}

/* ------------------------------------------------------------------ */
/* the command */


i32 Cmd_Merge(Arena *arena, String8 *args, u32 count) {
    b32 ff_only = b_false, no_ff = b_false, abort = b_false, cont = b_false, quiet = b_false;
    String8 msg = {0}, other = {0};
    for (u32 i = 0; i < count; i++) {
        String8 a = args[i];
        if (Arg_Is(a, "--ff-only")) ff_only = b_true;
        else if (Arg_Is(a, "--no-ff")) no_ff = b_true;
        else if (Arg_Is(a, "--abort")) abort = b_true;
        else if (Arg_Is(a, "--continue")) cont = b_true;
        else if (Arg_Is(a, "--ff") || Arg_Is(a, "--no-edit") || Arg_Is(a, "--edit")) {}
        else if (Arg_Is(a, "-q") || Arg_Is(a, "--quiet")) quiet = b_true;
        else if (Arg_Is(a, "-m") && i + 1 < count) msg = args[++i];
        else if (a.size && a.str[0] == '-') OS_DieF("unknown option '%.*s'", Str8Expand(a));
        else other = a;
    }
    Repo *r = Repo_OpenWork(arena);
    MergeState ms = Merge_Load(arena, r);
    if (abort) {
        if (!ms.active) OS_Die(Str8Lit("There is no merge to abort (MERGE_HEAD missing)."));
        return merge_abort(arena, r, &ms);
    }
    if (cont) {
        if (!ms.active) OS_Die(Str8Lit("There is no merge in progress (MERGE_HEAD missing)."));
        String8 cargs[1] = { Str8Lit("--no-edit") };
        return Cmd_Commit(arena, cargs, 1);
    }
    if (ms.active) OS_Die(Str8Lit("You have not concluded your merge (MERGE_HEAD exists).\n"
                                  "Please, commit your changes before you merge."));
    if (ms.count) OS_Die(Str8Lit("Merging is not possible because you have unmerged files."));
    if (!other.size) OS_Die(Str8Lit("No remote for the current branch."));
    Head h = Repo_Head(r);
    Hash theirs = Repo_Resolve(r, other);
    if (!h.has_commit) OS_Die(Str8Lit("merging into an unborn branch is not supported"));
    if (Repo_IsAncestor(r, theirs, h.commit)) { if (!quiet) OS_PrintF("Already up to date.\n"); return 0; }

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
        Repo_SetReflogMsg(r, Str8F(arena, "merge %.*s: Fast-forward", Str8Expand(other)));
        if (h.detached) Repo_SetHeadDetached(r, theirs); else Repo_WriteBranch(r, h.branch, theirs);
        DiffOpts opts = { .stat = b_true };
        Changes ch = Changes_Compute(arena, ws.head, tf, b_true, 0);
        Changes_Similar(arena, r, &ch, b_false, b_false);
        Diff_Render(&o, r, ch, &opts);
        if (!quiet) Out_Flush(&o);
        return 0;
    }
    if (ff_only) OS_Die(Str8Lit("Not possible to fast-forward, aborting."));

    Hash base_id = {0};
    FileList base = {0};
    b32 has_base = Repo_MergeBase(r, h.commit, theirs, &base_id);
    if (has_base) base = Repo_CommitFiles(r, base_id);

    FileList tf_orig = tf;
    MergeLabels lb = Merge_Labels(arena, r, Str8Lit("HEAD"), has_base ? Hash_Short(arena, base_id) : Str8Lit("empty tree"), other);
    TreeMerge tm = Merge_Trees(arena, r, base, has_base, ws.head, tf_orig, &lb);
    if (!Merge_ApplyToWorktree(arena, r, &ws, &tm)) return 2;
    for (String8Node *nd = tm.report.first; nd; nd = nd->next) OutF(&o, "%.*s\n", Str8Expand(nd->string));

    String8 subject = msg.size ? Message_Clean(arena, msg, b_false)
                               : Str8F(arena, "Merge %s '%.*s'\n", Repo_ReadBranch(r, other, &base_id) ? "branch" : "commit", Str8Expand(other));
    if (tm.nconf) {
        String8List m = {0};
        Str8ListPush(arena, &m, subject);
        Str8ListPush(arena, &m, Str8Lit("\n# Conflicts:\n"));
        for (u64 i = 0; i < tm.nconf; i++) Str8ListPushF(arena, &m, "#\t%.*s\n", Str8Expand(tm.conf[i].path));
        OS_FileWriteAtomic(state_path(arena, r, "MERGE_MSG"), Str8ListJoin(arena, &m, Str8Lit("")), 0644);
        OS_FileWriteAtomic(state_path(arena, r, "MERGE_HEAD"), Str8F(arena, "%.*s\n", Str8Expand(HashToHex(arena, theirs))), 0644);
        OutF(&o, "Automatic merge failed; fix conflicts and then commit the result.\n");
        if (!quiet) Out_Flush(&o);
        return 1;
    }

    Hash parents[2] = { h.commit, theirs };
    Commit c = {0};
    c.tree         = Repo_BuildTree(r, r->index);
    c.parents      = parents;
    c.parent_count = 2;
    c.author       = Config_Ident(arena, r, b_false);
    c.committer    = Config_Ident(arena, r, b_true);
    c.message      = subject;
    Hash id = Store_Put(r, Obj_Commit, Commit_Encode(arena, &c));
    Repo_SetReflogMsg(r, Str8F(arena, "merge %.*s: Merge made by the 'gyt' strategy.", Str8Expand(other)));
    if (h.detached) Repo_SetHeadDetached(r, id); else Repo_WriteBranch(r, h.branch, id);
    OutF(&o, "Merge made by the 'gyt' strategy.\n");
    DiffOpts opts = { .stat = b_true };
    Changes ch = Changes_Compute(arena, ws.head, tm.merged, b_true, 0);
    Changes_Similar(arena, r, &ch, b_false, b_false);
    Diff_Render(&o, r, ch, &opts);
    if (!quiet) Out_Flush(&o);
    return 0;
}
