#include "gyt.h"

#include <stdlib.h>  /* qsort */

#define GYT_DIR        ".gyt"
#define CDC_MIN        KB(16)
#define CDC_AVG        KB(64)
#define CDC_MAX        KB(256)
#define WHOLE_MAX      KB(64)
#define DEFAULT_CHUNKER "fastcdc-2p"
#define PAR_CHUNK_MIN  MB(16)   /* splittable chunkers use all threads above this */


/* ------------------------------------------------------------------ */
/* init / open */

void Repo_SetupParams(Repo *r) {
    String8 algo = OS_GetEnv(Str8Lit("GYT_CHUNKER"));
    if (!algo.size) algo = Str8Lit(DEFAULT_CHUNKER);
    r->chunker   = ChunkerMake(Str8CStr(r->arena, algo), (u32)CDC_MIN, (u32)CDC_AVG, (u32)CDC_MAX);
    if (!r->chunker.name) OS_DieF("GYT_CHUNKER=%.*s: unknown (try fastcdc, fastcdc-2p, ultracdc, ram, ae)", Str8Expand(algo));
    r->cdc_id    = Str8C(r->chunker.id);
    r->whole_max = WHOLE_MAX;
    /* adapt to the machine: CPU work uses every usable core; writes on a
     * spinning disk use 2 threads (more just seeks); batches stay within
     * a quarter of RAM so data read in one phase is still cached in the next */
    r->sys       = OS_GetSysInfo();
    r->storage   = r->root.size ? OS_StorageOf(r->root) : OS_Storage_Unknown;
    String8 t    = OS_GetEnv(Str8Lit("GYT_THREADS"));
    r->threads   = t.size ? (u32)Str8ToU64(t, 10) : r->sys.cores;
    r->threads   = Clamp(1, r->threads, 256);
    String8 io   = OS_GetEnv(Str8Lit("GYT_IO_THREADS"));
    r->io_threads = io.size ? (u32)Str8ToU64(io, 10)
                  : r->storage == OS_Storage_Rotational ? Min(2u, r->threads) : r->threads;
    r->io_threads = Clamp(1, r->io_threads, 256);
    u64 ram = r->sys.ram_total ? r->sys.ram_total : GB(4);
    r->batch_bytes = Clamp(MB(64), ram / 4, GB(4));
    r->no_stat_cache = OS_GetEnv(Str8Lit("GYT_NO_CACHE")).size > 0;
    if (r->dir.size) r->check_stat_minimal = Str8Match(Config_GetOr(r->arena, r, Str8Lit("core.checkstat"), Str8Lit("")), Str8Lit("minimal"));
    String8 cz   = OS_GetEnv(Str8Lit("GYT_COMPRESS"));
    if (!cz.size && r->dir.size) cz = Config_GetOr(r->arena, r, Str8Lit("core.compression"), Str8Lit(""));
    r->compress  = !cz.size ? 1 : Str8Match(cz, Str8Lit("false")) || Str8Match(cz, Str8Lit("off")) ? 0
                 : Str8Match(cz, Str8Lit("true")) ? 1 : (u32)Min(Str8ToU64(cz, 10), 3ull);
    String8 fs   = OS_GetEnv(Str8Lit("GYT_FSYNC"));
    if (!fs.size && r->dir.size) fs = Config_GetOr(r->arena, r, Str8Lit("core.fsync"), Str8Lit(""));
    OS_SetFsync(!(Str8Match(fs, Str8Lit("0")) || Str8Match(fs, Str8Lit("false")) || Str8Match(fs, Str8Lit("off")) || Str8Match(fs, Str8Lit("no"))));
    if (r->dir.size) r->partial_remote = Config_GetOr(r->arena, r, Str8Lit("extensions.partialclone"), Str8Lit(""));
    /* like git: bigger files are diffed and merged as binary */
    String8 bf   = r->dir.size ? Config_GetOr(r->arena, r, Str8Lit("core.bigFileThreshold"), Str8Lit("")) : Str8(0, 0);
    r->big_file  = MB(512);
    if (bf.size) {
        u64 v = Str8ToU64(bf, 10);
        u8 unit = bf.str[bf.size - 1] | 0x20;
        r->big_file = unit == 'k' ? KB(v) : unit == 'm' ? MB(v) : unit == 'g' ? GB(v) : v;
    }
    String8 pm   = OS_GetEnv(Str8Lit("GYT_PACK"));
    r->pack_mode = Str8Match(pm, Str8Lit("always")) ? 1 : Str8Match(pm, Str8Lit("never")) ? -1 : 0;
}

/* like git init: safe to run again on an existing repository. A bare
 * repository is the .gyt directory itself, with no working tree. */
void Repo_Init(Arena *arena, String8 path, String8 branch, b32 bare) {
    String8 dir = bare ? path : Str8PathJoin(arena, path, Str8Lit(GYT_DIR));
    b32 existed = OS_StatPath(Str8PathJoin(arena, dir, Str8Lit("HEAD"))).kind == OS_Kind_File;
    OS_MkDirP(dir);
    String8 objects = Str8PathJoin(arena, dir, Str8Lit("objects"));
    OS_MkDir(objects);
    for (u32 i = 0; i < 256; i++) OS_MkDir(Str8F(arena, "%.*s/%02x", Str8Expand(objects), i));
    OS_MkDir(Str8PathJoin(arena, objects, Str8Lit("pack")));
    OS_MkDirP(Str8PathJoin(arena, dir, Str8Lit("refs/heads")));
    OS_MkDirP(Str8PathJoin(arena, dir, Str8Lit("refs/tags")));
    OS_MkDirP(Str8PathJoin(arena, dir, Str8Lit("info")));
    if (existed) return;
    String8 exclude = Str8Lit("# gyt ls-files --others --exclude-from=.gyt/info/exclude\n"
                              "# Lines that start with '#' are comments.\n"
                              "# For a project mostly in C, the following would be a good set of\n"
                              "# exclude patterns (uncomment them if you want to use them):\n"
                              "# *.[oa]\n# *~\n");
    OS_FileWriteAtomic(Str8PathJoin(arena, dir, Str8Lit("info/exclude")), exclude, 0644);
    OS_FileWriteAtomic(Str8PathJoin(arena, dir, Str8Lit("config")),
                       Str8F(arena, "[core]\n\trepositoryformatversion = 0\n\tbare = %s\n", bare ? "true" : "false"), 0644);
    String8 head = Str8F(arena, "ref: refs/heads/%.*s\n", Str8Expand(branch));
    if (!OS_FileWriteAtomic(Str8PathJoin(arena, dir, Str8Lit("HEAD")), head, 0644)) {
        OS_DieF("cannot write HEAD in %.*s", Str8Expand(dir));
    }
}

internal Repo *repo_make(Arena *arena, String8 root, String8 dir, b32 bare, String8 prefix) {
    Repo *r   = PushStruct(arena, Repo);
    r->arena  = arena;
    r->root   = root;
    r->dir    = dir;
    r->bare   = bare;
    r->prefix = prefix;
    Repo_SetupParams(r);
    return r;
}

/* a directory holding HEAD, objects/ and refs/ */
internal b32 looks_like_gyt_dir(Arena *arena, String8 dir) {
    return OS_StatPath(Str8PathJoin(arena, dir, Str8Lit("HEAD"))).kind == OS_Kind_File &&
           OS_StatPath(Str8PathJoin(arena, dir, Str8Lit("objects"))).kind == OS_Kind_Dir &&
           OS_StatPath(Str8PathJoin(arena, dir, Str8Lit("refs"))).kind == OS_Kind_Dir;
}

Repo *Repo_OpenAt(Arena *arena, String8 path) {
    String8 dot = Str8PathJoin(arena, path, Str8Lit(GYT_DIR));
    if (looks_like_gyt_dir(arena, dot)) return repo_make(arena, path, dot, b_false, Str8Lit(""));
    if (looks_like_gyt_dir(arena, path)) return repo_make(arena, path, path, b_true, Str8Lit(""));
    return 0;
}

Repo *Repo_TryOpen(Arena *arena) {
    String8 cwd = OS_GetCwd(arena);
    String8 cur = cwd;
    for (;;) {
        String8 dir = Str8PathJoin(arena, cur, Str8Lit(GYT_DIR));
        if (OS_StatPath(dir).kind == OS_Kind_Dir) {
            String8 prefix = Str8Lit("");
            if (cwd.size > cur.size) prefix = Str8Skip(cwd, cur.size + (cur.size > 1 ? 1 : 0));
            return repo_make(arena, cur, dir, b_false, prefix);
        }
        if (looks_like_gyt_dir(arena, cur)) return repo_make(arena, cur, cur, b_true, Str8Lit(""));
        if (cur.size <= 1) break;
        cur = Str8PathDir(cur);
        if (cur.size == 0) cur = Str8Lit("/");
    }
    return 0;
}

Repo *Repo_Open(Arena *arena) {
    Repo *r = Repo_TryOpen(arena);
    if (!r) OS_Die(Str8Lit("not a gyt repository (or any of the parent directories): .gyt"));
    return r;
}

Repo *Repo_OpenWork(Arena *arena) {
    Repo *r = Repo_Open(arena);
    if (r->bare) OS_Die(Str8Lit("this operation must be run in a work tree"));
    return r;
}

/* ------------------------------------------------------------------ */
/* refs: files under .gyt/refs holding a hex id, like git's loose refs */

/* git check-ref-format, the parts that matter */
b32 Repo_ValidRefName(String8 n) {
    if (n.size == 0 || n.str[0] == '-' || n.str[0] == '/' || n.str[n.size-1] == '/' || n.str[n.size-1] == '.') return b_false;
    if (Str8Match(n, Str8Lit("HEAD")) || Str8Match(n, Str8Lit("@"))) return b_false;
    if (Str8FindSubstr(n, Str8Lit("..")) != STR8_NOT_FOUND) return b_false;
    if (Str8FindSubstr(n, Str8Lit("//")) != STR8_NOT_FOUND) return b_false;
    if (Str8FindSubstr(n, Str8Lit("@{")) != STR8_NOT_FOUND) return b_false;
    if (n.size >= 5 && Str8Match(Str8Suffix(n, 5), Str8Lit(".lock"))) return b_false;
    for (usize i = 0; i < n.size; i++) {
        u8 c = n.str[i];
        if (c <= ' ' || c == '~' || c == '^' || c == ':' || c == '?' || c == '*' || c == '[' || c == '\\' || c == 127) return b_false;
        if (c == '.' && (i == 0 || n.str[i-1] == '/')) return b_false;
    }
    return b_true;
}

/* every ref written or deleted is "refs/<valid name>": the path is joined
 * onto .gyt, so a bad name (from a remote, say) must never reach the disk */
internal void ref_name_check(String8 full) {
    if (!Str8HasPrefix(full, Str8Lit("refs/")) || !Repo_ValidRefName(Str8Skip(full, 5))) {
        ArenaTemp t = ScratchGet(0, 0);
        OS_DieF("refusing to write a ref with a bad name: %.*s", Str8Expand(Path_Quote(t.arena, full)));
    }
}

/* ------------------------------------------------------------------ */
/* reflogs */

global String8 g_reflog_default;

void Repo_SetReflogDefault(String8 cmd) { g_reflog_default = cmd; }

void Repo_SetReflogMsg(Repo *r, String8 msg) {
    usize nl = Str8FindByte(msg, '\n');
    r->reflog_msg = Str8Copy(r->arena, Str8Trim(nl == STR8_NOT_FOUND ? msg : Str8Prefix(msg, nl)));
}

String8 Repo_ReflogPath(Arena *arena, Repo *r, String8 full) {
    return Str8F(arena, "%.*s/logs/%.*s", Str8Expand(r->dir), Str8Expand(full));
}

/* git logs HEAD, branches and remote-tracking refs (core.logAllRefUpdates,
 * on in repositories with a working tree), and refs/stash always */
internal b32 reflog_wanted(Repo *r, String8 full) {
    if (Str8Match(full, Str8Lit("refs/stash"))) return b_true;
    if (r->bare) return b_false;
    return Str8Match(full, Str8Lit("HEAD")) || Str8HasPrefix(full, Str8Lit("refs/heads/")) || Str8HasPrefix(full, Str8Lit("refs/remotes/"));
}

internal String8 reflog_line(Arena *arena, ReflogEntry *e) {
    return Str8F(arena, "%.*s %.*s %.*s\t%.*s\n", Str8Expand(HashToHex(arena, e->old)), Str8Expand(HashToHex(arena, e->neu)),
                 Str8Expand(Ident_Format(arena, e->who)), Str8Expand(e->msg));
}

void Repo_AppendReflog(Repo *r, String8 full, Hash old, Hash neu) {
    if (!reflog_wanted(r, full)) return;
    ArenaTemp t = ScratchGet(0, 0);
    ReflogEntry e = { old, neu, Config_IdentSoft(t.arena, r), r->reflog_msg.size ? r->reflog_msg : g_reflog_default };
    String8 path = Repo_ReflogPath(t.arena, r, full);
    OS_MkDirP(Str8PathDir(path));
    OS_FileAppend(path, reflog_line(t.arena, &e));
    ScratchRelease(t);
}

u64 Repo_ReadReflog(Arena *arena, Repo *r, String8 full, ReflogEntry **out) {
    String8 text = OS_FileRead(arena, Repo_ReflogPath(arena, r, full));
    u64 lines = 0;
    for (usize i = 0; i < text.size; i++) lines += text.str[i] == '\n';
    ReflogEntry *v = PushArray(arena, ReflogEntry, lines + 1);
    u64 n = 0;
    while (text.size) {
        String8 line = Str8Eat(&text, '\n');
        usize tab = Str8FindByte(line, '\t');
        String8 head = tab == STR8_NOT_FOUND ? line : Str8Prefix(line, tab);
        ReflogEntry *e = &v[n];
        if (!HashFromHex(Str8Eat(&head, ' '), &e->old) || !HashFromHex(Str8Eat(&head, ' '), &e->neu)) continue;
        usize gt = Str8FindByteRev(head, '>');
        if (gt != STR8_NOT_FOUND) {
            usize lt = Str8FindByte(head, '<');
            e->who.name  = lt == STR8_NOT_FOUND ? head : Str8Trim(Str8Prefix(head, lt));
            e->who.email = lt == STR8_NOT_FOUND ? Str8Lit("") : Str8Substr(head, lt + 1, gt);
            String8 when = Str8Trim(Str8Skip(head, gt + 1));
            e->who.time = Str8ToI64(Str8Eat(&when, ' '));
            if (when.size) {
                i32 sign = when.str[0] == '-' ? -1 : 1;
                u64 hhmm = Str8ToU64(Str8Skip(when, 1), 10);
                e->who.tz = sign * (i32)((hhmm / 100) * 60 + hhmm % 100);
            }
        }
        e->msg = tab == STR8_NOT_FOUND ? Str8Lit("") : Str8Skip(line, tab + 1);
        n++;
    }
    *out = v;
    return n;
}

void Repo_WriteReflog(Repo *r, String8 full, ReflogEntry *v, u64 n) {
    ArenaTemp t = ScratchGet(0, 0);
    String8 path = Repo_ReflogPath(t.arena, r, full);
    if (!n) { OS_FileDelete(path); ScratchRelease(t); return; }
    String8List l = {0};
    for (u64 i = 0; i < n; i++) Str8ListPush(t.arena, &l, reflog_line(t.arena, &v[i]));
    OS_MkDirP(Str8PathDir(path));
    if (!OS_FileWriteAtomic(path, Str8ListJoin(t.arena, &l, Str8Lit("")), 0644)) OS_DieF("cannot write %.*s", Str8Expand(path));
    ScratchRelease(t);
}

/* Refs as this process read them. A write takes <ref>.lock and refuses if
 * the ref no longer holds what was read: compare-and-swap, as git's ref
 * transactions, without passing old values through every caller. A ref is
 * remembered at its first read; writes update what's remembered. */
typedef struct RefSeen { struct RefSeen *next; String8 name, raw; } RefSeen;

internal RefSeen **ref_slot(Repo *r, String8 name) {
    u64 h = 1469598103934665603ull;
    for (usize i = 0; i < name.size; i++) h = (h ^ name.str[i]) * 1099511628211ull;
    return &r->refs_seen[h % ArrayCount(r->refs_seen)];
}

internal RefSeen *ref_seen_find(Repo *r, String8 name) {
    for (RefSeen *s = *ref_slot(r, name); s; s = s->next) if (Str8Match(s->name, name)) return s;
    return 0;
}

internal void ref_seen(Repo *r, String8 name, String8 raw, b32 overwrite) {
    RefSeen *s = ref_seen_find(r, name);
    if (s) { if (overwrite) s->raw = Str8Copy(r->arena, raw); return; }
    s = PushStruct(r->arena, RefSeen);
    s->name = Str8Copy(r->arena, name);
    s->raw  = Str8Copy(r->arena, raw);
    RefSeen **slot = ref_slot(r, name);
    s->next = *slot;
    *slot = s;
}

void Repo_ForgetRefs(Repo *r) { MemZero(r->refs_seen, sizeof(r->refs_seen)); }

/* a ref file's contents, trimmed ("" if missing), remembered as read */
internal String8 ref_read_raw(Arena *arena, Repo *r, String8 name) {
    String8 s = Str8Trim(OS_FileRead(arena, Str8PathJoin(arena, r->dir, name)));
    ref_seen(r, name, s, b_false);
    return s;
}

/* take <ref>.lock (waiting up to a second for another writer) and check the
 * ref still holds what this process read; returns the lock's path */
internal String8 ref_lock(Arena *arena, Repo *r, String8 name, String8 *cur) {
    String8 path = Str8PathJoin(arena, r->dir, name);
    String8 lock = Str8Cat2(arena, path, Str8Lit(".lock"));
    OS_MkDirP(Str8PathDir(path));
    i32 fd = -1;
    for (u32 waited = 0;; waited += 10) {
        fd = OS_FileCreateExclusive(lock, 0644);
        if (fd >= 0 || waited >= 1000) break;
        OS_SleepMs(10);
    }
    if (fd < 0) OS_DieF("cannot lock ref '%.*s': '%.*s' exists.\n\nAnother gyt process seems to be running in this repository. If it\n"
                        "died, remove the file and try again.", Str8Expand(name), Str8Expand(lock));
    OS_Close(fd);
    OS_RemoveOnExit(lock);
    *cur = Str8Trim(OS_FileRead(arena, path));
    RefSeen *s = ref_seen_find(r, name);
    if (s && !Str8Match(s->raw, *cur)) {
        OS_FileDelete(lock);
        OS_KeepOnExit(lock);
        OS_DieF("cannot update '%.*s': another gyt process moved it while this one ran; nothing was written", Str8Expand(name));
    }
    return lock;
}

/* write the ref under its lock, then release it */
internal void ref_write_locked(Repo *r, String8 name, String8 lock, String8 body) {
    ArenaTemp t = ScratchGet(0, 0);
    b32 ok = OS_FileWriteAtomic(Str8PathJoin(t.arena, r->dir, name), body, 0644);
    OS_FileDelete(lock);
    OS_KeepOnExit(lock);
    if (!ok) OS_DieF("cannot write ref %.*s", Str8Expand(name));
    ref_seen(r, name, Str8Trim(body), b_true);
    ScratchRelease(t);
}

/* the ref HEAD points at ("refs/heads/x"), or empty when detached */
internal String8 head_target(Arena *arena, Repo *r) {
    String8 s = ref_read_raw(arena, r, Str8Lit("HEAD"));
    return Str8HasPrefix(s, Str8Lit("ref: ")) ? Str8Skip(s, 5) : Str8(0, 0);
}

/* log a move of `full`, and of HEAD too when HEAD points at it */
internal void reflog_ref_moved(Repo *r, String8 full, Hash old, Hash neu) {
    if (HashMatch(old, neu)) return;
    Repo_AppendReflog(r, full, old, neu);
    ArenaTemp t = ScratchGet(0, 0);
    if (Str8Match(head_target(t.arena, r), full)) Repo_AppendReflog(r, Str8Lit("HEAD"), old, neu);
    ScratchRelease(t);
}

b32 Repo_ReadRef(Repo *r, String8 full, Hash *out) {
    ArenaTemp scratch = ScratchGet(0, 0);
    String8 s = ref_read_raw(scratch.arena, r, full);
    for (u32 depth = 0; depth < 5 && Str8HasPrefix(s, Str8Lit("ref: ")); depth++) {     /* symbolic ref */
        s = ref_read_raw(scratch.arena, r, Str8Skip(s, 5));
    }
    b32 ok = HashFromHex(s, out);
    ScratchRelease(scratch);
    return ok;
}

void Repo_WriteSymref(Repo *r, String8 full, String8 target) {
    ref_name_check(full);
    ref_name_check(target);
    Store_Durable(r);
    ArenaTemp scratch = ScratchGet(0, 0);
    String8 cur, lock = ref_lock(scratch.arena, r, full, &cur);
    ref_write_locked(r, full, lock, Str8F(scratch.arena, "ref: %.*s\n", Str8Expand(target)));
    ScratchRelease(scratch);
}

b32 Repo_UpdateRef(Repo *r, String8 full, Hash old, Hash neu, String8 *why) {
    ref_name_check(full);
    Store_Durable(r);
    ArenaTemp scratch = ScratchGet(0, 0);
    String8 path = Str8PathJoin(scratch.arena, r->dir, full);
    String8 lock = Str8Cat2(scratch.arena, path, Str8Lit(".lock"));
    OS_MkDirP(Str8PathDir(path));
    b32 ok = b_false;
    i32 fd = OS_FileCreateExclusive(lock, 0644);
    if (fd < 0) {
        *why = Str8Lit("failed to lock");
    } else {
        Hash cur = {0};
        b32 exists = Repo_ReadRef(r, full, &cur);
        if (exists ? !HashMatch(cur, old) : !HashIsZero(old)) {
            *why = Str8Lit("stale info");          /* someone else moved it first */
            OS_Close(fd);
            OS_FileDelete(lock);
        } else if (HashIsZero(neu)) {
            OS_Close(fd);
            OS_FileDelete(path);
            OS_FileDelete(lock);
            OS_FileDelete(Repo_ReflogPath(scratch.arena, r, full));
            ref_seen(r, full, Str8Lit(""), b_true);
            ok = b_true;
        } else {
            OS_WriteAll(fd, Str8Cat2(scratch.arena, HashToHex(scratch.arena, neu), Str8Lit("\n")));
            if (OS_FsyncOn()) OS_FileSync(fd);
            OS_Close(fd);
            ok = OS_Rename(lock, path);
            if (ok && OS_FsyncOn()) OS_PathSync(Str8PathDir(path));
            if (!ok) { *why = Str8Lit("failed to write"); OS_FileDelete(lock); }
            else { ref_seen(r, full, HashToHex(scratch.arena, neu), b_true); reflog_ref_moved(r, full, cur, neu); }
        }
    }
    ScratchRelease(scratch);
    return ok;
}

void Repo_WriteRef(Repo *r, String8 full, Hash id) {
    ref_name_check(full);
    Store_Durable(r);
    ArenaTemp scratch = ScratchGet(0, 0);
    String8 cur, lock = ref_lock(scratch.arena, r, full, &cur);
    Hash old = {0};
    if (!HashFromHex(cur, &old)) MemZero(&old, sizeof(old));
    ref_write_locked(r, full, lock, Str8Cat2(scratch.arena, HashToHex(scratch.arena, id), Str8Lit("\n")));
    reflog_ref_moved(r, full, old, id);
    ScratchRelease(scratch);
}

b32 Repo_DeleteRef(Repo *r, String8 full) {
    ref_name_check(full);
    ArenaTemp scratch = ScratchGet(0, 0);
    String8 path = Str8PathJoin(scratch.arena, r->dir, full);
    String8 cur, lock = ref_lock(scratch.arena, r, full, &cur);
    b32 had = OS_StatPath(path).kind == OS_Kind_File;
    OS_FileDelete(path);
    OS_FileDelete(lock);
    OS_KeepOnExit(lock);
    ref_seen(r, full, Str8Lit(""), b_true);
    OS_FileDelete(Repo_ReflogPath(scratch.arena, r, full));      /* git drops a deleted branch's log */
    /* prune empty parent dirs below refs/<kind> */
    for (String8 d = Str8PathDir(full); Str8FindByte(Str8Skip(d, 5), '/') != STR8_NOT_FOUND; d = Str8PathDir(d)) {
        if (!OS_RmDir(Str8PathJoin(scratch.arena, r->dir, d))) break;
    }
    ScratchRelease(scratch);
    return had;
}

b32 Repo_ReadBranch(Repo *r, String8 name, Hash *out) {
    ArenaTemp scratch = ScratchGet(0, 0);
    b32 ok = Repo_ReadRef(r, Str8Cat2(scratch.arena, Str8Lit("refs/heads/"), name), out);
    ScratchRelease(scratch);
    return ok;
}

void Repo_WriteBranch(Repo *r, String8 name, Hash id) {
    ArenaTemp scratch = ScratchGet(0, 0);
    Repo_WriteRef(r, Str8Cat2(scratch.arena, Str8Lit("refs/heads/"), name), id);
    ScratchRelease(scratch);
}

Head Repo_Head(Repo *r) {
    Head h = {0};
    String8 s = ref_read_raw(r->arena, r, Str8Lit("HEAD"));
    if (Str8HasPrefix(s, Str8Lit("ref: refs/heads/"))) {
        h.branch     = Str8Skip(s, 16);
        h.has_commit = Repo_ReadBranch(r, h.branch, &h.commit);
    } else if (HashFromHex(s, &h.commit)) {
        h.detached   = b_true;
        h.has_commit = b_true;
    } else {
        OS_Die(Str8Lit("HEAD is unreadable"));
    }
    return h;
}

/* HEAD's commit before a change to HEAD itself (zero if unborn) */
internal Hash head_commit_now(Repo *r) {
    Hash id = {0};
    ArenaTemp t = ScratchGet(0, 0);
    String8 s = ref_read_raw(t.arena, r, Str8Lit("HEAD"));
    if (Str8HasPrefix(s, Str8Lit("ref: "))) { if (!Repo_ReadRef(r, Str8Skip(s, 5), &id)) MemZero(&id, sizeof(id)); }
    else if (!HashFromHex(s, &id)) MemZero(&id, sizeof(id));
    ScratchRelease(t);
    return id;
}

void Repo_SetHeadBranch(Repo *r, String8 name) {
    ref_name_check(Str8F(r->arena, "refs/heads/%.*s", Str8Expand(name)));
    Store_Durable(r);
    ArenaTemp scratch = ScratchGet(0, 0);
    Hash old = head_commit_now(r), neu = {0};
    String8 cur, lock = ref_lock(scratch.arena, r, Str8Lit("HEAD"), &cur);
    b32 same = Str8Match(cur, Str8F(scratch.arena, "ref: refs/heads/%.*s", Str8Expand(name)));
    ref_write_locked(r, Str8Lit("HEAD"), lock, Str8F(scratch.arena, "ref: refs/heads/%.*s\n", Str8Expand(name)));
    if (!same && Repo_ReadBranch(r, name, &neu)) Repo_AppendReflog(r, Str8Lit("HEAD"), old, neu);   /* even between branches at one commit */
    ScratchRelease(scratch);
}

void Repo_SetHeadDetached(Repo *r, Hash id) {
    Store_Durable(r);
    ArenaTemp scratch = ScratchGet(0, 0);
    Hash old = head_commit_now(r);
    String8 cur, lock = ref_lock(scratch.arena, r, Str8Lit("HEAD"), &cur);
    ref_write_locked(r, Str8Lit("HEAD"), lock, Str8Cat2(scratch.arena, HashToHex(scratch.arena, id), Str8Lit("\n")));
    Repo_AppendReflog(r, Str8Lit("HEAD"), old, id);
    ScratchRelease(scratch);
}

internal void refs_walk(Arena *arena, String8 base, String8 rel, String8List *out) {
    ArenaTemp scratch = ScratchGet(&arena, 1);
    OS_NameList names = OS_DirList(scratch.arena, Str8PathJoin(scratch.arena, base, rel));
    for (u32 i = 0; i < names.count; i++) {
        String8 nm = names.names[i];
        if (Str8FindSubstr(nm, Str8Lit(".tmp")) != STR8_NOT_FOUND || Str8FindSubstr(nm, Str8Lit(".lock")) != STR8_NOT_FOUND) continue;
        String8 child = Str8PathJoin(arena, rel, nm);
        OS_Kind k = OS_StatPath(Str8PathJoin(scratch.arena, base, child)).kind;
        if      (k == OS_Kind_Dir)  refs_walk(arena, base, child, out);
        else if (k == OS_Kind_File) Str8ListPush(arena, out, child);
    }
    ScratchRelease(scratch);
}

internal int str8_qsort_cmp(void const *a, void const *b) {
    return Str8Cmp(*(String8 const*)a, *(String8 const*)b);
}

String8List Repo_Refs(Arena *arena, Repo *r, String8 kind) {
    String8List unsorted = {0}, out = {0};
    ArenaTemp scratch = ScratchGet(&arena, 1);
    refs_walk(arena, Str8F(scratch.arena, "%.*s/refs/%.*s", Str8Expand(r->dir), Str8Expand(kind)), Str8(0, 0), &unsorted);
    String8 *v = PushArrayNoZero(scratch.arena, String8, unsorted.node_count + 1);
    u64 n = 0;
    for (String8Node *it = unsorted.first; it; it = it->next) v[n++] = it->string;
    qsort(v, n, sizeof(String8), str8_qsort_cmp);
    for (u64 i = 0; i < n; i++) Str8ListPush(arena, &out, v[i]);
    ScratchRelease(scratch);
    return out;
}

/* ------------------------------------------------------------------ */
/* revisions, like git's:
 *   <base>   HEAD | @ | refs/<path> | <tag> | <branch> | <hex prefix (>= 4)>
 *   then any of: ~N (Nth first-parent ancestor), ~, ^N (Nth parent), ^
 * Refs are tried in git's order: refs/<name>, refs/tags/<name>, refs/heads/<name>,
 * refs/remotes/<name>, refs/remotes/<name>/HEAD. */

/* unique object with this hex prefix; commits win over other kinds */
internal b32 resolve_prefix(Repo *r, String8 prefix, Hash *out) {
    if (prefix.size < 4 || prefix.size > HASH_HEX_LEN || !Str8IsHex(prefix)) return b_false;
    if (prefix.size == HASH_HEX_LEN) return HashFromHex(prefix, out) && Store_Exists(r, *out);
    ArenaTemp scratch = ScratchGet(0, 0);
    Hash *ids = 0;
    u64 n = Store_FindPrefix(scratch.arena, r, prefix, &ids);
    u32 any = 0, commits = 0;
    Hash any_id = {0}, commit_id = {0};
    for (u64 i = 0; i < n; i++) {
        any++; any_id = ids[i];
        if (Store_KindOf(r, ids[i]) == Obj_Commit) { commits++; commit_id = ids[i]; }
    }
    ScratchRelease(scratch);
    if (commits == 1) { *out = commit_id; return b_true; }
    if (commits > 1 || any > 1) OS_DieF("short object ID %.*s is ambiguous", Str8Expand(prefix));
    if (any == 1) { *out = any_id; return b_true; }
    return b_false;
}

String8 Repo_FullRefName(Arena *arena, Repo *r, String8 name) {
    Hash id;
    if (Str8Match(name, Str8Lit("HEAD"))) return Str8Lit("HEAD");
    if (Str8Match(name, Str8Lit("stash"))) return Str8Lit("refs/stash");
    if (Str8HasPrefix(name, Str8Lit("refs/")) && Repo_ReadRef(r, name, &id)) return name;
    if (!Repo_ValidRefName(name)) return Str8(0, 0);
    char const *pre[] = { "refs/", "refs/tags/", "refs/heads/", "refs/remotes/" };
    for (u32 i = 0; i < 4; i++) {
        String8 full = Str8F(arena, "%s%.*s", pre[i], Str8Expand(name));
        if (Repo_ReadRef(r, full, &id)) return full;
    }
    return Str8(0, 0);
}

/* the n-th branch checked out before the current one, from HEAD's reflog */
internal String8 previous_branch(Arena *arena, Repo *r, u64 n) {
    ReflogEntry *v = 0;
    u64 count = Repo_ReadReflog(arena, r, Str8Lit("HEAD"), &v);
    for (u64 i = count; i-- > 0;) {
        String8 m = v[i].msg;
        if (!Str8HasPrefix(m, Str8Lit("checkout: moving from "))) continue;
        if (--n) continue;
        String8 rest = Str8Skip(m, 22);
        usize to = Str8FindSubstr(rest, Str8Lit(" to "));
        return to == STR8_NOT_FOUND ? Str8(0, 0) : Str8Prefix(rest, to);
    }
    return Str8(0, 0);
}

String8 Repo_PreviousBranch(Arena *arena, Repo *r, u64 n) { return previous_branch(arena, r, n); }

/* <ref>@{n}: where that ref was n moves ago; @{n}: the current branch;
 * @{-n}: the n-th previously checked-out branch */
internal b32 resolve_reflog(Repo *r, String8 base, Hash *out) {
    usize at = Str8FindSubstr(base, Str8Lit("@{"));
    if (at == STR8_NOT_FOUND || base.str[base.size - 1] != '}') return b_false;
    String8 name = Str8Prefix(base, at), sel = Str8Substr(base, at + 2, base.size - 1);
    ArenaTemp t = ScratchGet(0, 0);
    b32 ok = b_false;
    if (sel.size > 1 && sel.str[0] == '-') {
        String8 prev = previous_branch(t.arena, r, Str8ToU64(Str8Skip(sel, 1), 10));
        ok = !name.size && prev.size && Repo_TryResolve(r, prev, out);
        ScratchRelease(t);
        return ok;
    }
    for (usize i = 0; i < sel.size; i++) if (sel.str[i] < '0' || sel.str[i] > '9') { ScratchRelease(t); return b_false; }
    if (!sel.size) { ScratchRelease(t); return b_false; }
    String8 full;
    if (!name.size || Str8Match(name, Str8Lit("@"))) {
        Head h = Repo_Head(r);
        full = h.detached ? Str8Lit("HEAD") : Str8F(t.arena, "refs/heads/%.*s", Str8Expand(h.branch));
    } else {
        full = Repo_FullRefName(t.arena, r, name);
    }
    if (full.size) {
        ReflogEntry *v = 0;
        u64 n = Repo_ReadReflog(t.arena, r, full, &v), k = Str8ToU64(sel, 10);
        if (k < n) { *out = v[n - 1 - k].neu; ok = b_true; }
        else if (n) OS_DieF("log for '%.*s' only has %llu entries", Str8Expand(name.size ? name : Str8Lit("HEAD")), (unsigned long long)n);
    }
    ScratchRelease(t);
    return ok;
}

internal b32 resolve_base(Repo *r, String8 base, Hash *out) {
    ArenaTemp scratch = ScratchGet(0, 0);
    b32 ok = b_false;
    if (Str8FindSubstr(base, Str8Lit("@{")) != STR8_NOT_FOUND) {
        ok = resolve_reflog(r, base, out);
    } else if (Str8Match(base, Str8Lit("HEAD")) || Str8Match(base, Str8Lit("@"))) {
        Head h = Repo_Head(r);
        ok = h.has_commit;
        *out = h.commit;
    } else if (Str8HasPrefix(base, Str8Lit("refs/")) && Repo_ReadRef(r, base, out)) {
        ok = b_true;
    } else if (Str8Match(base, Str8Lit("stash")) && Repo_ReadRef(r, Str8Lit("refs/stash"), out)) {
        ok = b_true;
    } else if (Repo_ValidRefName(base) &&
               (Repo_ReadRef(r, Str8Cat2(scratch.arena, Str8Lit("refs/"), base), out) ||
                Repo_ReadRef(r, Str8Cat2(scratch.arena, Str8Lit("refs/tags/"), base), out) ||
                Repo_ReadRef(r, Str8Cat2(scratch.arena, Str8Lit("refs/heads/"), base), out) ||
                Repo_ReadRef(r, Str8Cat2(scratch.arena, Str8Lit("refs/remotes/"), base), out) ||
                Repo_ReadRef(r, Str8F(scratch.arena, "refs/remotes/%.*s/HEAD", Str8Expand(base)), out))) {
        ok = b_true;
    } else {
        ok = resolve_prefix(r, base, out);
    }
    ScratchRelease(scratch);
    return ok;
}

b32 Repo_TryResolve(Repo *r, String8 rev, Hash *out) {
    usize cut = rev.size;
    for (usize i = 0; i < rev.size; i++) if (rev.str[i] == '~' || rev.str[i] == '^') { cut = i; break; }
    Hash id;
    if (!resolve_base(r, Str8Prefix(rev, cut), &id)) return b_false;
    String8 ops = Str8Skip(rev, cut);
    ArenaTemp scratch = ScratchGet(0, 0);
    b32 ok = b_true;
    while (ok && ops.size) {
        u8 op = ops.str[0];
        ops = Str8Skip(ops, 1);
        usize nd = 0;
        while (nd < ops.size && ops.str[nd] >= '0' && ops.str[nd] <= '9') nd++;
        u64 n = nd ? Str8ToU64(Str8Prefix(ops, nd), 10) : 1;
        ops = Str8Skip(ops, nd);
        if (Store_KindOf(r, id) != Obj_Commit) { ok = b_false; break; }
        if (op == '~') {
            for (u64 k = 0; k < n && ok; k++) {
                Commit c = Repo_ReadCommit(scratch.arena, r, id);
                if (!c.parent_count) ok = b_false; else id = c.parents[0];
            }
        } else if (n > 0) {                           /* ^N; ^0 is the commit itself */
            Commit c = Repo_ReadCommit(scratch.arena, r, id);
            if (n > c.parent_count) ok = b_false; else id = c.parents[n - 1];
        }
    }
    ScratchRelease(scratch);
    if (ok) *out = id;
    return ok;
}

Hash Repo_Resolve(Repo *r, String8 rev) {
    Hash id;
    if (!Repo_TryResolve(r, rev, &id)) {
        OS_DieF("ambiguous argument '%.*s': unknown revision or path not in the working tree.\n"
                "Use '--' to separate paths from revisions, like this:\n"
                "'gyt <command> [<revision>...] -- [<file>...]'", Str8Expand(rev));
    }
    return id;
}

/* ancestry: walk parents with a visited set */
internal void mark_ancestors(Repo *r, Hash start, HashSet *seen, Arena *arena) {
    u64 cap = 1024, top = 0;
    Hash *stack = PushArrayNoZero(arena, Hash, cap);
    stack[top++] = start;
    while (top) {
        Hash id = stack[--top];
        if (!HashSetInsert(arena, seen, id)) continue;
        ArenaTemp t = ScratchGet(&arena, 1);
        Commit c = Repo_ReadCommit(t.arena, r, id);
        for (u32 i = 0; i < c.parent_count; i++) {
            if (top == cap) {
                Hash *bigger = PushArrayNoZero(arena, Hash, cap * 2);
                MemCopy(bigger, stack, sizeof(Hash) * cap);
                stack = bigger; cap *= 2;
            }
            stack[top++] = c.parents[i];
        }
        ScratchRelease(t);
    }
}

b32 Repo_IsAncestor(Repo *r, Hash ancestor, Hash of) {
    if (HashMatch(ancestor, of)) return b_true;
    ArenaTemp scratch = ScratchGet(0, 0);
    HashSet seen = HashSetMake(scratch.arena, 4096);
    mark_ancestors(r, of, &seen, scratch.arena);
    b32 yes = HashSetHas(&seen, ancestor);
    ScratchRelease(scratch);
    return yes;
}

/* a best common ancestor: common to both, and not an ancestor of another
 * common one (git merge-base picks one the same way when there are several) */
b32 Repo_MergeBase(Repo *r, Hash a, Hash b, Hash *out) {
    ArenaTemp scratch = ScratchGet(0, 0);
    HashSet anc_a = HashSetMake(scratch.arena, 4096), seen = HashSetMake(scratch.arena, 4096);
    mark_ancestors(r, a, &anc_a, scratch.arena);
    /* breadth-first from b: the first common commits found are the candidates */
    u64 cap = 4096, head = 0, tail = 0, ncand = 0;
    Hash *queue = PushArrayNoZero(scratch.arena, Hash, cap), *cand = PushArrayNoZero(scratch.arena, Hash, 64);
    queue[tail++] = b;
    while (head < tail) {
        Hash id = queue[head++];
        if (!HashSetInsert(scratch.arena, &seen, id)) continue;
        if (HashSetHas(&anc_a, id)) { if (ncand < 64) cand[ncand++] = id; continue; }
        Commit c = Repo_ReadCommit(scratch.arena, r, id);
        for (u32 i = 0; i < c.parent_count; i++) {
            if (tail == cap) {
                Hash *bigger = PushArrayNoZero(scratch.arena, Hash, cap * 2);
                MemCopy(bigger, queue, sizeof(Hash) * cap);
                queue = bigger; cap *= 2;
            }
            queue[tail++] = c.parents[i];
        }
    }
    b32 found = b_false;
    for (u64 i = 0; i < ncand && !found; i++) {
        b32 best = b_true;
        for (u64 j = 0; j < ncand && best; j++) {
            if (i != j && !HashMatch(cand[i], cand[j]) && Repo_IsAncestor(r, cand[i], cand[j])) best = b_false;
        }
        if (best) { *out = cand[i]; found = b_true; }
    }
    ScratchRelease(scratch);
    return found;
}

/* ------------------------------------------------------------------ */
/* FileList helpers */

internal int fileref_cmp(void const *a, void const *b) {
    return Str8Cmp(((FileRef const*)a)->path, ((FileRef const*)b)->path);
}

/* lists are produced in path order already; only sort if something odd
 * (a hand-edited cache file) broke that */
internal void filelist_ensure_sorted(FileList l) {
    for (u64 i = 1; i < l.count; i++) {
        if (Str8Cmp(l.v[i-1].path, l.v[i].path) > 0) {
            qsort(l.v, l.count, sizeof(FileRef), fileref_cmp);
            return;
        }
    }
}

FileRef *FileList_Find(FileList l, String8 path) {
    u64 lo = 0, hi = l.count;
    while (lo < hi) {
        u64 mid = lo + (hi - lo) / 2;
        i32 c = Str8Cmp(l.v[mid].path, path);
        if (c == 0) return &l.v[mid];
        if (c < 0) lo = mid + 1; else hi = mid;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* snapshot pipeline, run per batch of files:
 *
 *   A  parallel over files:  mmap, cut chunk boundaries
 *   B  parallel over pieces: hash 1 MiB content blocks; hash + store chunks
 *   C  serial:               combine content hash, store manifests, unmap
 *
 * Pieces of one big file spread over all threads, so a single 10 GB file
 * goes as fast as 10,000 small ones. Batches bound how many files are
 * mapped at once (vm.max_map_count) and how much address space is held.
 */

#define BATCH_FILES 2048

typedef struct {
    FileRef  *f;
    OS_Map    map;
    ChunkRef *chunks;
    u64       chunk_count;
    Hash     *blocks;
    u64       block_count;
    b32       deferred;    /* big file of a splittable chunker: cut after phase A */
    Chunker   ck;          /* per file: .gitattributes may pick another */
} SnapFile;

typedef struct {
    u32 file;
    u32 is_chunk;
    u64 index;
    u64 offset;
    u64 len;
} SnapJob;

typedef struct {
    Repo     *r;
    SnapFile *files;
    u64       file_count;
    SnapJob  *jobs;
    u64       job_count;
    u64       next;        /* shared work counter */
    b32       write;
} SnapCtx;

internal void snap_map_worker(void *p) {
    SnapCtx *c = (SnapCtx*)p;
    Repo    *r = c->r;
    for (;;) {
        u64 i = AtomicFetchAdd(&c->next, 1);
        if (i >= c->file_count) break;
        SnapFile *sf = &c->files[i];

        ArenaTemp scratch = ScratchGet(0, 0);
        String8 abs = Str8PathJoin(scratch.arena, r->root, sf->f->path);
        sf->map = OS_FileMap(abs);
        if (!sf->map.ok) OS_DieF("cannot read %.*s", Str8Expand(abs));
        ScratchRelease(scratch);

        String8 d = sf->map.data;
        if (d.size != sf->f->size) {
            OS_DieF("%.*s changed while gyt was reading it", Str8Expand(sf->f->path));
        }
        sf->block_count = (d.size + CONTENT_BLOCK - 1) / CONTENT_BLOCK;
        if (!c->write) continue;

        if (d.size <= r->whole_max) {
            if (d.size) { sf->chunks[0].len = (u32)d.size; sf->chunk_count = 1; }
        } else if (sf->ck.splittable && d.size >= PAR_CHUNK_MIN) {
            sf->deferred = b_true;          /* cut later with every thread */
        } else {
            for (usize at = 0; at < d.size;) {
                usize n = ChunkerCut(&sf->ck, d.str + at, d.size - at);
                sf->chunks[sf->chunk_count++].len = (u32)n;
                at += n;
            }
        }
    }
}

internal void snap_hash_worker(void *p) {
    SnapCtx *c = (SnapCtx*)p;
    for (;;) {
        u64 i = AtomicFetchAdd(&c->next, 1);
        if (i >= c->job_count) break;
        SnapJob  *j  = &c->jobs[i];
        SnapFile *sf = &c->files[j->file];
        String8 piece = Str8(sf->map.data.str + j->offset, j->len);
        if (j->is_chunk) sf->chunks[j->index].id = Store_Put(c->r, Obj_Chunk, piece);
        else             sf->blocks[j->index]    = HashBytes(piece);
    }
}

internal void snapshot_batch(Repo *r, FileRef **files, u64 count, b32 write) {
    /* batch-lifetime data lives on scratch: ba also holds lazily built
     * caches (ignore/attribute rules, index growth) that must outlive it */
    ArenaTemp temp = ScratchGet(&r->arena, 1);
    Arena *ba = temp.arena;
    SnapCtx c = {0};
    c.r          = r;
    c.write      = write;
    c.file_count = count;
    c.files      = PushArray(ba, SnapFile, count);
    for (u64 i = 0; i < count; i++) {
        SnapFile *sf = &c.files[i];
        u64 size   = files[i]->size;
        sf->f      = files[i];
        sf->blocks = PushArrayNoZero(ba, Hash, size / CONTENT_BLOCK + 1);
        if (write) {
            sf->ck     = Repo_ChunkerFor(r, sf->f->path);
            sf->chunks = PushArray(ba, ChunkRef, size / Min(sf->ck.min, sf->ck.window ? sf->ck.window : sf->ck.min) + 2);
        }
    }

    /* A */
    u32 threads = (u32)Min((u64)r->threads, count);
    OS_ParallelRun(threads, snap_map_worker, &c);
    for (u64 i = 0; i < count; i++) {           /* A': big files, two-phase on all threads */
        SnapFile *sf = &c.files[i];
        if (!sf->deferred) continue;
        ArenaTemp t = ScratchGet(&ba, 1);
        ChunkLens lens = ChunkBuffer(t.arena, &sf->ck, sf->map.data, r->threads);
        for (u64 k = 0; k < lens.count; k++) sf->chunks[k].len = lens.v[k];
        sf->chunk_count = lens.count;
        ScratchRelease(t);
    }

    /* B: build the piece list, biggest work first is unnecessary since
     * pieces are all <= 1 MiB; order is just file order */
    u64 jobs = 0;
    for (u64 i = 0; i < count; i++) jobs += c.files[i].block_count + c.files[i].chunk_count;
    c.jobs = PushArrayNoZero(ba, SnapJob, jobs);
    for (u64 i = 0; i < count; i++) {
        SnapFile *sf = &c.files[i];
        u64 size = sf->map.data.size;
        for (u64 b = 0; b < sf->block_count; b++) {
            SnapJob *j = &c.jobs[c.job_count++];
            j->file = (u32)i; j->is_chunk = 0; j->index = b;
            j->offset = b * CONTENT_BLOCK;
            j->len    = Min(CONTENT_BLOCK, size - j->offset);
        }
        u64 at = 0;
        for (u64 k = 0; k < sf->chunk_count; k++) {
            SnapJob *j = &c.jobs[c.job_count++];
            j->file = (u32)i; j->is_chunk = 1; j->index = k;
            j->offset = at;
            j->len    = sf->chunks[k].len;
            at += j->len;
        }
    }
    c.next = 0;
    threads = (u32)Min((u64)(write ? r->io_threads : r->threads), c.job_count);
    OS_ParallelRun(threads ? threads : 1, snap_hash_worker, &c);

    /* C */
    for (u64 i = 0; i < count; i++) {
        SnapFile *sf = &c.files[i];
        FileRef  *f  = sf->f;
        f->content = ContentFromBlocks(sf->map.data.size, sf->blocks, sf->block_count);
        if (write && sf->map.data.size <= r->whole_max) {     /* a small file is its one chunk */
            f->manifest = sf->chunk_count ? sf->chunks[0].id : Store_Put(r, Obj_Chunk, Str8(0, 0));
        } else if (write) {
            ArenaTemp scratch = ScratchGet(&ba, 1);
            Manifest m = {0};
            m.chunker     = sf->map.data.size <= r->whole_max ? Str8Lit("whole") : Str8C(sf->ck.id);
            m.content     = f->content;
            m.size        = sf->map.data.size;
            m.chunks      = sf->chunks;
            m.chunk_count = sf->chunk_count;
            f->manifest   = Repo_PutManifest(r, &m);
            ScratchRelease(scratch);
        }
        OS_FileUnmap(sf->map);
    }
    ScratchRelease(temp);
}

/* hash (and with `store`, chunk and store) files, in batches that bound
 * mapped bytes and open files */
void Repo_HashFiles(Repo *r, FileRef **todo, u64 todo_count, b32 store) {
    /* many new objects: one pack file instead of a file per object. The
     * estimate counts one object per small file, and a manifest plus a
     * chunk per average chunk size for bigger ones; already stored objects
     * make it an overestimate. */
    b32 packing = b_false;
    if (store) {
        u64 objects = 0;
        for (u64 i = 0; i < todo_count; i++) objects += todo[i]->size <= r->whole_max ? 1 : 2 + todo[i]->size / CDC_AVG;
        packing = Pack_Wanted(r, objects) && Pack_Begin(r);
    }
    for (u64 lo = 0; lo < todo_count;) {
        u64 hi = lo, bytes = 0;
        while (hi < todo_count && hi - lo < BATCH_FILES && (hi == lo || bytes + todo[hi]->size <= r->batch_bytes)) {
            bytes += todo[hi]->size;
            hi++;
        }
        snapshot_batch(r, todo + lo, hi - lo, store);
        lo = hi;
    }
    if (packing) Pack_End(r);
}

/* store bytes that aren't a file on disk (a merge result) as `path` would be */
FileRef Repo_StoreBytes(Repo *r, String8 path, String8 data, b32 exec) {
    FileRef f = {0};
    f.path = Str8Copy(r->arena, path);
    f.size = data.size;
    f.exec = exec;
    ArenaTemp t = ScratchGet(&r->arena, 1);
    Chunker ck = Repo_ChunkerFor(r, path);
    b32 whole = data.size <= r->whole_max;
    ChunkLens lens = {0};
    if (whole) {
        lens.v = PushArrayNoZero(t.arena, u32, 1);
        if (data.size) lens.v[lens.count++] = (u32)data.size;
    } else {
        lens = ChunkBuffer(t.arena, &ck, data, r->threads);
    }
    ChunkRef *chunks = PushArrayNoZero(t.arena, ChunkRef, lens.count + 1);
    u64 at = 0;
    for (u64 k = 0; k < lens.count; k++) {
        chunks[k].len = lens.v[k];
        chunks[k].id  = Store_Put(r, Obj_Chunk, Str8(data.str + at, lens.v[k]));
        at += lens.v[k];
    }
    ContentCtx cc;
    ContentBegin(&cc, data.size);
    ContentUpdate(&cc, data);
    f.content = ContentEnd(&cc);
    if (whole) {                                  /* a small file is its one chunk */
        f.manifest = lens.count ? chunks[0].id : Store_Put(r, Obj_Chunk, Str8(0, 0));
        ScratchRelease(t);
        return f;
    }
    Manifest m = {0};
    m.chunker     = Str8C(ck.id);
    m.content     = f.content;
    m.size        = data.size;
    m.chunks      = chunks;
    m.chunk_count = lens.count;
    f.manifest    = Repo_PutManifest(r, &m);
    ScratchRelease(t);
    return f;
}

/* ------------------------------------------------------------------ */
/* trees <-> flat file lists */

typedef struct WalkNode WalkNode;
struct WalkNode { WalkNode *next; FileRef f; };
typedef struct { WalkNode *first, *last; u64 count; } WalkList;

/* files[lo..hi) all share the first `skip` bytes of path; sorted, so each
 * subdirectory's files are contiguous */
/* With `dirs` (building the index's own tree), directories the index
 * remembers a tree for are taken as they are, and every directory's tree
 * is collected into `dirs` for the next time. */
typedef struct { IndexDir *v; u64 count, cap; u64 built; } DirOut;

internal u64 dirout_push(Repo *r, DirOut *d, String8 prefix, Hash id) {
    if (d->count == d->cap) {
        u64 cap = d->cap ? d->cap * 2 : 64;
        IndexDir *v = PushArrayNoZero(r->arena, IndexDir, cap);
        if (d->count) MemCopy(v, d->v, sizeof(IndexDir) * d->count);
        d->v = v; d->cap = cap;
    }
    d->v[d->count] = (IndexDir){ prefix, id };
    return d->count++;
}

internal Hash build_tree(Repo *r, FileList files, u64 lo, u64 hi, usize skip, DirOut *dirs) {
    ArenaTemp scratch = ScratchGet(&r->arena, 1);
    Tree t = {0};
    t.entries = PushArray(scratch.arena, TreeEntry, hi - lo);
    u64 i = lo;
    while (i < hi) {
        String8 rest  = Str8Skip(files.v[i].path, skip);
        usize   slash = Str8FindByte(rest, '/');
        TreeEntry *e  = &t.entries[t.count++];
        if (slash == STR8_NOT_FOUND) {
            FileRef *f = &files.v[i];
            e->kind    = f->exec ? Entry_Exec : Entry_File;
            e->id      = f->manifest;
            e->content = f->content;
            e->size    = f->size;
            e->name    = rest;
            i++;
        } else {
            String8 prefix = Str8Prefix(files.v[i].path, skip + slash + 1); /* "dir/.../name/" */
            u64 j = i;
            while (j < hi && Str8HasPrefix(files.v[j].path, prefix)) j++;
            e->kind = Entry_Dir;
            e->name = Str8Prefix(rest, slash);
            Hash cached;
            if (dirs && Index_DirTree(r, prefix, &cached) && Store_Exists(r, cached)) {
                e->id = cached;                   /* unchanged since the last commit: keep it and what's under it */
                IndexDir *under;
                u64 nu = Index_DirsUnder(r, prefix, &under);
                for (u64 k = 0; k < nu; k++) if (!HashIsZero(under[k].id)) dirout_push(r, dirs, under[k].prefix, under[k].id);
            } else if (dirs) {
                u64 slot = dirout_push(r, dirs, Str8Copy(r->arena, prefix), (Hash){0});
                e->id = build_tree(r, files, i, j, prefix.size, dirs);
                dirs->v[slot].id = e->id;
                dirs->built++;
            } else {
                e->id = build_tree(r, files, i, j, prefix.size, 0);
            }
            i = j;
        }
    }
    Hash id = Store_Put(r, Obj_Tree, Tree_Encode(scratch.arena, &t));
    ScratchRelease(scratch);
    return id;
}

Hash Repo_BuildTree(Repo *r, FileList files) {
    for (u64 i = 0; i < files.count; i++) {
        if (HashIsZero(files.v[i].manifest)) {
            OS_DieF("internal: %.*s was not snapshotted", Str8Expand(files.v[i].path));
        }
    }
    b32 own = files.v == r->index.v && files.count == r->index.count;
    if (!own) return build_tree(r, files, 0, files.count, 0, 0);
    if (r->index_tree_ok && Store_Exists(r, r->index_tree)) return r->index_tree;
    /* the index's own tree: only directories that changed are hashed again */
    DirOut dirs = {0};
    Hash tree = build_tree(r, files, 0, files.count, 0, &dirs);
    r->index_dirs = dirs.v;
    r->index_dir_count = dirs.count;
    r->index_dir_cap = dirs.cap;
    r->index_tree = tree;                         /* remembered in the index: status needn't read HEAD's tree */
    r->index_tree_ok = b_true;
    r->index_dirty = b_true;
    return tree;
}

/* after moving the index to `tree`: if it now is exactly that tree (no
 * staged change was kept), remember so, as a commit would, and status
 * needn't read the tree. Only directories that changed are hashed again,
 * and nothing is written. (git primes its cache-tree the same way.) */
void Index_PrimeTree(Repo *r, Hash tree) {
    for (u64 i = 0; i < r->index.count; i++) if (HashIsZero(r->index.v[i].manifest)) return;
    b32 dry = r->dry_store;
    r->dry_store = b_true;
    Hash got = Repo_BuildTree(r, r->index);
    r->dry_store = dry;
    if (!HashMatch(got, tree)) r->index_tree_ok = b_false;   /* the directory trees it hashed stay: they're checked before reuse */
    else r->index_dirty = b_true;
}

internal void flatten_into(Repo *r, Hash tree, String8 prefix, WalkList *out) {
    Tree t = Repo_TreeCached(r, tree)->tree;
    for (u64 i = 0; i < t.count; i++) {
        TreeEntry *e = &t.entries[i];
        String8 path = Str8PathJoin(r->arena, prefix, e->name);
        if (e->kind == Entry_Dir) {
            flatten_into(r, e->id, path, out);
        } else {
            WalkNode *n = PushStruct(r->arena, WalkNode);
            n->f.path     = path;
            n->f.manifest = e->id;
            n->f.content  = e->content;
            n->f.size     = e->size;
            n->f.exec     = e->kind == Entry_Exec;
            SLLQueuePush(out->first, out->last, n);
            out->count++;
        }
    }
}

/* the whole tree as a sorted file list. Computed once per tree id; each
 * call gets its own copy of the array (callers may change it), the path
 * strings are shared */
FileList Repo_FlattenTree(Repo *r, Hash tree) {
    TreeCacheNode *c = Repo_TreeCached(r, tree);
    if (!c->has_flat) {
        WalkList walk = {0};
        flatten_into(r, tree, Str8(0, 0), &walk);
        FileList l = {0};
        l.v = PushArrayNoZero(r->arena, FileRef, walk.count + 1);
        for (WalkNode *n = walk.first; n; n = n->next) l.v[l.count++] = n->f;
        filelist_ensure_sorted(l);   /* trees are written in path order; no-op normally */
        c->flat = l;
        c->has_flat = b_true;
    }
    FileList out = { PushArrayNoZero(r->arena, FileRef, c->flat.count + 1), c->flat.count };
    if (out.count) MemCopy(out.v, c->flat.v, sizeof(FileRef) * out.count);
    return out;
}

/* Tree comparison, as git's diff-tree: walk both trees together by entry
 * name; equal ids are skipped whole, differing directories are descended
 * into, and a directory facing a file (or nothing) contributes every file
 * under it. A one-file commit in a 100-directory tree reads 2 trees, not 101. */
typedef struct { FileRef *v; u64 count, cap; } FileVec;

internal void filevec_push(Repo *r, FileVec *l, FileRef f) {
    if (l->count == l->cap) {
        u64 cap = l->cap ? l->cap * 2 : 64;
        FileRef *v = PushArrayNoZero(r->arena, FileRef, cap);
        if (l->count) MemCopy(v, l->v, sizeof(FileRef) * l->count);
        l->v = v; l->cap = cap;
    }
    l->v[l->count++] = f;
}

internal FileRef entry_file(String8 path, TreeEntry *e) {
    FileRef f = {0};
    f.path = path; f.manifest = e->id; f.content = e->content; f.size = e->size; f.exec = e->kind == Entry_Exec;
    return f;
}

internal void tree_all(Repo *r, Hash tree, String8 prefix, FileVec *out) {
    FileList l = Repo_FlattenTree(r, tree);
    for (u64 i = 0; i < l.count; i++) {
        FileRef f = l.v[i];
        f.path = Str8PathJoin(r->arena, prefix, f.path);
        filevec_push(r, out, f);
    }
}

/* one side's entry: a file, or every file of a directory */
internal void entry_all(Repo *r, TreeEntry *e, String8 path, FileVec *out) {
    if (e->kind == Entry_Dir) tree_all(r, e->id, path, out);
    else filevec_push(r, out, entry_file(path, e));
}

internal i32 entry_key_cmp(TreeEntry *x, TreeEntry *y) {
    usize n = Min(x->name.size, y->name.size);
    i32 c = MemCmp(x->name.str, y->name.str, n);
    if (c) return c;
    /* one name is a prefix of the other: the next byte is '/' for a directory, nothing for a file */
    i32 bx = x->name.size > n ? x->name.str[n] : x->kind == Entry_Dir ? '/' : -1;
    i32 by = y->name.size > n ? y->name.str[n] : y->kind == Entry_Dir ? '/' : -1;
    return bx < by ? -1 : bx > by ? 1 : 0;
}

internal b32 tree_in_order(Tree *t) {
    for (u64 k = 1; k < t->count; k++) if (entry_key_cmp(&t->entries[k - 1], &t->entries[k]) >= 0) return b_false;
    return b_true;
}

internal void tree_diff(Repo *r, Hash a, Hash b, String8 prefix, FileVec *oa, FileVec *ob) {
    Tree ta = HashIsZero(a) ? (Tree){0} : Repo_TreeCached(r, a)->tree;
    Tree tb = HashIsZero(b) ? (Tree){0} : Repo_TreeCached(r, b)->tree;
    if (!tree_in_order(&ta) || !tree_in_order(&tb)) {   /* (gyt never writes one) list both whole: still right, just slower */
        if (!HashIsZero(a)) tree_all(r, a, prefix, oa);
        if (!HashIsZero(b)) tree_all(r, b, prefix, ob);
        return;
    }
    /* entries are written in path order, a directory sorting as "name/"
     * (build_tree): merge the two lists by that key. A name that is a file
     * on one side and a directory on the other has two keys, and comes out
     * as one file removed and the directory's files added, which it is. */
    u64 i = 0, j = 0;
    while (i < ta.count || j < tb.count) {
        i32 c = i >= ta.count ? 1 : j >= tb.count ? -1 : entry_key_cmp(&ta.entries[i], &tb.entries[j]);
        if (c < 0) { TreeEntry *e = &ta.entries[i++]; entry_all(r, e, Str8PathJoin(r->arena, prefix, e->name), oa); continue; }
        if (c > 0) { TreeEntry *e = &tb.entries[j++]; entry_all(r, e, Str8PathJoin(r->arena, prefix, e->name), ob); continue; }
        TreeEntry *ea = &ta.entries[i++], *eb = &tb.entries[j++];
        b32 dira = ea->kind == Entry_Dir, dirb = eb->kind == Entry_Dir;
        if (HashMatch(ea->id, eb->id) && ea->kind == eb->kind) continue;
        String8 path = Str8PathJoin(r->arena, prefix, ea->name);
        if (dira && dirb) { tree_diff(r, ea->id, eb->id, path, oa, ob); continue; }
        entry_all(r, ea, path, oa);
        entry_all(r, eb, path, ob);
    }
}

void Repo_TreeDiffFiles(Repo *r, Hash a, Hash b, FileList *out_a, FileList *out_b) {
    FileVec oa = {0}, ob = {0};
    if (!HashMatch(a, b)) tree_diff(r, a, b, Str8(0, 0), &oa, &ob);
    *out_a = (FileList){ oa.v, oa.count };
    *out_b = (FileList){ ob.v, ob.count };
    filelist_ensure_sorted(*out_a);
    filelist_ensure_sorted(*out_b);
}

FileList Repo_CommitFiles(Repo *r, Hash commit) {
    ArenaTemp t = ScratchGet(&r->arena, 1);
    Hash tree = Repo_ReadCommit(t.arena, r, commit).tree;
    ScratchRelease(t);
    return Repo_FlattenTree(r, tree);
}

/* ------------------------------------------------------------------ */
/* shared work stack (see gyt.h) */

void WorkStack_Init(WorkStack *ws, Arena *arena, u32 item_size) {
    MemZero(ws, sizeof(*ws));
    ws->arena = arena;
    ws->item  = item_size;
}

void WorkStack_Push(WorkStack *ws, void const *item) {
    if (ws->count == ws->cap) {
        u64 cap = ws->cap ? ws->cap * 2 : 1024;
        u8 *v = (u8*)ArenaPushAligned(ws->arena, cap * ws->item, 8);
        if (ws->count) MemCopy(v, ws->v, ws->count * ws->item);
        ws->v = v;
        ws->cap = cap;
    }
    MemCopy(ws->v + ws->count * ws->item, item, ws->item);
    ws->count++;
    ws->pushed_since++;
}

void WorkStack_Run(WorkStack *ws, u32 threads, OS_ThreadFn *worker, void *ctx) {
    if (!ws->count) return;
    ws->sync = OS_SyncAlloc();
    OS_ParallelRun(Max(threads, 1u), worker, ctx);
    OS_SyncFree(ws->sync);
    ws->sync = 0;
}

b32 WorkStack_Pop(WorkStack *ws, void *out) {
    OS_SyncLock(ws->sync);
    while (!ws->count && ws->active) { ws->waiting++; OS_SyncWait(ws->sync); ws->waiting--; }
    if (!ws->count) {                                  /* nothing queued, nobody working: done */
        OS_SyncWakeAll(ws->sync);
        OS_SyncUnlock(ws->sync);
        return b_false;
    }
    ws->count--;
    MemCopy(out, ws->v + ws->count * ws->item, ws->item);
    ws->active++;
    OS_SyncUnlock(ws->sync);
    return b_true;
}

void WorkStack_Lock(WorkStack *ws) {
    OS_SyncLock(ws->sync);
    ws->pushed_since = 0;
}

void WorkStack_Finish(WorkStack *ws) {
    ws->active--;
    if ((ws->pushed_since && ws->waiting) || (!ws->count && !ws->active)) OS_SyncWakeAll(ws->sync);
    OS_SyncUnlock(ws->sync);
}
