#include "gyt.h"

#include <math.h>    /* log2 */
#include <stdlib.h>  /* qsort */

/* on-disk object: "gy1" kind payload */
#define OBJ_MAGIC     "gy1"
#define OBJ_HEADER    4
#define FRAME_LIMIT   ((u64)1 << 30)   /* biggest object we accept (as the protocol) */

internal Hash obj_id(ObjKind kind, String8 payload) {
    u8 k = (u8)kind;
    HashCtx ctx;
    HashBegin(&ctx);
    HashUpdate(&ctx, Str8(&k, 1));
    HashUpdate(&ctx, payload);
    return HashEnd(&ctx);
}

Hash Store_ChunkId(String8 data) { return obj_id(Obj_Chunk, data); }
Hash Store_ObjId(ObjKind kind, String8 payload) { return obj_id(kind, payload); }

String8 Store_ObjPath(Arena *arena, Repo *r, Hash id) {
    ArenaTemp scratch = ScratchGet(&arena, 1);
    String8 hex = HashToHex(scratch.arena, id);
    String8 path = Str8F(arena, "%.*s/objects/%.2s/%.*s",
                         Str8Expand(r->dir), (char*)hex.str, 62, (char*)hex.str + 2);
    ScratchRelease(scratch);
    return path;
}

b32 Store_Exists(Repo *r, Hash id) {
    if (Pack_Has(r, id)) return b_true;
    ArenaTemp scratch = ScratchGet(0, 0);
    b32 has = OS_StatPath(Store_ObjPath(scratch.arena, r, id)).kind == OS_Kind_File;
    ScratchRelease(scratch);
    return has;
}


/* ------------------------------------------------------------------ */
/* records: what an object looks like on disk (a loose file, a pack entry)
 *
 *   "gy1" kind payload                      stored as is
 *   "gyz" kind u32le(size) lz-stream        compressed (base_lz)
 *
 * The id is always the hash of the uncompressed kind || payload, so
 * compression changes nothing about identity or deduplication. Objects
 * that look compressed already (byte entropy above ~7.5 bits) are stored
 * as is without trying, and a compressed form is kept only if it saves at
 * least 5%. */

#define LZ_MAGIC      "gyz"
#define LZ_HEADER     (OBJ_HEADER + 4)
#define LZ_MIN_SIZE   64

/* order-0 entropy, bits per byte, of up to four 4 KiB samples */
internal f64 sample_entropy(String8 p) {
    u32 hist[256] = {0};
    u64 total = 0;
    usize step = p.size > KB(16) ? p.size / 4 : p.size;
    for (usize at = 0; at < p.size; at += step) {
        usize n = Min((usize)KB(4), p.size - at);
        for (usize i = 0; i < n; i++) hist[p.str[at + i]]++;
        total += n;
        if (step == p.size) break;
    }
    f64 h = 0;
    for (u32 i = 0; i < 256; i++) if (hist[i]) { f64 q = (f64)hist[i] / (f64)total; h -= q * log2(q); }
    return h;
}

String8 Store_EncodeRecord(Arena *arena, Repo *r, ObjKind kind, String8 payload) {
    if (r->compress && payload.size >= LZ_MIN_SIZE && payload.size <= 0xffffffffu && sample_entropy(payload) < 7.5) {
        usize cap = LZ_HEADER + payload.size - payload.size / 20;      /* must save 5% */
        u8 *buf = (u8*)ArenaPushAligned(arena, LZ_HEADER + Lz_Bound(payload.size), 1);
        usize zn = Lz_Compress(arena, buf + LZ_HEADER, cap - LZ_HEADER, payload, r->compress);
        if (zn && LZ_HEADER + zn <= cap) {
            buf[0] = 'g'; buf[1] = 'y'; buf[2] = 'z'; buf[3] = (u8)kind;
            for (u32 k = 0; k < 4; k++) buf[4 + k] = (u8)(payload.size >> (8 * k));
            ArenaPopTo(arena, ArenaPos(arena) - (Lz_Bound(payload.size) - zn));   /* give back the slack */
            return Str8(buf, LZ_HEADER + zn);
        }
    }
    u8 *buf = (u8*)ArenaPushAligned(arena, OBJ_HEADER + payload.size, 1);
    buf[0] = OBJ_MAGIC[0]; buf[1] = OBJ_MAGIC[1]; buf[2] = OBJ_MAGIC[2]; buf[3] = (u8)kind;
    if (payload.size) MemCopy(buf + OBJ_HEADER, payload.str, payload.size);
    return Str8(buf, OBJ_HEADER + payload.size);
}

b32 Store_DecodeRecord(Arena *arena, String8 rec, ObjKind *kind, String8 *payload) {
    if (rec.size < OBJ_HEADER) return b_false;
    *kind = (ObjKind)rec.str[3];
    if (MemMatch(rec.str, OBJ_MAGIC, 3)) { *payload = Str8Skip(rec, OBJ_HEADER); return b_true; }
    if (!MemMatch(rec.str, LZ_MAGIC, 3) || rec.size < LZ_HEADER) return b_false;
    u64 n = (u64)rec.str[4] | (u64)rec.str[5] << 8 | (u64)rec.str[6] << 16 | (u64)rec.str[7] << 24;
    if (n > FRAME_LIMIT) return b_false;
    u8 *out = (u8*)ArenaPushAligned(arena, n + 1, 1);
    if (!Lz_Decompress(out, n, Str8Skip(rec, LZ_HEADER))) return b_false;
    *payload = Str8(out, n);
    return b_true;
}

b32 Store_RecordIsCompressed(String8 rec) { return rec.size >= LZ_HEADER && MemMatch(rec.str, LZ_MAGIC, 3); }

internal void write_loose(String8 path, String8 rec) {
    ArenaTemp scratch = ScratchGet(0, 0);
    String8 tmp = Str8F(scratch.arena, "%.*s.tmp%d.%u", Str8Expand(path), OS_GetPid(), OS_ThreadId());
    i32 fd = OS_FileCreate(tmp, 0444);
    if (fd < 0) {                       /* fan-out dir missing (old repo) */
        OS_MkDir(Str8PathDir(path));
        fd = OS_FileCreate(tmp, 0444);
    }
    if (fd < 0) OS_DieF("cannot write object %.*s", Str8Expand(path));
    OS_WriteAll(fd, rec);
    OS_Close(fd);
    if (!OS_Rename(tmp, path)) OS_DieF("cannot rename object %.*s", Str8Expand(path));
    ScratchRelease(scratch);
}

/* crash safety, the cheap way: loose objects aren't flushed one by one as
 * they're written (an add may write hundreds); they're remembered, and
 * flushed together, with their directories, right before something that
 * points at them (a ref, the index) is written. Many of them are flushed
 * from several threads at once (the filesystem's journal groups concurrent
 * flushes). Not syncfs: it waits for every dirty page on the filesystem,
 * whoever wrote it (a commit after copying 80 MB of files took 8 s on a
 * slow disk). */

internal void durable_note(Repo *r, Hash id) {
    if (!OS_FsyncOn()) return;
    SpinLock(&r->dur_lock);
    if (r->dur_count == r->dur_cap) {
        if (!r->dur_arena) r->dur_arena = ArenaAlloc(GB(1));
        u64 cap = r->dur_cap ? r->dur_cap * 2 : 256;
        Hash *v = PushArrayNoZero(r->dur_arena, Hash, cap);
        if (r->dur_count) MemCopy(v, r->dur_ids, sizeof(Hash) * r->dur_count);
        r->dur_ids = v;
        r->dur_cap = cap;
    }
    r->dur_ids[r->dur_count++] = id;
    SpinUnlock(&r->dur_lock);
}

void Store_Durable(Repo *r) {
    if (!OS_FsyncOn() || !r->dur_count) return;
    if (OS_SyncBatchActive()) return;             /* the end of the batch flushes them */
    ArenaTemp t = ScratchGet(0, 0);
    String8 *paths = PushArrayNoZero(t.arena, String8, r->dur_count + 1);
    b32 dirs[256] = {0};
    for (u64 i = 0; i < r->dur_count; i++) {
        paths[i] = Store_ObjPath(t.arena, r, r->dur_ids[i]);
        dirs[r->dur_ids[i].b[0]] = b_true;
    }
    OS_SyncPaths(paths, r->dur_count, r->io_threads);   /* data first, then the names */
    u64 nd = 0;
    for (u32 d = 0; d < 256; d++) if (dirs[d]) paths[nd++] = Str8F(t.arena, "%.*s/objects/%02x", Str8Expand(r->dir), d);
    OS_SyncPaths(paths, nd, r->io_threads);
    r->dur_count = 0;
    ScratchRelease(t);
}

internal void sync_batch_hook(void *ctx) { Store_Durable((Repo*)ctx); }
void Repo_SyncBatchBegin(Repo *r) { OS_SyncBatchBegin(sync_batch_hook, r); }

/* A write that finds its object already stored freshens it: an old
 * unreachable object may be about to be pruned by a gc that walked the refs
 * before this write's caller pointed the index or a ref at it. A fresh
 * mtime puts it in gc's grace period, and gc checks mtimes again right
 * before deleting. Only objects older than this are touched (a syscall). */
#define FRESHEN_AFTER_NS (3600ull * 1000000000ull)

internal void freshen_loose(String8 path, u64 mtime_ns) {
    u64 now = OS_TimeUnixNs();
    if (mtime_ns + FRESHEN_AFTER_NS < now) OS_Touch(path);
}

internal b32 have_packed(Repo *r, Hash id) {
    if (!Pack_Has(r, id)) return b_false;
    Pack_Freshen(r, id, OS_TimeUnixNs() - FRESHEN_AFTER_NS);
    return b_true;
}

/* a record whose id is known (and checked by the caller): into the open
 * pack, or loose. True if it was new. The loose file is looked for once
 * (not_loose: the caller already did); it used to be stat'ed twice. */
internal b32 put_record(Repo *r, Hash id, ObjKind kind, String8 rec, b32 not_loose) {
    ArenaTemp scratch = ScratchGet(0, 0);
    b32 fresh = b_false;
    String8 path = Store_ObjPath(scratch.arena, r, id);
    OS_Stat st = {0};
    if (!not_loose) st = OS_StatPath(path);       /* once: Store_Put may have looked already */
    if (st.kind == OS_Kind_File) {
        freshen_loose(path, st.mtime_ns);          /* already loose */
    } else if (r->packs.w) {
        fresh = Pack_Put(r, id, rec) == 1;
    } else {
        write_loose(path, rec);
        durable_note(r, id);
        fresh = b_true;
    }
    if (fresh) {
        if (kind == Obj_Chunk) AtomicFetchAdd(&r->stats.chunks_new, 1);
        AtomicFetchAdd(&r->stats.objects_new, 1);
    }
    ScratchRelease(scratch);
    return fresh;
}

/* safe to call from many threads at once: each writer uses its own tmp
 * name and rename() is atomic, so racing writers of the same object agree.
 * While a pack is open (Pack_Begin), new objects go into it instead. */
Hash Store_Put(Repo *r, ObjKind kind, String8 payload) {
    Hash id = obj_id(kind, payload);
    if (r->dry_store) return id;
    if (have_packed(r, id)) return id;
    ArenaTemp scratch = ScratchGet(0, 0);
    {                                             /* before compressing: maybe it's stored already */
        String8 path = Store_ObjPath(scratch.arena, r, id);
        OS_Stat st = OS_StatPath(path);
        if (st.kind == OS_Kind_File) { freshen_loose(path, st.mtime_ns); ScratchRelease(scratch); return id; }
    }
    put_record(r, id, kind, Store_EncodeRecord(scratch.arena, r, kind, payload), b_true);
    ScratchRelease(scratch);
    return id;
}

/* a record as received (already compressed by the sender): verified by
 * decoding it, then stored as it is. The id it has, or zero if malformed. */
Hash Store_PutRecord(Repo *r, String8 rec) {
    Hash zero = {0};
    ArenaTemp scratch = ScratchGet(0, 0);
    ObjKind kind;
    String8 payload;
    if (!Store_DecodeRecord(scratch.arena, rec, &kind, &payload)) { ScratchRelease(scratch); return zero; }
    Hash id = obj_id(kind, payload);
    if (!r->dry_store && !have_packed(r, id)) put_record(r, id, kind, rec, b_false);
    ScratchRelease(scratch);
    return id;
}

/* ------------------------------------------------------------------ */
/* content hash */

void ContentBegin(ContentCtx *c, u64 size) {
    u8 le[8];
    for (u32 i = 0; i < 8; i++) le[i] = (u8)(size >> (8*i));
    HashBegin(&c->outer);
    HashUpdate(&c->outer, Str8Lit("gyt-content-1"));
    HashUpdate(&c->outer, Str8(le, 8));
    HashBegin(&c->block);
    c->in_block = 0;
}

void ContentUpdate(ContentCtx *c, String8 data) {
    while (data.size) {
        usize take = Min(data.size, CONTENT_BLOCK - c->in_block);
        HashUpdate(&c->block, Str8Prefix(data, take));
        c->in_block += take;
        data = Str8Skip(data, take);
        if (c->in_block == CONTENT_BLOCK) {
            Hash h = HashEnd(&c->block);
            HashUpdate(&c->outer, Str8(h.b, 32));
            HashBegin(&c->block);
            c->in_block = 0;
        }
    }
}

Hash ContentEnd(ContentCtx *c) {
    if (c->in_block) {
        Hash h = HashEnd(&c->block);
        HashUpdate(&c->outer, Str8(h.b, 32));
    }
    return HashEnd(&c->outer);
}

Hash ContentFromBlocks(u64 size, Hash *blocks, u64 count) {
    ContentCtx c;
    ContentBegin(&c, size);
    for (u64 i = 0; i < count; i++) HashUpdate(&c.outer, Str8(blocks[i].b, 32));
    return HashEnd(&c.outer);
}

void Store_Prefetch(Repo *r, Hash *ids, u64 n) {
    if (!r->partial_remote.size || r->no_lazy_fetch || !n) return;
    ArenaTemp t = ScratchGet(0, 0);
    HashSet seen = HashSetMake(t.arena, 1024);
    Hash *missing = PushArrayNoZero(t.arena, Hash, n);
    u64 m = 0;
    for (u64 i = 0; i < n; i++) {
        if (!HashSetInsert(t.arena, &seen, ids[i])) continue;
        if (!Store_Exists(r, ids[i])) missing[m++] = ids[i];
    }
    if (m) Promisor_Fetch(r, missing, m);
    ScratchRelease(t);
}

internal String8 read_record_local(Arena *arena, Repo *r, Hash id) {
    String8 data = {0};
    if (Pack_ReadRaw(arena, r, id, &data, ~(u64)0)) return data;
    ArenaTemp scratch = ScratchGet(&arena, 1);
    data = OS_FileRead(arena, Store_ObjPath(scratch.arena, r, id));
    ScratchRelease(scratch);
    if (!data.size) {                           /* maybe packed by another process since we looked */
        Pack_Reload(r);
        Pack_ReadRaw(arena, r, id, &data, ~(u64)0);
    }
    return data;
}

/* the record of an object as stored, not checked; in a partial clone a
 * missing one is fetched (one at a time, so callers that know they need
 * many prefetch them) */
internal String8 read_record(Arena *arena, Repo *r, Hash id) {
    String8 data = read_record_local(arena, r, id);
    if (data.size || !r->partial_remote.size || r->no_lazy_fetch) return data;
    /* other threads missing objects sleep meanwhile instead of spinning */
    OS_Sync *m = __atomic_load_n(&r->lazy_sync, __ATOMIC_ACQUIRE);
    if (!m) {
        OS_Sync *fresh = OS_SyncAlloc(), *none = 0;
        if (__atomic_compare_exchange_n(&r->lazy_sync, &none, fresh, b_false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) m = fresh;
        else { OS_SyncFree(fresh); m = none; }
    }
    OS_SyncLock(m);
    if (!Store_Exists(r, id)) Promisor_Fetch(r, &id, 1);
    OS_SyncUnlock(m);
    return read_record_local(arena, r, id);
}

/* the record, checked: it decodes and hashes to id */
String8 Store_GetRecord(Arena *arena, Repo *r, Hash id, ObjKind *out_kind) {
    String8 rec = read_record(arena, r, id);
    ArenaTemp scratch = ScratchGet(&arena, 1);
    ObjKind kind;
    String8 payload;
    if (!Store_DecodeRecord(scratch.arena, rec, &kind, &payload)) {
        OS_DieF("missing or malformed object %.*s", Str8Expand(HashToHex(scratch.arena, id)));
    }
    if (!HashMatch(obj_id(kind, payload), id)) OS_DieF("object %.*s is corrupt (hash mismatch)", Str8Expand(HashToHex(scratch.arena, id)));
    ScratchRelease(scratch);
    if (out_kind) *out_kind = kind;
    return rec;
}

/* as stored, without decoding or hashing it: for sending, where the
 * receiver decodes and hashes every object anyway (checking here too made
 * each object cost a decompression and a hash on both ends) */
String8 Store_GetRecordUnchecked(Arena *arena, Repo *r, Hash id, ObjKind *out_kind) {
    String8 rec = read_record(arena, r, id);
    b32 ok = rec.size >= OBJ_HEADER && (MemMatch(rec.str, OBJ_MAGIC, 3) || MemMatch(rec.str, LZ_MAGIC, 3));
    if (!ok) OS_DieF("missing or malformed object %.*s", Str8Expand(HashToHex(arena, id)));
    if (out_kind) *out_kind = (ObjKind)rec.str[3];
    return rec;
}

String8 Store_Get(Arena *arena, Repo *r, Hash id, ObjKind *out_kind) {
    ArenaTemp scratch = ScratchGet(&arena, 1);
    String8 rec = read_record(scratch.arena, r, id);
    ObjKind kind;
    String8 payload;
    if (!Store_DecodeRecord(arena, rec, &kind, &payload)) {
        OS_DieF("missing or malformed object %.*s", Str8Expand(HashToHex(scratch.arena, id)));
    }
    if (!Store_RecordIsCompressed(rec)) payload = Str8Copy(arena, payload);   /* rec lives on scratch */
    if (!HashMatch(obj_id(kind, payload), id)) {
        OS_DieF("object %.*s is corrupt (hash mismatch)", Str8Expand(HashToHex(scratch.arena, id)));
    }
    ScratchRelease(scratch);
    if (out_kind) *out_kind = kind;
    return payload;
}

ObjKind Store_KindOf(Repo *r, Hash id) {
    ArenaTemp scratch = ScratchGet(0, 0);
    String8 head = {0};
    if (!Pack_ReadRaw(scratch.arena, r, id, &head, OBJ_HEADER)) {
        head = OS_FileReadPrefix(scratch.arena, Store_ObjPath(scratch.arena, r, id), OBJ_HEADER);
    }
    b32 known = head.size == OBJ_HEADER && (MemMatch(head.str, OBJ_MAGIC, 3) || MemMatch(head.str, LZ_MAGIC, 3));
    ObjKind k = known ? (ObjKind)head.str[3] : (ObjKind)0;
    ScratchRelease(scratch);
    return k;
}

/* every stored id (loose or packed) whose hex starts with `hex` (>= 2 digits), each once */
u64 Store_FindPrefix(Arena *arena, Repo *r, String8 hex, Hash **out) {
    Hash *packed = 0;
    u64 np = Pack_FindPrefix(arena, r, hex, &packed);
    ArenaTemp scratch = ScratchGet(&arena, 1);
    String8 dir = Str8F(scratch.arena, "%.*s/objects/%.2s", Str8Expand(r->dir), (char*)hex.str);
    String8 rest = Str8Skip(hex, 2);
    OS_NameList names = OS_DirList(scratch.arena, dir);
    Hash *v = PushArrayNoZero(arena, Hash, np + names.count + 1);
    u64 n = 0;
    for (u64 i = 0; i < np; i++) {
        b32 dup = b_false;
        for (u64 k = 0; k < n && !dup; k++) dup = HashMatch(v[k], packed[i]);
        if (!dup) v[n++] = packed[i];
    }
    for (u32 i = 0; i < names.count; i++) {
        String8 name = names.names[i];
        if (name.size != HASH_HEX_LEN - 2 || !Str8HasPrefix(name, rest)) continue;
        Hash h;
        if (!HashFromHex(Str8Cat2(scratch.arena, Str8Prefix(hex, 2), name), &h)) continue;
        b32 dup = b_false;
        for (u64 k = 0; k < n && !dup; k++) dup = HashMatch(v[k], h);
        if (!dup) v[n++] = h;
    }
    ScratchRelease(scratch);
    *out = v;
    return n;
}

String8 Store_GetKind(Arena *arena, Repo *r, Hash id, ObjKind want) {
    ObjKind kind;
    String8 payload = Store_Get(arena, r, id, &kind);
    if (kind != want) {
        ArenaTemp scratch = ScratchGet(&arena, 1);
        OS_DieF("object %.*s is a '%c', expected '%c'",
                Str8Expand(HashToHex(scratch.arena, id)), (char)kind, (char)want);
    }
    return payload;
}

/* ------------------------------------------------------------------ */
/* line codec helpers */

internal Hash eat_hash(String8 *line, u8 sep) {
    Hash h;
    String8 hex = Str8Eat(line, sep);
    if (!HashFromHex(hex, &h)) OS_DieF("bad hash '%.*s' in object", Str8Expand(hex));
    return h;
}

/* lines in s, the last one counted even without its '\n' (the decoders'
 * loops run once per line, so their arrays must have this many slots) */
internal u64 count_lines(String8 s) {
    u64 n = 0;
    for (usize i = 0; i < s.size; i++) n += s.str[i] == '\n';
    return n + (s.size && s.str[s.size - 1] != '\n');
}

/* "key value" -> value, dies if key differs */
internal String8 expect_field(String8 *s, String8 key) {
    String8 line = Str8Eat(s, '\n');
    String8 k    = Str8Eat(&line, ' ');
    if (!Str8Match(k, key)) OS_DieF("expected field '%.*s' in object", Str8Expand(key));
    return line;
}

/* ------------------------------------------------------------------ */
/* Manifest (text):
 *   chunker <id>\n size <n>\n content <hex>\n chunks <n>\n depth <d>\n
 *   depth 0: <chunk-hex> <len>\n ...
 *   depth d: <node-hex> <bytes> <chunks>\n ...
 *
 * Node (binary, little endian):
 *   u8 level, then entries: level 1 -> 32 B id + u32 len
 *                           level k -> 32 B id + u64 bytes + u64 chunks
 */

#define TREE_INLINE   64      /* at most this many entries in the manifest */
#define TREE_TARGET   64      /* average entries per node */
#define TREE_MAX      256

String8 Manifest_Encode(Arena *arena, Manifest *m) {
    u64 n = m->depth ? m->top_count : m->chunk_count;
    usize cap = 128 + m->chunker.size + HASH_HEX_LEN + n * (HASH_HEX_LEN + 3 + 2 * 20);
    u8 *buf = (u8*)ArenaPushAligned(arena, cap, 1), *p = buf;
    p = PutBytes(p, Str8Lit("chunker ")); p = PutBytes(p, m->chunker);
    p = PutBytes(p, Str8Lit("\nsize "));  p = PutU64(p, m->size);
    p = PutBytes(p, Str8Lit("\ncontent ")); p = PutHashHex(p, m->content);
    p = PutBytes(p, Str8Lit("\nchunks ")); p = PutU64(p, m->chunk_count);
    p = PutBytes(p, Str8Lit("\ndepth ")); p = PutU64(p, m->depth); *p++ = '\n';
    for (u64 i = 0; i < n; i++) {
        if (m->depth) {
            p = PutHashHex(p, m->top[i].id);  *p++ = ' ';
            p = PutU64(p, m->top[i].bytes);   *p++ = ' ';
            p = PutU64(p, m->top[i].chunks);  *p++ = '\n';
        } else {
            p = PutHashHex(p, m->chunks[i].id); *p++ = ' ';
            p = PutU64(p, m->chunks[i].len);    *p++ = '\n';
        }
    }
    return Str8Range(buf, p);
}

/* decodes the header and the manifest's own entries (does not expand) */
Manifest Manifest_Decode(Arena *arena, String8 s) {
    Manifest m = {0};
    m.chunker     = Str8Copy(arena, expect_field(&s, Str8Lit("chunker")));
    m.size        = Str8ToU64(expect_field(&s, Str8Lit("size")), 10);
    String8 c     = expect_field(&s, Str8Lit("content"));
    m.content     = eat_hash(&c, ' ');
    u64 chunks    = Str8ToU64(expect_field(&s, Str8Lit("chunks")), 10);
    m.depth       = (u32)Str8ToU64(expect_field(&s, Str8Lit("depth")), 10);
    u64 lines = count_lines(s);
    if (m.depth == 0) {
        if (lines != chunks) OS_Die(Str8Lit("manifest chunk count mismatch"));
        m.chunks = PushArrayNoZero(arena, ChunkRef, lines);
        while (s.size) {
            String8 line = Str8Eat(&s, '\n');
            ChunkRef *ref = &m.chunks[m.chunk_count++];
            ref->id  = eat_hash(&line, ' ');
            ref->len = (u32)Str8ToU64(line, 10);
        }
    } else {
        m.chunk_count = chunks;
        m.top = PushArrayNoZero(arena, NodeRef, lines);
        while (s.size) {
            String8 line = Str8Eat(&s, '\n');
            NodeRef *ref = &m.top[m.top_count++];
            ref->id     = eat_hash(&line, ' ');
            ref->bytes  = Str8ToU64(Str8Eat(&line, ' '), 10);
            ref->chunks = Str8ToU64(line, 10);
        }
    }
    return m;
}

internal b32 tree_boundary(Hash id) {
    u64 k;
    MemCopy(&k, id.b, 8);
    return k % TREE_TARGET == 0;
}


Hash Repo_PutManifest(Repo *r, Manifest *m) {
    ArenaTemp scratch = ScratchGet(&r->arena, 1);
    m->depth = 0;
    m->top_count = 0;
    if (m->chunk_count > TREE_INLINE) {
        /* level entries start as the chunks themselves */
        u64 n = m->chunk_count;
        NodeRef *cur = PushArrayNoZero(scratch.arena, NodeRef, n);
        for (u64 i = 0; i < n; i++) { cur[i].id = m->chunks[i].id; cur[i].bytes = m->chunks[i].len; cur[i].chunks = 1; }
        u32 level = 0;
        while (n > TREE_INLINE) {
            level++;
            u32 esize = level == 1 ? 36 : 48;
            NodeRef *up = PushArrayNoZero(scratch.arena, NodeRef, n);
            u64 nup = 0;
            u8 *node = (u8*)ArenaPushAligned(scratch.arena, 1 + TREE_MAX * 48, 1);
            u64 start = 0;
            for (u64 i = 0; i < n; i++) {
                b32 cut = tree_boundary(cur[i].id) || i + 1 - start == TREE_MAX || i + 1 == n;
                if (!cut) continue;
                node[0] = (u8)level;
                u8 *p = node + 1;
                NodeRef ref = {0};
                for (u64 k = start; k <= i; k++) {
                    MemCopy(p, cur[k].id.b, 32);
                    if (level == 1) PutLE(p + 32, cur[k].bytes, 4);
                    else { PutLE(p + 32, cur[k].bytes, 8); PutLE(p + 40, cur[k].chunks, 8); }
                    p += esize;
                    ref.bytes  += cur[k].bytes;
                    ref.chunks += cur[k].chunks;
                }
                ref.id = Store_Put(r, Obj_Node, Str8Range(node, p));
                up[nup++] = ref;
                start = i + 1;
            }
            cur = up;
            n = nup;
        }
        m->depth     = level;
        m->top       = cur;
        m->top_count = n;
    }
    Hash id = Store_Put(r, Obj_Manifest, Manifest_Encode(scratch.arena, m));
    ScratchRelease(scratch);
    return id;
}

Node Node_Decode(Arena *arena, String8 payload) {
    Node n = {0};
    if (payload.size < 1) OS_Die(Str8Lit("malformed chunk-tree node"));
    n.level = payload.str[0];
    u32 esize = n.level == 1 ? 36 : 48;
    if (!n.level || (payload.size - 1) % esize) OS_Die(Str8Lit("malformed chunk-tree node"));
    n.v = PushArrayNoZero(arena, NodeRef, (payload.size - 1) / esize + 1);
    for (u8 *p = payload.str + 1; p < payload.str + payload.size; p += esize) {
        NodeRef *e = &n.v[n.count++];
        MemCopy(e->id.b, p, 32);
        if (n.level == 1) { e->bytes = GetLE(p + 32, 4); e->chunks = 1; }
        else { e->bytes = GetLE(p + 32, 8); e->chunks = GetLE(p + 40, 8); }
    }
    return n;
}

/* append the chunks under `ref` (a level-`level` node) to out */
internal void expand_node(Repo *r, NodeRef ref, u32 level, ChunkRef *out, u64 *count, u64 cap) {
    ArenaTemp scratch = ScratchGet(0, 0);
    Node node = Node_Decode(scratch.arena, Store_GetKind(scratch.arena, r, ref.id, Obj_Node));
    if (node.level != level) OS_Die(Str8Lit("malformed chunk-tree node"));
    u64 before = *count;
    for (u64 i = 0; i < node.count; i++) {
        if (level == 1) {
            if (*count == cap) OS_Die(Str8Lit("chunk-tree has more chunks than its manifest says"));
            out[*count].id  = node.v[i].id;
            out[*count].len = (u32)node.v[i].bytes;
            (*count)++;
        } else {
            expand_node(r, node.v[i], level - 1, out, count, cap);
        }
    }
    if (*count - before != ref.chunks) OS_Die(Str8Lit("chunk-tree node count mismatch"));
    ScratchRelease(scratch);
}

/* ------------------------------------------------------------------ */
/* Tree: one line per entry, name last so it may contain spaces
 *   <kind> <id> <content> <size> <name>\n
 */

String8 Tree_Encode(Arena *arena, Tree *t) {
    usize cap = 0;
    for (u64 i = 0; i < t->count; i++) cap += 2 + 2 * (HASH_HEX_LEN + 1) + 21 + t->entries[i].name.size + 1;
    u8 *buf = (u8*)ArenaPushAligned(arena, cap + 1, 1), *p = buf;
    for (u64 i = 0; i < t->count; i++) {
        TreeEntry *e = &t->entries[i];
        *p++ = (u8)e->kind;              *p++ = ' ';
        p = PutHashHex(p, e->id);        *p++ = ' ';
        p = PutHashHex(p, e->content);   *p++ = ' ';
        p = PutU64(p, e->size);          *p++ = ' ';
        p = PutBytes(p, e->name);        *p++ = '\n';
    }
    return Str8Range(buf, p);
}

internal b32 ascii_ieq(String8 a, char const *b) {
    usize n = 0;
    for (; b[n]; n++) if (n >= a.size || (a.str[n] | 0x20) != (u8)b[n]) return b_false;
    return n == a.size;
}

/* a name a tree may hold: one path component, never "." or "..", never the
 * repository's own directory (".git"/".gyt" in any case, with the trailing
 * dots and spaces Windows ignores, or their 8.3 names), as git's
 * verify_path. Checked out, anything else could write outside the working
 * tree or over .gyt/config, so trees from anywhere are refused. */
internal b32 tree_name_ok(String8 n) {
    if (!n.size || Str8Match(n, Str8Lit(".")) || Str8Match(n, Str8Lit(".."))) return b_false;
    for (usize i = 0; i < n.size; i++) if (n.str[i] == '/' || n.str[i] == 0) return b_false;
    String8 t = n;
    while (t.size && (t.str[t.size - 1] == '.' || t.str[t.size - 1] == ' ')) t.size--;
    return !(ascii_ieq(t, ".git") || ascii_ieq(t, ".gyt") || ascii_ieq(t, "git~1") || ascii_ieq(t, "gyt~1"));
}

internal int str8_ptr_cmp(void const *a, void const *b) { return Str8Cmp(*(String8 const*)a, *(String8 const*)b); }

/* what's wrong with a decoded tree, or 0 */
char const *Tree_Problem(Tree *t, String8 *name) {
    b32 increasing = b_true;
    for (u64 i = 0; i < t->count; i++) {
        TreeEntry *e = &t->entries[i];
        *name = e->name;
        if (e->kind != Entry_File && e->kind != Entry_Exec && e->kind != Entry_Dir) return "bad entry kind";
        if (!tree_name_ok(e->name)) return "unsafe entry name";
        if (i && Str8Cmp(t->entries[i - 1].name, e->name) >= 0) increasing = b_false;
    }
    if (increasing) return 0;                    /* names strictly increasing: no duplicates */
    ArenaTemp s = ScratchGet(0, 0);
    String8 *v = PushArrayNoZero(s.arena, String8, t->count);
    for (u64 i = 0; i < t->count; i++) v[i] = t->entries[i].name;
    qsort(v, t->count, sizeof(String8), str8_ptr_cmp);
    char const *why = 0;
    for (u64 i = 1; i < t->count && !why; i++) if (Str8Match(v[i - 1], v[i])) { why = "duplicate entry name"; *name = v[i]; }
    ScratchRelease(s);                           /* the names themselves live with the tree */
    return why;
}

Tree Tree_DecodeRaw(Arena *arena, String8 s) {
    Tree t = {0};
    t.entries = PushArray(arena, TreeEntry, count_lines(s));
    while (s.size) {
        String8 line = Str8Eat(&s, '\n');
        TreeEntry *e = &t.entries[t.count++];
        String8 kind = Str8Eat(&line, ' ');
        e->kind    = kind.size ? (EntryKind)kind.str[0] : Entry_File;
        e->id      = eat_hash(&line, ' ');
        e->content = eat_hash(&line, ' ');
        e->size    = Str8ToU64(Str8Eat(&line, ' '), 10);
        e->name    = Str8Copy(arena, line);
    }
    return t;
}

Tree Tree_Decode(Arena *arena, String8 s) {
    Tree t = Tree_DecodeRaw(arena, s);
    String8 name = {0};
    char const *why = Tree_Problem(&t, &name);
    if (why) OS_DieF("refusing a tree: %s '%.*s'", why, Str8Expand(Path_Quote(arena, name)));
    return t;
}

/* ------------------------------------------------------------------ */
/* Commit, like git's:
 *   tree <hex>\n parent <hex>\n*
 *   author Name <email> <unix> <+hhmm>\n committer ...\n \n <message>
 */

String8 Ident_Format(Arena *arena, Ident id) {
    i32 tz = id.tz < 0 ? -id.tz : id.tz;
    return Str8F(arena, "%.*s <%.*s> %lld %c%02d%02d", Str8Expand(id.name), Str8Expand(id.email),
                 (long long)id.time, id.tz < 0 ? '-' : '+', tz / 60, tz % 60);
}

internal Ident ident_parse(Arena *arena, String8 s) {
    Ident id = {0};
    usize lt = Str8FindByte(s, '<'), gt = Str8FindByteRev(s, '>');
    if (lt == STR8_NOT_FOUND || gt == STR8_NOT_FOUND || gt < lt) OS_Die(Str8Lit("malformed ident in commit"));
    id.name  = Str8Copy(arena, Str8Trim(Str8Prefix(s, lt)));
    id.email = Str8Copy(arena, Str8Substr(s, lt + 1, gt));
    String8 rest = Str8Trim(Str8Skip(s, gt + 1));
    id.time = Str8ToI64(Str8Eat(&rest, ' '));
    if (rest.size) {
        i32 sign = rest.str[0] == '-' ? -1 : 1;
        u64 hhmm = Str8ToU64(Str8Skip(rest, 1), 10);
        id.tz = sign * (i32)((hhmm / 100) * 60 + hhmm % 100);
    }
    return id;
}

String8 Commit_Encode(Arena *arena, Commit *c) {
    ArenaTemp scratch = ScratchGet(&arena, 1);
    String8List l = {0};
    Str8ListPushF(scratch.arena, &l, "tree %.*s\n", Str8Expand(HashToHex(scratch.arena, c->tree)));
    for (u32 i = 0; i < c->parent_count; i++) {
        Str8ListPushF(scratch.arena, &l, "parent %.*s\n", Str8Expand(HashToHex(scratch.arena, c->parents[i])));
    }
    Str8ListPushF(scratch.arena, &l, "author %.*s\ncommitter %.*s\n\n%.*s",
                  Str8Expand(Ident_Format(scratch.arena, c->author)),
                  Str8Expand(Ident_Format(scratch.arena, c->committer)), Str8Expand(c->message));
    String8 out = Str8ListJoin(arena, &l, Str8Lit(""));
    ScratchRelease(scratch);
    return out;
}

Commit Commit_Decode(Arena *arena, String8 s) {
    Commit c = {0};
    String8 t = expect_field(&s, Str8Lit("tree"));
    c.tree = eat_hash(&t, ' ');
    u64 np = 0;
    for (String8 scan = s; Str8HasPrefix(scan, Str8Lit("parent ")); Str8Eat(&scan, '\n')) np++;
    c.parents = PushArray(arena, Hash, np + 1);
    while (Str8HasPrefix(s, Str8Lit("parent "))) {
        String8 p = expect_field(&s, Str8Lit("parent"));
        c.parents[c.parent_count++] = eat_hash(&p, ' ');
    }
    c.author    = ident_parse(arena, expect_field(&s, Str8Lit("author")));
    c.committer = ident_parse(arena, expect_field(&s, Str8Lit("committer")));
    Str8Eat(&s, '\n');
    c.message = Str8Copy(arena, s);
    return c;
}

internal Manifest whole_manifest(Arena *arena, Hash id, u64 size, Hash content) {
    Manifest m = {0};
    m.chunker = Str8Lit("whole");
    m.content = content;
    m.size    = size;
    m.chunks  = PushArrayNoZero(arena, ChunkRef, 1);
    if (size) { m.chunks[0] = (ChunkRef){ id, (u32)size }; m.chunk_count = 1; }
    return m;
}

/* small entries name a chunk (now) or a manifest (repositories from
 * before): the object's kind says which, from its header alone. In a
 * partial clone a missing one is a chunk: manifests are always fetched. */
b32 Repo_IsWholeFile(Repo *r, Hash id, u64 size) {
    if (size > r->whole_max) return b_false;
    ObjKind k = Store_KindOf(r, id);
    return k == Obj_Chunk || (k == 0 && r->partial_remote.size);
}

Manifest Repo_FileManifest(Arena *arena, Repo *r, Hash id, u64 size, Hash content) {
    if (Repo_IsWholeFile(r, id, size)) return whole_manifest(arena, id, size, content);
    return Repo_ReadManifest(arena, r, id);
}

Manifest Repo_ReadManifest(Arena *arena, Repo *r, Hash id) {
    if (Store_KindOf(r, id) == Obj_Chunk) {           /* a whole file: its size and content from the bytes */
        ArenaTemp t = ScratchGet(&arena, 1);
        String8 data = Store_GetKind(t.arena, r, id, Obj_Chunk);
        ContentCtx cc;
        ContentBegin(&cc, data.size);
        ContentUpdate(&cc, data);
        Manifest m = whole_manifest(arena, id, data.size, ContentEnd(&cc));
        ScratchRelease(t);
        return m;
    }
    ArenaTemp scratch = ScratchGet(&arena, 1);
    Manifest m = Manifest_Decode(arena, Store_GetKind(scratch.arena, r, id, Obj_Manifest));
    ScratchRelease(scratch);
    if (m.depth) {
        m.chunks = PushArrayNoZero(arena, ChunkRef, m.chunk_count);
        u64 n = 0;
        for (u64 i = 0; i < m.top_count; i++) expand_node(r, m.top[i], m.depth, m.chunks, &n, m.chunk_count);
        if (n != m.chunk_count) OS_Die(Str8Lit("manifest chunk count mismatch"));
    }
    return m;
}

/* Trees are read over and over (a rebase flattened every commit's whole
 * tree about five times per step), and each read is a decompress, a
 * SHA-256 check and a decode. Decoded trees are kept by id for the rest of
 * the process, in r->arena, up to TREE_CACHE_MAX_ENTRIES entries in all. */
#define TREE_CACHE_SLOTS        4096
#define TREE_CACHE_MAX_ENTRIES  (1u << 20)

struct TreeCache { TreeCacheNode *slots[TREE_CACHE_SLOTS]; u64 entries, flat_entries; };

internal TreeCacheNode **tree_slot(Repo *r, Hash id) {
    if (!r->tree_cache) r->tree_cache = PushStruct(r->arena, TreeCache);
    u32 h;
    MemCopy(&h, id.b, sizeof(h));
    return &r->tree_cache->slots[h % TREE_CACHE_SLOTS];
}

TreeCacheNode *Repo_TreeCached(Repo *r, Hash id) {
    TreeCacheNode **slot = tree_slot(r, id);
    for (TreeCacheNode *n = *slot; n; n = n->next) if (HashMatch(n->id, id)) return n;
    ArenaTemp scratch = ScratchGet(&r->arena, 1);
    TreeCacheNode tmp = { .id = id };
    TreeCache *c = r->tree_cache;
    b32 keep = c->entries < TREE_CACHE_MAX_ENTRIES;
    TreeCacheNode *n = keep ? PushStruct(r->arena, TreeCacheNode) : &tmp;
    *n = tmp;
    n->tree = Tree_Decode(keep ? r->arena : scratch.arena, Store_GetKind(scratch.arena, r, id, Obj_Tree));
    if (keep) {
        c->entries += n->tree.count;
        n->next = *slot;
        *slot = n;
        ScratchRelease(scratch);
        return n;
    }
    /* cache full: hand back a copy that lives in r->arena */
    TreeCacheNode *out = PushStruct(r->arena, TreeCacheNode);
    *out = *n;
    out->tree.entries = PushArrayNoZero(r->arena, TreeEntry, n->tree.count + 1);
    for (u64 i = 0; i < n->tree.count; i++) {
        out->tree.entries[i] = n->tree.entries[i];
        out->tree.entries[i].name = Str8Copy(r->arena, n->tree.entries[i].name);
    }
    ScratchRelease(scratch);
    return out;
}

Tree Repo_ReadTree(Arena *arena, Repo *r, Hash id) {
    Tree src = Repo_TreeCached(r, id)->tree;
    Tree t = { PushArrayNoZero(arena, TreeEntry, src.count + 1), src.count };
    if (src.count) MemCopy(t.entries, src.entries, sizeof(TreeEntry) * src.count);   /* names stay shared */
    return t;
}

Commit Repo_ReadCommit(Arena *arena, Repo *r, Hash id) {
    ArenaTemp scratch = ScratchGet(&arena, 1);
    Commit c = Commit_Decode(arena, Store_GetKind(scratch.arena, r, id, Obj_Commit));
    ScratchRelease(scratch);
    return c;
}
