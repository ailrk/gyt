#include "gyt.h"

#include <string.h>  /* strcmp */

/*
 * File locking, for files nobody can merge (images, scenes, binaries),
 * like git-lfs locks but part of the server.
 *
 *   gyt lock <path>...                  take the lock (or say who has it)
 *   gyt unlock [--force] <path>...      give it back (--force: someone else's)
 *   gyt locks [--mine] [--remote <r>]   list them
 *
 * The server keeps the locks of a repository in its `locks` file, one per
 * line: id, path, owner key, owner, time (tab separated), and changes it
 * only while holding `locks.lock`. The owner key is the authenticated user
 * when the server has one (REMOTE_USER behind an HTTPS server), else the
 * email the client sends: without authentication locks are cooperative.
 *
 * A push is refused if one of the commits it brings changes a file that
 * someone else has locked. Files with the `lockable` attribute are checked
 * out read-only unless this clone holds their lock (kept in
 * .gyt/info/locks); taking a lock makes the file writable, giving it back
 * makes it read-only again.
 *
 * Requests (an 'M' message, the reply is one too):
 *   locks\nop lock|unlock|list\nident <Name> <email>\n[force\n](path <p>\n)*
 *   reply lines: "ok\t<path>\t<id>\t<owner>\t<unix time>" or "err\t<path>\t<why>"
 */

typedef struct { String8 id, path, key, owner; i64 time; } Lock;
typedef struct { Lock *v; u64 count; } LockList;

/* ------------------------------------------------------------------ */
/* the server's store */

internal String8 locks_path(Arena *arena, Repo *r) { return Str8PathJoin(arena, r->dir, Str8Lit("locks")); }

internal LockList locks_load(Arena *arena, Repo *r) {
    LockList l = {0};
    String8 text = OS_FileRead(arena, locks_path(arena, r));
    u64 lines = 0;
    for (usize i = 0; i < text.size; i++) lines += text.str[i] == '\n';
    l.v = PushArrayNoZero(arena, Lock, lines + 1);
    while (text.size) {
        String8 line = Str8Eat(&text, '\n');
        Lock k = {0};
        k.id = Str8Eat(&line, '\t'); k.path = Str8Eat(&line, '\t'); k.key = Str8Eat(&line, '\t'); k.owner = Str8Eat(&line, '\t');
        k.time = Str8ToI64(line);
        if (k.id.size && k.path.size) l.v[l.count++] = k;
    }
    return l;
}

internal void locks_save(Arena *arena, Repo *r, LockList *l) {
    String8List out = {0};
    for (u64 i = 0; i < l->count; i++) {
        Lock *k = &l->v[i];
        Str8ListPushF(arena, &out, "%.*s\t%.*s\t%.*s\t%.*s\t%lld\n", Str8Expand(k->id), Str8Expand(k->path), Str8Expand(k->key),
                      Str8Expand(k->owner), (long long)k->time);
    }
    if (!OS_FileWriteAtomic(locks_path(arena, r), Str8ListJoin(arena, &out, Str8Lit("")), 0644)) OS_Die(Str8Lit("cannot write the locks file"));
}

/* one writer at a time; a few seconds of patience */
internal b32 store_lock(Arena *arena, Repo *r) {
    String8 p = Str8Cat2(arena, locks_path(arena, r), Str8Lit(".lock"));
    for (u32 attempt = 0; attempt < 200; attempt++) {
        i32 fd = OS_FileCreateExclusive(p, 0644);
        if (fd >= 0) { OS_Close(fd); return b_true; }
        OS_SleepMs(20);
    }
    return b_false;
}
internal void store_unlock(Arena *arena, Repo *r) { OS_FileDelete(Str8Cat2(arena, locks_path(arena, r), Str8Lit(".lock"))); }

internal Lock *find_lock(LockList *l, String8 path) {
    for (u64 i = 0; i < l->count; i++) if (Str8Match(l->v[i].path, path)) return &l->v[i];
    return 0;
}

/* "Name <email>" -> email; the key when there's no authenticated user */
internal String8 ident_key(String8 ident) {
    usize lt = Str8FindByteRev(ident, '<'), gt = Str8FindByteRev(ident, '>');
    return lt != STR8_NOT_FOUND && gt != STR8_NOT_FOUND && gt > lt ? Str8Substr(ident, lt + 1, gt) : Str8Trim(ident);
}

internal String8 clean_field(Arena *arena, String8 s) {          /* no tabs or newlines in the store */
    u8 *p = (u8*)ArenaPushAligned(arena, s.size + 1, 1);
    for (usize i = 0; i < s.size; i++) p[i] = s.str[i] == '\t' || s.str[i] == '\n' ? ' ' : s.str[i];
    return Str8(p, s.size);
}

String8 Locks_Serve(Arena *arena, Repo *r, String8 msg, String8 auth_user, b32 may_write) {
    String8 op = {0}, ident = {0};
    b32 force = b_false;
    String8List paths = {0};
    for (String8 rest = msg; rest.size;) {
        String8 line = Str8Eat(&rest, '\n');
        if (Str8HasPrefix(line, Str8Lit("op "))) op = Str8Skip(line, 3);
        else if (Str8HasPrefix(line, Str8Lit("ident "))) ident = clean_field(arena, Str8Skip(line, 6));
        else if (Str8HasPrefix(line, Str8Lit("path "))) Str8ListPush(arena, &paths, clean_field(arena, Str8Skip(line, 5)));
        else if (Str8Match(line, Str8Lit("force"))) force = b_true;
    }
    String8 key = auth_user.size ? clean_field(arena, auth_user) : ident_key(ident);
    String8 owner = auth_user.size ? (ident.size ? Str8F(arena, "%.*s (%.*s)", Str8Expand(ident), Str8Expand(key)) : key) : ident;
    String8List out = {0};
    if (Str8Match(op, Str8Lit("list"))) {
        LockList l = locks_load(arena, r);
        Str8ListPushF(arena, &out, "you\t-\t%.*s\n", Str8Expand(key));   /* who the server takes you for */
        for (u64 i = 0; i < l.count; i++) {
            Lock *k = &l.v[i];
            b32 want = !paths.first;
            for (String8Node *n = paths.first; n && !want; n = n->next) want = Str8Match(n->string, k->path);
            if (want) Str8ListPushF(arena, &out, "ok\t%.*s\t%.*s\t%.*s\t%lld\t%.*s\n", Str8Expand(k->path), Str8Expand(k->id), Str8Expand(k->owner),
                                    (long long)k->time, Str8Expand(k->key));
        }
        return Str8ListJoin(arena, &out, Str8Lit(""));
    }
    if (!Str8Match(op, Str8Lit("lock")) && !Str8Match(op, Str8Lit("unlock"))) return Str8Lit("err\t-\tunknown lock request\n");
    if (!may_write) return Str8Lit("err\t-\tlocking needs push access to this repository (log in, or the server is read-only)\n");
    if (!key.size) return Str8Lit("err\t-\tno identity: set user.email\n");
    if (!store_lock(arena, r)) return Str8Lit("err\t-\tthe locks are busy; try again\n");
    LockList l = locks_load(arena, r);
    Lock *grown = PushArrayNoZero(arena, Lock, l.count + paths.node_count + 1);
    MemCopy(grown, l.v, sizeof(Lock) * l.count);
    l.v = grown;
    i64 now = OS_TimeUnix();
    b32 changed = b_false;
    for (String8Node *n = paths.first; n; n = n->next) {
        String8 p = n->string;
        Lock *k = find_lock(&l, p);
        if (Str8Match(op, Str8Lit("lock"))) {
            if (k && !Str8Match(k->key, key)) { Str8ListPushF(arena, &out, "err\t%.*s\tlocked by %.*s\n", Str8Expand(p), Str8Expand(k->owner)); continue; }
            if (!k) {
                k = &l.v[l.count++];
                ArenaTemp t = ScratchGet(&arena, 1);
                Hash h = HashBytes(Str8F(t.arena, "%.*s\n%.*s\n%lld\n%d", Str8Expand(p), Str8Expand(key), (long long)now, OS_GetPid()));
                k->id = Str8Copy(arena, Str8Prefix(HashToHex(t.arena, h), 16));
                ScratchRelease(t);
                k->path = p; k->key = key; k->owner = owner; k->time = now;
                changed = b_true;
            }
            Str8ListPushF(arena, &out, "ok\t%.*s\t%.*s\t%.*s\t%lld\n", Str8Expand(p), Str8Expand(k->id), Str8Expand(k->owner), (long long)k->time);
        } else {
            if (!k) { Str8ListPushF(arena, &out, "err\t%.*s\tnot locked\n", Str8Expand(p)); continue; }
            if (!Str8Match(k->key, key) && !force) {
                Str8ListPushF(arena, &out, "err\t%.*s\tlocked by %.*s (use --force to break it)\n", Str8Expand(p), Str8Expand(k->owner));
                continue;
            }
            Str8ListPushF(arena, &out, "ok\t%.*s\t%.*s\t%.*s\t%lld\n", Str8Expand(p), Str8Expand(k->id), Str8Expand(k->owner), (long long)k->time);
            *k = l.v[--l.count];
            changed = b_true;
        }
    }
    if (changed) locks_save(arena, r, &l);
    store_unlock(arena, r);
    return Str8ListJoin(arena, &out, Str8Lit(""));
}

/* a push: does any commit it brings change a file someone else has locked?
 * The commits are those reachable from neu but not from what the server
 * had (have). Returns the reason to refuse, or empty. */
String8 Locks_CheckPush(Arena *arena, Repo *r, Hash neu, Hash *have, u64 nhave, String8 pusher_key) {
    LockList l = locks_load(arena, r);
    u64 others = 0;
    for (u64 i = 0; i < l.count; i++) others += !Str8Match(l.v[i].key, pusher_key);
    if (!others || HashIsZero(neu)) return Str8(0, 0);
    HashSet hidden = HashSetMake(arena, 1024), seen = HashSetMake(arena, 1024);
    u64 cap = 256, top = 0;
    Hash *stack = PushArrayNoZero(arena, Hash, cap);
    for (u64 i = 0; i < nhave; i++) {
        if (!Store_Exists(r, have[i])) continue;
        if (top == cap) { Hash *b = PushArrayNoZero(arena, Hash, cap * 2); MemCopy(b, stack, sizeof(Hash) * top); stack = b; cap *= 2; }
        stack[top++] = have[i];
    }
    while (top) {                                       /* what the server already had */
        Hash id = stack[--top];
        if (!HashSetInsert(arena, &hidden, id)) continue;
        Commit c = Repo_ReadCommit(arena, r, id);
        for (u32 k = 0; k < c.parent_count; k++) {
            if (top == cap) { Hash *b = PushArrayNoZero(arena, Hash, cap * 2); MemCopy(b, stack, sizeof(Hash) * top); stack = b; cap *= 2; }
            stack[top++] = c.parents[k];
        }
    }
    if (top == cap) { Hash *b = PushArrayNoZero(arena, Hash, cap * 2); MemCopy(b, stack, sizeof(Hash) * top); stack = b; cap *= 2; }
    stack[top++] = neu;
    u64 walked = 0;
    while (top && walked < 100000) {
        Hash id = stack[--top];
        if (HashSetHas(&hidden, id) || !HashSetInsert(arena, &seen, id)) continue;
        walked++;
        ArenaTemp t = ScratchGet(&arena, 1);
        Commit c = Repo_ReadCommit(t.arena, r, id);
        FileList before = c.parent_count ? Repo_CommitFiles(r, c.parents[0]) : (FileList){0};
        FileList after = Repo_FlattenTree(r, c.tree);
        Changes ch = Changes_Compute(t.arena, before, after, b_false, 0);
        for (u64 i = 0; i < ch.count; i++) {
            Lock *k = find_lock(&l, Change_Path(&ch.v[i]));
            if (k && !Str8Match(k->key, pusher_key)) {
                String8 why = Str8F(arena, "locked: %.*s is locked by %.*s", Str8Expand(k->path), Str8Expand(k->owner));
                ScratchRelease(t);
                return why;
            }
        }
        for (u32 k = 0; k < c.parent_count; k++) {
            if (top == cap) { Hash *b = PushArrayNoZero(arena, Hash, cap * 2); MemCopy(b, stack, sizeof(Hash) * top); stack = b; cap *= 2; }
            stack[top++] = c.parents[k];
        }
        ScratchRelease(t);
    }
    return Str8(0, 0);
}

/* ------------------------------------------------------------------ */
/* the client: this clone's own locks, read-only lockable files */

internal String8 mine_path(Arena *arena, Repo *r) { return Str8PathJoin(arena, r->dir, Str8Lit("info/locks")); }

internal String8List mine_load(Arena *arena, Repo *r) {
    String8List l = {0};
    String8 text = OS_FileRead(arena, mine_path(arena, r));
    while (text.size) { String8 p = Str8Eat(&text, '\n'); if (p.size) Str8ListPush(arena, &l, p); }
    return l;
}

internal void mine_save(Arena *arena, Repo *r, String8List *l) {
    String8List out = {0};
    for (String8Node *n = l->first; n; n = n->next) Str8ListPushF(arena, &out, "%.*s\n", Str8Expand(n->string));
    OS_MkDirP(Str8PathJoin(arena, r->dir, Str8Lit("info")));
    OS_FileWriteAtomic(mine_path(arena, r), Str8ListJoin(arena, &out, Str8Lit("")), 0644);
}

b32 Lock_HeldHere(Repo *r, String8 path) {
    ArenaTemp t = ScratchGet(0, 0);
    String8List l = mine_load(t.arena, r);
    b32 held = b_false;
    for (String8Node *n = l.first; n && !held; n = n->next) held = Str8Match(n->string, path);
    ScratchRelease(t);
    return held;
}

/* the mode to write a file with: lockable files are read-only unless held */
u32 Lock_FileMode(Repo *r, String8 path, b32 exec) {
    u32 mode = exec ? 0755 : 0644;
    AttrValue a = Attr_Get(r, path, Str8Lit("lockable"));
    if (a.state == Attr_Set && !Lock_HeldHere(r, path)) mode &= ~0222u;
    return mode;
}

internal void set_writable(Arena *arena, Repo *r, String8 path, b32 writable) {
    String8 abs = Str8PathJoin(arena, r->root, path);
    OS_Stat st = OS_StatPath(abs);
    if (st.kind != OS_Kind_File) return;
    u32 mode = st.mode;
    if (writable) mode |= 0200; else if (Attr_Get(r, path, Str8Lit("lockable")).state == Attr_Set) mode &= ~0222u;
    OS_Chmod(abs, mode);
}

/* a configured remote's URL, or a URL given directly (as push takes either) */
internal String8 remote_url(Arena *arena, Repo *r, String8 remote) {
    String8 url;
    if (Config_Get(arena, r, Str8F(arena, "remote.%.*s.url", Str8Expand(remote)), &url)) return url;
    if (Str8FindByte(remote, '/') != STR8_NOT_FOUND || Str8FindByte(remote, ':') != STR8_NOT_FOUND) return remote;
    OS_DieF("'%.*s' is not a configured remote", Str8Expand(remote));
}

internal String8 ago(Arena *arena, i64 t) {
    i64 d = OS_TimeUnix() - t;
    if (d < 60) return Str8Lit("just now");
    if (d < 3600) return Str8F(arena, "%lld minutes ago", (long long)(d / 60));
    if (d < 86400) return Str8F(arena, "%lld hours ago", (long long)(d / 3600));
    return Str8F(arena, "%lld days ago", (long long)(d / 86400));
}

internal i32 lock_cmd(Arena *arena, String8 *args, u32 count, char const *op) {
    String8 remote = {0};
    b32 force = b_false, mine = b_false;
    String8List paths = {0};
    Repo *r = Repo_OpenWork(arena);
    for (u32 i = 0; i < count; i++) {
        String8 a = args[i];
        if ((Arg_Is(a, "--remote") || Arg_Is(a, "-r")) && i + 1 < count) remote = args[++i];
        else if (Str8HasPrefix(a, Str8Lit("--remote="))) remote = Str8Skip(a, 9);
        else if (Arg_Is(a, "-f") || Arg_Is(a, "--force")) force = b_true;
        else if (Arg_Is(a, "--mine")) mine = b_true;
        else if (a.size > 1 && a.str[0] == '-') OS_DieF("unknown option '%.*s'", Str8Expand(a));
        else Str8ListPush(arena, &paths, Repo_UserPath(arena, r, a));
    }
    b32 listing = !strcmp(op, "list");
    if (!listing && !paths.first) OS_DieF("usage: gyt %s <path>...", !strcmp(op, "lock") ? "lock" : "unlock [--force]");
    if (!remote.size) {
        Head h = Repo_Head(r);
        if (!h.detached) remote = Config_GetOr(arena, r, Str8F(arena, "branch.%.*s.remote", Str8Expand(h.branch)), Str8Lit(""));
        if (!remote.size) remote = Str8Lit("origin");
    }
    Ident me = Config_IdentSoft(arena, r);
    String8List msg = {0};
    Str8ListPushF(arena, &msg, "locks\nop %s\nident %.*s <%.*s>\n", op, Str8Expand(me.name), Str8Expand(me.email));
    if (force) Str8ListPush(arena, &msg, Str8Lit("force\n"));
    for (String8Node *n = paths.first; n; n = n->next) {
        if (!listing && !strcmp(op, "lock") && OS_StatPath(Str8PathJoin(arena, r->root, n->string)).kind != OS_Kind_File) {
            Index_Load(r);
            if (!FileList_Find(r->index, n->string)) OS_DieF("%.*s: no such file", Str8Expand(n->string));
        }
        Str8ListPushF(arena, &msg, "path %.*s\n", Str8Expand(n->string));
    }
    String8 reply = Remote_Request(arena, r, remote_url(arena, r, remote), Str8ListJoin(arena, &msg, Str8Lit("")), "locks");

    /* replies; and this clone's own lock list follows them */
    String8List held = mine_load(arena, r), now = {0};
    i32 rc = 0;
    String8 my_key = {0};
    Out o = Out_Make(arena, r);
    for (String8 rest = reply; rest.size;) {
        String8 line = Str8Eat(&rest, '\n');
        String8 status = Str8Eat(&line, '\t'), p = Str8Eat(&line, '\t');
        if (Str8Match(status, Str8Lit("you"))) { my_key = line; continue; }
        if (Str8Match(status, Str8Lit("err"))) {
            OS_ErrorF("%.*s%s%.*s", Str8Expand(Str8Match(p, Str8Lit("-")) ? Str8Lit("") : p), Str8Match(p, Str8Lit("-")) ? "" : ": ", Str8Expand(line));
            rc = 1;
            continue;
        }
        String8 id = Str8Eat(&line, '\t'), owner = Str8Eat(&line, '\t');
        i64 when = Str8ToI64(Str8Eat(&line, '\t'));
        String8 key = line;
        if (listing) {
            b32 is_mine = Str8Match(key, my_key.size ? my_key : me.email);
            if (is_mine) Str8ListPush(arena, &now, p);
            if (!mine || is_mine) OutF(&o, "%.*s\t%.*s\tID:%.*s\t%.*s\n", Str8Expand(Path_Show(arena, r, p)), Str8Expand(owner), Str8Expand(id), Str8Expand(ago(arena, when)));
            continue;
        }
        if (!strcmp(op, "lock")) {
            OutF(&o, "Locked %.*s\n", Str8Expand(Path_Show(arena, r, p)));
            b32 had = b_false;
            for (String8Node *n = held.first; n && !had; n = n->next) had = Str8Match(n->string, p);
            if (!had) Str8ListPush(arena, &held, p);
            set_writable(arena, r, p, b_true);
        } else {
            OutF(&o, "Unlocked %.*s\n", Str8Expand(Path_Show(arena, r, p)));
            String8List keep = {0};
            for (String8Node *n = held.first; n; n = n->next) if (!Str8Match(n->string, p)) Str8ListPush(arena, &keep, n->string);
            held = keep;
        }
    }
    Out_Flush(&o);
    if (listing && !paths.first) held = now;                /* the server's word is the truth */
    mine_save(arena, r, &held);
    if (!strcmp(op, "unlock")) for (String8Node *n = paths.first; n; n = n->next) if (!Lock_HeldHere(r, n->string)) set_writable(arena, r, n->string, b_false);
    return rc;
}

i32 Cmd_Lock(Arena *arena, String8 *args, u32 count)   { return lock_cmd(arena, args, count, "lock"); }
i32 Cmd_Unlock(Arena *arena, String8 *args, u32 count) { return lock_cmd(arena, args, count, "unlock"); }
i32 Cmd_Locks(Arena *arena, String8 *args, u32 count)  { return lock_cmd(arena, args, count, "list"); }
