#include "gyt.h"

#include <stdlib.h>  /* qsort */

/*
 * Packs: many objects in one file, for operations that write a lot of them
 * (staging a big directory, receiving a clone). Writing one file per object
 * makes the filesystem create tens of thousands of inodes and directory
 * entries; appending to one file is a stream of sequential writes.
 *
 *   objects/pack/pack-<hex>.pack   "gypack1\n", then objects back to back,
 *                                  each exactly the bytes of a loose object
 *                                  (a record: "gy1"/"gyz", see gyt_store)
 *   objects/pack/pack-<hex>.idx    "gyidx1\n\0", u64 count, u32 fanout[256]
 *                                  (cumulative counts by first id byte),
 *                                  then count x { id[32], u64 offset, u64 length }
 *                                  sorted by id; integers little endian
 *
 * <hex> is the hash of the sorted ids. A pack is written as
 * objects/pack/tmp-<pid>-<n>.pack; sealing renames it and then writes the
 * .idx (itself tmp + rename), so readers, which only look at .idx files,
 * never see a partial pack. A writer that dies leaves its tmp file; the
 * next writer deletes tmp files whose process is gone.
 *
 * Objects are still verified by hash on every read, exactly like loose ones.
 */

#define PACK_MAGIC     "gypack1\n"
#define IDX_MAGIC      "gyidx1\n\0"
#define IDX_HEADER     (8 + 8 + 256 * 4)
#define IDX_ENTRY      48
#define WRITER_RESERVE GB(4)

struct PackFile {
    String8 name;          /* "pack-<hex>" */
    OS_Map  idx;
    OS_Map  pack;
    u64     count;
    u64     mtime_ns;      /* of the .pack: when it was sealed */
    b32     deleted;       /* removed by gc; the mapping stays valid for readers holding it */
};

typedef struct {
    Hash id;
    u64  offset;
    u64  len;              /* whole record, header included */
    u32  ready;            /* set (release) once the bytes are written */
} WEntry;

struct PackWriter {
    Arena   *arena;        /* entries, then the table; freed when sealed */
    String8  tmp_path;
    i32      fd;
    i32      read_fd;      /* opened on demand to read back objects not sealed yet */
    u64      end;          /* next free offset */
    WEntry  *entries;      /* contiguous in `arena`, stable addresses */
    u64      count;
    u32     *table;        /* open addressing: entry index + 1, 0 = empty */
    u64      table_cap;    /* power of two */
    Arena   *wa_self;      /* holds this struct and tmp_path */
};

/* ------------------------------------------------------------------ */
/* small helpers */

internal void spin_lock(u32 *l) {
    while (__atomic_exchange_n(l, 1, __ATOMIC_ACQUIRE)) {
        while (__atomic_load_n(l, __ATOMIC_RELAXED)) {}
    }
}
internal void spin_unlock(u32 *l) { __atomic_store_n(l, 0, __ATOMIC_RELEASE); }

internal void put_le(u8 *p, u64 v, u32 n) { for (u32 i = 0; i < n; i++) p[i] = (u8)(v >> (8*i)); }
internal u64  get_le(u8 const *p, u32 n) { u64 v = 0; for (u32 i = 0; i < n; i++) v |= (u64)p[i] << (8*i); return v; }

internal u64 hash_slot(Hash id) { u64 k; MemCopy(&k, id.b, 8); return k; }

internal b32 has_suffix(String8 s, String8 suf) {
    return s.size >= suf.size && MemMatch(s.str + s.size - suf.size, suf.str, suf.size);
}

internal i32 hex_digit(u8 c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

internal String8 pack_dir(Arena *arena, Repo *r) { return Str8PathJoin(arena, r->dir, Str8Lit("objects/pack")); }

/* ------------------------------------------------------------------ */
/* policy */

b32 Pack_Wanted(Repo *r, u64 objects) {
    if (r->dry_store || r->pack_mode < 0) return b_false;
    return r->pack_mode > 0 || objects >= PACK_MIN_OBJECTS;
}

/* ------------------------------------------------------------------ */
/* sealed packs */

internal b32 pack_open(Arena *arena, String8 dir, String8 name, PackFile *out) {
    ArenaTemp t = ScratchGet(&arena, 1);
    PackFile p = {0};
    p.name = Str8Copy(arena, name);
    p.idx  = OS_FileMap(Str8F(t.arena, "%.*s/%.*s.idx", Str8Expand(dir), Str8Expand(name)));
    b32 ok = p.idx.ok && p.idx.data.size >= IDX_HEADER && MemMatch(p.idx.data.str, IDX_MAGIC, 8);
    if (ok) {
        p.count = get_le(p.idx.data.str + 8, 8);
        ok = p.idx.data.size == IDX_HEADER + p.count * IDX_ENTRY &&
             get_le(p.idx.data.str + 16 + 255 * 4, 4) == p.count;
    }
    if (ok) {
        p.pack = OS_FileMap(Str8F(t.arena, "%.*s/%.*s.pack", Str8Expand(dir), Str8Expand(name)));
        ok = p.pack.ok && p.pack.data.size >= 8 && MemMatch(p.pack.data.str, PACK_MAGIC, 8);
        p.mtime_ns = OS_StatPath(Str8F(t.arena, "%.*s/%.*s.pack", Str8Expand(dir), Str8Expand(name))).mtime_ns;
    }
    ScratchRelease(t);
    if (!ok) {
        if (p.idx.ok) OS_FileUnmap(p.idx);
        if (p.pack.ok) OS_FileUnmap(p.pack);
        return b_false;
    }
    *out = p;
    return b_true;
}

/* adds packs on disk not in the list yet; call with the lock held */
internal void packs_scan_locked(Repo *r) {
    PackState *ps = &r->packs;
    if (!ps->arena) ps->arena = ArenaAlloc(GB(1));
    ArenaTemp t = ScratchGet(&ps->arena, 1);
    String8 dir = pack_dir(t.arena, r);
    OS_NameList names = OS_DirList(t.arena, dir);
    PackFile *list = 0;
    u32 count = ps->count;
    for (u32 i = 0; i < names.count; i++) {
        String8 n = names.names[i];
        if (!Str8HasPrefix(n, Str8Lit("pack-")) || !has_suffix(n, Str8Lit(".idx"))) continue;
        String8 name = Str8Chop(n, 4);
        b32 known = b_false;
        for (u32 k = 0; k < count && !known; k++) known = Str8Match((list ? list : ps->list)[k].name, name);
        if (known) continue;
        PackFile p;
        if (!pack_open(ps->arena, dir, name, &p)) continue;     /* half-written or foreign: skip */
        if (!list) {                                            /* copy on first change: readers keep the old array */
            list = PushArrayNoZero(ps->arena, PackFile, ps->count + names.count);
            if (ps->count) MemCopy(list, ps->list, sizeof(PackFile) * ps->count);
        }
        list[count++] = p;
    }
    if (list) {
        /* old prefix stays valid, so any (list, count) pair a reader sees works */
        __atomic_store_n(&ps->list, list, __ATOMIC_RELEASE);
        __atomic_store_n(&ps->count, count, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&ps->loaded, b_true, __ATOMIC_RELEASE);
    ScratchRelease(t);
}

internal void packs_ensure(Repo *r) {
    if (__atomic_load_n(&r->packs.loaded, __ATOMIC_ACQUIRE)) return;
    spin_lock(&r->packs.lock);
    if (!r->packs.loaded) packs_scan_locked(r);
    spin_unlock(&r->packs.lock);
}

void Pack_Reload(Repo *r) {
    spin_lock(&r->packs.lock);
    packs_scan_locked(r);
    spin_unlock(&r->packs.lock);
}

/* index of id in p, or -1 */
internal i64 pack_find(PackFile *p, Hash id) {
    u8 const *fan = p->idx.data.str + 16;
    u8 const *ent = p->idx.data.str + IDX_HEADER;
    u32 b = id.b[0];
    u64 lo = b ? get_le(fan + (b - 1) * 4, 4) : 0, hi = get_le(fan + b * 4, 4);
    if (hi > p->count || lo > hi) return -1;
    while (lo < hi) {
        u64 mid = lo + (hi - lo) / 2;
        i32 c = MemCmp(ent + mid * IDX_ENTRY, id.b, 32);
        if (c == 0) return (i64)mid;
        if (c < 0) lo = mid + 1; else hi = mid;
    }
    return -1;
}

/* the sealed pack holding id and its record, or 0 */
internal PackFile *sealed_find(Repo *r, Hash id, u64 *offset, u64 *len) {
    packs_ensure(r);
    u32 count = __atomic_load_n(&r->packs.count, __ATOMIC_ACQUIRE);
    PackFile *list = __atomic_load_n(&r->packs.list, __ATOMIC_ACQUIRE);
    for (u32 i = count; i-- > 0;) {                 /* newest first */
        i64 k = pack_find(&list[i], id);
        if (k < 0) continue;
        u8 const *e = list[i].idx.data.str + IDX_HEADER + (u64)k * IDX_ENTRY;
        *offset = get_le(e + 32, 8);
        *len    = get_le(e + 40, 8);
        return &list[i];
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* the open pack's table (lock held) */

internal WEntry *wtable_find(PackWriter *w, Hash id) {
    if (!w->table_cap) return 0;
    u64 mask = w->table_cap - 1;
    for (u64 s = hash_slot(id) & mask;; s = (s + 1) & mask) {
        u32 v = w->table[s];
        if (!v) return 0;
        if (HashMatch(w->entries[v - 1].id, id)) return &w->entries[v - 1];
    }
}

internal void wtable_insert(PackWriter *w, u64 index) {
    u64 mask = w->table_cap - 1;
    u64 s = hash_slot(w->entries[index].id) & mask;
    while (w->table[s]) s = (s + 1) & mask;
    w->table[s] = (u32)(index + 1);
}

/* one more entry; the table is rebuilt at half full. Entries are pushed
 * on the writer's own arena (nothing else goes there), so they stay one
 * contiguous array; the table lives in its own mapping. */
internal WEntry *wtable_add(PackWriter *w, Hash id) {
    if ((w->count + 1) * 2 > w->table_cap) {
        u64 cap = w->table_cap ? w->table_cap * 2 : 1 << 16;
        if (w->table) OS_MemRelease(w->table, w->table_cap * sizeof(u32));
        w->table = (u32*)OS_MemReserve(cap * sizeof(u32));     /* zeroed */
        w->table_cap = cap;
        for (u64 i = 0; i < w->count; i++) wtable_insert(w, i);
    }
    WEntry *e = PushStruct(w->arena, WEntry);
    e->id = id;
    w->count++;
    wtable_insert(w, w->count - 1);
    return e;
}

/* ------------------------------------------------------------------ */
/* writing */

/* tmp packs of processes that are gone (killed mid-write) */
internal void remove_stale_tmp(Repo *r) {
    ArenaTemp t = ScratchGet(0, 0);
    String8 dir = pack_dir(t.arena, r);
    OS_NameList names = OS_DirList(t.arena, dir);
    for (u32 i = 0; i < names.count; i++) {
        String8 n = names.names[i];
        if (!Str8HasPrefix(n, Str8Lit("tmp-"))) continue;
        String8 rest = Str8Skip(n, 4);
        i32 pid = (i32)Str8ToU64(Str8Eat(&rest, '-'), 10);
        if (pid && pid != OS_GetPid() && !OS_ProcessAlive(pid)) OS_FileDelete(Str8PathJoin(t.arena, dir, n));
    }
    ScratchRelease(t);
}

global u32 g_pack_seq;

b32 Pack_Begin(Repo *r) {
    if (r->packs.w || r->dry_store) return b_false;
    ArenaTemp t = ScratchGet(0, 0);
    String8 dir = pack_dir(t.arena, r);
    OS_MkDir(dir);                                  /* repositories made before packs */
    remove_stale_tmp(r);
    Arena *wa = ArenaAlloc(KB(64));
    PackWriter *w = PushStruct(wa, PackWriter);
    w->arena    = ArenaAlloc(WRITER_RESERVE);
    w->entries  = (WEntry*)ArenaPushAligned(w->arena, 0, _Alignof(WEntry));
    w->tmp_path = Str8F(wa, "%.*s/tmp-%d-%u.pack", Str8Expand(dir), OS_GetPid(), AtomicFetchAdd(&g_pack_seq, 1));
    w->read_fd  = -1;
    w->fd       = OS_FileCreate(w->tmp_path, 0444);
    ScratchRelease(t);
    if (w->fd < 0) { ArenaRelease(w->arena); ArenaRelease(wa); return b_false; }   /* loose objects then */
    if (!OS_FileWriteAt(w->fd, Str8Lit(PACK_MAGIC), 0)) OS_DieF("cannot write %.*s", Str8Expand(w->tmp_path));
    w->end = 8;
    w->wa_self = wa;
    r->packs.w = w;
    return b_true;
}

i32 Pack_Put(Repo *r, Hash id, String8 rec) {
    PackWriter *w = r->packs.w;
    if (!w) return -1;
    spin_lock(&r->packs.lock);
    if (wtable_find(w, id)) { spin_unlock(&r->packs.lock); return 0; }
    WEntry *e = wtable_add(w, id);
    e->offset = w->end;
    e->len    = rec.size;
    w->end   += rec.size;
    spin_unlock(&r->packs.lock);
    if (!OS_FileWriteAt(w->fd, rec, e->offset)) OS_DieF("cannot write %.*s", Str8Expand(w->tmp_path));
    __atomic_store_n(&e->ready, 1, __ATOMIC_RELEASE);
    return 1;
}

internal int idx_entry_cmp(void const *a, void const *b) { return MemCmp(a, b, 32); }

String8 Pack_End(Repo *r) {
    PackWriter *w = r->packs.w;
    if (!w) return Str8(0, 0);
    String8 sealed = {0};
    r->packs.w = 0;                                 /* no writers are running: callers end after joining */
    if (w->count && OS_FsyncOn()) OS_FileSync(w->fd);   /* the data before the index that makes it visible */
    OS_Close(w->fd);
    if (w->read_fd >= 0) OS_Close(w->read_fd);
    ArenaTemp t = ScratchGet(0, 0);
    if (!w->count) {
        OS_FileDelete(w->tmp_path);
    } else {
        /* the index: sorted entries, fanout, name from the ids */
        u64 n = w->count;
        u8 *idx = (u8*)ArenaPushAligned(t.arena, IDX_HEADER + n * IDX_ENTRY, 8);
        u8 *ent = idx + IDX_HEADER;
        for (u64 i = 0; i < n; i++) {
            u8 *e = ent + i * IDX_ENTRY;
            MemCopy(e, w->entries[i].id.b, 32);
            put_le(e + 32, w->entries[i].offset, 8);
            put_le(e + 40, w->entries[i].len, 8);
        }
        qsort(ent, n, IDX_ENTRY, idx_entry_cmp);
        MemCopy(idx, IDX_MAGIC, 8);
        put_le(idx + 8, n, 8);
        u64 at = 0;
        HashCtx ctx;
        HashBegin(&ctx);
        for (u32 b = 0; b < 256; b++) {
            while (at < n && ent[at * IDX_ENTRY] == b) { HashUpdate(&ctx, Str8(ent + at * IDX_ENTRY, 32)); at++; }
            put_le(idx + 16 + b * 4, at, 4);
        }
        String8 hex  = HashToHex(t.arena, HashEnd(&ctx));
        sealed       = Str8F(r->arena, "pack-%.*s", Str8Expand(hex));
        String8 dir  = pack_dir(t.arena, r);
        String8 pack = Str8F(t.arena, "%.*s/pack-%.*s.pack", Str8Expand(dir), Str8Expand(hex));
        String8 idxp = Str8F(t.arena, "%.*s/pack-%.*s.idx", Str8Expand(dir), Str8Expand(hex));
        if (OS_StatPath(idxp).kind == OS_Kind_File) {
            OS_FileDelete(w->tmp_path);             /* the very same objects are packed already */
        } else {
            if (!OS_Rename(w->tmp_path, pack)) OS_DieF("cannot rename %.*s", Str8Expand(w->tmp_path));
            if (!OS_FileWriteAtomic(idxp, Str8(idx, IDX_HEADER + n * IDX_ENTRY), 0444)) {
                OS_DieF("cannot write %.*s", Str8Expand(idxp));
            }
        }
    }
    ScratchRelease(t);
    if (w->table) OS_MemRelease(w->table, w->table_cap * sizeof(u32));
    ArenaRelease(w->arena);
    ArenaRelease(w->wa_self);
    Pack_Reload(r);                                 /* visible to Store_Exists/Get from here on */
    return sealed;
}

/* ------------------------------------------------------------------ */
/* reading */

/* an object a write found already packed: touch its pack if old, so a gc
 * running meanwhile sees it as recent and keeps it (git freshens the same
 * way). Racing threads may both touch it; that's harmless. */
void Pack_Freshen(Repo *r, Hash id, u64 older_than_ns) {
    u64 off, len;
    PackFile *p = sealed_find(r, id, &off, &len);
    if (!p || __atomic_load_n(&p->mtime_ns, __ATOMIC_RELAXED) >= older_than_ns) return;
    ArenaTemp t = ScratchGet(0, 0);
    OS_Touch(Str8F(t.arena, "%.*s/%.*s.pack", Str8Expand(pack_dir(t.arena, r)), Str8Expand(p->name)));
    __atomic_store_n(&p->mtime_ns, OS_TimeUnixNs(), __ATOMIC_RELAXED);
    ScratchRelease(t);
}

b32 Pack_Has(Repo *r, Hash id) {
    u64 off, len;
    if (sealed_find(r, id, &off, &len)) return b_true;
    PackWriter *w = r->packs.w;
    if (!w) return b_false;
    spin_lock(&r->packs.lock);
    b32 has = wtable_find(w, id) != 0;
    spin_unlock(&r->packs.lock);
    return has;
}

b32 Pack_ReadRaw(Arena *arena, Repo *r, Hash id, String8 *out, u64 max) {
    u64 off, len;
    PackFile *p = sealed_find(r, id, &off, &len);
    if (p) {
        if (off < 8 || off > p->pack.data.size || len > p->pack.data.size - off) {
            OS_DieF("pack %.*s: entry out of range", Str8Expand(p->name));
        }
        len = Min(len, max);
        u8 *buf = (u8*)ArenaPushAligned(arena, len, 1);
        MemCopy(buf, p->pack.data.str + off, len);
        *out = Str8(buf, len);
        return b_true;
    }
    /* an object written earlier in this same operation */
    PackWriter *w = r->packs.w;
    if (!w) return b_false;
    spin_lock(&r->packs.lock);
    WEntry *e = wtable_find(w, id);
    if (e) {
        off = e->offset; len = e->len;
        if (w->read_fd < 0) w->read_fd = OS_FileOpenRead(w->tmp_path);
    }
    i32 fd = w->read_fd;
    spin_unlock(&r->packs.lock);
    if (!e) return b_false;
    while (!__atomic_load_n(&e->ready, __ATOMIC_ACQUIRE)) {}   /* another thread is still writing it */
    len = Min(len, max);
    u8 *buf = (u8*)ArenaPushAligned(arena, len, 1);
    if (fd < 0 || !OS_FileReadAt(fd, buf, len, off)) OS_DieF("cannot read back %.*s", Str8Expand(w->tmp_path));
    *out = Str8(buf, len);
    return b_true;
}

/* ids in sealed packs whose hex starts with `hex` (at least 2 digits) */
u64 Pack_FindPrefix(Arena *arena, Repo *r, String8 hex, Hash **out) {
    packs_ensure(r);
    u32 count = __atomic_load_n(&r->packs.count, __ATOMIC_ACQUIRE);
    PackFile *list = __atomic_load_n(&r->packs.list, __ATOMIC_ACQUIRE);
    u64 n = 0, cap = 16;
    Hash *v = PushArrayNoZero(arena, Hash, cap);
    *out = v;
    if (hex.size < 2 || hex_digit(hex.str[0]) < 0 || hex_digit(hex.str[1]) < 0) return 0;
    u32 b = (u32)(hex_digit(hex.str[0]) * 16 + hex_digit(hex.str[1]));
    ArenaTemp t = ScratchGet(&arena, 1);
    for (u32 i = 0; i < count; i++) {
        PackFile *p = &list[i];
        u8 const *fan = p->idx.data.str + 16;
        u64 lo = b ? get_le(fan + (b - 1) * 4, 4) : 0, hi = get_le(fan + b * 4, 4);
        for (u64 k = lo; k < hi && k < p->count; k++) {
            Hash h;
            MemCopy(h.b, p->idx.data.str + IDX_HEADER + k * IDX_ENTRY, 32);
            if (!Str8HasPrefix(HashToHex(t.arena, h), hex)) continue;
            if (n == cap) {
                Hash *bigger = PushArrayNoZero(arena, Hash, cap * 2);
                MemCopy(bigger, v, sizeof(Hash) * n);
                v = bigger; cap *= 2;
            }
            v[n++] = h;
        }
    }
    ScratchRelease(t);
    *out = v;
    return n;
}

PackStats Pack_Stats(Repo *r) {
    packs_ensure(r);
    PackStats st = {0};
    u32 count = __atomic_load_n(&r->packs.count, __ATOMIC_ACQUIRE);
    PackFile *list = __atomic_load_n(&r->packs.list, __ATOMIC_ACQUIRE);
    for (u32 i = 0; i < count; i++) {
        if (list[i].deleted) continue;
        st.packs++;
        st.objects += list[i].count;
        st.bytes   += list[i].pack.data.size + list[i].idx.data.size;
    }
    return st;
}

/* ------------------------------------------------------------------ */
/* for gc */

u32 Pack_List(Arena *arena, Repo *r, PackInfo **out) {
    Pack_Reload(r);
    u32 count = __atomic_load_n(&r->packs.count, __ATOMIC_ACQUIRE);
    PackFile *list = __atomic_load_n(&r->packs.list, __ATOMIC_ACQUIRE);
    PackInfo *v = PushArray(arena, PackInfo, count + 1);
    u32 n = 0;
    for (u32 i = 0; i < count; i++) {
        if (list[i].deleted) continue;
        v[n].name     = Str8Copy(arena, list[i].name);
        v[n].objects  = list[i].count;
        v[n].bytes    = list[i].pack.data.size + list[i].idx.data.size;
        v[n].mtime_ns = list[i].mtime_ns;
        n++;
    }
    *out = v;
    return n;
}

internal PackFile *pack_by_name(Repo *r, String8 name) {
    packs_ensure(r);
    u32 count = __atomic_load_n(&r->packs.count, __ATOMIC_ACQUIRE);
    PackFile *list = __atomic_load_n(&r->packs.list, __ATOMIC_ACQUIRE);
    for (u32 i = 0; i < count; i++) if (!list[i].deleted && Str8Match(list[i].name, name)) return &list[i];
    return 0;
}

u64 Pack_Ids(Arena *arena, Repo *r, String8 name, Hash **out) {
    PackFile *p = pack_by_name(r, name);
    u64 n = p ? p->count : 0;
    Hash *v = PushArrayNoZero(arena, Hash, n + 1);
    for (u64 i = 0; i < n; i++) MemCopy(v[i].b, p->idx.data.str + IDX_HEADER + i * IDX_ENTRY, 32);
    *out = v;
    return n;
}

/* the .idx goes first: from then on no reader picks the pack up. Readers
 * that already mapped it keep a valid mapping, so the entry stays in the
 * list, marked deleted. */
void Pack_Delete(Repo *r, String8 name) {
    ArenaTemp t = ScratchGet(0, 0);
    String8 dir = pack_dir(t.arena, r);
    OS_FileDelete(Str8F(t.arena, "%.*s/%.*s.idx", Str8Expand(dir), Str8Expand(name)));
    OS_FileDelete(Str8F(t.arena, "%.*s/%.*s.pack", Str8Expand(dir), Str8Expand(name)));
    ScratchRelease(t);
    spin_lock(&r->packs.lock);
    PackFile *p = 0;
    for (u32 i = 0; i < r->packs.count && !p; i++) if (Str8Match(r->packs.list[i].name, name)) p = &r->packs.list[i];
    if (p) p->deleted = b_true;
    spin_unlock(&r->packs.lock);
}

/* leftovers of writers that died: tmp packs and half-written indexes */
void Pack_RemoveStale(Repo *r, u64 older_than_ns) {
    remove_stale_tmp(r);
    ArenaTemp t = ScratchGet(0, 0);
    String8 dir = pack_dir(t.arena, r);
    OS_NameList names = OS_DirList(t.arena, dir);
    for (u32 i = 0; i < names.count; i++) {
        String8 n = names.names[i];
        if (Str8FindByte(n, '.') == STR8_NOT_FOUND) continue;
        b32 tmp_idx = Str8HasPrefix(n, Str8Lit("pack-")) && !has_suffix(n, Str8Lit(".idx")) && !has_suffix(n, Str8Lit(".pack"));
        String8 path = Str8PathJoin(t.arena, dir, n);
        if (tmp_idx && OS_StatPath(path).mtime_ns < older_than_ns) OS_FileDelete(path);
    }
    ScratchRelease(t);
}

/* ------------------------------------------------------------------ */
/* for fsck */

/* entry k of a pack: its id and record, as a slice of the mapped pack */
b32 Pack_Entry(Repo *r, String8 name, u64 k, Hash *id, String8 *rec) {
    PackFile *p = pack_by_name(r, name);
    if (!p || k >= p->count) return b_false;
    u8 const *e = p->idx.data.str + IDX_HEADER + k * IDX_ENTRY;
    MemCopy(id->b, e, 32);
    u64 off = get_le(e + 32, 8), len = get_le(e + 40, 8);
    if (off < 8 || off > p->pack.data.size || len > p->pack.data.size - off) return b_false;
    *rec = Str8(p->pack.data.str + off, len);
    return b_true;
}

/* the index is sorted without duplicates, the fanout agrees with it, and
 * every entry lies inside the pack; problems as text, one per line */
String8List Pack_Verify(Arena *arena, Repo *r, String8 name) {
    String8List errs = {0};
    PackFile *p = pack_by_name(r, name);
    if (!p) { Str8ListPushF(arena, &errs, "%.*s: cannot be opened", Str8Expand(name)); return errs; }
    u8 const *fan = p->idx.data.str + 16, *ent = p->idx.data.str + IDX_HEADER;
    u64 prev_fan = 0;
    for (u32 b = 0; b < 256; b++) {
        u64 f = get_le(fan + b * 4, 4);
        if (f < prev_fan || f > p->count) { Str8ListPushF(arena, &errs, "%.*s: index fanout is inconsistent", Str8Expand(name)); break; }
        prev_fan = f;
    }
    u64 bad_order = 0, bad_range = 0, bad_bucket = 0;
    for (u64 k = 0; k < p->count; k++) {
        u8 const *e = ent + k * IDX_ENTRY;
        if (k && MemCmp(e - IDX_ENTRY, e, 32) >= 0) bad_order++;
        u64 off = get_le(e + 32, 8), len = get_le(e + 40, 8);
        if (off < 8 || off > p->pack.data.size || len > p->pack.data.size - off || len < 4) bad_range++;
        u32 b = e[0];
        u64 lo = b ? get_le(fan + (b - 1) * 4, 4) : 0, hi = get_le(fan + b * 4, 4);
        if (k < lo || k >= hi) bad_bucket++;
    }
    if (bad_order)  Str8ListPushF(arena, &errs, "%.*s: index not sorted (%llu entries)", Str8Expand(name), (unsigned long long)bad_order);
    if (bad_range)  Str8ListPushF(arena, &errs, "%.*s: %llu entries point outside the pack", Str8Expand(name), (unsigned long long)bad_range);
    if (bad_bucket) Str8ListPushF(arena, &errs, "%.*s: %llu entries in the wrong fanout bucket", Str8Expand(name), (unsigned long long)bad_bucket);
    return errs;
}
