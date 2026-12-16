#include "gyt.h"

#include <stdio.h>   /* snprintf */

#define PACK_ROLL MB(128)   /* receiving: seal the pack after this many bytes */

/*
 * The wire protocol, the same over every transport (a child process's
 * pipes, ssh, or a TCP socket): frames of
 *
 *     u8 type | u32 little-endian length | payload
 *
 *   'M' text message      'I' object ids (n * 32 bytes)    'B' bitmap
 *   'O' object (kind byte, 32-byte id, payload)            'D' end of a sequence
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
    HashSet seen;            /* objects already handled (or known on the other side) */
    HashVec chunks, nodes, manifests, trees, commits;
} Walk;

internal b32 walk_take(Walk *w, Hash id) {
    if (!HashSetInsert(w->arena, &w->seen, id)) return b_false;
    if (w->verify && !Store_Exists(w->r, id)) { w->missing = b_true; return b_false; }
    return b_true;
}

internal void walk_node(Walk *w, Hash id) {
    if (!walk_take(w, id)) return;
    hv_push(w->arena, &w->nodes, id);
    ArenaTemp t = ScratchGet(&w->arena, 1);
    Node n = Node_Decode(t.arena, Store_GetKind(t.arena, w->r, id, Obj_Node));
    for (u64 i = 0; i < n.count; i++) {
        if (n.level > 1) walk_node(w, n.v[i].id);
        else if (walk_take(w, n.v[i].id)) hv_push(w->arena, &w->chunks, n.v[i].id);
    }
    ScratchRelease(t);
}

internal void walk_manifest(Walk *w, Hash id) {
    if (!walk_take(w, id)) return;
    hv_push(w->arena, &w->manifests, id);
    ArenaTemp t = ScratchGet(&w->arena, 1);
    Manifest m = Manifest_Decode(t.arena, Store_GetKind(t.arena, w->r, id, Obj_Manifest));
    if (m.depth) for (u64 i = 0; i < m.top_count; i++) walk_node(w, m.top[i].id);
    else for (u64 i = 0; i < m.chunk_count; i++) if (walk_take(w, m.chunks[i].id)) hv_push(w->arena, &w->chunks, m.chunks[i].id);
    ScratchRelease(t);
}

internal void walk_tree(Walk *w, Hash id) {
    if (!walk_take(w, id)) return;
    hv_push(w->arena, &w->trees, id);
    ArenaTemp t = ScratchGet(&w->arena, 1);
    Tree tree = Repo_ReadTree(t.arena, w->r, id);
    for (u64 i = 0; i < tree.count; i++) {
        if (tree.entries[i].kind == Entry_Dir) walk_tree(w, tree.entries[i].id);
        else walk_manifest(w, tree.entries[i].id);
    }
    ScratchRelease(t);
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
    for (u64 i = 0; i < ntips; i++) if (!HashIsZero(tips[i])) hv_push(w->arena, &stack, tips[i]);
    while (stack.count) {
        Hash id = stack.v[--stack.count];
        if (HashSetHas(&hidden, id) || !walk_take(w, id)) continue;
        hv_push(w->arena, &w->commits, id);
        ArenaTemp t = ScratchGet(&w->arena, 1);
        Commit c = Repo_ReadCommit(t.arena, r, id);
        for (u32 k = 0; k < c.parent_count; k++) hv_push(w->arena, &stack, c.parents[k]);
        walk_tree(w, c.tree);
        ScratchRelease(t);
    }
}

ObjList Proto_Needed(Arena *arena, Repo *r, Hash *tips, u64 ntips, Hash *haves, u64 nhaves) {
    Walk w = { .r = r, .arena = arena, .seen = HashSetMake(arena, 1 << 16) };
    walk_run(&w, tips, ntips, haves, nhaves);
    ObjList l = {0};
    l.count = w.chunks.count + w.nodes.count + w.manifests.count + w.trees.count + w.commits.count;
    l.v = PushArrayNoZero(arena, ObjRef, l.count + 1);
    u64 k = 0;
    HashVec *groups[] = { &w.chunks, &w.nodes, &w.manifests, &w.trees };
    ObjKind kinds[] = { Obj_Chunk, Obj_Node, Obj_Manifest, Obj_Tree };
    for (u32 g = 0; g < 4; g++) for (u64 i = 0; i < groups[g]->count; i++) l.v[k++] = (ObjRef){ groups[g]->v[i], kinds[g] };
    for (u64 i = w.commits.count; i > 0; i--) l.v[k++] = (ObjRef){ w.commits.v[i - 1], Obj_Commit };   /* oldest first */
    return l;
}

b32 Proto_Connected(Repo *r, Hash *tips, u64 ntips, Hash *haves, u64 nhaves) {
    ArenaTemp t = ScratchGet(0, 0);
    Walk w = { .r = r, .arena = t.arena, .verify = b_true, .seen = HashSetMake(t.arena, 1 << 16) };
    for (u64 i = 0; i < ntips; i++) if (!HashIsZero(tips[i]) && !Store_Exists(r, tips[i])) w.missing = b_true;
    if (!w.missing) walk_run(&w, tips, ntips, haves, nhaves);
    b32 ok = !w.missing;
    ScratchRelease(t);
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

/* sender: the wanted objects, in offer order (chunks first, commits last) */
TransferStats Proto_SendWanted(Conn *c, Repo *r, ObjList objs, u8 *want, u64 nwant, char const *label) {
    TransferStats st = {0};
    ArenaTemp t = ScratchGet(0, 0);
    u64 t0 = OS_TimeNs();
    for (u64 i = 0; i < objs.count; i++) {
        if (!want[i]) continue;
        ArenaTemp o = ArenaTempBegin(t.arena);
        ObjKind kind;
        String8 payload = Store_Get(t.arena, r, objs.v[i].id, &kind);
        u8 hdr[33];
        hdr[0] = (u8)kind;
        MemCopy(hdr + 1, objs.v[i].id.b, 32);
        Conn_Send(c, F_OBJ, Str8(hdr, 33), payload, Str8(0, 0));
        st.objects++; st.bytes += payload.size;
        ArenaTempEnd(o);
        if ((st.objects & 255) == 0 && label) progress(label, st.objects, nwant, st.bytes, t0, b_false);
    }
    Conn_SendDone(c);
    Conn_Flush(c);
    if (label && nwant) progress(label, st.objects, nwant, st.bytes, t0, b_true);
    ScratchRelease(t);
    return st;
}

TransferStats Proto_SendObjects(Conn *c, Repo *r, ObjList objs, char const *label) {
    ArenaTemp t = ScratchGet(0, 0);
    Proto_SendOffer(c, objs);
    u64 nwant = 0;
    u8 *want = Proto_RecvBitmap(t.arena, c, objs.count, &nwant);
    TransferStats st = Proto_SendWanted(c, r, objs, want, nwant, label);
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

/* receiver: objects until 'D', each verified by hash. A big transfer goes
 * into packs, sealed every PACK_ROLL bytes so an interrupted one keeps most
 * of its work (only what's sealed survives; fetch picks up the rest). */
TransferStats Proto_RecvStream(Conn *c, Repo *r, u64 nwant, char const *label) {
    TransferStats st = {0};
    ArenaTemp t = ScratchGet(0, 0);
    u64 t0 = OS_TimeNs();
    b32 packing = Pack_Wanted(r, nwant) && Pack_Begin(r);
    u64 since_seal = 0;
    for (;;) {
        ArenaTemp o = ArenaTempBegin(t.arena);
        Frame f = Conn_Recv(t.arena, c);
        if (f.type == F_DONE) { ArenaTempEnd(o); break; }
        if (packing && since_seal >= PACK_ROLL) { Pack_End(r); packing = Pack_Begin(r); since_seal = 0; }
        if (f.type != F_OBJ || f.payload.size < 33) OS_Die(Str8Lit("protocol error: expected an object"));
        ObjKind kind = (ObjKind)f.payload.str[0];
        if (kind != Obj_Chunk && kind != Obj_Node && kind != Obj_Manifest && kind != Obj_Tree && kind != Obj_Commit) {
            OS_Die(Str8Lit("protocol error: unknown object kind"));
        }
        Hash claimed;
        MemCopy(claimed.b, f.payload.str + 1, 32);
        Hash id = Store_Put(r, kind, Str8Skip(f.payload, 33));
        if (!HashMatch(id, claimed)) OS_Die(Str8Lit("received a corrupt object (hash mismatch)"));
        st.objects++; st.bytes += f.payload.size - 33;
        since_seal += f.payload.size;
        ArenaTempEnd(o);
        if ((st.objects & 255) == 0 && label) progress(label, st.objects, nwant, st.bytes, t0, b_false);
    }
    if (packing) Pack_End(r);
    if (label && nwant) progress(label, st.objects, nwant, st.bytes, t0, b_true);
    ScratchRelease(t);
    return st;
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
    Str8ListPush(arena, &l, Str8Lit("gyt-protocol 1\n"));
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
        if (Str8HasPrefix(line, Str8Lit("symref HEAD "))) { ad.head_target = Str8Copy(arena, Str8Skip(line, 12)); continue; }
        String8 hex = Str8Eat(&line, ' ');
        Hash id;
        if (!HashFromHex(hex, &id)) continue;
        if (Str8Match(line, Str8Lit("HEAD"))) { ad.head_detached = id; continue; }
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
