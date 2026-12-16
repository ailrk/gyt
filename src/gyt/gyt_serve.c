#include "gyt.h"

/*
 * The server side.
 *
 *   gyt serve [--read-only] <path>   speak the protocol on stdin/stdout: what
 *                                     ssh runs remotely, and what a local
 *                                     clone/fetch/push spawns
 *   gyt daemon [options]             listen on TCP (gyt://host/path); each
 *                                     connection gets its own `gyt serve`
 *                                     child with the socket as stdin/stdout
 *
 * Daemon options, like git daemon's: --port=N (9419), --listen=<host>,
 * --base-path=<dir> (requested paths are inside it), --export-all (else a
 * repo needs a "gyt-daemon-export-ok" file), --enable=receive-pack (allow
 * push; off by default, the daemon has no authentication), --verbose.
 */

#define DAEMON_PORT 9419

/* ------------------------------------------------------------------ */
/* push: check and apply ref updates */

typedef struct { Hash old, neu; String8 ref; b32 force; } Update;

internal String8 check_update(Arena *arena, Repo *r, Update *u) {
    if (!Str8HasPrefix(u->ref, Str8Lit("refs/heads/")) && !Str8HasPrefix(u->ref, Str8Lit("refs/tags/"))) return Str8Lit("funny refname");
    if (!Repo_ValidRefName(Str8Skip(u->ref, 5))) return Str8Lit("funny refname");
    Head h = Repo_Head(r);
    if (!r->bare && !h.detached && Str8Match(u->ref, Str8F(arena, "refs/heads/%.*s", Str8Expand(h.branch)))) {
        return Str8Lit("branch is currently checked out");       /* git's receive.denyCurrentBranch */
    }
    Hash cur;
    b32 exists = Repo_ReadRef(r, u->ref, &cur);
    if (exists ? !HashMatch(cur, u->old) : !HashIsZero(u->old)) return Str8Lit("stale info");
    if (HashIsZero(u->neu)) return Str8Lit("");                    /* delete */
    if (exists && !u->force) {
        if (Str8HasPrefix(u->ref, Str8Lit("refs/tags/"))) return Str8Lit("already exists");
        if (!Repo_IsAncestor(r, cur, u->neu)) return Str8Lit("non-fast-forward");
    }
    return Str8Lit("");
}

internal void serve_push(Arena *arena, Repo *r, Conn *c, String8 msg, b32 read_only) {
    if (read_only) { Conn_SendError(c, Str8Lit("pushing is not allowed here")); OS_Exit(1); }
    Update *ups = PushArray(arena, Update, msg.size / 64 + 2);
    u32 n = 0;
    for (String8 rest = msg; rest.size;) {
        String8 line = Str8Eat(&rest, '\n');
        if (!Str8HasPrefix(line, Str8Lit("update "))) continue;
        line = Str8Skip(line, 7);
        Update *u = &ups[n];
        if (!HashFromHex(Str8Eat(&line, ' '), &u->old) || !HashFromHex(Str8Eat(&line, ' '), &u->neu)) continue;
        u->ref = Str8Eat(&line, ' ');
        u->force = Str8Match(line, Str8Lit("force"));
        n++;
    }
    /* everything a ref points at now is complete: the base for the connectivity check */
    String8List heads = Repo_Refs(arena, r, Str8Lit("heads")), tags = Repo_Refs(arena, r, Str8Lit("tags"));
    Hash *have = PushArrayNoZero(arena, Hash, heads.node_count + tags.node_count + 1);
    u64 nh = 0;
    for (String8Node *x = heads.first; x; x = x->next) if (Repo_ReadBranch(r, x->string, &have[nh])) nh++;
    for (String8Node *x = tags.first; x; x = x->next) if (Repo_ReadRef(r, Str8F(arena, "refs/tags/%.*s", Str8Expand(x->string)), &have[nh])) nh++;

    Proto_RecvObjects(c, r, 0);

    String8List out = {0};
    for (u32 i = 0; i < n; i++) {
        Update *u = &ups[i];
        String8 why = check_update(arena, r, u);
        if (!why.size && !HashIsZero(u->neu) && !Proto_Connected(r, &u->neu, 1, have, nh)) why = Str8Lit("missing necessary objects");
        if (!why.size && !Repo_UpdateRef(r, u->ref, u->old, u->neu, &why)) {}
        if (why.size) Str8ListPushF(arena, &out, "ng %.*s %.*s\n", Str8Expand(u->ref), Str8Expand(why));
        else Str8ListPushF(arena, &out, "ok %.*s\n", Str8Expand(u->ref));
    }
    Conn_SendMsg(c, Str8ListJoin(arena, &out, Str8Lit("")));
    Conn_Flush(c);
    Gc_Auto(r, b_true);         /* after the client has its answer */
}

/* ------------------------------------------------------------------ */
/* fetch: send what the client lacks */

internal void serve_fetch(Arena *arena, Repo *r, Conn *c, String8 msg) {
    u64 cap = msg.size / 70 + 2, nw = 0, nh = 0;
    Hash *wants = PushArrayNoZero(arena, Hash, cap), *haves = PushArrayNoZero(arena, Hash, cap);
    for (String8 rest = msg; rest.size;) {
        String8 line = Str8Eat(&rest, '\n');
        Hash id;
        if (Str8HasPrefix(line, Str8Lit("want ")) && HashFromHex(Str8Skip(line, 5), &id)) {
            if (!Store_Exists(r, id)) { Conn_SendError(c, Str8Lit("want of an object the server doesn't have")); OS_Exit(1); }
            wants[nw++] = id;
        } else if (Str8HasPrefix(line, Str8Lit("have ")) && HashFromHex(Str8Skip(line, 5), &id)) {
            haves[nh++] = id;
        }
    }
    ObjList objs = Proto_Needed(arena, r, wants, nw, haves, nh);
    Proto_SendObjects(c, r, objs, 0);
}

/* ------------------------------------------------------------------ */
/* serve */

internal void serve_session(Arena *arena, Repo *r, Conn *c, b32 read_only) {
    Conn_SendMsg(c, Proto_Advertise(arena, r));
    Conn_Flush(c);
    for (;;) {
        if (Conn_AtEOF(c)) break;                 /* client went away without "bye" */
        ArenaTemp t = ScratchGet(&arena, 1);
        Frame f = Conn_Expect(t.arena, c, F_MSG);
        String8 body = f.payload;
        String8 cmd = Str8Eat(&body, '\n');
        if (Str8Match(cmd, Str8Lit("bye"))) { ScratchRelease(t); break; }
        if (Str8Match(cmd, Str8Lit("fetch"))) serve_fetch(t.arena, r, c, body);
        else if (Str8Match(cmd, Str8Lit("push"))) serve_push(t.arena, r, c, body, read_only);
        else { Conn_SendError(c, Str8F(t.arena, "unknown command '%.*s'", Str8Expand(cmd))); OS_Exit(1); }
        ScratchRelease(t);
    }
    Conn_Flush(c);
}

/* a path from a daemon client: inside base, no ".." */
internal String8 daemon_path(Arena *arena, String8 base, String8 req) {
    String8List parts = {0};
    for (String8 rest = req; rest.size;) {
        String8 p = Str8Eat(&rest, '/');
        if (!p.size || Str8Match(p, Str8Lit("."))) continue;
        if (Str8Match(p, Str8Lit(".."))) return Str8(0, 0);
        Str8ListPush(arena, &parts, p);
    }
    return Str8PathJoin(arena, base, Str8ListJoin(arena, &parts, Str8Lit("/")));
}

i32 Cmd_Serve(Arena *arena, String8 *args, u32 count) {
    b32 read_only = b_false, daemon_child = b_false, export_all = b_false;
    String8 path = {0}, base = {0};
    for (u32 i = 0; i < count; i++) {
        String8 a = args[i];
        if (Arg_Is(a, "--read-only")) read_only = b_true;
        else if (Arg_Is(a, "--daemon-child")) daemon_child = b_true;
        else if (Arg_Is(a, "--export-all")) export_all = b_true;
        else if (Str8HasPrefix(a, Str8Lit("--base-path="))) base = Str8Skip(a, 12);
        else if (a.size && a.str[0] == '-') OS_DieF("unknown option '%.*s'", Str8Expand(a));
        else path = a;
    }
    Conn *c = Conn_Open(arena, OS_STDIN, OS_STDOUT);
    if (daemon_child) {
        Frame f = Conn_Expect(arena, c, F_MSG);
        String8 req = f.payload;
        if (!Str8HasPrefix(req, Str8Lit("serve "))) { Conn_SendError(c, Str8Lit("bad request")); return 1; }
        path = daemon_path(arena, base, Str8Skip(req, 6));
        if (!path.size) { Conn_SendError(c, Str8Lit("no such repository")); return 1; }
    }
    if (!path.size) OS_Die(Str8Lit("usage: gyt serve [--read-only] <path>"));
    if (path.str[0] != '/') path = Str8PathJoin(arena, OS_GetCwd(arena), path);
    Repo *r = Repo_OpenAt(arena, path);
    if (!r) r = Repo_OpenAt(arena, Str8Cat2(arena, path, Str8Lit(".gyt")));
    if (!r || (daemon_child && !export_all && OS_StatPath(Str8PathJoin(arena, r->dir, Str8Lit("gyt-daemon-export-ok"))).kind != OS_Kind_File)) {
        Conn_SendError(c, Str8F(arena, "'%.*s' does not appear to be a gyt repository", Str8Expand(daemon_child ? Str8Skip(path, base.size) : path)));
        return 1;
    }
    serve_session(arena, r, c, read_only);
    return 0;
}

/* ------------------------------------------------------------------ */
/* daemon */

i32 Cmd_Daemon(Arena *arena, String8 *args, u32 count) {
    u16 port = DAEMON_PORT;
    String8 host = {0}, base = {0};
    b32 export_all = b_false, allow_push = b_false, verbose = b_false;
    for (u32 i = 0; i < count; i++) {
        String8 a = args[i];
        if (Str8HasPrefix(a, Str8Lit("--port="))) port = (u16)Str8ToU64(Str8Skip(a, 7), 10);
        else if (Str8HasPrefix(a, Str8Lit("--listen="))) host = Str8Skip(a, 9);
        else if (Str8HasPrefix(a, Str8Lit("--base-path="))) base = Str8Skip(a, 12);
        else if (Arg_Is(a, "--export-all")) export_all = b_true;
        else if (Arg_Is(a, "--enable=receive-pack")) allow_push = b_true;
        else if (Arg_Is(a, "--verbose")) verbose = b_true;
        else OS_DieF("unknown option '%.*s'", Str8Expand(a));
    }
    if (!base.size) base = OS_GetCwd(arena);
    else if (base.str[0] != '/') base = Str8PathJoin(arena, OS_GetCwd(arena), base);
    i32 lfd = OS_TcpListen(host, port);
    if (lfd < 0) OS_DieF("unable to listen on port %u", port);
    OS_ReapChildren();
    if (verbose) OS_EPrintF("[gyt daemon] ready on port %u, serving %.*s%s\n", port, Str8Expand(base), allow_push ? " (push enabled)" : "");
    String8 self = OS_SelfExe(arena);
    for (;;) {
        ArenaTemp t = ScratchGet(&arena, 1);
        String8 peer = {0};
        i32 fd = OS_TcpAccept(lfd, &peer, t.arena);
        if (fd < 0) { ScratchRelease(t); continue; }
        String8 argv[6];
        u32 argc = 0;
        argv[argc++] = self;
        argv[argc++] = Str8Lit("serve");
        argv[argc++] = Str8Lit("--daemon-child");
        argv[argc++] = Str8F(t.arena, "--base-path=%.*s", Str8Expand(base));
        if (export_all) argv[argc++] = Str8Lit("--export-all");
        if (!allow_push) argv[argc++] = Str8Lit("--read-only");
        i64 pid = OS_SpawnWithStdio(argv, argc, fd, fd);
        if (verbose) OS_EPrintF("[gyt daemon] connection from %.*s -> pid %lld\n", Str8Expand(peer), (long long)pid);
        OS_Close(fd);
        ScratchRelease(t);
    }
}
