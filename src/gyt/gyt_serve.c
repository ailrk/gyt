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
 *   gyt http-backend                 the protocol over HTTP: a CGI program for a
 *                                     web server, or raw HTTP on stdin/stdout
 *
 * Daemon options, like git daemon's: --port=N (9419; 8080 with --http),
 * --http (plain HTTP instead of the gyt protocol), --listen=<host>,
 * --base-path=<dir> (requested paths are inside it), --export-all (else a
 * repo needs a "gyt-daemon-export-ok" file), --enable=receive-pack (allow
 * push; off by default, the daemon has no authentication), --verbose.
 */

#define DAEMON_PORT      9419
#define DAEMON_HTTP_PORT 8080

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

/* stream_objects < 0: the full offer/bitmap/objects exchange (a two-way
 * stream); otherwise the objects alone follow, that many (HTTP, where the
 * offer was a separate push-check request) */
internal void serve_push(Arena *arena, Repo *r, Conn *c, String8 msg, b32 read_only, i64 stream_objects, String8 auth_user) {
    if (read_only) { Conn_SendError(c, Str8Lit("pushing is not allowed here")); OS_Exit(1); }
    Update *ups = PushArray(arena, Update, msg.size / 64 + 2);
    u32 n = 0;
    String8 pusher = auth_user;                    /* who, for locks: the authenticated user, else the email sent */
    for (String8 rest = msg; rest.size;) {
        String8 line = Str8Eat(&rest, '\n');
        if (Str8HasPrefix(line, Str8Lit("ident ")) && !auth_user.size) {
            String8 id = Str8Skip(line, 6);
            usize lt = Str8FindByteRev(id, '<'), gt = Str8FindByteRev(id, '>');
            pusher = lt != STR8_NOT_FOUND && gt != STR8_NOT_FOUND && gt > lt ? Str8Substr(id, lt + 1, gt) : id;
            continue;
        }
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

    if (stream_objects < 0) Proto_RecvObjects(c, r, 0);
    else Proto_RecvStream(c, r, (u64)stream_objects, 0);

    String8List out = {0};
    for (u32 i = 0; i < n; i++) {
        Update *u = &ups[i];
        String8 why = check_update(arena, r, u);
        if (!why.size && !HashIsZero(u->neu) && !Proto_Connected(r, &u->neu, 1, have, nh)) why = Str8Lit("missing necessary objects");
        if (!why.size && Str8HasPrefix(u->ref, Str8Lit("refs/heads/"))) why = Locks_CheckPush(arena, r, u->neu, have, nh, pusher);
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

typedef enum { Fetch_Stream, Fetch_Offer, Fetch_Wanted } FetchStep;

/* Stream: the whole exchange on a two-way stream. Over HTTP, Offer answers
 * with the candidate ids and Wanted reads the client's bitmap of them and
 * sends those objects; both recompute the same candidate list from the
 * wants and haves, so the server keeps no state between requests and never
 * sends anything those wants don't reach. */
internal void serve_fetch(Arena *arena, Repo *r, Conn *c, String8 msg, FetchStep step) {
    u64 cap = msg.size / 70 + 2, nw = 0, nh = 0;
    Hash *wants = PushArrayNoZero(arena, Hash, cap), *haves = PushArrayNoZero(arena, Hash, cap);
    b32 lz = b_false;
    u64 chunk_limit = ~(u64)0;
    for (String8 rest = msg; rest.size;) {
        String8 line = Str8Eat(&rest, '\n');
        Hash id;
        if (Str8Match(line, Str8Lit("caps lz"))) { lz = b_true; continue; }
        if (Str8HasPrefix(line, Str8Lit("filter "))) {
            if (!Proto_ParseFilter(Str8Skip(line, 7), &chunk_limit)) { Conn_SendError(c, Str8Lit("unknown filter")); OS_Exit(1); }
            continue;
        }
        if (Str8HasPrefix(line, Str8Lit("want ")) && HashFromHex(Str8Skip(line, 5), &id)) {
            if (!Store_Exists(r, id)) { Conn_SendError(c, Str8Lit("want of an object the server doesn't have")); OS_Exit(1); }
            wants[nw++] = id;
        } else if (Str8HasPrefix(line, Str8Lit("have ")) && HashFromHex(Str8Skip(line, 5), &id)) {
            haves[nh++] = id;
        }
    }
    ObjList objs = Proto_NeededFiltered(arena, r, wants, nw, haves, nh, chunk_limit);
    if (step == Fetch_Stream) Proto_SendObjects(c, r, objs, lz, 0);
    else if (step == Fetch_Offer) { Proto_SendOffer(c, objs); Conn_Flush(c); }
    else {
        u64 nwant = 0;
        u8 *want = Proto_RecvBitmap(arena, c, objs.count, &nwant);
        Proto_SendWanted(c, r, objs, want, nwant, lz, 0);
    }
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
        if (Str8Match(cmd, Str8Lit("fetch"))) serve_fetch(t.arena, r, c, body, Fetch_Stream);
        else if (Str8Match(cmd, Str8Lit("objects"))) Proto_ServeObjects(c, r, Str8FindSubstr(body, Str8Lit("caps lz")) != STR8_NOT_FOUND);
        else if (Str8Match(cmd, Str8Lit("push"))) serve_push(t.arena, r, c, body, read_only, -1, Str8(0, 0));
        else if (Str8Match(cmd, Str8Lit("locks"))) { Conn_SendMsg(c, Locks_Serve(t.arena, r, body, Str8(0, 0), !read_only)); Conn_Flush(c); }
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
/* http-backend: the protocol over HTTP
 *
 *   GET  <repo>/gyt/refs          the ref advertisement
 *   POST <repo>/gyt/fetch-offer   wants/haves -> candidate ids
 *   POST <repo>/gyt/fetch         wants/haves + bitmap -> those objects
 *   POST <repo>/gyt/push-check    ids -> bitmap of the ones missing here
 *   POST <repo>/gyt/push          ref updates + objects -> per-ref status
 *   POST <repo>/gyt/objects       object ids -> those objects (partial clones)
 *   POST <repo>/gyt/locks         lock, unlock, list (taking locks needs push rights)
 *
 * Bodies are protocol frames (Content-Type application/x-gyt). Protocol
 * errors are 'E' frames in a 200 response, like on the other transports;
 * HTTP errors are for routing and permissions.
 *
 * As a CGI program (the default) behind a web server that does TLS and
 * authentication: GYT_PROJECT_ROOT (or GIT_PROJECT_ROOT) + PATH_INFO name
 * the repository, which must contain gyt-daemon-export-ok unless
 * GYT_HTTP_EXPORT_ALL is set. Pushing needs an authenticated user
 * (REMOTE_USER) unless the repository's config says http.receivepack.
 * With --stdio it reads a raw HTTP request on stdin and answers on stdout:
 * what `gyt daemon --http` runs per connection.
 */

typedef struct {
    String8  method, path;
    ConnBody body;
    u64      length;
    b32      expect_continue;
    String8  remote_user;
} HttpReq;

internal i32 hex_val(u8 ch) {
    return ch >= '0' && ch <= '9' ? ch - '0' : ch >= 'a' && ch <= 'f' ? ch - 'a' + 10 : ch >= 'A' && ch <= 'F' ? ch - 'A' + 10 : -1;
}

internal String8 url_decode(Arena *arena, String8 s) {
    u8 *out = (u8*)ArenaPushAligned(arena, s.size + 1, 1);
    usize n = 0;
    for (usize i = 0; i < s.size; i++) {
        if (s.str[i] == '%' && i + 2 < s.size && hex_val(s.str[i + 1]) >= 0 && hex_val(s.str[i + 2]) >= 0) {
            out[n++] = (u8)(hex_val(s.str[i + 1]) * 16 + hex_val(s.str[i + 2]));
            i += 2;
        } else {
            out[n++] = s.str[i];
        }
    }
    return Str8(out, n);
}

internal b32 header_is(String8 name, char const *want) {
    String8 w = Str8C(want);
    if (name.size != w.size) return b_false;
    for (usize i = 0; i < w.size; i++) {
        u8 a = name.str[i], b = w.str[i];
        if (a >= 'A' && a <= 'Z') a = (u8)(a + 32);
        if (a != b) return b_false;
    }
    return b_true;
}

internal void http_head(Conn *c, b32 cgi, u32 code, char const *reason, char const *ctype) {
    ArenaTemp t = ScratchGet(0, 0);
    String8 h = cgi ? Str8F(t.arena, "Status: %u %s\r\nContent-Type: %s\r\nCache-Control: no-cache\r\n\r\n", code, reason, ctype)
                    : Str8F(t.arena, "HTTP/1.1 %u %s\r\nContent-Type: %s\r\nCache-Control: no-cache\r\nConnection: close\r\n\r\n", code, reason, ctype);
    OS_WriteFull(c->wfd, h);
    ScratchRelease(t);
}

internal i32 http_fail(Conn *c, b32 cgi, u32 code, char const *reason, String8 text) {
    http_head(c, cgi, code, reason, "text/plain; charset=utf-8");
    OS_WriteFull(c->wfd, text);
    OS_WriteFull(c->wfd, Str8Lit("\n"));
    return 0;
}

/* -1 unknown, else push allowed */
internal i32 config_receivepack(Arena *arena, Repo *r) {
    String8 v;
    if (!Config_Get(arena, r, Str8Lit("http.receivepack"), &v)) return -1;
    return Str8Match(v, Str8Lit("true")) || Str8Match(v, Str8Lit("1")) || Str8Match(v, Str8Lit("yes"));
}

internal i32 http_serve(Arena *arena, Conn *c, HttpReq *rq, String8 base, b32 export_all, b32 push_flag, b32 cgi) {
    usize at = Str8FindSubstr(rq->path, Str8Lit("/gyt/"));
    for (usize k = at; k != STR8_NOT_FOUND;) {               /* the last "/gyt/" names the operation */
        usize next = Str8FindSubstr(Str8Skip(rq->path, k + 1), Str8Lit("/gyt/"));
        if (next == STR8_NOT_FOUND) break;
        k = k + 1 + next; at = k;
    }
    if (at == STR8_NOT_FOUND) return http_fail(c, cgi, 404, "Not Found", Str8Lit("not a gyt URL (expected <repository>/gyt/<operation>)"));
    String8 op = Str8Skip(rq->path, at + 5), repo = Str8Prefix(rq->path, at);
    b32 is_get = Str8Match(rq->method, Str8Lit("GET")), is_post = Str8Match(rq->method, Str8Lit("POST"));
    b32 known = Str8Match(op, Str8Lit("refs")) || Str8Match(op, Str8Lit("fetch-offer")) || Str8Match(op, Str8Lit("fetch")) ||
                Str8Match(op, Str8Lit("push-check")) || Str8Match(op, Str8Lit("push")) || Str8Match(op, Str8Lit("objects")) ||
                Str8Match(op, Str8Lit("locks"));
    if (!known) return http_fail(c, cgi, 404, "Not Found", Str8F(arena, "unknown operation '%.*s'", Str8Expand(op)));
    if (Str8Match(op, Str8Lit("refs")) ? !is_get : !is_post) return http_fail(c, cgi, 405, "Method Not Allowed", Str8Lit("wrong method"));

    String8 path = daemon_path(arena, base, repo);
    Repo *r = path.size ? Repo_OpenAt(arena, path) : 0;
    if (!r && path.size) r = Repo_OpenAt(arena, Str8Cat2(arena, path, Str8Lit(".gyt")));
    if (!r || (!export_all && OS_StatPath(Str8PathJoin(arena, r->dir, Str8Lit("gyt-daemon-export-ok"))).kind != OS_Kind_File)) {
        return http_fail(c, cgi, 404, "Not Found", Str8F(arena, "'%.*s' does not appear to be a gyt repository", Str8Expand(repo)));
    }
    b32 pushing = Str8HasPrefix(op, Str8Lit("push"));
    i32 cfg = config_receivepack(arena, r);
    b32 may_write = cgi ? (cfg >= 0 ? cfg : rq->remote_user.size > 0) : (push_flag && cfg != 0);   /* push, and take locks */
    if (pushing) {
        b32 allowed = may_write;
        if (!allowed) {
            if (cgi && !rq->remote_user.size && cfg < 0) return http_fail(c, cgi, 401, "Unauthorized", Str8Lit("pushing requires an authenticated user"));
            return http_fail(c, cgi, 403, "Forbidden", Str8Lit("pushing is not allowed here"));
        }
    }
    if (rq->expect_continue && !cgi) OS_WriteFull(c->wfd, Str8Lit("HTTP/1.1 100 Continue\r\n\r\n"));
    Conn_SetBody(c, rq->body, rq->length);
    http_head(c, cgi, 200, "OK", "application/x-gyt");
    if (Str8Match(op, Str8Lit("refs"))) {
        Conn_SendMsg(c, Proto_Advertise(arena, r));
    } else if (Str8Match(op, Str8Lit("push-check"))) {
        u64 offered = 0, nwant = 0;
        u8 *bits = Proto_RecvOfferMissing(arena, c, r, &offered, &nwant);
        Proto_SendBitmap(c, bits, offered);
    } else {
        Frame f = Conn_Expect(arena, c, F_MSG);
        String8 body = f.payload;
        String8 cmd = Str8Eat(&body, '\n');
        if (Str8Match(op, Str8Lit("locks"))) {
            Conn_SendMsg(c, Locks_Serve(arena, r, body, rq->remote_user, may_write));
        } else if (Str8Match(op, Str8Lit("objects"))) {
            Proto_ServeObjects(c, r, Str8FindSubstr(body, Str8Lit("caps lz")) != STR8_NOT_FOUND);
        } else if (Str8Match(op, Str8Lit("push"))) {
            if (!Str8Match(cmd, Str8Lit("push"))) { Conn_SendError(c, Str8Lit("bad request")); return 0; }
            String8 first = body, count_line = Str8Eat(&first, '\n');
            i64 n = Str8HasPrefix(count_line, Str8Lit("objects ")) ? (i64)Str8ToU64(Str8Skip(count_line, 8), 10) : 0;
            serve_push(arena, r, c, body, b_false, n, rq->remote_user);
        } else {
            if (!Str8Match(cmd, Str8Lit("fetch"))) { Conn_SendError(c, Str8Lit("bad request")); return 0; }
            serve_fetch(arena, r, c, body, Str8Match(op, Str8Lit("fetch")) ? Fetch_Wanted : Fetch_Offer);
        }
    }
    Conn_Flush(c);
    return 0;
}

i32 Cmd_HttpBackend(Arena *arena, String8 *args, u32 count) {
    b32 stdio = b_false, export_all = b_false, read_only = b_false;
    String8 base = {0};
    for (u32 i = 0; i < count; i++) {
        String8 a = args[i];
        if (Arg_Is(a, "--stdio")) stdio = b_true;
        else if (Arg_Is(a, "--export-all")) export_all = b_true;
        else if (Arg_Is(a, "--read-only")) read_only = b_true;
        else if (Str8HasPrefix(a, Str8Lit("--base-path="))) base = Str8Skip(a, 12);
        else OS_DieF("unknown option '%.*s'", Str8Expand(a));
    }
    Conn *c = Conn_Open(arena, OS_STDIN, OS_STDOUT);
    HttpReq rq = {0};
    if (stdio) {
        String8 line = Conn_RawLine(arena, c, 8192);
        rq.method = Str8Eat(&line, ' ');
        String8 target = Str8Eat(&line, ' ');
        b32 chunked = b_false, have_length = b_false;
        for (;;) {
            String8 h = Conn_RawLine(arena, c, 8192);
            if (!h.size) break;
            usize colon = Str8FindByte(h, ':');
            if (colon == STR8_NOT_FOUND) continue;
            String8 name = Str8Prefix(h, colon), value = Str8Trim(Str8Skip(h, colon + 1));
            if (header_is(name, "content-length")) { rq.length = Str8ToU64(value, 10); have_length = b_true; }
            else if (header_is(name, "transfer-encoding")) chunked = Str8FindSubstr(value, Str8Lit("chunked")) != STR8_NOT_FOUND;
            else if (header_is(name, "expect")) rq.expect_continue = Str8FindSubstr(value, Str8Lit("100")) != STR8_NOT_FOUND;
        }
        usize q = Str8FindByte(target, '?');
        rq.path = url_decode(arena, q == STR8_NOT_FOUND ? target : Str8Prefix(target, q));
        rq.body = chunked ? Body_Chunked : Body_Length;
        if (!rq.method.size || !rq.path.size) return http_fail(c, b_false, 400, "Bad Request", Str8Lit("bad request"));
        if (Str8Match(rq.method, Str8Lit("POST")) && !chunked && !have_length) return http_fail(c, b_false, 411, "Length Required", Str8Lit("length required"));
    } else {
        rq.method = OS_GetEnv(Str8Lit("REQUEST_METHOD"));
        rq.path = OS_GetEnv(Str8Lit("PATH_INFO"));
        rq.remote_user = OS_GetEnv(Str8Lit("REMOTE_USER"));
        String8 len = OS_GetEnv(Str8Lit("CONTENT_LENGTH"));
        if (len.size) { rq.body = Body_Length; rq.length = Str8ToU64(len, 10); }
        else rq.body = Str8Match(rq.method, Str8Lit("POST")) ? Body_Raw : Body_Length;   /* the server already removed any chunking */
        if (!base.size) base = OS_GetEnv(Str8Lit("GYT_PROJECT_ROOT"));
        if (!base.size) base = OS_GetEnv(Str8Lit("GIT_PROJECT_ROOT"));
        export_all |= OS_GetEnv(Str8Lit("GYT_HTTP_EXPORT_ALL")).size > 0 || OS_GetEnv(Str8Lit("GIT_HTTP_EXPORT_ALL")).size > 0;
        if (!rq.method.size) OS_Die(Str8Lit("http-backend is a CGI program (REQUEST_METHOD is not set); use --stdio for raw HTTP"));
    }
    if (!base.size) base = OS_GetCwd(arena);
    else if (base.str[0] != '/') base = Str8PathJoin(arena, OS_GetCwd(arena), base);
    return http_serve(arena, c, &rq, base, export_all, !read_only, !stdio);
}

/* ------------------------------------------------------------------ */
/* daemon */

i32 Cmd_Daemon(Arena *arena, String8 *args, u32 count) {
    u16 port = DAEMON_PORT;
    String8 host = {0}, base = {0};
    b32 export_all = b_false, allow_push = b_false, verbose = b_false, http = b_false, port_set = b_false;
    for (u32 i = 0; i < count; i++) {
        String8 a = args[i];
        if (Str8HasPrefix(a, Str8Lit("--port="))) { port = (u16)Str8ToU64(Str8Skip(a, 7), 10); port_set = b_true; }
        else if (Arg_Is(a, "--http")) http = b_true;
        else if (Str8HasPrefix(a, Str8Lit("--listen="))) host = Str8Skip(a, 9);
        else if (Str8HasPrefix(a, Str8Lit("--base-path="))) base = Str8Skip(a, 12);
        else if (Arg_Is(a, "--export-all")) export_all = b_true;
        else if (Arg_Is(a, "--enable=receive-pack")) allow_push = b_true;
        else if (Arg_Is(a, "--verbose")) verbose = b_true;
        else OS_DieF("unknown option '%.*s'", Str8Expand(a));
    }
    if (http && !port_set) port = DAEMON_HTTP_PORT;
    if (!base.size) base = OS_GetCwd(arena);
    else if (base.str[0] != '/') base = Str8PathJoin(arena, OS_GetCwd(arena), base);
    i32 lfd = OS_TcpListen(host, port);
    if (lfd < 0) OS_DieF("unable to listen on port %u", port);
    OS_ReapChildren();
    if (verbose) OS_EPrintF("[gyt daemon] ready on port %u (%s), serving %.*s%s\n", port, http ? "http" : "gyt", Str8Expand(base), allow_push ? " (push enabled)" : "");
    String8 self = OS_SelfExe(arena);
    for (;;) {
        ArenaTemp t = ScratchGet(&arena, 1);
        String8 peer = {0};
        i32 fd = OS_TcpAccept(lfd, &peer, t.arena);
        if (fd < 0) { ScratchRelease(t); continue; }
        String8 argv[6];
        u32 argc = 0;
        argv[argc++] = self;
        if (http) { argv[argc++] = Str8Lit("http-backend"); argv[argc++] = Str8Lit("--stdio"); }
        else { argv[argc++] = Str8Lit("serve"); argv[argc++] = Str8Lit("--daemon-child"); }
        argv[argc++] = Str8F(t.arena, "--base-path=%.*s", Str8Expand(base));
        if (export_all) argv[argc++] = Str8Lit("--export-all");
        if (!allow_push) argv[argc++] = Str8Lit("--read-only");
        i64 pid = OS_SpawnWithStdio(argv, argc, fd, fd);
        if (verbose) OS_EPrintF("[gyt daemon] connection from %.*s -> pid %lld\n", Str8Expand(peer), (long long)pid);
        OS_Close(fd);
        ScratchRelease(t);
    }
}
