#include "gyt.h"

#include <stdio.h>   /* snprintf */
#include <stdlib.h>  /* malloc: per-slot buffers shared between threads */

#define PACK_ROLL MB(128)   /* receiving: seal the pack after this many bytes */

/*
 * The wire protocol, the same over every transport (a child process's
 * pipes, ssh, or a TCP socket): frames of
 *
 *     u8 type | u32 little-endian length | payload
 *
 *   'M' text message      'I' object ids (n * 32 bytes)    'B' bitmap
 *   'O' object (kind byte, 32-byte id, payload)            'D' end of a sequence
 *   'Z' 32-byte id + the object's stored record, compressed ("gyz"...):
 *       sent as is, so neither side recompresses; only to a peer that
 *       said "caps lz" (the server in its advertisement, the client in
 *       its fetch request)
 *   'E' fatal error text (the peer prints "remote: ..." and stops)
 *
 * Transfer, for fetch (server sends) and push (client sends) alike:
 *
 *   sender:   ids of every object the receiver might lack     I... D
 *   receiver: which of those it lacks, by checking its store  B... D
 *   sender:   those objects, chunks first, commits last       O... D
 *
 * Candidates come from walking the commits being sent, skipping history
 * the receiver has and trees/manifests in the tips it has; the bitmap then
 * removes anything else it already stores (other branches, earlier partial
 * transfers). So only missing chunks travel, and an interrupted transfer
 * resumes by running it again.
 */

#define CONN_BUF      MB(1)
#define FRAME_MAX     (u32)GB(1)
#define IDS_PER_FRAME 65536

Conn *Conn_Open(Arena *arena, i32 rfd, i32 wfd) {
    Conn *c = PushStruct(arena, Conn);
    c->rfd = rfd; c->wfd = wfd;
    c->rbuf = (u8*)ArenaPush(arena, CONN_BUF);
    c->wbuf = (u8*)ArenaPush(arena, CONN_BUF);
    return c;
}

/* writes go through conn_write: raw, or as HTTP chunks */
internal void conn_write(Conn *c, String8 s) {
    if (!s.size) return;
    if (c->chunked_out) {
        char head[24];
        int n = snprintf(head, sizeof(head), "%llx\r\n", (unsigned long long)s.size);
        if (!OS_WriteFull(c->wfd, Str8((u8*)head, (usize)n)) || !OS_WriteFull(c->wfd, s) || !OS_WriteFull(c->wfd, Str8Lit("\r\n"))) {
            OS_Die(Str8Lit("the remote end hung up unexpectedly"));
        }
    } else if (!OS_WriteFull(c->wfd, s)) {
        OS_Die(Str8Lit("the remote end hung up unexpectedly"));
    }
    c->bytes_out += s.size;
}

void Conn_Flush(Conn *c) {
    conn_write(c, Str8(c->wbuf, c->wlen));
    c->wlen = 0;
}

void Conn_EndBody(Conn *c) {
    Conn_Flush(c);
    if (c->chunked_out && !OS_WriteFull(c->wfd, Str8Lit("0\r\n\r\n"))) OS_Die(Str8Lit("the remote end hung up unexpectedly"));
    c->chunked_out = b_false;
}

internal void conn_put(Conn *c, String8 s) {
    if (c->wlen + s.size > CONN_BUF) {
        Conn_Flush(c);
        if (s.size > CONN_BUF / 2) { conn_write(c, s); return; }   /* big payloads skip the buffer */
    }
    MemCopy(c->wbuf + c->wlen, s.str, s.size);
    c->wlen += s.size;
}

void Conn_Send(Conn *c, u8 type, String8 a, String8 b, String8 d) {
    u64 len = a.size + b.size + d.size;
    if (len > FRAME_MAX) OS_Die(Str8Lit("object too large to send"));
    u8 h[5] = { type, (u8)len, (u8)(len >> 8), (u8)(len >> 16), (u8)(len >> 24) };
    conn_put(c, Str8(h, 5));
    if (a.size) conn_put(c, a);
    if (b.size) conn_put(c, b);
    if (d.size) conn_put(c, d);
}

void Conn_SendMsg(Conn *c, String8 text) { Conn_Send(c, F_MSG, text, Str8(0, 0), Str8(0, 0)); }
void Conn_SendDone(Conn *c)              { Conn_Send(c, F_DONE, Str8(0, 0), Str8(0, 0), Str8(0, 0)); }

void Conn_SendError(Conn *c, String8 msg) {
    Conn_Send(c, F_ERR, msg, Str8(0, 0), Str8(0, 0));
    Conn_Flush(c);
}

/* reading: rbuf holds raw bytes from the fd; the body mode decides how many
 * of them belong to the stream (all until EOF, a length, or HTTP chunks) */
internal b32 raw_fill(Conn *c) {
    isize got = OS_ReadSome(c->rfd, c->rbuf, CONN_BUF);
    if (got <= 0) return b_false;
    c->rpos = 0; c->rlen = (usize)got;
    c->bytes_in += (u64)got;
    return b_true;
}

i32 Conn_RawByte(Conn *c) {
    if (c->rpos == c->rlen && !raw_fill(c)) return -1;
    return c->rbuf[c->rpos++];
}

String8 Conn_RawLine(Arena *arena, Conn *c, usize max) {
    u8 *buf = (u8*)ArenaPushAligned(arena, max + 1, 1);
    usize n = 0;
    for (;;) {
        i32 ch = Conn_RawByte(c);
        if (ch < 0) { if (!n) return Str8(0, 0); break; }
        if (ch == '\n') break;
        if (n < max) buf[n++] = (u8)ch;
    }
    if (n && buf[n - 1] == '\r') n--;
    buf[n] = 0;
    return Str8(buf, n);
}

void Conn_SetBody(Conn *c, ConnBody mode, u64 length) {
    c->in_mode = mode; c->in_left = length; c->in_eof = mode == Body_Length && length == 0; c->in_started = b_false;
}

/* bytes of the stream available in rbuf right now (reading more if needed);
 * 0 at its end */
internal usize body_avail(Conn *c) {
    if (c->in_eof) return 0;
    if (c->in_mode == Body_Chunked && c->in_left == 0) {
        ArenaTemp t = ScratchGet(0, 0);
        if (c->in_started) Conn_RawLine(t.arena, c, 16);          /* the CRLF after the last chunk's data */
        c->in_started = b_true;
        String8 line = Conn_RawLine(t.arena, c, 256);
        u64 size = 0;
        b32 any = b_false;
        for (usize i = 0; i < line.size; i++) {
            u8 ch = line.str[i];
            i32 d = ch >= '0' && ch <= '9' ? ch - '0' : ch >= 'a' && ch <= 'f' ? ch - 'a' + 10 : ch >= 'A' && ch <= 'F' ? ch - 'A' + 10 : -1;
            if (d < 0) break;
            size = size * 16 + (u64)d;
            any = b_true;
        }
        if (!any) OS_Die(Str8Lit("protocol error: bad HTTP chunk"));
        if (!size) {
            while (Conn_RawLine(t.arena, c, 1024).size) {}          /* trailers, up to the empty line */
            c->in_eof = b_true;
        }
        c->in_left = size;
        ScratchRelease(t);
        if (c->in_eof) return 0;
    }
    if (c->rpos == c->rlen && !raw_fill(c)) {
        c->in_eof = b_true;
        if (c->in_mode != Body_Raw) OS_Die(Str8Lit("the remote end hung up unexpectedly"));
        return 0;
    }
    usize av = c->rlen - c->rpos;
    if (c->in_mode != Body_Raw) av = (usize)Min((u64)av, c->in_left);
    return av;
}

internal void body_consume(Conn *c, usize n) {
    c->rpos += n;
    if (c->in_mode == Body_Raw) return;
    c->in_left -= n;
    if (c->in_mode == Body_Length && !c->in_left) c->in_eof = b_true;
}

internal void conn_read(Conn *c, u8 *dst, usize n) {
    while (n) {
        usize av = body_avail(c);
        if (!av) OS_Die(Str8Lit("the remote end hung up unexpectedly"));
        usize take = Min(n, av);
        MemCopy(dst, c->rbuf + c->rpos, take);
        body_consume(c, take);
        dst += take; n -= take;
    }
}

usize Conn_ReadSome(Conn *c, u8 *dst, usize n) {
    usize av = body_avail(c);
    usize take = Min(n, av);
    MemCopy(dst, c->rbuf + c->rpos, take);
    body_consume(c, take);
    return take;
}

b32 Conn_AtEOF(Conn *c) {
    Conn_Flush(c);
    return body_avail(c) == 0;
}

Frame Conn_Recv(Arena *arena, Conn *c) {
    Conn_Flush(c);                            /* never wait for an answer to something unsent */
    u8 h[5];
    conn_read(c, h, 5);
    Frame f = {0};
    f.type = h[0];
    u32 len = (u32)h[1] | (u32)h[2] << 8 | (u32)h[3] << 16 | (u32)h[4] << 24;
    if (len > FRAME_MAX) OS_Die(Str8Lit("protocol error: frame too large"));
    u8 *p = (u8*)ArenaPushAligned(arena, len + 1, 8);
    conn_read(c, p, len);
    p[len] = 0;
    f.payload = Str8(p, len);
    if (f.type == F_ERR) OS_DieF("remote: %.*s", Str8Expand(f.payload));
    return f;
}

Frame Conn_Expect(Arena *arena, Conn *c, u8 type) {
    Frame f = Conn_Recv(arena, c);
    if (f.type != type) OS_DieF("protocol error: expected '%c', got '%c'", type, f.type);
    return f;
}

/* ------------------------------------------------------------------ */
/* walking what a set of commits needs */

typedef struct { Hash *v; u64 count, cap; } HashVec;

internal void hv_push(Arena *arena, HashVec *v, Hash h) {
    if (v->count == v->cap) {
        u64 cap = v->cap ? v->cap * 2 : 1024;
        Hash *n = PushArrayNoZero(arena, Hash, cap);
        if (v->count) MemCopy(n, v->v, sizeof(Hash) * v->count);
        v->v = n; v->cap = cap;
    }
    v->v[v->count++] = h;
}

typedef struct {
    Repo   *r;
    Arena  *arena;
    b32     verify;          /* check existence instead of collecting */
    b32     missing;         /* verify mode: something wasn't there */
    b32     promised;        /* verify mode: chunks may be missing (a partial clone) */
    u64     chunk_limit;     /* chunks of files bigger than this are left out (filter) */
    HashSet seen;            /* objects already handled (or known on the other side) */
    HashVec chunks, nodes, manifests, trees, commits;
} Walk;

internal b32 walk_take(Walk *w, Hash id) {
    if (!HashSetInsert(w->arena, &w->seen, id)) return b_false;
    if (w->verify && !Store_Exists(w->r, id)) { w->missing = b_true; return b_false; }
    return b_true;
}

internal void walk_chunk(Walk *w, Hash id, b32 skip) {
    if (skip) return;                                   /* filtered out: the receiver fetches it when needed */
    if (w->verify && w->promised) return;               /* a partial clone needn't have it */
    if (walk_take(w, id)) hv_push(w->arena, &w->chunks, id);
}

/* The content under the commits (trees, manifests, nodes) is walked by
 * several threads: reading an object (decompress, hash, decode) is the
 * cost, and a history has thousands of trees; one thread made a clone
 * wait half a second on each side. The seen set and the result lists are
 * shared under one lock; objects are read outside it. */
typedef struct { Hash id; u64 size; u8 kind; u8 skip; } WalkItem;   /* kind: Obj_Tree, Obj_Manifest, Obj_Node */

typedef struct {
    Walk     *w;
    OS_Sync  *sync;
    WalkItem *q;
    u64       count, cap;
    u32       active, waiting;
} WalkPar;

/* with the lock held */
internal void wp_push(WalkPar *p, WalkItem it) {
    if (p->count == p->cap) {
        u64 cap = p->cap ? p->cap * 2 : 1024;
        WalkItem *v = PushArrayNoZero(p->w->arena, WalkItem, cap);
        if (p->count) MemCopy(v, p->q, sizeof(WalkItem) * p->count);
        p->q = v; p->cap = cap;
    }
    p->q[p->count++] = it;
}

/* with the lock held: a file entry (whole: a small file stored as its one chunk) */
internal void wp_file(WalkPar *p, Hash id, u64 size, b32 whole) {
    Walk *w = p->w;
    if (whole) { walk_chunk(w, id, size > w->chunk_limit); return; }
    if (!walk_take(w, id)) return;
    hv_push(w->arena, &w->manifests, id);
    wp_push(p, (WalkItem){ id, size, Obj_Manifest, 0 });
}

internal void wp_tree(WalkPar *p, Hash id) {
    Walk *w = p->w;
    if (!walk_take(w, id)) return;
    hv_push(w->arena, &w->trees, id);
    wp_push(p, (WalkItem){ id, 0, Obj_Tree, 0 });
}

internal void wp_node(WalkPar *p, Hash id, b32 skip) {
    Walk *w = p->w;
    if (!walk_take(w, id)) return;
    hv_push(w->arena, &w->nodes, id);
    wp_push(p, (WalkItem){ id, 0, Obj_Node, (u8)skip });
}

internal void walk_worker(void *arg) {
    WalkPar *p = (WalkPar*)arg;
    Walk *w = p->w;
    for (;;) {
        OS_SyncLock(p->sync);
        while (!p->count && p->active) { p->waiting++; OS_SyncWait(p->sync); p->waiting--; }
        if (!p->count) { OS_SyncWakeAll(p->sync); OS_SyncUnlock(p->sync); return; }   /* nothing queued, nobody working: done */
        WalkItem it = p->q[--p->count];
        p->active++;
        OS_SyncUnlock(p->sync);

        ArenaTemp t = ScratchGet(0, 0);
        Tree tree = {0};
        Manifest m = {0};
        Node n = {0};
        u8 *whole = 0;
        if (it.kind == Obj_Tree) {
            tree = Tree_Decode(t.arena, Store_GetKind(t.arena, w->r, it.id, Obj_Tree));
            whole = PushArrayNoZero(t.arena, u8, tree.count + 1);       /* object headers are read outside the lock */
            for (u64 i = 0; i < tree.count; i++) {
                whole[i] = tree.entries[i].kind != Entry_Dir && Repo_IsWholeFile(w->r, tree.entries[i].id, tree.entries[i].size);
            }
        }
        else if (it.kind == Obj_Manifest) m = Manifest_Decode(t.arena, Store_GetKind(t.arena, w->r, it.id, Obj_Manifest));
        else n = Node_Decode(t.arena, Store_GetKind(t.arena, w->r, it.id, Obj_Node));

        OS_SyncLock(p->sync);
        u64 before = p->count;
        if (it.kind == Obj_Tree) {
            for (u64 i = 0; i < tree.count; i++) {
                if (tree.entries[i].kind == Entry_Dir) wp_tree(p, tree.entries[i].id);
                else wp_file(p, tree.entries[i].id, tree.entries[i].size, whole[i]);
            }
        } else if (it.kind == Obj_Manifest) {
            b32 skip = m.size > w->chunk_limit;
            if (m.depth) for (u64 i = 0; i < m.top_count; i++) wp_node(p, m.top[i].id, skip);
            else for (u64 i = 0; i < m.chunk_count; i++) walk_chunk(w, m.chunks[i].id, skip);
        } else {
            for (u64 i = 0; i < n.count; i++) {
                if (n.level > 1) wp_node(p, n.v[i].id, it.skip);
                else walk_chunk(w, n.v[i].id, it.skip);
            }
        }
        p->active--;
        if ((p->count > before && p->waiting) || (!p->count && !p->active)) OS_SyncWakeAll(p->sync);
        OS_SyncUnlock(p->sync);
        ScratchRelease(t);
    }
}

/* everything under the queued roots */
internal void walk_content(WalkPar *p) {
    if (!p->count) return;
    p->sync = OS_SyncAlloc();
    u32 threads = (u32)Clamp(1, (u64)p->w->r->threads, 8);
    OS_ParallelRun(threads, walk_worker, p);
    OS_SyncFree(p->sync);
}

/* tree and manifest ids under a tree we know the other side has: mark seen */
internal void mark_known_tree(Walk *w, Hash id) {
    if (!HashSetInsert(w->arena, &w->seen, id)) return;
    ArenaTemp t = ScratchGet(&w->arena, 1);
    Tree tree = Repo_ReadTree(t.arena, w->r, id);
    for (u64 i = 0; i < tree.count; i++) {
        if (tree.entries[i].kind == Entry_Dir) mark_known_tree(w, tree.entries[i].id);
        else HashSetInsert(w->arena, &w->seen, tree.entries[i].id);
    }
    ScratchRelease(t);
}

/* commits reachable from `tips` but not from `haves`, then their content.
 * Haves the local repo doesn't have are skipped. */
internal void walk_run(Walk *w, Hash *tips, u64 ntips, Hash *haves, u64 nhaves) {
    Repo *r = w->r;
    HashSet hidden = HashSetMake(w->arena, 4096);
    HashVec stack = {0};
    for (u64 i = 0; i < nhaves; i++) {
        if (!Store_Exists(r, haves[i])) continue;
        hv_push(w->arena, &stack, haves[i]);
        ArenaTemp t = ScratchGet(&w->arena, 1);
        mark_known_tree(w, Repo_ReadCommit(t.arena, r, haves[i]).tree);
        ScratchRelease(t);
    }
    while (stack.count) {                       /* everything the other side has */
        Hash id = stack.v[--stack.count];
        if (!HashSetInsert(w->arena, &hidden, id)) continue;
        ArenaTemp t = ScratchGet(&w->arena, 1);
        Commit c = Repo_ReadCommit(t.arena, r, id);
        for (u32 k = 0; k < c.parent_count; k++) if (Store_Exists(r, c.parents[k])) hv_push(w->arena, &stack, c.parents[k]);
        ScratchRelease(t);
    }
    WalkPar par = { .w = w };
    for (u64 i = 0; i < ntips; i++) if (!HashIsZero(tips[i])) hv_push(w->arena, &stack, tips[i]);
    while (stack.count) {
        Hash id = stack.v[--stack.count];
        if (HashSetHas(&hidden, id) || !walk_take(w, id)) continue;
        hv_push(w->arena, &w->commits, id);
        ArenaTemp t = ScratchGet(&w->arena, 1);
        Commit c = Repo_ReadCommit(t.arena, r, id);
        for (u32 k = 0; k < c.parent_count; k++) hv_push(w->arena, &stack, c.parents[k]);
        wp_tree(&par, c.tree);                    /* queued; walked below, in parallel */
        ScratchRelease(t);
    }
    walk_content(&par);
}

ObjList Proto_Needed(Arena *arena, Repo *r, Hash *tips, u64 ntips, Hash *haves, u64 nhaves) {
    return Proto_NeededFiltered(arena, r, tips, ntips, haves, nhaves, ~(u64)0);
}

/* The walk's own data (seen set, lists, queue) lives on an arena of its
 * own, never a scratch arena: worker threads allocate on it under the lock
 * while the calling thread, working too, opens and rolls back temp scopes
 * on its scratch arenas, which would throw their allocations away. */
ObjList Proto_NeededFiltered(Arena *arena, Repo *r, Hash *tips, u64 ntips, Hash *haves, u64 nhaves, u64 chunk_limit) {
    Arena *wa = ArenaAlloc(GB(4));
    Walk w = { .r = r, .arena = wa, .seen = HashSetMake(wa, 1 << 16), .chunk_limit = chunk_limit };
    walk_run(&w, tips, ntips, haves, nhaves);
    ObjList l = {0};
    l.count = w.chunks.count + w.nodes.count + w.manifests.count + w.trees.count + w.commits.count;
    l.v = PushArrayNoZero(arena, ObjRef, l.count + 1);
    u64 k = 0;
    HashVec *groups[] = { &w.chunks, &w.nodes, &w.manifests, &w.trees };
    ObjKind kinds[] = { Obj_Chunk, Obj_Node, Obj_Manifest, Obj_Tree };
    for (u32 g = 0; g < 4; g++) for (u64 i = 0; i < groups[g]->count; i++) l.v[k++] = (ObjRef){ groups[g]->v[i], kinds[g] };
    for (u64 i = w.commits.count; i > 0; i--) l.v[k++] = (ObjRef){ w.commits.v[i - 1], Obj_Commit };   /* oldest first */
    ArenaRelease(wa);
    return l;
}

b32 Proto_Connected(Repo *r, Hash *tips, u64 ntips, Hash *haves, u64 nhaves) {
    Arena *wa = ArenaAlloc(GB(4));                /* not scratch: see Proto_NeededFiltered */
    Walk w = { .r = r, .arena = wa, .verify = b_true, .seen = HashSetMake(wa, 1 << 16), .chunk_limit = ~(u64)0,
               .promised = r->partial_remote.size > 0 };
    for (u64 i = 0; i < ntips; i++) if (!HashIsZero(tips[i]) && !Store_Exists(r, tips[i])) w.missing = b_true;
    if (!w.missing) walk_run(&w, tips, ntips, haves, nhaves);
    b32 ok = !w.missing;
    ArenaRelease(wa);
    return ok;
}

/* ------------------------------------------------------------------ */
/* the transfer itself */

internal void progress(char const *what, u64 done, u64 total, u64 bytes, u64 t0, b32 final) {
    if (!OS_IsTerminal(OS_STDERR) && !final) return;
    ArenaTemp t = ScratchGet(0, 0);
    f64 secs = (f64)(OS_TimeNs() - t0) / 1e9;
    String8 rate = Fmt_Bytes(t.arena, secs > 0 ? (u64)((f64)bytes / secs) : 0);
    OS_EPrintF("\r%s: %3u%% (%llu/%llu), %.*s | %.*s/s%s", what, total ? (u32)(done * 100 / total) : 100,
               (unsigned long long)done, (unsigned long long)total, Str8Expand(Fmt_Bytes(t.arena, bytes)),
               Str8Expand(rate), final ? ", done.\n" : "");
    ScratchRelease(t);
}

/* sender: the ids of every candidate object */
void Proto_SendOffer(Conn *c, ObjList objs) {
    ArenaTemp t = ScratchGet(0, 0);
    for (u64 i = 0; i < objs.count; i += IDS_PER_FRAME) {
        u64 n = Min((u64)IDS_PER_FRAME, objs.count - i);
        u8 *buf = (u8*)ArenaPush(t.arena, n * 32);
        for (u64 k = 0; k < n; k++) MemCopy(buf + k * 32, objs.v[i + k].id.b, 32);
        Conn_Send(c, F_IDS, Str8(buf, n * 32), Str8(0, 0), Str8(0, 0));
    }
    Conn_SendDone(c);
    ScratchRelease(t);
}

/* sender: which of `count` offered objects the receiver wants, one byte each */
u8 *Proto_RecvBitmap(Arena *arena, Conn *c, u64 count, u64 *nwant_out) {
    u8 *want = PushArray(arena, u8, count + 1);
    u64 got = 0, nwant = 0;
    for (;;) {
        ArenaTemp t = ScratchGet(&arena, 1);
        Frame f = Conn_Recv(t.arena, c);
        if (f.type == F_DONE) { ScratchRelease(t); break; }
        if (f.type != F_BITS) OS_Die(Str8Lit("protocol error: expected a bitmap"));
        for (u64 k = 0; k < f.payload.size * 8 && got < count; k++, got++) {
            want[got] = (f.payload.str[k / 8] >> (k % 8)) & 1;
            nwant += want[got];
        }
        ScratchRelease(t);
    }
    if (got != count) OS_Die(Str8Lit("protocol error: short bitmap"));
    *nwant_out = nwant;
    return want;
}

/* sender: the wanted objects, in offer order (chunks first, commits last).
 * Reading an object verifies its hash, which is the expensive part, so
 * loader threads read ahead into a window of slots and one thread sends
 * them in order. */
typedef struct { u8 *buf; u64 cap, len; ObjKind kind; Hash id; b32 ready, z; } SendSlot;
typedef struct {
    Conn      *c;
    Repo      *r;
    ObjList    objs;
    u64       *order;        /* indexes of the wanted objects */
    u64        n;
    SendSlot  *slots;
    u64        window;
    u64        next_load;    /* next order[] index a loader takes */
    u64        sent;         /* how many have been sent */
    u32        role;
    OS_Sync   *sync;             /* C_READY: the sender waits for a slot; C_SPACE: loaders wait for room */
    u64        sender_wait;      /* slot index + 1 the sender sleeps on, 0 if it doesn't */
    u32        loaders_waiting;
    TransferStats st;
    char const *label;
    u64        t0;
    b32        lz;
} SendCtx;

enum { C_READY = 0, C_SPACE = 1, C_FREE = 1 };

/* Objects are small (a chunk is ~64 KiB): a few threads keep up with
 * the connection, and every hand-off wakes them all, so more threads only
 * add wake-ups (24 threads: 1M context switches and twice the time of 4). */
#define TRANSFER_THREADS_MAX 6

internal void send_worker(void *p) {
    SendCtx *x = (SendCtx*)p;
    b32 sender = AtomicFetchAdd(&x->role, 1) == 0;
    if (sender) {
        for (u64 k = 0; k < x->n; k++) {
            SendSlot *s = &x->slots[k % x->window];
            OS_SyncLock(x->sync);
            while (!s->ready) { x->sender_wait = k + 1; OS_SyncWaitOn(x->sync, C_READY); }
            x->sender_wait = 0;
            OS_SyncUnlock(x->sync);
            if (s->z) Conn_Send(x->c, F_ZOBJ, Str8(s->id.b, 32), Str8(s->buf, s->len), Str8(0, 0));
            else {
                u8 hdr[33];
                hdr[0] = (u8)s->kind;
                MemCopy(hdr + 1, s->id.b, 32);
                Conn_Send(x->c, F_OBJ, Str8(hdr, 33), Str8(s->buf, s->len), Str8(0, 0));
            }
            x->st.objects++; x->st.bytes += s->len;
            if ((x->st.objects & 255) == 0 && x->label) progress(x->label, x->st.objects, x->n, x->st.bytes, x->t0, b_false);
            OS_SyncLock(x->sync);
            s->ready = b_false;
            x->sent = k + 1;
            if (x->loaders_waiting) OS_SyncWakeAllOn(x->sync, C_SPACE);
            OS_SyncUnlock(x->sync);
        }
        return;
    }
    for (;;) {
        OS_SyncLock(x->sync);
        u64 k = x->next_load;
        if (k >= x->n) { OS_SyncUnlock(x->sync); return; }
        x->next_load++;
        while (k >= x->sent + x->window) {                /* its slot is still being sent */
            x->loaders_waiting++;
            OS_SyncWaitOn(x->sync, C_SPACE);
            x->loaders_waiting--;
        }
        OS_SyncUnlock(x->sync);
        ArenaTemp t = ScratchGet(0, 0);
        ObjRef *o = &x->objs.v[x->order[k]];
        ObjKind kind;
        String8 payload;
        b32 z = b_false;
        if (x->lz) {                                    /* a compressed record goes as stored */
            String8 rec = Store_GetRecordUnchecked(t.arena, x->r, o->id, &kind);   /* the receiver verifies */
            z = Store_RecordIsCompressed(rec);
            if (z) payload = rec;
            else if (!Store_DecodeRecord(t.arena, rec, &kind, &payload)) OS_Die(Str8Lit("internal: record changed"));
        } else {
            payload = Store_Get(t.arena, x->r, o->id, &kind);
        }
        SendSlot *s = &x->slots[k % x->window];
        if (s->cap < payload.size) {
            free(s->buf);
            s->cap = Max(payload.size, (u64)KB(256));
            s->buf = (u8*)malloc(s->cap);
            if (!s->buf) OS_Die(Str8Lit("out of memory"));
        }
        MemCopy(s->buf, payload.str, payload.size);
        s->len = payload.size; s->kind = kind; s->id = o->id; s->z = z;
        ScratchRelease(t);
        OS_SyncLock(x->sync);
        s->ready = b_true;
        if (x->sender_wait == k + 1) OS_SyncWakeOne(x->sync, C_READY);
        OS_SyncUnlock(x->sync);
    }
}

TransferStats Proto_SendWanted(Conn *c, Repo *r, ObjList objs, u8 *want, u64 nwant, b32 lz, char const *label) {
    ArenaTemp t = ScratchGet(0, 0);
    SendCtx x = {0};
    x.c = c; x.r = r; x.objs = objs; x.label = label; x.t0 = OS_TimeNs(); x.lz = lz;
    x.order = PushArrayNoZero(t.arena, u64, nwant + 1);
    for (u64 i = 0; i < objs.count; i++) if (want[i]) x.order[x.n++] = i;
    u32 threads = (u32)Clamp(1, (u64)r->threads, TRANSFER_THREADS_MAX);
    x.window = (u64)threads * 8;
    x.slots = PushArray(t.arena, SendSlot, x.window);
    x.sync = OS_SyncAlloc();
    /* at least one loader besides the sender */
    if (x.n) OS_ParallelRun(Max(2u, threads + 1), send_worker, &x);
    OS_SyncFree(x.sync);
    for (u64 i = 0; i < x.window; i++) free(x.slots[i].buf);
    Conn_SendDone(c);
    Conn_Flush(c);
    if (label && nwant) progress(label, x.st.objects, nwant, x.st.bytes, x.t0, b_true);
    ScratchRelease(t);
    return x.st;
}

TransferStats Proto_SendObjects(Conn *c, Repo *r, ObjList objs, b32 lz, char const *label) {
    ArenaTemp t = ScratchGet(0, 0);
    Proto_SendOffer(c, objs);
    u64 nwant = 0;
    u8 *want = Proto_RecvBitmap(t.arena, c, objs.count, &nwant);
    TransferStats st = Proto_SendWanted(c, r, objs, want, nwant, lz, label);
    ScratchRelease(t);
    return st;
}

/* receiver: read the whole offer and answer which ids are missing here, as
 * a bitmap. The whole offer is read before anything is sent back: the
 * sender writes all ids before it reads, so answering early could fill both
 * pipes and deadlock on huge repositories. */
u8 *Proto_RecvOfferMissing(Arena *arena, Conn *c, Repo *r, u64 *offered_out, u64 *nwant_out) {
    u64 cap = 1 << 16, nwant = 0, offered = 0;
    u8 *bits = PushArray(arena, u8, cap / 8);
    for (;;) {
        ArenaTemp t = ScratchGet(&arena, 1);
        Frame f = Conn_Recv(t.arena, c);
        if (f.type == F_DONE) { ScratchRelease(t); break; }
        if (f.type != F_IDS || f.payload.size % 32) OS_Die(Str8Lit("protocol error: expected object ids"));
        u64 n = f.payload.size / 32;
        if (offered + n > cap) {
            u64 ncap = Max(cap * 2, offered + n);
            u8 *nb = PushArray(arena, u8, ncap / 8 + 1);
            MemCopy(nb, bits, cap / 8);
            bits = nb; cap = ncap;
        }
        for (u64 k = 0; k < n; k++, offered++) {
            Hash h;
            MemCopy(h.b, f.payload.str + k * 32, 32);
            if (!Store_Exists(r, h)) { bits[offered / 8] |= (u8)(1u << (offered % 8)); nwant++; }
        }
        ScratchRelease(t);
    }
    *offered_out = offered;
    *nwant_out = nwant;
    return bits;
}

void Proto_SendBitmap(Conn *c, u8 *bits, u64 count) {
    for (u64 i = 0; i < count; i += IDS_PER_FRAME) {
        u64 n = Min((u64)IDS_PER_FRAME, count - i);              /* i is a multiple of 8 */
        Conn_Send(c, F_BITS, Str8(bits + i / 8, (n + 7) / 8), Str8(0, 0), Str8(0, 0));
    }
    Conn_SendDone(c);
    Conn_Flush(c);
}

/* receiver: objects until 'D', each verified by hash. One thread reads
 * frames off the connection into a ring of buffers; the others verify and
 * store them (Store_Put, and the open pack, are safe from many threads).
 * A big transfer goes into packs, sealed every PACK_ROLL bytes so an
 * interrupted one keeps most of its work (only what's sealed survives;
 * fetch picks up the rest); sealing waits for the workers to drain. */
typedef struct { u8 *buf; u64 cap, len; u8 type; } RecvSlot;
typedef struct {
    Conn      *c;
    Repo      *r;
    RecvSlot  *slots;
    u32       *free_q, *ready_q;     /* stacks of slot numbers */
    u32        nfree, nready, nslots;
    u32        busy;                 /* slots being stored right now */
    b32        done;
    u32        role;
    OS_Sync   *sync;                 /* C_READY: storers wait for work; C_FREE: the reader waits for a slot or a drain */
    u32        idle;                 /* storers waiting */
    b32        reader_waiting;
    TransferStats st;
    u64        nwant, t0;
    char const *label;
    b32        packing;
} RecvCtx;

internal void recv_store(RecvCtx *x, RecvSlot *s) {
    if (s->len < 33) OS_Die(Str8Lit("protocol error: expected an object"));
    if (s->type == F_ZOBJ) {                            /* a stored record: decoded to check it, kept as is */
        Hash claimed;
        MemCopy(claimed.b, s->buf, 32);
        String8 rec = Str8(s->buf + 32, s->len - 32);
        if (!Store_RecordIsCompressed(rec)) OS_Die(Str8Lit("protocol error: bad compressed object"));
        ObjKind kind = (ObjKind)rec.str[3];
        if (kind != Obj_Chunk && kind != Obj_Node && kind != Obj_Manifest && kind != Obj_Tree && kind != Obj_Commit) {
            OS_Die(Str8Lit("protocol error: unknown object kind"));
        }
        Hash id = Store_PutRecord(x->r, rec);
        if (!HashMatch(id, claimed)) OS_Die(Str8Lit("received a corrupt object (hash mismatch)"));
        return;
    }
    ObjKind kind = (ObjKind)s->buf[0];
    if (kind != Obj_Chunk && kind != Obj_Node && kind != Obj_Manifest && kind != Obj_Tree && kind != Obj_Commit) {
        OS_Die(Str8Lit("protocol error: unknown object kind"));
    }
    Hash claimed;
    MemCopy(claimed.b, s->buf + 1, 32);
    Hash id = Store_Put(x->r, kind, Str8(s->buf + 33, s->len - 33));
    if (!HashMatch(id, claimed)) OS_Die(Str8Lit("received a corrupt object (hash mismatch)"));
}

internal void recv_worker(void *p) {
    RecvCtx *x = (RecvCtx*)p;
    b32 reader = AtomicFetchAdd(&x->role, 1) == 0;
    if (!reader) {
        for (;;) {
            OS_SyncLock(x->sync);
            while (!x->nready && !x->done) { x->idle++; OS_SyncWaitOn(x->sync, C_READY); x->idle--; }
            if (!x->nready) { OS_SyncUnlock(x->sync); return; }
            u32 k = x->ready_q[--x->nready];
            x->busy++;
            OS_SyncUnlock(x->sync);
            recv_store(x, &x->slots[k]);
            OS_SyncLock(x->sync);
            x->busy--;
            x->free_q[x->nfree++] = k;
            if (x->reader_waiting) OS_SyncWakeOne(x->sync, C_FREE);
            OS_SyncUnlock(x->sync);
        }
    }
    u64 since_seal = 0;
    for (;;) {
        if (x->packing && since_seal >= PACK_ROLL) {
            OS_SyncLock(x->sync);
            while (x->nready || x->busy) { x->reader_waiting = b_true; OS_SyncWaitOn(x->sync, C_FREE); }
            x->reader_waiting = b_false;
            Pack_End(x->r);
            x->packing = Pack_Begin(x->r);
            OS_SyncUnlock(x->sync);
            since_seal = 0;
        }
        OS_SyncLock(x->sync);
        while (!x->nfree) { x->reader_waiting = b_true; OS_SyncWaitOn(x->sync, C_FREE); }
        x->reader_waiting = b_false;
        u32 k = x->free_q[--x->nfree];
        OS_SyncUnlock(x->sync);
        RecvSlot *s = &x->slots[k];
        u8 h[5];
        conn_read(x->c, h, 5);
        u32 len = (u32)h[1] | (u32)h[2] << 8 | (u32)h[3] << 16 | (u32)h[4] << 24;
        if (len > FRAME_MAX) OS_Die(Str8Lit("protocol error: frame too large"));
        if (s->cap < len) {
            free(s->buf);
            s->cap = Max((u64)len, (u64)KB(256));
            s->buf = (u8*)malloc(s->cap);
            if (!s->buf) OS_Die(Str8Lit("out of memory"));
        }
        conn_read(x->c, s->buf, len);
        s->len = len;
        s->type = h[0];
        if (h[0] == F_ERR) OS_DieF("remote: %.*s", (int)len, (char*)s->buf);
        b32 last = h[0] == F_DONE;
        if (!last && h[0] != F_OBJ && h[0] != F_ZOBJ) OS_Die(Str8Lit("protocol error: expected an object"));
        OS_SyncLock(x->sync);
        if (last) {
            x->free_q[x->nfree++] = k;
            x->done = b_true;
            OS_SyncWakeAllOn(x->sync, C_READY);
        } else {
            x->ready_q[x->nready++] = k;
            x->st.objects++; x->st.bytes += len - Min(len, 33u);
            if (x->idle) OS_SyncWakeOne(x->sync, C_READY);
        }
        OS_SyncUnlock(x->sync);
        if (last) break;
        since_seal += len;
        if ((x->st.objects & 255) == 0 && x->label) progress(x->label, x->st.objects, x->nwant, x->st.bytes, x->t0, b_false);
    }
    /* the reader helps store what's left */
    for (;;) {
        OS_SyncLock(x->sync);
        if (!x->nready) {
            while (x->busy) { x->reader_waiting = b_true; OS_SyncWaitOn(x->sync, C_FREE); }
            x->reader_waiting = b_false;
            OS_SyncUnlock(x->sync);
            return;
        }
        u32 k = x->ready_q[--x->nready];
        x->busy++;
        OS_SyncUnlock(x->sync);
        recv_store(x, &x->slots[k]);
        OS_SyncLock(x->sync);
        x->busy--;
        x->free_q[x->nfree++] = k;
        OS_SyncUnlock(x->sync);
    }
}

TransferStats Proto_RecvStream(Conn *c, Repo *r, u64 nwant, char const *label) {
    ArenaTemp t = ScratchGet(0, 0);
    RecvCtx x = {0};
    x.c = c; x.r = r; x.nwant = nwant; x.label = label; x.t0 = OS_TimeNs();
    u32 threads = (u32)Clamp(1, (u64)r->io_threads, TRANSFER_THREADS_MAX);
    x.nslots = threads * 8;
    x.slots = PushArray(t.arena, RecvSlot, x.nslots);
    x.free_q = PushArrayNoZero(t.arena, u32, x.nslots);
    x.ready_q = PushArrayNoZero(t.arena, u32, x.nslots);
    for (u32 i = 0; i < x.nslots; i++) x.free_q[x.nfree++] = i;
    x.sync = OS_SyncAlloc();
    /* received objects go into a pack from a handful on (Pack_Wanted) */
    x.packing = Pack_Wanted(r, nwant) && Pack_Begin(r);
    OS_ParallelRun(Max(2u, threads + 1), recv_worker, &x);
    if (x.packing) Pack_End(r);
    OS_SyncFree(x.sync);
    for (u32 i = 0; i < x.nslots; i++) free(x.slots[i].buf);
    if (label && nwant) progress(label, x.st.objects, nwant, x.st.bytes, x.t0, b_true);
    ScratchRelease(t);
    return x.st;
}

TransferStats Proto_RecvObjects(Conn *c, Repo *r, char const *label) {
    ArenaTemp t = ScratchGet(0, 0);
    u64 offered = 0, nwant = 0;
    u8 *bits = Proto_RecvOfferMissing(t.arena, c, r, &offered, &nwant);
    Proto_SendBitmap(c, bits, offered);
    TransferStats st = Proto_RecvStream(c, r, nwant, label);
    ScratchRelease(t);
    return st;
}

/* ------------------------------------------------------------------ */
/* ref advertisement: "HEAD <target>" then "<hex> <refname>" lines */

String8 Proto_Advertise(Arena *arena, Repo *r) {
    String8List l = {0};
    Str8ListPush(arena, &l, Str8Lit("gyt-protocol 1\ncaps lz filter objects\n"));
    Head h = Repo_Head(r);
    if (!h.detached) Str8ListPushF(arena, &l, "symref HEAD refs/heads/%.*s\n", Str8Expand(h.branch));
    else Str8ListPushF(arena, &l, "%.*s HEAD\n", Str8Expand(HashToHex(arena, h.commit)));
    char const *kinds[] = { "heads", "tags" };
    for (u32 k = 0; k < 2; k++) {
        String8List names = Repo_Refs(arena, r, Str8C(kinds[k]));
        for (String8Node *n = names.first; n; n = n->next) {
            String8 full = Str8F(arena, "refs/%s/%.*s", kinds[k], Str8Expand(n->string));
            Hash id;
            if (Repo_ReadRef(r, full, &id)) Str8ListPushF(arena, &l, "%.*s %.*s\n", Str8Expand(HashToHex(arena, id)), Str8Expand(full));
        }
    }
    return Str8ListJoin(arena, &l, Str8Lit(""));
}

RefAd Proto_ParseAdvert(Arena *arena, String8 text) {
    RefAd ad = {0};
    u64 lines = 1;
    for (usize i = 0; i < text.size; i++) lines += text.str[i] == '\n';
    ad.names = PushArrayNoZero(arena, String8, lines);
    ad.ids   = PushArrayNoZero(arena, Hash, lines);
    String8 first = Str8Eat(&text, '\n');
    if (!Str8Match(first, Str8Lit("gyt-protocol 1"))) OS_DieF("remote speaks an unknown protocol: '%.*s'", Str8Expand(first));
    while (text.size) {
        String8 line = Str8Eat(&text, '\n');
        if (Str8HasPrefix(line, Str8Lit("symref HEAD "))) {
            String8 target = Str8Skip(line, 12);
            if (Str8HasPrefix(target, Str8Lit("refs/heads/")) && Repo_ValidRefName(Str8Skip(target, 11))) ad.head_target = Str8Copy(arena, target);
            continue;
        }
        if (Str8HasPrefix(line, Str8Lit("caps "))) {
            String8 caps = Str8Cat2(arena, line, Str8Lit(" "));
            ad.caps_lz      |= Str8FindSubstr(caps, Str8Lit(" lz ")) != STR8_NOT_FOUND;
            ad.caps_filter  |= Str8FindSubstr(caps, Str8Lit(" filter ")) != STR8_NOT_FOUND;
            ad.caps_objects |= Str8FindSubstr(caps, Str8Lit(" objects ")) != STR8_NOT_FOUND;
            continue;
        }
        String8 hex = Str8Eat(&line, ' ');
        Hash id;
        if (!HashFromHex(hex, &id)) continue;
        if (Str8Match(line, Str8Lit("HEAD"))) { ad.head_detached = id; continue; }
        /* names become files under .gyt/refs: a server could otherwise
         * write anywhere with "refs/tags/../../x" */
        if (!Str8HasPrefix(line, Str8Lit("refs/")) || !Repo_ValidRefName(Str8Skip(line, 5))) {
            OS_EPrintF("warning: ignoring a ref with a bad name from the remote: %.*s\n", Str8Expand(Path_Quote(arena, line)));
            continue;
        }
        ad.names[ad.count] = Str8Copy(arena, line);
        ad.ids[ad.count]   = id;
        ad.count++;
    }
    return ad;
}

b32 RefAd_Find(RefAd *ad, String8 name, Hash *out) {
    for (u64 i = 0; i < ad->count; i++) if (Str8Match(ad->names[i], name)) { *out = ad->ids[i]; return b_true; }
    return b_false;
}

/* ------------------------------------------------------------------ */
/* partial clones */

/* "chunks" or "blob:none": no chunks at all; "size:<n>[kmg]" or
 * "blob:limit=<n>[kmg]": none of files bigger than n. False if unknown. */
b32 Proto_ParseFilter(String8 spec, u64 *chunk_limit) {
    if (Str8Match(spec, Str8Lit("chunks")) || Str8Match(spec, Str8Lit("blob:none"))) { *chunk_limit = 0; return b_true; }
    String8 n = {0};
    if (Str8HasPrefix(spec, Str8Lit("size:"))) n = Str8Skip(spec, 5);
    else if (Str8HasPrefix(spec, Str8Lit("blob:limit="))) n = Str8Skip(spec, 11);
    else return b_false;
    if (!n.size) return b_false;
    u64 mul = 1;
    u8 last = n.str[n.size - 1] | 0x20;
    if (last == 'k') mul = 1ull << 10; else if (last == 'm') mul = 1ull << 20; else if (last == 'g') mul = 1ull << 30;
    if (mul != 1) n = Str8Chop(n, 1);
    for (usize i = 0; i < n.size; i++) if (n.str[i] < '0' || n.str[i] > '9') return b_false;
    *chunk_limit = Str8ToU64(n, 10) * mul;
    return b_true;
}

/* server: "objects" -- the client names objects by id (I... D) and gets the
 * ones that are here; for a partial clone fetching what it left out */
void Proto_ServeObjects(Conn *c, Repo *r, b32 lz) {
    ArenaTemp t = ScratchGet(0, 0);
    u64 cap = 1024, n = 0;
    ObjRef *v = PushArrayNoZero(t.arena, ObjRef, cap);
    for (;;) {
        ArenaTemp f_t = ScratchGet(&t.arena, 1);
        Frame f = Conn_Recv(f_t.arena, c);
        if (f.type == F_DONE) { ScratchRelease(f_t); break; }
        if (f.type != F_IDS || f.payload.size % 32) OS_Die(Str8Lit("protocol error: expected object ids"));
        for (u64 k = 0; k < f.payload.size / 32; k++) {
            Hash h;
            MemCopy(h.b, f.payload.str + k * 32, 32);
            ObjKind kind = Store_KindOf(r, h);
            if (!kind) continue;                            /* not here: the client will say so */
            if (n == cap) { ObjRef *nv = PushArrayNoZero(t.arena, ObjRef, cap * 2); MemCopy(nv, v, sizeof(ObjRef) * n); v = nv; cap *= 2; }
            v[n++] = (ObjRef){ h, kind };
        }
        ScratchRelease(f_t);
    }
    ObjList objs = { v, n };
    u8 *want = PushArrayNoZero(t.arena, u8, n + 1);
    MemSet(want, 1, n + 1);
    Proto_SendWanted(c, r, objs, want, n, lz, 0);
    ScratchRelease(t);
}

/* client: ask for these objects (I... D), then receive them */
void Proto_RequestObjects(Conn *c, Hash *ids, u64 n) {
    ArenaTemp t = ScratchGet(0, 0);
    for (u64 i = 0; i < n; i += IDS_PER_FRAME) {
        u64 m = Min((u64)IDS_PER_FRAME, n - i);
        u8 *buf = (u8*)ArenaPush(t.arena, m * 32);
        for (u64 k = 0; k < m; k++) MemCopy(buf + k * 32, ids[i + k].b, 32);
        Conn_Send(c, F_IDS, Str8(buf, m * 32), Str8(0, 0), Str8(0, 0));
    }
    Conn_SendDone(c);
    Conn_Flush(c);
    ScratchRelease(t);
}
