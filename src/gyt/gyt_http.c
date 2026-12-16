#include "gyt.h"

/*
 * The client side of the protocol over HTTP (the server is
 * `gyt http-backend`, gyt_serve.c). Each step of a fetch or push is one
 * request whose body and response are protocol frames:
 *
 *   ls-remote   GET  <url>/gyt/refs
 *   fetch       POST <url>/gyt/fetch-offer   (wants, haves -> candidate ids)
 *               POST <url>/gyt/fetch         (wants, haves, bitmap -> objects)
 *   push        POST <url>/gyt/push-check    (ids -> bitmap of the missing)
 *               POST <url>/gyt/push          (updates, objects -> status)
 *
 * http:// uses a small built-in HTTP/1.1 client: chunked request bodies,
 * Content-Length, chunked or close-delimited responses, Basic auth from
 * "user:password@" in the URL. https:// runs curl, so gyt needs no TLS code
 * of its own, as ssh does the crypto for ssh URLs; curl also brings proxies
 * and ~/.netrc. GYT_HTTP=curl uses curl for http:// too, and GYT_CURL
 * replaces the curl command ("curl --cacert my.pem").
 */

typedef struct {
    b32     tls;
    String8 userinfo;      /* "user:password", or empty */
    String8 host;
    u16     port;
    String8 path;          /* without a trailing '/' */
    String8 base;          /* scheme://[userinfo@]host[:port]path, for curl */
} HttpUrl;

b32 Http_IsUrl(String8 url) {
    return Str8HasPrefix(url, Str8Lit("http://")) || Str8HasPrefix(url, Str8Lit("https://"));
}

/* a URL fit to print: "https://user:pw@host/x" -> "https://host/x" (any
 * scheme with "//"; other URLs as they are) */
String8 Url_Redact(Arena *arena, String8 url) {
    usize scheme = Str8FindSubstr(url, Str8Lit("://"));
    if (scheme == STR8_NOT_FOUND) return url;
    String8 rest = Str8Skip(url, scheme + 3);
    usize slash = Str8FindByte(rest, '/');
    String8 auth = slash == STR8_NOT_FOUND ? rest : Str8Prefix(rest, slash);
    usize at = Str8FindByteRev(auth, '@');
    if (at == STR8_NOT_FOUND) return url;
    return Str8Cat2(arena, Str8Prefix(url, scheme + 3), Str8Skip(rest, at + 1));
}

internal HttpUrl http_url(Arena *arena, String8 s) {
    HttpUrl u = {0};
    u.tls = Str8HasPrefix(s, Str8Lit("https://"));
    String8 rest = Str8Skip(s, u.tls ? 8 : 7);
    usize slash = Str8FindByte(rest, '/');
    String8 auth = slash == STR8_NOT_FOUND ? rest : Str8Prefix(rest, slash);
    u.path = slash == STR8_NOT_FOUND ? Str8Lit("") : Str8Skip(rest, slash);
    while (u.path.size && u.path.str[u.path.size - 1] == '/') u.path = Str8Chop(u.path, 1);
    usize at = Str8FindByteRev(auth, '@');
    if (at != STR8_NOT_FOUND) { u.userinfo = Str8Prefix(auth, at); auth = Str8Skip(auth, at + 1); }
    usize colon = Str8FindByteRev(auth, ':');
    u.host = colon == STR8_NOT_FOUND ? auth : Str8Prefix(auth, colon);
    u.port = colon == STR8_NOT_FOUND ? (u.tls ? 443 : 80) : (u16)Str8ToU64(Str8Skip(auth, colon + 1), 10);
    if (!u.host.size) OS_DieF("invalid URL '%.*s'", Str8Expand(s));
    String8 base = s;
    while (base.size && base.str[base.size - 1] == '/') base = Str8Chop(base, 1);
    u.base = Str8Copy(arena, base);
    return u;
}

internal String8 base64(Arena *arena, String8 s) {
    static char const tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    u8 *out = (u8*)ArenaPushAligned(arena, (s.size + 2) / 3 * 4 + 1, 1);
    usize n = 0;
    for (usize i = 0; i < s.size; i += 3) {
        u32 v = (u32)s.str[i] << 16 | (i + 1 < s.size ? (u32)s.str[i + 1] << 8 : 0) | (i + 2 < s.size ? s.str[i + 2] : 0);
        out[n++] = tbl[v >> 18 & 63];
        out[n++] = tbl[v >> 12 & 63];
        out[n++] = i + 1 < s.size ? tbl[v >> 6 & 63] : '=';
        out[n++] = i + 2 < s.size ? tbl[v & 63] : '=';
    }
    return Str8(out, n);
}

internal String8 url_shown(Arena *arena, HttpUrl *u) {   /* without the password */
    String8 port = u->port == (u->tls ? 443 : 80) ? Str8Lit("") : Str8F(arena, ":%u", u->port);
    return Str8F(arena, "%s://%.*s%.*s%.*s", u->tls ? "https" : "http", Str8Expand(u->host), Str8Expand(port), Str8Expand(u->path));
}

internal i32 hexv(u8 ch) {
    return ch >= '0' && ch <= '9' ? ch - '0' : ch >= 'a' && ch <= 'f' ? ch - 'a' + 10 : ch >= 'A' && ch <= 'F' ? ch - 'A' + 10 : -1;
}

/* "user:p%40ss" -> "user:p@ss" */
internal String8 pct_decode(Arena *arena, String8 s) {
    u8 *out = (u8*)ArenaPushAligned(arena, s.size + 1, 1);
    usize n = 0;
    for (usize i = 0; i < s.size; i++) {
        if (s.str[i] == '%' && i + 2 < s.size && hexv(s.str[i + 1]) >= 0 && hexv(s.str[i + 2]) >= 0) {
            out[n++] = (u8)(hexv(s.str[i + 1]) * 16 + hexv(s.str[i + 2]));
            i += 2;
        } else {
            out[n++] = s.str[i];
        }
    }
    return Str8(out, n);
}

/* ------------------------------------------------------------------ */
/* one request */

typedef struct {
    Conn   *c;
    i64     pid;           /* curl, or 0 */
    HttpUrl u;
    String8 what;          /* for messages */
} HttpCall;

internal b32 use_curl(HttpUrl *u) { return u->tls || Str8Match(OS_GetEnv(Str8Lit("GYT_HTTP")), Str8Lit("curl")); }

/* sends the request line and headers; a POST body is then written to h.c */
internal HttpCall http_start(Arena *arena, HttpUrl *u, char const *op, b32 post) {
    HttpCall h = {0};
    h.u = *u;
    h.what = Str8F(arena, "%.*s/gyt/%s", Str8Expand(url_shown(arena, u)), op);
    if (use_curl(u)) {
        String8 argv[32];
        u32 argc = 0;
        String8 curl = OS_GetEnv(Str8Lit("GYT_CURL"));
        if (!curl.size) curl = Str8Lit("curl");
        while (curl.size && argc < 12) { String8 w = Str8Eat(&curl, ' '); if (w.size) argv[argc++] = w; }
        argv[argc++] = Str8Lit("-sS");
        argv[argc++] = Str8Lit("-f");
        argv[argc++] = Str8Lit("--netrc-optional");
        argv[argc++] = Str8Lit("-A");
        argv[argc++] = Str8Lit("gyt/1");
        argv[argc++] = Str8Lit("-H"); argv[argc++] = Str8Lit("Accept: application/x-gyt");
        if (post) {
            argv[argc++] = Str8Lit("-H"); argv[argc++] = Str8Lit("Content-Type: application/x-gyt");
            argv[argc++] = Str8Lit("-H"); argv[argc++] = Str8Lit("Expect:");
            argv[argc++] = Str8Lit("-X"); argv[argc++] = Str8Lit("POST");
            argv[argc++] = Str8Lit("-T"); argv[argc++] = Str8Lit("-");      /* stream stdin as a chunked body */
        }
        argv[argc++] = Str8F(arena, "%.*s/gyt/%s", Str8Expand(u->base), op);
        OS_Child ch = OS_SpawnPiped(argv, argc);
        if (!ch.pid) OS_DieF("cannot run %.*s (https needs curl)", Str8Expand(argv[0]));
        h.pid = ch.pid;
        h.c = Conn_Open(arena, ch.from_child, ch.to_child);
        if (!post) { OS_Close(ch.to_child); h.c->wfd = -1; }
        return h;
    }
    i32 fd = OS_TcpConnect(u->host, u->port);
    if (fd < 0) OS_DieF("unable to connect to %.*s:%u", Str8Expand(u->host), u->port);
    h.c = Conn_Open(arena, fd, fd);
    String8List l = {0};
    Str8ListPushF(arena, &l, "%s %.*s/gyt/%s HTTP/1.1\r\nHost: %.*s", post ? "POST" : "GET",
                  Str8Expand(u->path.size ? u->path : Str8Lit("")), op, Str8Expand(u->host));
    if (u->port != 80) Str8ListPushF(arena, &l, ":%u", u->port);
    Str8ListPush(arena, &l, Str8Lit("\r\nUser-Agent: gyt/1\r\nAccept: application/x-gyt\r\nConnection: close\r\n"));
    if (u->userinfo.size) Str8ListPushF(arena, &l, "Authorization: Basic %.*s\r\n", Str8Expand(base64(arena, pct_decode(arena, u->userinfo))));
    if (post) Str8ListPush(arena, &l, Str8Lit("Content-Type: application/x-gyt\r\nTransfer-Encoding: chunked\r\n"));
    Str8ListPush(arena, &l, Str8Lit("\r\n"));
    if (!OS_WriteFull(fd, Str8ListJoin(arena, &l, Str8Lit("")))) OS_DieF("cannot send to %.*s", Str8Expand(h.what));
    h.c->chunked_out = post;
    return h;
}

/* ends the request body and gets the response ready to be read as frames */
internal void http_response(Arena *arena, HttpCall *h) {
    Conn *c = h->c;
    if (h->pid) {
        if (c->wfd >= 0) { Conn_Flush(c); OS_Close(c->wfd); c->wfd = -1; }
        if (Conn_AtEOF(c)) {                 /* curl failed and said why on stderr */
            i32 code = OS_ChildWait(h->pid);
            h->pid = 0;
            OS_DieF("HTTP request to %.*s failed (curl exit %d)%s", Str8Expand(h->what), code,
                    code == 22 ? "\nhint: on a 401, give credentials (user:password@ in the URL, or ~/.netrc)" : "");
        }
        return;
    }
    Conn_EndBody(c);
    String8 status = Conn_RawLine(arena, c, 1024);
    if (!status.size) OS_DieF("%.*s: the server closed the connection without answering", Str8Expand(h->what));
    String8 rest = status;
    Str8Eat(&rest, ' ');
    u32 code = (u32)Str8ToU64(Str8Eat(&rest, ' '), 10);
    ConnBody mode = Body_Raw;
    u64 length = 0;
    String8 location = {0};
    for (;;) {
        String8 line = Conn_RawLine(arena, c, 8192);
        if (!line.size) break;
        usize colon = Str8FindByte(line, ':');
        if (colon == STR8_NOT_FOUND) continue;
        String8 name = Str8Prefix(line, colon), value = Str8Trim(Str8Skip(line, colon + 1));
        for (usize i = 0; i < name.size; i++) if (name.str[i] >= 'A' && name.str[i] <= 'Z') name.str[i] = (u8)(name.str[i] + 32);
        if (Str8Match(name, Str8Lit("content-length")) && mode != Body_Chunked) { mode = Body_Length; length = Str8ToU64(value, 10); }
        else if (Str8Match(name, Str8Lit("transfer-encoding")) && Str8FindSubstr(value, Str8Lit("chunked")) != STR8_NOT_FOUND) mode = Body_Chunked;
        else if (Str8Match(name, Str8Lit("location"))) location = value;
    }
    Conn_SetBody(c, mode, length);
    if (code == 200) return;
    /* an error: say what the server said */
    u8 buf[1024];
    usize n = 0;
    for (usize got; n < sizeof(buf) && (got = Conn_ReadSome(c, buf + n, sizeof(buf) - n)) > 0;) n += got;
    String8 text = Str8Trim(Str8(buf, n));
    if (code == 401) OS_DieF("%.*s: authentication required (put user:password in the URL, or use https with ~/.netrc)", Str8Expand(h->what));
    if (code >= 300 && code < 400) OS_DieF("%.*s: redirected to %.*s; use that URL", Str8Expand(h->what), Str8Expand(location));
    if (text.size) OS_DieF("remote: %.*s (HTTP %u)", Str8Expand(text), code);
    OS_DieF("%.*s: HTTP %u", Str8Expand(h->what), code);
}

internal void http_finish(HttpCall *h) {
    Conn *c = h->c;
    if (c->wfd >= 0 && c->wfd != c->rfd) OS_Close(c->wfd);
    OS_Close(c->rfd);
    if (h->pid) {
        i32 code = OS_ChildWait(h->pid);
        if (code) OS_DieF("HTTP request to %.*s failed (curl exit %d)%s", Str8Expand(h->what), code,
                          code == 22 ? "\nhint: on a 401, give credentials (user:password@ in the URL, or ~/.netrc)" : "");
    }
}

/* ------------------------------------------------------------------ */
/* the operations */

RefAd Http_Advert(Arena *arena, String8 url) {
    HttpUrl u = http_url(arena, url);
    HttpCall h = http_start(arena, &u, "refs", b_false);
    http_response(arena, &h);
    Frame f = Conn_Expect(arena, h.c, F_MSG);
    RefAd ad = Proto_ParseAdvert(arena, f.payload);
    http_finish(&h);
    return ad;
}

TransferStats Http_Fetch(Arena *arena, Repo *r, String8 url, String8 fetch_msg, char const *label) {
    HttpUrl u = http_url(arena, url);
    TransferStats st = {0};
    HttpCall h = http_start(arena, &u, "fetch-offer", b_true);
    Conn_SendMsg(h.c, fetch_msg);
    http_response(arena, &h);
    u64 offered = 0, nwant = 0;
    u8 *bits = Proto_RecvOfferMissing(arena, h.c, r, &offered, &nwant);
    http_finish(&h);
    if (!nwant) return st;
    h = http_start(arena, &u, "fetch", b_true);
    Conn_SendMsg(h.c, fetch_msg);
    Proto_SendBitmap(h.c, bits, offered);
    http_response(arena, &h);
    st = Proto_RecvStream(h.c, r, nwant, label);
    http_finish(&h);
    return st;
}

String8 Http_Push(Arena *arena, Repo *r, String8 url, String8 updates, ObjList objs, b32 lz, char const *label) {
    HttpUrl u = http_url(arena, url);
    HttpCall h = http_start(arena, &u, "push-check", b_true);
    Proto_SendOffer(h.c, objs);
    http_response(arena, &h);
    u64 nwant = 0;
    u8 *want = Proto_RecvBitmap(arena, h.c, objs.count, &nwant);
    http_finish(&h);
    h = http_start(arena, &u, "push", b_true);
    Conn_SendMsg(h.c, Str8F(arena, "push\nobjects %llu\n%.*s", (unsigned long long)nwant, Str8Expand(updates)));
    Proto_SendWanted(h.c, r, objs, want, nwant, lz, label);
    http_response(arena, &h);
    Frame f = Conn_Expect(arena, h.c, F_MSG);
    http_finish(&h);
    return f.payload;
}

/* a partial clone fetching what it left out */
void Http_Objects(Arena *arena, Repo *r, String8 url, Hash *ids, u64 n, char const *label) {
    HttpUrl u = http_url(arena, url);
    HttpCall h = http_start(arena, &u, "objects", b_true);
    Conn_SendMsg(h.c, Str8Lit("objects\ncaps lz\n"));
    Proto_RequestObjects(h.c, ids, n);
    http_response(arena, &h);
    Proto_RecvStream(h.c, r, n, label);
    http_finish(&h);
}

/* a one-message request (locks) */
String8 Http_Request(Arena *arena, String8 url, String8 msg, char const *op) {
    HttpUrl u = http_url(arena, url);
    HttpCall h = http_start(arena, &u, op, b_true);
    Conn_SendMsg(h.c, msg);
    http_response(arena, &h);
    String8 reply = Str8Copy(arena, Conn_Expect(arena, h.c, F_MSG).payload);
    http_finish(&h);
    return reply;
}
