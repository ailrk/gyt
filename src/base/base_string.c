#include "base_string.h"

#include <stdarg.h>
#include <stdio.h>   /* vsnprintf only */

internal b32 is_space(u8 c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

String8 Str8C(char const *cstr) {
    usize len = 0;
    while (cstr[len]) len++;
    return Str8((u8*)cstr, len);
}

String8 Str8Range(u8 *first, u8 *opl) {
    Assert(opl >= first);
    return Str8(first, (usize)(opl - first));
}

String8 Str8Prefix(String8 s, usize n) { return Str8(s.str, Min(n, s.size)); }
String8 Str8Suffix(String8 s, usize n) { n = Min(n, s.size); return Str8(s.str + s.size - n, n); }
String8 Str8Skip(String8 s, usize n)   { n = Min(n, s.size); return Str8(s.str + n, s.size - n); }
String8 Str8Chop(String8 s, usize n)   { n = Min(n, s.size); return Str8(s.str, s.size - n); }

String8 Str8Substr(String8 s, usize lo, usize hi) {
    lo = Min(lo, s.size);
    hi = Min(hi, s.size);
    if (hi <= lo) return Str8(s.str, 0);
    return Str8(s.str + lo, hi - lo);
}

String8 Str8Trim(String8 s) {
    while (s.size > 0 && is_space(s.str[0]))        { s.str++; s.size--; }
    while (s.size > 0 && is_space(s.str[s.size-1])) { s.size--; }
    return s;
}

usize Str8FindByte(String8 s, u8 byte) {
    for (usize i = 0; i < s.size; i++) if (s.str[i] == byte) return i;
    return STR8_NOT_FOUND;
}

usize Str8FindByteRev(String8 s, u8 byte) {
    for (usize i = s.size; i > 0; i--) if (s.str[i-1] == byte) return i-1;
    return STR8_NOT_FOUND;
}

usize Str8FindSubstr(String8 hay, String8 needle) {
    if (needle.size == 0) return 0;
    if (needle.size > hay.size) return STR8_NOT_FOUND;
    usize limit = hay.size - needle.size;
    for (usize i = 0; i <= limit; i++) {
        if (MemMatch(hay.str + i, needle.str, needle.size)) return i;
    }
    return STR8_NOT_FOUND;
}

b32 Str8Match(String8 a, String8 b) {
    return a.size == b.size && (!a.size || MemMatch(a.str, b.str, a.size));
}

b32 Str8HasPrefix(String8 s, String8 prefix) {
    return prefix.size <= s.size && (!prefix.size || MemMatch(s.str, prefix.str, prefix.size));
}

i32 Str8Cmp(String8 a, String8 b) {
    usize n = Min(a.size, b.size);
    i32 c = n ? MemCmp(a.str, b.str, n) : 0;
    if (c) return c;
    return (a.size > b.size) - (a.size < b.size);
}

String8 Str8Eat(String8 *s, u8 sep) {
    usize at = Str8FindByte(*s, sep);
    String8 head;
    if (at == STR8_NOT_FOUND) { head = *s; *s = Str8(s->str + s->size, 0); }
    else                      { head = Str8Prefix(*s, at); *s = Str8Skip(*s, at + 1); }
    return head;
}

void Str8ListPush(Arena *arena, String8List *list, String8 str) {
    String8Node *node = PushStruct(arena, String8Node);
    node->string = str;
    SLLQueuePush(list->first, list->last, node);
    list->node_count++;
    list->total_size += str.size;
}

internal String8 str8_fv(Arena *arena, char const *fmt, va_list args) {
    if (!fmt) return Str8(0, 0);
    va_list copy;
    va_copy(copy, args);
    char probe[1];
    int need = vsnprintf(probe, sizeof(probe), fmt, copy);
    va_end(copy);
    Assert(need >= 0);
    u8 *buf = (u8*)ArenaPushAligned(arena, (usize)need + 1, 1);
    vsnprintf((char*)buf, (usize)need + 1, fmt, args);
    return Str8(buf, (usize)need);
}

String8 Str8F(Arena *arena, char const *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    String8 s = str8_fv(arena, fmt, args);
    va_end(args);
    return s;
}

void Str8ListPushF(Arena *arena, String8List *list, char const *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    String8 s = str8_fv(arena, fmt, args);
    va_end(args);
    Str8ListPush(arena, list, s);
}

String8 Str8ListJoin(Arena *arena, String8List *list, String8 sep) {
    usize total = list->total_size;
    if (list->node_count > 1) total += sep.size * (list->node_count - 1);
    u8 *buf = (u8*)ArenaPushAligned(arena, total + 1, 1);
    u8 *cur = buf;
    for (String8Node *n = list->first; n; n = n->next) {
        MemCopy(cur, n->string.str, n->string.size);
        cur += n->string.size;
        if (n->next && sep.size) { MemCopy(cur, sep.str, sep.size); cur += sep.size; }
    }
    *cur = 0;
    return Str8(buf, total);
}

String8 Str8Cat2(Arena *arena, String8 a, String8 b) {
    return Str8Cat3(arena, a, b, Str8(0, 0));
}

String8 Str8Cat3(Arena *arena, String8 a, String8 b, String8 c) {
    usize total = a.size + b.size + c.size;
    u8 *buf = (u8*)ArenaPushAligned(arena, total + 1, 1);
    if (a.size) MemCopy(buf,                   a.str, a.size);
    if (b.size) MemCopy(buf + a.size,          b.str, b.size);
    if (c.size) MemCopy(buf + a.size + b.size, c.str, c.size);
    buf[total] = 0;
    return Str8(buf, total);
}

String8 Str8Copy(Arena *arena, String8 s) {
    return Str8Cat3(arena, s, Str8(0, 0), Str8(0, 0));
}

char *Str8CStr(Arena *arena, String8 s) {
    return (char*)Str8Copy(arena, s).str;
}

String8 Str8PathJoin(Arena *arena, String8 a, String8 b) {
    if (a.size == 0) return Str8Copy(arena, b);
    if (b.size == 0) return Str8Copy(arena, a);
    if (a.str[a.size-1] == '/') return Str8Cat2(arena, a, b);
    return Str8Cat3(arena, a, Str8Lit("/"), b);
}

String8 Str8PathDir(String8 path) {
    usize at = Str8FindByteRev(path, '/');
    return at == STR8_NOT_FOUND ? Str8(path.str, 0) : Str8Prefix(path, at);
}

u64 Str8ToU64(String8 s, u32 base) {
    u64 result = 0;
    for (usize i = 0; i < s.size; i++) {
        u8 c = s.str[i];
        u64 digit;
        if      (c >= '0' && c <= '9') digit = (u64)(c - '0');
        else if (c >= 'a' && c <= 'f') digit = (u64)(10 + c - 'a');
        else if (c >= 'A' && c <= 'F') digit = (u64)(10 + c - 'A');
        else break;
        if (digit >= base) break;
        result = result * base + digit;
    }
    return result;
}

i64 Str8ToI64(String8 s) {
    if (s.size > 0 && s.str[0] == '-') return -(i64)Str8ToU64(Str8Skip(s, 1), 10);
    return (i64)Str8ToU64(s, 10);
}

b32 Str8IsHex(String8 s) {
    for (usize i = 0; i < s.size; i++) {
        u8 c = s.str[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return b_false;
    }
    return s.size > 0;
}

u8 *PutU64(u8 *p, u64 v) {
    u8 tmp[20];
    u32 n = 0;
    do { tmp[n++] = (u8)('0' + v % 10); v /= 10; } while (v);
    while (n) *p++ = tmp[--n];
    return p;
}

u8 *PutBytes(u8 *p, String8 s) {
    if (s.size) MemCopy(p, s.str, s.size);
    return p + s.size;
}
