#include "gyt.h"

/*
 * Remotes, the client side: clone, fetch, pull, push, remote, ls-remote.
 *
 * URLs, like git's:
 *   /path, ./path, file:///path       a local repository (runs `gyt serve`)
 *   user@host:path, ssh://host/path   over ssh (runs `gyt serve` remotely;
 *                                     GYT_SSH overrides the ssh command,
 *                                     GYT_REMOTE_GYT the remote gyt binary)
 *   gyt://host[:port]/path            a `gyt daemon`
 *   http[s]://[user:pw@]host/path     `gyt http-backend` behind a web server,
 *                                     or `gyt daemon --http` (gyt_http.c)
 *
 * Config, like git's:
 *   [remote "origin"]  url = ...   fetch = +refs/heads/<b>:refs/remotes/origin/<b> (as a glob)
 *   [branch "main"]    remote = origin   merge = refs/heads/main
 */

#define DAEMON_PORT 9419

typedef enum { Url_Local, Url_Ssh, Url_Daemon, Url_Http } UrlKind;
typedef struct { UrlKind kind; String8 host; u16 port; String8 path; } Url;

internal Url url_parse(Arena *arena, String8 s) {
    Url u = {0};
    if (Http_IsUrl(s)) { u.kind = Url_Http; u.path = s; return u; }
    if (Str8HasPrefix(s, Str8Lit("gyt://")) || Str8HasPrefix(s, Str8Lit("ssh://"))) {
        u.kind = s.str[0] == 'g' ? Url_Daemon : Url_Ssh;
        String8 rest = Str8Skip(s, 6);
        usize slash = Str8FindByte(rest, '/');
        String8 hostport = slash == STR8_NOT_FOUND ? rest : Str8Prefix(rest, slash);
        u.path = slash == STR8_NOT_FOUND ? Str8Lit("/") : Str8Skip(rest, slash);
        usize colon = Str8FindByteRev(hostport, ':');
        u.host = colon == STR8_NOT_FOUND ? hostport : Str8Prefix(hostport, colon);
        u.port = colon == STR8_NOT_FOUND ? 0 : (u16)Str8ToU64(Str8Skip(hostport, colon + 1), 10);
        if (u.kind == Url_Daemon && !u.port) u.port = DAEMON_PORT;
        return u;
    }
    if (Str8HasPrefix(s, Str8Lit("file://"))) { u.kind = Url_Local; u.path = Str8Skip(s, 7); return u; }
    /* scp-like "host:path": a colon before any slash (but not a Windows
     * drive like "C:\\dir") */
    usize colon = Str8FindByte(s, ':'), slash = Str8FindByte(s, '/');
    b32 drive = colon == 1 && s.size > 2 && s.str[2] == '\\';
    if (colon != STR8_NOT_FOUND && colon > 0 && !drive && (slash == STR8_NOT_FOUND || colon < slash)) {
        u.kind = Url_Ssh;
        u.host = Str8Prefix(s, colon);
        u.path = Str8Skip(s, colon + 1);
        return u;
    }
    u.kind = Url_Local;
    u.path = s.size && s.str[0] == '/' ? s : Str8PathJoin(arena, OS_GetCwd(arena), s);
    return u;
}

/* single-quote for a remote shell */
internal String8 sh_quote(Arena *arena, String8 s) {
    String8List l = {0};
    Str8ListPush(arena, &l, Str8Lit("'"));
    for (usize i = 0; i < s.size; i++) {
        if (s.str[i] == '\'') Str8ListPush(arena, &l, Str8Lit("'\\''"));
        else Str8ListPush(arena, &l, Str8(&s.str[i], 1));
    }
    Str8ListPush(arena, &l, Str8Lit("'"));
    return Str8ListJoin(arena, &l, Str8Lit(""));
}

/* http links have no connection: each step is its own request */
typedef struct { Conn *c; i64 pid; RefAd ad; String8 url; b32 http; } Link;

internal Link link_open(Arena *arena, String8 url_text) {
    Link l = {0};
    l.url = url_text;
    if (Http_IsUrl(url_text)) {
        l.http = b_true;
        l.ad = Http_Advert(arena, url_text);
        return l;
    }
    Url u = url_parse(arena, url_text);
    if (u.kind == Url_Daemon) {
        i32 fd = OS_TcpConnect(u.host, u.port);
        if (fd < 0) OS_DieF("unable to connect to %.*s:%u", Str8Expand(u.host), u.port);
        l.c = Conn_Open(arena, fd, fd);
        Conn_SendMsg(l.c, Str8F(arena, "serve %.*s", Str8Expand(u.path)));
    } else {
        String8 argv[16];
        u32 argc = 0;
        if (u.kind == Url_Local) {
            argv[argc++] = OS_SelfExe(arena);
            argv[argc++] = Str8Lit("serve");
            argv[argc++] = u.path;
        } else {
            String8 ssh = OS_GetEnv(Str8Lit("GYT_SSH"));
            if (!ssh.size) ssh = Str8Lit("ssh");
            while (ssh.size && argc < 8) { String8 w = Str8Eat(&ssh, ' '); if (w.size) argv[argc++] = w; }   /* "ssh -i key" */
            if (u.port) { argv[argc++] = Str8Lit("-p"); argv[argc++] = Str8F(arena, "%u", u.port); }
            argv[argc++] = u.host;
            String8 gyt = OS_GetEnv(Str8Lit("GYT_REMOTE_GYT"));
            if (!gyt.size) gyt = Str8Lit("gyt");
            argv[argc++] = Str8F(arena, "%.*s serve %.*s", Str8Expand(gyt), Str8Expand(sh_quote(arena, u.path)));
        }
        OS_Child ch = OS_SpawnPiped(argv, argc);
        if (!ch.pid) OS_DieF("cannot run %.*s", Str8Expand(argv[0]));
        l.pid = ch.pid;
        l.c = Conn_Open(arena, ch.from_child, ch.to_child);
    }
    Frame f = Conn_Expect(arena, l.c, F_MSG);
    l.ad = Proto_ParseAdvert(arena, f.payload);
    return l;
}

internal void link_close(Link *l) {
    if (l->http) return;
    ArenaTemp t = ScratchGet(0, 0);
    Conn_SendMsg(l->c, Str8Lit("bye"));
    Conn_Flush(l->c);
    OS_Close(l->c->wfd);
    if (l->c->rfd != l->c->wfd) OS_Close(l->c->rfd);
    if (l->pid) OS_ChildWait(l->pid);
    ScratchRelease(t);
}

/* ------------------------------------------------------------------ */
/* remote config */

typedef struct { String8 name, url; } RemoteSpec;

/* a configured remote's name, or a URL used directly */
internal RemoteSpec remote_resolve(Arena *arena, Repo *r, String8 name_or_url) {
    RemoteSpec rs = {0};
    String8 url;
    if (Config_Get(arena, r, Str8F(arena, "remote.%.*s.url", Str8Expand(name_or_url)), &url)) {
        rs.name = name_or_url; rs.url = url;
    } else {
        rs.url = name_or_url;
    }
    return rs;
}

internal String8 default_remote(Arena *arena, Repo *r) {
    Head h = Repo_Head(r);
    String8 v;
    if (!h.detached && Config_Get(arena, r, Str8F(arena, "branch.%.*s.remote", Str8Expand(h.branch)), &v)) return v;
    return Str8Lit("origin");
}

internal String8 config_path(Arena *arena, Repo *r) { return Str8PathJoin(arena, r->dir, Str8Lit("config")); }

internal void set_upstream(Arena *arena, Repo *r, String8 branch, String8 remote, String8 remote_branch) {
    Config_Set(arena, config_path(arena, r), Str8F(arena, "branch.%.*s.remote", Str8Expand(branch)), remote);
    Config_Set(arena, config_path(arena, r), Str8F(arena, "branch.%.*s.merge", Str8Expand(branch)),
               Str8F(arena, "refs/heads/%.*s", Str8Expand(remote_branch)));
}

typedef struct { Hash *v; u64 count; } HashList;

/* every local ref tip: what we tell a server we have */
internal HashList local_tips(Arena *arena, Repo *r) {
    HashList v = {0};
    char const *kinds[] = { "heads", "tags", "remotes" };
    u64 cap = 64;
    v.v = PushArrayNoZero(arena, Hash, cap);
    for (u32 k = 0; k < 3; k++) {
        String8List names = Repo_Refs(arena, r, Str8C(kinds[k]));
        for (String8Node *n = names.first; n; n = n->next) {
            Hash id;
            if (!Repo_ReadRef(r, Str8F(arena, "refs/%s/%.*s", kinds[k], Str8Expand(n->string)), &id)) continue;
            if (v.count == cap) { Hash *b = PushArrayNoZero(arena, Hash, cap * 2); MemCopy(b, v.v, sizeof(Hash) * cap); v.v = b; cap *= 2; }
            v.v[v.count++] = id;
        }
    }
    return v;
}

/* ------------------------------------------------------------------ */
/* fetch */

internal void ref_line(Arena *arena, char flag, String8 summary, String8 from, String8 to, char const *suffix) {
    OS_EPrintF(" %c %-17.*s %-10.*s -> %.*s%s\n", flag, Str8Expand(summary), Str8Expand(from), Str8Expand(to), suffix);
    Unused(arena);
}

/* fetch a remote's branches into refs/remotes/<name>/ (and new tags) */
/* quiet: no ref lines; progress: show the transfer progress line */
internal Link do_fetch(Arena *arena, Repo *r, RemoteSpec rs, b32 keep_open, b32 quiet, b32 progress) {
    Link l = link_open(arena, rs.url);
    u64 n = l.ad.count;
    String8 *local = PushArrayNoZero(arena, String8, n + 1);
    Hash *wants = PushArrayNoZero(arena, Hash, n + 1);
    u64 nw = 0;
    for (u64 i = 0; i < n; i++) {
        String8 ref = l.ad.names[i];
        local[i] = Str8(0, 0);
        if (Str8HasPrefix(ref, Str8Lit("refs/heads/")) && rs.name.size) local[i] = Str8F(arena, "refs/remotes/%.*s/%.*s", Str8Expand(rs.name), Str8Expand(Str8Skip(ref, 11)));
        else if (Str8HasPrefix(ref, Str8Lit("refs/tags/"))) { Hash have; if (!Repo_ReadRef(r, ref, &have)) local[i] = ref; }
        if (!local[i].size) continue;
        if (!Store_Exists(r, l.ad.ids[i])) {
            b32 dup = b_false;
            for (u64 k = 0; k < nw; k++) dup |= HashMatch(wants[k], l.ad.ids[i]);
            if (!dup) wants[nw++] = l.ad.ids[i];
        }
    }
    HashList haves = local_tips(arena, r);
    if (nw) {
        String8List msg = {0};
        Str8ListPush(arena, &msg, Str8Lit("fetch\ncaps lz\n"));
        /* a partial clone keeps its filter for every fetch from that remote */
        String8 filter;
        if (rs.name.size && Config_Get(arena, r, Str8F(arena, "remote.%.*s.partialclonefilter", Str8Expand(rs.name)), &filter)) {
            if (l.ad.caps_filter) Str8ListPushF(arena, &msg, "filter %.*s\n", Str8Expand(filter));
            else OS_EPrintF("warning: the remote doesn't support filters; fetching everything\n");
        }
        for (u64 i = 0; i < nw; i++) Str8ListPushF(arena, &msg, "want %.*s\n", Str8Expand(HashToHex(arena, wants[i])));
        for (u64 i = 0; i < haves.count; i++) Str8ListPushF(arena, &msg, "have %.*s\n", Str8Expand(HashToHex(arena, haves.v[i])));
        if (l.http) Http_Fetch(arena, r, l.url, Str8ListJoin(arena, &msg, Str8Lit("")), progress ? "Receiving objects" : 0);
        else {
            Conn_SendMsg(l.c, Str8ListJoin(arena, &msg, Str8Lit("")));
            Proto_RecvObjects(l.c, r, progress ? "Receiving objects" : 0);
        }
        if (!Proto_Connected(r, wants, nw, haves.v, haves.count)) OS_Die(Str8Lit("remote did not send all necessary objects"));
    }
    b32 printed = b_false;
    for (u64 i = 0; i < n; i++) {
        if (!local[i].size) continue;
        Hash old = {0};
        b32 had = Repo_ReadRef(r, local[i], &old);
        if (had && HashMatch(old, l.ad.ids[i])) continue;
        Repo_SetReflogMsg(r, Str8F(arena, "fetch: %s", !had ? "storing head" : Repo_IsAncestor(r, old, l.ad.ids[i]) ? "fast-forward" : "forced-update"));
        Repo_WriteRef(r, local[i], l.ad.ids[i]);
        if (quiet) continue;
        if (!printed) { OS_EPrintF("From %.*s\n", Str8Expand(Url_Redact(arena, rs.url))); printed = b_true; }
        String8 short_from = Str8HasPrefix(l.ad.names[i], Str8Lit("refs/heads/")) ? Str8Skip(l.ad.names[i], 11) : Str8Skip(l.ad.names[i], 10);
        String8 short_to = Str8HasPrefix(local[i], Str8Lit("refs/remotes/")) ? Str8Skip(local[i], 13) : Str8Skip(local[i], 10);
        b32 tag = Str8HasPrefix(local[i], Str8Lit("refs/tags/"));
        if (!had) ref_line(arena, '*', tag ? Str8Lit("[new tag]") : Str8Lit("[new branch]"), short_from, short_to, "");
        else if (Repo_IsAncestor(r, old, l.ad.ids[i])) ref_line(arena, ' ', Str8F(arena, "%.*s..%.*s", Str8Expand(Hash_Short(arena, old)), Str8Expand(Hash_Short(arena, l.ad.ids[i]))), short_from, short_to, "");
        else ref_line(arena, '+', Str8F(arena, "%.*s...%.*s", Str8Expand(Hash_Short(arena, old)), Str8Expand(Hash_Short(arena, l.ad.ids[i]))), short_from, short_to, "  (forced update)");
    }
    if (rs.name.size && l.ad.head_target.size) {
        Repo_WriteSymref(r, Str8F(arena, "refs/remotes/%.*s/HEAD", Str8Expand(rs.name)),
                         Str8F(arena, "refs/remotes/%.*s/%.*s", Str8Expand(rs.name), Str8Expand(Str8Skip(l.ad.head_target, 11))));
    }
    if (!keep_open) link_close(&l);
    if (nw) Gc_Auto(r, quiet);
    return l;
}

i32 Cmd_Fetch(Arena *arena, String8 *args, u32 count) {
    String8 name = {0};
    b32 quiet = b_false, all = b_false;
    for (u32 i = 0; i < count; i++) {
        if (Arg_Is(args[i], "-q") || Arg_Is(args[i], "--quiet")) quiet = b_true;
        else if (Arg_Is(args[i], "--all")) all = b_true;
        else if (args[i].size && args[i].str[0] == '-') OS_DieF("unknown option '%.*s'", Str8Expand(args[i]));
        else if (!name.size) name = args[i];
    }
    Repo *r = Repo_Open(arena);
    if (all) {
        String8List cfg = Config_List(arena, r, b_false, b_false);
        for (String8Node *n = cfg.first; n; n = n->next) {
            String8 kv = n->string;
            if (!Str8HasPrefix(kv, Str8Lit("remote.")) || Str8FindSubstr(kv, Str8Lit(".url=")) == STR8_NOT_FOUND) continue;
            String8 nm = Str8Substr(kv, 7, Str8FindSubstr(kv, Str8Lit(".url=")));
            do_fetch(arena, r, remote_resolve(arena, r, nm), b_false, quiet, !quiet);
        }
        return 0;
    }
    if (!name.size) name = default_remote(arena, r);
    RemoteSpec rs = remote_resolve(arena, r, name);
    if (!rs.name.size && !Str8Match(name, rs.url)) OS_DieF("'%.*s' does not appear to be a gyt repository", Str8Expand(name));
    do_fetch(arena, r, rs, b_false, quiet, !quiet);
    return 0;
}

/* ------------------------------------------------------------------ */
/* clone */

global String8 g_clone_dir;

internal void clone_die_hint(String8 msg) {
    Unused(msg);
    if (g_clone_dir.size) {
        OS_EPrintF("hint: what was downloaded is kept in '%.*s'; run 'gyt fetch' there to resume,\n"
                   "hint: then 'gyt checkout <branch>'\n", Str8Expand(g_clone_dir));
    }
}

i32 Cmd_Clone(Arena *arena, String8 *args, u32 count) {
    String8 url = {0}, dir = {0}, branch = {0}, filter = {0};
    b32 bare = b_false, quiet = b_false, no_checkout = b_false, sparse = b_false;
    for (u32 i = 0; i < count; i++) {
        String8 a = args[i];
        if ((Arg_Is(a, "-b") || Arg_Is(a, "--branch")) && i + 1 < count) branch = args[++i];
        else if (Arg_Is(a, "--bare")) bare = b_true;
        else if (Arg_Is(a, "-q") || Arg_Is(a, "--quiet")) quiet = b_true;
        else if (Arg_Is(a, "-n") || Arg_Is(a, "--no-checkout")) no_checkout = b_true;
        else if (Str8HasPrefix(a, Str8Lit("--filter="))) filter = Str8Skip(a, 9);
        else if (Arg_Is(a, "--sparse")) sparse = b_true;
        else if (Arg_Is(a, "--filter") && i + 1 < count) filter = args[++i];
        else if (a.size && a.str[0] == '-') OS_DieF("unknown option '%.*s'", Str8Expand(a));
        else if (!url.size) url = a;
        else dir = a;
    }
    if (!url.size) OS_Die(Str8Lit("You must specify a repository to clone."));
    u64 limit;
    if (filter.size && !Proto_ParseFilter(filter, &limit)) OS_DieF("invalid filter '%.*s' (try chunks, blob:none, size:100m)", Str8Expand(filter));
    if (!dir.size) {
        String8 p = url;
        while (p.size && p.str[p.size - 1] == '/') p = Str8Chop(p, 1);
        usize cut = Max(Str8FindByteRev(p, '/') + 1, Str8FindByteRev(p, ':') + 1);
        if (cut > p.size) cut = 0;
        dir = Str8Skip(p, cut);
        if (Str8HasPrefix(Str8Suffix(dir, 4), Str8Lit(".gyt")) || Str8HasPrefix(Str8Suffix(dir, 4), Str8Lit(".git"))) dir = Str8Chop(dir, 4);
        if (bare) dir = Str8Cat2(arena, dir, Str8Lit(".gyt"));
    }
    String8 abs = dir.str[0] == '/' ? dir : Str8PathJoin(arena, OS_GetCwd(arena), dir);
    OS_Stat st = OS_StatPath(abs);
    if (st.kind != OS_Kind_None && (st.kind != OS_Kind_Dir || OS_DirList(arena, abs).count)) {
        OS_DieF("destination path '%.*s' already exists and is not an empty directory.", Str8Expand(dir));
    }
    /* a URL that is a local path is resolved before we chdir away */
    Url u = url_parse(arena, url);
    if (u.kind == Url_Local) url = u.path;
    if (!quiet) OS_EPrintF("Cloning into %s'%.*s'...\n", bare ? "bare repository " : "", Str8Expand(dir));
    Repo_Init(arena, abs, Str8Lit("master"), bare);
    if (!OS_ChDir(abs)) OS_DieF("cannot enter '%.*s'", Str8Expand(abs));
    g_clone_dir = dir;
    OS_SetDieHook(clone_die_hint);
    Repo *r = Repo_Open(arena);
    Config_Set(arena, config_path(arena, r), Str8Lit("remote.origin.url"), url);
    Config_Set(arena, config_path(arena, r), Str8Lit("remote.origin.fetch"), Str8Lit("+refs/heads/*:refs/remotes/origin/*"));
    if (filter.size) {                                      /* a partial clone: origin has what's left out */
        Config_Set(arena, config_path(arena, r), Str8Lit("remote.origin.promisor"), Str8Lit("true"));
        Config_Set(arena, config_path(arena, r), Str8Lit("remote.origin.partialclonefilter"), filter);
        Config_Set(arena, config_path(arena, r), Str8Lit("extensions.partialclone"), Str8Lit("origin"));
        r->partial_remote = Str8Lit("origin");
    }
    if (sparse && !bare) Sparse_Init(arena, r);            /* the top level only, until sparse-checkout set */
    RemoteSpec rs = { Str8Lit("origin"), url };
    Link l = do_fetch(arena, r, rs, b_false, b_true, !quiet);
    OS_SetDieHook(0);

    if (!branch.size && l.ad.head_target.size) branch = Str8Skip(l.ad.head_target, 11);
    Hash tip;
    if (!branch.size || !Repo_ReadRef(r, Str8F(arena, "refs/remotes/origin/%.*s", Str8Expand(branch)), &tip)) {
        if (l.ad.count == 0) { OS_EPrintF("warning: You appear to have cloned an empty repository.\n"); return 0; }
        if (branch.size) OS_DieF("Remote branch %.*s not found in upstream origin", Str8Expand(branch));
        return 0;
    }
    Repo_SetReflogMsg(r, Str8F(arena, "clone: from %.*s", Str8Expand(Url_Redact(arena, url))));
    Repo_WriteBranch(r, branch, tip);
    Repo_SetHeadBranch(r, branch);
    set_upstream(arena, r, branch, Str8Lit("origin"), branch);
    if (!bare && !no_checkout) {
        ScanOpts so = { .untracked = b_true, .no_head = b_true };   /* nothing checked out yet */
        WorkState ws = Repo_State(r, so);
        Worktree_MoveTo(r, &ws, Repo_CommitFiles(r, tip), b_false, Move_Checkout);
        Index_PrimeTree(r, Repo_ReadCommit(arena, r, tip).tree);
        Index_Save(r);
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* pull: fetch, then merge the upstream */

i32 Cmd_Pull(Arena *arena, String8 *args, u32 count) {
    String8 pos[2] = {0};
    u32 npos = 0;
    b32 ff_only = b_false, quiet = b_false;
    i32 rebase = -1;                                       /* -1: pull.rebase decides */
    for (u32 i = 0; i < count; i++) {
        if (Arg_Is(args[i], "--ff-only")) ff_only = b_true;
        else if (Arg_Is(args[i], "-q") || Arg_Is(args[i], "--quiet")) quiet = b_true;
        else if (Arg_Is(args[i], "-r") || Arg_Is(args[i], "--rebase")) rebase = 1;
        else if (Arg_Is(args[i], "--no-rebase")) rebase = 0;
        else if (Arg_Is(args[i], "--ff") || Arg_Is(args[i], "--no-edit")) {}
        else if (args[i].size && args[i].str[0] == '-') OS_DieF("unknown option '%.*s'", Str8Expand(args[i]));
        else if (npos < 2) pos[npos++] = args[i];
    }
    Repo *r = Repo_OpenWork(arena);
    Head h = Repo_Head(r);
    String8 remote = npos ? pos[0] : default_remote(arena, r);
    String8 branch = npos > 1 ? pos[1] : Str8(0, 0);
    if (!branch.size && !h.detached) {
        String8 merge;
        if (Config_Get(arena, r, Str8F(arena, "branch.%.*s.merge", Str8Expand(h.branch)), &merge) && Str8HasPrefix(merge, Str8Lit("refs/heads/"))) branch = Str8Skip(merge, 11);
        else if (!npos) {
            OS_EPrintF("There is no tracking information for the current branch.\n"
                       "Please specify which branch you want to merge with.\n\n    gyt pull <remote> <branch>\n\n"
                       "If you wish to set tracking information for this branch you can do so with:\n\n"
                       "    gyt branch --set-upstream-to=%.*s/<branch> %.*s\n\n", Str8Expand(remote), Str8Expand(h.branch));
            return 1;
        }
    }
    if (!branch.size) branch = h.branch;
    RemoteSpec rs = remote_resolve(arena, r, remote);
    do_fetch(arena, r, rs, b_false, quiet, !quiet);
    String8 target = rs.name.size ? Str8F(arena, "refs/remotes/%.*s/%.*s", Str8Expand(rs.name), Str8Expand(branch)) : Str8F(arena, "refs/heads/%.*s", Str8Expand(branch));
    Hash tip;
    if (!Repo_ReadRef(r, target, &tip)) OS_DieF("couldn't find remote ref %.*s", Str8Expand(branch));
    if (rebase < 0) rebase = Config_Bool(arena, r, Str8Lit("pull.rebase"), b_false);
    if (rebase) {
        String8 rargs[2];
        u32 nr = 0;
        if (quiet) rargs[nr++] = Str8Lit("-q");
        rargs[nr++] = target;
        return Cmd_Rebase(arena, rargs, nr);
    }
    String8 margs[4];
    u32 nm = 0;
    if (ff_only) margs[nm++] = Str8Lit("--ff-only");
    margs[nm++] = Str8Lit("-m");
    margs[nm++] = Str8F(arena, "Merge branch '%.*s' of %.*s", Str8Expand(branch), Str8Expand(Url_Redact(arena, rs.url)));
    margs[nm++] = target;
    return Cmd_Merge(arena, margs, nm);
}

/* ------------------------------------------------------------------ */
/* push */

typedef struct {
    String8 src;        /* local ref, "" for a delete */
    String8 dst;        /* full remote ref */
    Hash    old, neu;
    b32     force;
    char const *status; /* 0 = to send; else why it isn't sent */
} PushRef;

internal String8 full_ref(Arena *arena, String8 name) {
    if (Str8HasPrefix(name, Str8Lit("refs/"))) return name;
    return Str8F(arena, "refs/heads/%.*s", Str8Expand(name));
}

internal String8 short_ref(String8 full) {
    if (Str8HasPrefix(full, Str8Lit("refs/heads/"))) return Str8Skip(full, 11);
    if (Str8HasPrefix(full, Str8Lit("refs/tags/"))) return Str8Skip(full, 10);
    return full;
}

i32 Cmd_Push(Arena *arena, String8 *args, u32 count) {
    b32 force = b_false, set_up = b_false, del = b_false, tags = b_false, quiet = b_false;
    String8 *pos = PushArrayNoZero(arena, String8, count + 1);
    u32 npos = 0;
    for (u32 i = 0; i < count; i++) {
        String8 a = args[i];
        if (Arg_Is(a, "-f") || Arg_Is(a, "--force")) force = b_true;
        else if (Arg_Is(a, "-u") || Arg_Is(a, "--set-upstream")) set_up = b_true;
        else if (Arg_Is(a, "-d") || Arg_Is(a, "--delete")) del = b_true;
        else if (Arg_Is(a, "--tags")) tags = b_true;
        else if (Arg_Is(a, "-q") || Arg_Is(a, "--quiet")) quiet = b_true;
        else if (a.size && a.str[0] == '-') OS_DieF("unknown option '%.*s'", Str8Expand(a));
        else pos[npos++] = a;
    }
    Repo *r = Repo_Open(arena);
    Head h = Repo_Head(r);
    String8 remote = npos ? pos[0] : default_remote(arena, r);
    RemoteSpec rs = remote_resolve(arena, r, remote);
    if (!rs.name.size && Str8Match(remote, Str8Lit("origin"))) {
        OS_Die(Str8Lit("No configured push destination.\nEither specify the URL from the command-line or configure a remote repository using\n\n"
                       "    gyt remote add <name> <url>\n\nand then push using the remote name\n\n    gyt push <name>"));
    }

    /* what to push */
    PushRef *refs = PushArray(arena, PushRef, count + 256);
    u32 nr = 0;
    for (u32 i = 1; i < npos; i++) {
        String8 spec = pos[i];
        PushRef *p = &refs[nr++];
        if (spec.size && spec.str[0] == '+') { p->force = b_true; spec = Str8Skip(spec, 1); }
        usize colon = Str8FindByte(spec, ':');
        String8 src = colon == STR8_NOT_FOUND ? spec : Str8Prefix(spec, colon);
        String8 dst = colon == STR8_NOT_FOUND ? spec : Str8Skip(spec, colon + 1);
        if (del) { src = Str8(0, 0); dst = spec; }
        p->src = src;
        p->dst = full_ref(arena, dst);
        if (src.size) {
            Hash tag;
            if (Repo_ReadRef(r, Str8F(arena, "refs/tags/%.*s", Str8Expand(src)), &tag) && colon == STR8_NOT_FOUND) p->dst = Str8F(arena, "refs/tags/%.*s", Str8Expand(src));
            p->neu = Repo_Resolve(r, src);
        }
    }
    if (npos <= 1 && !tags) {
        if (h.detached) OS_Die(Str8Lit("You are not currently on a branch."));
        if (!h.has_commit) OS_DieF("src refspec %.*s does not match any", Str8Expand(h.branch));
        String8 merge, dst = h.branch;
        if (Config_Get(arena, r, Str8F(arena, "branch.%.*s.merge", Str8Expand(h.branch)), &merge)) dst = short_ref(merge);
        refs[nr++] = (PushRef){ .src = h.branch, .dst = full_ref(arena, dst), .neu = h.commit };
    }
    if (tags) {
        String8List tl = Repo_Refs(arena, r, Str8Lit("tags"));
        for (String8Node *n = tl.first; n; n = n->next) {
            Hash id;
            Repo_ReadRef(r, Str8F(arena, "refs/tags/%.*s", Str8Expand(n->string)), &id);
            refs[nr++] = (PushRef){ .src = n->string, .dst = Str8F(arena, "refs/tags/%.*s", Str8Expand(n->string)), .neu = id };
        }
    }

    Link l = link_open(arena, rs.url);
    u32 to_send = 0;
    for (u32 i = 0; i < nr; i++) {
        PushRef *p = &refs[i];
        b32 exists = RefAd_Find(&l.ad, p->dst, &p->old);
        if (!p->src.size && !exists) { p->status = "remote ref does not exist"; continue; }
        if (exists && HashMatch(p->old, p->neu)) { p->status = "up-to-date"; continue; }
        if (Str8HasPrefix(p->dst, Str8Lit("refs/tags/")) && exists && !(force || p->force) && p->src.size) { p->status = "already exists"; continue; }
        if (exists && p->src.size && !(force || p->force)) {
            if (!Store_Exists(r, p->old)) { p->status = "fetch first"; continue; }
            if (!Repo_IsAncestor(r, p->old, p->neu)) { p->status = "non-fast-forward"; continue; }
        }
        to_send++;
    }
    b32 all_uptodate = b_true;
    for (u32 i = 0; i < nr; i++) if (!refs[i].status || !Str8Match(Str8C(refs[i].status), Str8Lit("up-to-date"))) all_uptodate = b_false;
    if (all_uptodate) {
        link_close(&l);
        if (!quiet) OS_EPrintF("Everything up-to-date\n");
        return 0;
    }

    String8List remote_status = {0};
    if (to_send) {
        String8List msg = {0};
        Str8ListPush(arena, &msg, Str8Lit("push\n"));
        Ident me = Config_IdentSoft(arena, r);
        Str8ListPushF(arena, &msg, "ident %.*s <%.*s>\n", Str8Expand(me.name), Str8Expand(me.email));   /* for locks */
        u64 ntips = 0;
        Hash *tips = PushArrayNoZero(arena, Hash, nr + 1);
        for (u32 i = 0; i < nr; i++) {
            PushRef *p = &refs[i];
            if (p->status) continue;
            Str8ListPushF(arena, &msg, "update %.*s %.*s %.*s%s\n", Str8Expand(HashToHex(arena, p->old)),
                          Str8Expand(HashToHex(arena, p->neu)), Str8Expand(p->dst), (force || p->force) ? " force" : "");
            if (!HashIsZero(p->neu)) tips[ntips++] = p->neu;
        }
        ObjList objs = Proto_Needed(arena, r, tips, ntips, l.ad.ids, l.ad.count);
        String8 status;
        if (l.http) {
            String8 updates = Str8Skip(Str8ListJoin(arena, &msg, Str8Lit("")), 5);    /* without "push\n" */
            status = Http_Push(arena, r, l.url, updates, objs, l.ad.caps_lz, quiet ? 0 : "Writing objects");
        } else {
            Conn_SendMsg(l.c, Str8ListJoin(arena, &msg, Str8Lit("")));
            Proto_SendObjects(l.c, r, objs, l.ad.caps_lz, quiet ? 0 : "Writing objects");
            status = Conn_Expect(arena, l.c, F_MSG).payload;
        }
        for (String8 rest = status; rest.size;) Str8ListPush(arena, &remote_status, Str8Eat(&rest, '\n'));
    }
    link_close(&l);

    /* report like git */
    b32 failed = b_false, nonff = b_false;
    if (!quiet) OS_EPrintF("To %.*s\n", Str8Expand(Url_Redact(arena, rs.url)));
    for (u32 i = 0; i < nr; i++) {
        PushRef *p = &refs[i];
        String8 from = p->src.size ? short_ref(full_ref(arena, p->src)) : Str8Lit("");
        String8 to = short_ref(p->dst);
        if (p->status) {
            if (Str8Match(Str8C(p->status), Str8Lit("up-to-date"))) continue;
            failed = b_true;
            nonff |= Str8Match(Str8C(p->status), Str8Lit("non-fast-forward")) || Str8Match(Str8C(p->status), Str8Lit("fetch first"));
            OS_EPrintF(" ! [rejected]        %.*s -> %.*s (%s)\n", Str8Expand(from), Str8Expand(to), p->status);
            continue;
        }
        String8 result = {0};
        for (String8Node *n = remote_status.first; n; n = n->next) {
            String8 line = n->string, word = Str8Eat(&line, ' '), ref = Str8Eat(&line, ' ');
            if (Str8Match(ref, p->dst)) result = Str8Match(word, Str8Lit("ok")) ? Str8Lit("") : line.size ? line : Str8Lit("rejected");
        }
        if (!result.str) result = Str8Lit("no status from the server");
        if (result.size) {
            failed = b_true;
            OS_EPrintF(" ! [remote rejected] %.*s -> %.*s (%.*s)\n", Str8Expand(from), Str8Expand(to), Str8Expand(result));
            continue;
        }
        if (rs.name.size && Str8HasPrefix(p->dst, Str8Lit("refs/heads/"))) {
            String8 tracking = Str8F(arena, "refs/remotes/%.*s/%.*s", Str8Expand(rs.name), Str8Expand(to));
            Repo_SetReflogMsg(r, Str8Lit("update by push"));
            if (HashIsZero(p->neu)) Repo_DeleteRef(r, tracking); else Repo_WriteRef(r, tracking, p->neu);
        }
        b32 track = set_up && rs.name.size && p->src.size && Str8HasPrefix(p->dst, Str8Lit("refs/heads/"));
        if (track) set_upstream(arena, r, p->src, rs.name, to);       /* -u works with -q too */
        if (quiet) continue;
        if (HashIsZero(p->neu)) OS_EPrintF(" - [deleted]         %.*s\n", Str8Expand(to));
        else if (HashIsZero(p->old)) OS_EPrintF(" * %-17s %.*s -> %.*s\n", Str8HasPrefix(p->dst, Str8Lit("refs/tags/")) ? "[new tag]" : "[new branch]", Str8Expand(from), Str8Expand(to));
        else if (Store_Exists(r, p->old) && Repo_IsAncestor(r, p->old, p->neu)) OS_EPrintF("   %.*s..%.*s  %.*s -> %.*s\n", Str8Expand(Hash_Short(arena, p->old)), Str8Expand(Hash_Short(arena, p->neu)), Str8Expand(from), Str8Expand(to));
        else OS_EPrintF(" + %.*s...%.*s %.*s -> %.*s (forced update)\n", Str8Expand(Hash_Short(arena, p->old)), Str8Expand(Hash_Short(arena, p->neu)), Str8Expand(from), Str8Expand(to));
        if (track) OS_EPrintF("branch '%.*s' set up to track '%.*s/%.*s'.\n", Str8Expand(p->src), Str8Expand(rs.name), Str8Expand(to));
    }
    if (failed) {
        OS_ErrorF("failed to push some refs to '%.*s'", Str8Expand(Url_Redact(arena, rs.url)));
        if (nonff) OS_EPrintF("hint: Updates were rejected because the remote contains work that you do not\n"
                              "hint: have locally. Integrate the remote changes (e.g.\n"
                              "hint: 'gyt pull ...') before pushing again.\n");
        return 1;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* remote, ls-remote */

i32 Cmd_Remote(Arena *arena, String8 *args, u32 count) {
    Repo *r = Repo_Open(arena);
    b32 verbose = count && (Arg_Is(args[0], "-v") || Arg_Is(args[0], "--verbose"));
    if (!count || verbose) {
        String8List cfg = Config_List(arena, r, b_false, b_false);
        for (String8Node *n = cfg.first; n; n = n->next) {
            usize at = Str8FindSubstr(n->string, Str8Lit(".url="));
            if (!Str8HasPrefix(n->string, Str8Lit("remote.")) || at == STR8_NOT_FOUND) continue;
            String8 name = Str8Substr(n->string, 7, at), url = Str8Skip(n->string, at + 5);
            if (verbose) OS_PrintF("%.*s\t%.*s (fetch)\n%.*s\t%.*s (push)\n", Str8Expand(name), Str8Expand(url), Str8Expand(name), Str8Expand(url));
            else OS_PrintF("%.*s\n", Str8Expand(name));
        }
        return 0;
    }
    String8 sub = args[0];
    String8 key_url = count > 1 ? Str8F(arena, "remote.%.*s.url", Str8Expand(args[1])) : Str8Lit("");
    String8 have;
    if (Arg_Is(sub, "add") && count == 3) {
        if (Config_Get(arena, r, key_url, &have)) { OS_ErrorF("remote %.*s already exists.", Str8Expand(args[1])); return 3; }
        Config_Set(arena, config_path(arena, r), key_url, args[2]);
        Config_Set(arena, config_path(arena, r), Str8F(arena, "remote.%.*s.fetch", Str8Expand(args[1])),
                   Str8F(arena, "+refs/heads/*:refs/remotes/%.*s/*", Str8Expand(args[1])));
        return 0;
    }
    if ((Arg_Is(sub, "remove") || Arg_Is(sub, "rm")) && count == 2) {
        if (!Config_Get(arena, r, key_url, &have)) { OS_ErrorF("No such remote: '%.*s'", Str8Expand(args[1])); return 2; }
        Config_Set(arena, config_path(arena, r), key_url, Str8(0, 0));
        Config_Set(arena, config_path(arena, r), Str8F(arena, "remote.%.*s.fetch", Str8Expand(args[1])), Str8(0, 0));
        String8List refs = Repo_Refs(arena, r, Str8F(arena, "remotes/%.*s", Str8Expand(args[1])));
        for (String8Node *n = refs.first; n; n = n->next) Repo_DeleteRef(r, Str8F(arena, "refs/remotes/%.*s/%.*s", Str8Expand(args[1]), Str8Expand(n->string)));
        Repo_DeleteRef(r, Str8F(arena, "refs/remotes/%.*s/HEAD", Str8Expand(args[1])));
        return 0;
    }
    if (Arg_Is(sub, "set-url") && count == 3) {
        if (!Config_Get(arena, r, key_url, &have)) { OS_ErrorF("No such remote '%.*s'", Str8Expand(args[1])); return 2; }
        Config_Set(arena, config_path(arena, r), key_url, args[2]);
        return 0;
    }
    if (Arg_Is(sub, "get-url") && count == 2) {
        if (!Config_Get(arena, r, key_url, &have)) { OS_ErrorF("No such remote '%.*s'", Str8Expand(args[1])); return 2; }
        OS_PrintF("%.*s\n", Str8Expand(have));
        return 0;
    }
    OS_Die(Str8Lit("usage: gyt remote [-v] | add <name> <url> | remove <name> | set-url <name> <url> | get-url <name>"));
}

i32 Cmd_LsRemote(Arena *arena, String8 *args, u32 count) {
    b32 heads = b_false, tags = b_false;
    String8 where = {0};
    for (u32 i = 0; i < count; i++) {
        if (Arg_Is(args[i], "--heads") || Arg_Is(args[i], "-h")) heads = b_true;
        else if (Arg_Is(args[i], "--tags") || Arg_Is(args[i], "-t")) tags = b_true;
        else if (args[i].size && args[i].str[0] == '-') OS_DieF("unknown option '%.*s'", Str8Expand(args[i]));
        else where = args[i];
    }
    Repo *r = Repo_TryOpen(arena);
    if (!where.size) where = r ? default_remote(arena, r) : Str8Lit("origin");
    String8 url = r ? remote_resolve(arena, r, where).url : where;
    Link l = link_open(arena, url);
    if (!heads && !tags) {
        Hash head;
        if (l.ad.head_target.size && RefAd_Find(&l.ad, l.ad.head_target, &head)) OS_PrintF("%.*s\tHEAD\n", Str8Expand(HashToHex(arena, head)));
        else if (!HashIsZero(l.ad.head_detached)) OS_PrintF("%.*s\tHEAD\n", Str8Expand(HashToHex(arena, l.ad.head_detached)));
    }
    for (u64 i = 0; i < l.ad.count; i++) {
        b32 is_head = Str8HasPrefix(l.ad.names[i], Str8Lit("refs/heads/")), is_tag = Str8HasPrefix(l.ad.names[i], Str8Lit("refs/tags/"));
        if ((heads || tags) && !((heads && is_head) || (tags && is_tag))) continue;
        OS_PrintF("%.*s\t%.*s\n", Str8Expand(HashToHex(arena, l.ad.ids[i])), Str8Expand(l.ad.names[i]));
    }
    link_close(&l);
    return 0;
}

/* ------------------------------------------------------------------ */
/* partial clones: fetching what was left out, by id, from the promisor remote */

void Promisor_Fetch(Repo *r, Hash *ids, u64 n) {
    if (!n || !r->partial_remote.size) return;
    ArenaTemp t = ScratchGet(0, 0);
    Arena *arena = t.arena;
    String8 url;
    if (!Config_Get(arena, r, Str8F(arena, "remote.%.*s.url", Str8Expand(r->partial_remote)), &url)) {
        OS_DieF("partial clone: remote '%.*s' (which has the missing objects) is not configured", Str8Expand(r->partial_remote));
    }
    char const *label = n > 16 && OS_IsTerminal(OS_STDERR) ? "Fetching objects" : 0;
    if (Http_IsUrl(url)) {
        Http_Objects(arena, r, url, ids, n, label);
    } else {
        Link l = link_open(arena, url);
        if (!l.ad.caps_objects) OS_DieF("partial clone: %.*s can't send objects by id (an older gyt?)", Str8Expand(Url_Redact(arena, url)));
        Conn_SendMsg(l.c, Str8Lit("objects\ncaps lz\n"));
        Proto_RequestObjects(l.c, ids, n);
        Proto_RecvStream(l.c, r, n, label);
        link_close(&l);
    }
    ScratchRelease(t);
}

/* ------------------------------------------------------------------ */
/* a one-message request (locks): send it, get the reply */

String8 Remote_Request(Arena *arena, Repo *r, String8 url, String8 msg, char const *http_op) {
    Unused(r);
    if (Http_IsUrl(url)) return Http_Request(arena, url, msg, http_op);
    Link l = link_open(arena, url);
    Conn_SendMsg(l.c, msg);
    String8 reply = Str8Copy(arena, Conn_Expect(arena, l.c, F_MSG).payload);
    link_close(&l);
    return reply;
}
