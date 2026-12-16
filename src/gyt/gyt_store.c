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
    if (Pack_Has(r, id)) return b_true;
    ArenaTemp scratch = ScratchGet(0, 0);
    b32 has = OS_StatPath(Store_ObjPath(scratch.arena, r, id)).kind == OS_Kind_File;
    ScratchRelease(scratch);
    return has;
}


/* safe to call from many threads at once: each writer uses its own tmp
 * name and rename() is atomic, so racing writers of the same object agree.
 * While a pack is open (Pack_Begin), new objects go into it instead. */
Hash Store_Put(Repo *r, ObjKind kind, String8 payload) {
    Hash id = obj_id(kind, payload);
    if (r->dry_store) return id;
    if (Pack_Has(r, id)) return id;
    ArenaTemp scratch = ScratchGet(0, 0);
    String8 path = Store_ObjPath(scratch.arena, r, id);
    if (OS_StatPath(path).kind == OS_Kind_File) {
        /* already loose */
    } else if (r->packs.w) {
        if (Pack_Put(r, id, kind, payload) == 1) {
            if (kind == Obj_Chunk) AtomicFetchAdd(&r->stats.chunks_new, 1);
            AtomicFetchAdd(&r->stats.objects_new, 1);
        }
    } else {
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
        AtomicFetchAdd(&r->stats.objects_new, 1);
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
    String8 data = {0};
    if (!Pack_ReadRaw(arena, r, id, &data, ~(u64)0)) {
        data = OS_FileRead(arena, path);
        if (!data.size) {                       /* maybe packed by another process since we looked */
            Pack_Reload(r);
            Pack_ReadRaw(arena, r, id, &data, ~(u64)0);
        }
    }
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

ObjKind Store_KindOf(Repo *r, Hash id) {
    ArenaTemp scratch = ScratchGet(0, 0);
    String8 head = {0};
    if (!Pack_ReadRaw(scratch.arena, r, id, &head, OBJ_HEADER)) {
        head = OS_FileReadPrefix(scratch.arena, Store_ObjPath(scratch.arena, r, id), OBJ_HEADER);
    }
    ObjKind k = head.size == OBJ_HEADER && MemMatch(head.str, OBJ_MAGIC, 3) ? (ObjKind)head.str[3] : (ObjKind)0;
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
    u64 lines = 0;
    for (usize i = 0; i < s.size; i++) lines += s.str[i] == '\n';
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

internal void put_le(u8 *p, u64 v, u32 n) { for (u32 i = 0; i < n; i++) p[i] = (u8)(v >> (8*i)); }
internal u64  get_le(u8 const *p, u32 n) { u64 v = 0; for (u32 i = 0; i < n; i++) v |= (u64)p[i] << (8*i); return v; }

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
                    if (level == 1) put_le(p + 32, cur[k].bytes, 4);
                    else { put_le(p + 32, cur[k].bytes, 8); put_le(p + 40, cur[k].chunks, 8); }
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
        if (n.level == 1) { e->bytes = get_le(p + 32, 4); e->chunks = 1; }
        else { e->bytes = get_le(p + 32, 8); e->chunks = get_le(p + 40, 8); }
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

Manifest Repo_ReadManifest(Arena *arena, Repo *r, Hash id) {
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
