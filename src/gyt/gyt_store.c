#include "gyt.h"

/* on-disk object: "gy1" kind payload */
#define OBJ_MAGIC     "gy1"
#define OBJ_HEADER    4

internal Hash obj_id(ObjKind kind, String8 payload) {
    u8 k = (u8)kind;
    HashCtx ctx;
    HashBegin(&ctx);
    HashUpdate(&ctx, Str8(&k, 1));
    HashUpdate(&ctx, payload);
    return HashEnd(&ctx);
}

Hash Store_ChunkId(String8 data) { return obj_id(Obj_Chunk, data); }

String8 Store_ObjPath(Arena *arena, Repo *r, Hash id) {
    ArenaTemp scratch = ScratchGet(&arena, 1);
    String8 hex = HashToHex(scratch.arena, id);
    String8 path = Str8F(arena, "%.*s/objects/%.2s/%.*s",
                         Str8Expand(r->dir), (char*)hex.str, 62, (char*)hex.str + 2);
    ScratchRelease(scratch);
    return path;
}

b32 Store_Exists(Repo *r, Hash id) {
    ArenaTemp scratch = ScratchGet(0, 0);
    b32 has = OS_StatPath(Store_ObjPath(scratch.arena, r, id)).kind == OS_Kind_File;
    ScratchRelease(scratch);
    return has;
}

b32 Store_Has(Repo *r, ObjKind kind, String8 payload, Hash *out_id) {
    *out_id = obj_id(kind, payload);
    return Store_Exists(r, *out_id);
}

/* safe to call from many threads at once: each writer uses its own tmp
 * name and rename() is atomic, so racing writers of the same object agree */
Hash Store_Put(Repo *r, ObjKind kind, String8 payload) {
    Hash id = obj_id(kind, payload);
    ArenaTemp scratch = ScratchGet(0, 0);
    String8 path = Store_ObjPath(scratch.arena, r, id);
    if (OS_StatPath(path).kind != OS_Kind_File) {
        String8 tmp = Str8F(scratch.arena, "%.*s.tmp%d.%u", Str8Expand(path), OS_GetPid(), OS_ThreadId());
        i32 fd = OS_FileCreate(tmp, 0444);
        if (fd < 0) {                       /* fan-out dir missing (old repo) */
            OS_MkDir(Str8PathDir(path));
            fd = OS_FileCreate(tmp, 0444);
        }
        if (fd < 0) OS_DieF("cannot write object %.*s", Str8Expand(path));
        u8 header[OBJ_HEADER] = { OBJ_MAGIC[0], OBJ_MAGIC[1], OBJ_MAGIC[2], (u8)kind };
        OS_WriteAll(fd, Str8(header, OBJ_HEADER));
        OS_WriteAll(fd, payload);
        OS_Close(fd);
        if (!OS_Rename(tmp, path)) OS_DieF("cannot rename object %.*s", Str8Expand(path));
        if (kind == Obj_Chunk) AtomicFetchAdd(&r->stats.chunks_new, 1);
        AtomicFetchAdd(&r->stats.bytes_new, payload.size);
    }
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

String8 Store_Get(Arena *arena, Repo *r, Hash id, ObjKind *out_kind) {
    ArenaTemp scratch = ScratchGet(&arena, 1);
    String8 path = Store_ObjPath(scratch.arena, r, id);
    String8 hex  = HashToHex(scratch.arena, id);
    String8 data = OS_FileRead(arena, path);
    if (data.size < OBJ_HEADER || !MemMatch(data.str, OBJ_MAGIC, 3)) {
        OS_DieF("missing or malformed object %.*s", Str8Expand(hex));
    }
    ObjKind kind    = (ObjKind)data.str[3];
    String8 payload = Str8Skip(data, OBJ_HEADER);
    if (!HashMatch(obj_id(kind, payload), id)) {
        OS_DieF("object %.*s is corrupt (hash mismatch)", Str8Expand(hex));
    }
    ScratchRelease(scratch);
    if (out_kind) *out_kind = kind;
    return payload;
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

/* "key value" -> value, dies if key differs */
internal String8 expect_field(String8 *s, String8 key) {
    String8 line = Str8Eat(s, '\n');
    String8 k    = Str8Eat(&line, ' ');
    if (!Str8Match(k, key)) OS_DieF("expected field '%.*s' in object", Str8Expand(key));
    return line;
}

/* ------------------------------------------------------------------ */
/* Manifest:
 *   chunker <id>\n size <n>\n content <hex>\n
 *   <hex> <len>\n ...
 */

String8 Manifest_Encode(Arena *arena, Manifest *m) {
    usize cap = 64 + m->chunker.size + HASH_HEX_LEN + m->chunk_count * (HASH_HEX_LEN + 1 + 20 + 1);
    u8 *buf = (u8*)ArenaPushAligned(arena, cap, 1), *p = buf;
    p = PutBytes(p, Str8Lit("chunker ")); p = PutBytes(p, m->chunker);
    p = PutBytes(p, Str8Lit("\nsize "));  p = PutU64(p, m->size);
    p = PutBytes(p, Str8Lit("\ncontent ")); p = PutHashHex(p, m->content); *p++ = '\n';
    for (u64 i = 0; i < m->chunk_count; i++) {
        p = PutHashHex(p, m->chunks[i].id); *p++ = ' ';
        p = PutU64(p, m->chunks[i].len);    *p++ = '\n';
    }
    return Str8Range(buf, p);
}

Manifest Manifest_Decode(Arena *arena, String8 s) {
    Manifest m = {0};
    m.chunker = Str8Copy(arena, expect_field(&s, Str8Lit("chunker")));
    m.size    = Str8ToU64(expect_field(&s, Str8Lit("size")), 10);
    String8 c = expect_field(&s, Str8Lit("content"));
    m.content = eat_hash(&c, ' ');
    u64 lines = 0;
    for (usize i = 0; i < s.size; i++) lines += s.str[i] == '\n';
    m.chunks = PushArrayNoZero(arena, ChunkRef, lines);
    while (s.size) {
        String8 line = Str8Eat(&s, '\n');
        ChunkRef *ref = &m.chunks[m.chunk_count++];
        ref->id  = eat_hash(&line, ' ');
        ref->len = (u32)Str8ToU64(line, 10);
    }
    return m;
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

Tree Tree_Decode(Arena *arena, String8 s) {
    Tree t = {0};
    u64 lines = 0;
    for (usize i = 0; i < s.size; i++) lines += s.str[i] == '\n';
    t.entries = PushArray(arena, TreeEntry, lines);
    while (s.size) {
        String8 line = Str8Eat(&s, '\n');
        TreeEntry *e = &t.entries[t.count++];
        String8 kind = Str8Eat(&line, ' ');
        e->kind    = kind.size ? (EntryKind)kind.str[0] : Entry_File;
        e->id      = eat_hash(&line, ' ');
        e->content = eat_hash(&line, ' ');
        e->size    = Str8ToU64(Str8Eat(&line, ' '), 10);
        e->name    = Str8Copy(arena, line);
        if (e->kind != Entry_File && e->kind != Entry_Exec && e->kind != Entry_Dir) {
            OS_DieF("bad tree entry kind '%c'", (char)e->kind);
        }
    }
    return t;
}

/* ------------------------------------------------------------------ */
/* Commit:
 *   tree <hex>\n parent <hex>\n* author <a>\n time <unix>\n \n <message>
 */

String8 Commit_Encode(Arena *arena, Commit *c) {
    ArenaTemp scratch = ScratchGet(&arena, 1);
    String8List l = {0};
    Str8ListPushF(scratch.arena, &l, "tree %.*s\n", Str8Expand(HashToHex(scratch.arena, c->tree)));
    for (u32 i = 0; i < c->parent_count; i++) {
        Str8ListPushF(scratch.arena, &l, "parent %.*s\n",
                      Str8Expand(HashToHex(scratch.arena, c->parents[i])));
    }
    Str8ListPushF(scratch.arena, &l, "author %.*s\ntime %lld\n\n%.*s",
                  Str8Expand(c->author), (long long)c->time, Str8Expand(c->message));
    String8 out = Str8ListJoin(arena, &l, Str8Lit(""));
    ScratchRelease(scratch);
    return out;
}

Commit Commit_Decode(Arena *arena, String8 s) {
    Commit c = {0};
    String8 t = expect_field(&s, Str8Lit("tree"));
    c.tree = eat_hash(&t, ' ');
    c.parents = PushArray(arena, Hash, 16);
    while (Str8HasPrefix(s, Str8Lit("parent "))) {
        String8 p = expect_field(&s, Str8Lit("parent"));
        if (c.parent_count == 16) OS_Die(Str8Lit("commit has more than 16 parents"));
        c.parents[c.parent_count++] = eat_hash(&p, ' ');
    }
    c.author = Str8Copy(arena, expect_field(&s, Str8Lit("author")));
    c.time   = Str8ToI64(expect_field(&s, Str8Lit("time")));
    Str8Eat(&s, '\n');
    c.message = Str8Copy(arena, s);
    return c;
}

Manifest Repo_ReadManifest(Arena *arena, Repo *r, Hash id) {
    ArenaTemp scratch = ScratchGet(&arena, 1);
    Manifest m = Manifest_Decode(arena, Store_GetKind(scratch.arena, r, id, Obj_Manifest));
    ScratchRelease(scratch);
    return m;
}

Tree Repo_ReadTree(Arena *arena, Repo *r, Hash id) {
    ArenaTemp scratch = ScratchGet(&arena, 1);
    Tree t = Tree_Decode(arena, Store_GetKind(scratch.arena, r, id, Obj_Tree));
    ScratchRelease(scratch);
    return t;
}

Commit Repo_ReadCommit(Arena *arena, Repo *r, Hash id) {
    ArenaTemp scratch = ScratchGet(&arena, 1);
    Commit c = Commit_Decode(arena, Store_GetKind(scratch.arena, r, id, Obj_Commit));
    ScratchRelease(scratch);
    return c;
}
