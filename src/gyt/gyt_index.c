#include "gyt.h"

#include <stdlib.h>  /* qsort */

/*
 * The index, and everything that decides which working-tree files count:
 *
 *   paths       user input is relative to the cwd, everything inside is
 *               relative to the repository root, output is relative again
 *   pathspecs   "dir", "file", "*.bin" (a '*' also crosses '/'), "." etc
 *   ignore      .gitignore and .gytignore in every directory, .gyt/info/exclude,
 *               core.excludesFile; git's rules and precedence
 *   attributes  .gitattributes and .gytattributes in every directory,
 *               .gyt/info/attributes, core.attributesFile
 *   index       the staging area; also the stat cache (size + mtime)
 */


/* ------------------------------------------------------------------ */
/* paths */

/* join base + user, resolve "." and "..", refuse to leave the repository */
internal String8 normalize_path(Arena *arena, Repo *r, String8 base, String8 user) {
    String8 full;
    if (user.size && user.str[0] == '/') {
        /* absolute: must be the root or below it */
        b32 inside = Str8HasPrefix(user, r->root) &&
                     (user.size == r->root.size || r->root.size == 1 || user.str[r->root.size] == '/');
        if (!inside) OS_DieF("'%.*s' is outside repository at '%.*s'", Str8Expand(user), Str8Expand(r->root));
        full = Str8Skip(user, r->root.size);
    } else {
        full = Str8PathJoin(arena, base, user);
    }
    String8 *parts = PushArrayNoZero(arena, String8, full.size + 1);
    u64 n = 0;
    while (full.size) {
        String8 c = Str8Eat(&full, '/');
        if (!c.size || Str8Match(c, Str8Lit("."))) continue;
        if (Str8Match(c, Str8Lit(".."))) {
            if (!n) OS_DieF("'%.*s' is outside repository at '%.*s'", Str8Expand(user), Str8Expand(r->root));
            n--;
            continue;
        }
        parts[n++] = c;
    }
    String8List l = {0};
    for (u64 i = 0; i < n; i++) Str8ListPush(arena, &l, parts[i]);
    return Str8ListJoin(arena, &l, Str8Lit("/"));
}

String8 Repo_UserPath(Arena *arena, Repo *r, String8 user) { return normalize_path(arena, r, r->prefix, user); }
String8 Repo_RootPath(Arena *arena, Repo *r, String8 path) { return normalize_path(arena, r, Str8Lit(""), path); }

String8 Repo_ShowPath(Arena *arena, Repo *r, String8 path) {
    if (!r->prefix.size) return path;
    String8 pre = r->prefix, p = path;
    /* drop common leading components */
    for (;;) {
        String8 a = pre, b = p;
        String8 ca = Str8Eat(&a, '/'), cb = Str8Eat(&b, '/');
        if (!ca.size || !cb.size || !Str8Match(ca, cb)) break;
        pre = a; p = b;
    }
    String8List l = {0};
    while (pre.size) { Str8Eat(&pre, '/'); Str8ListPush(arena, &l, Str8Lit("..")); }
    if (p.size) Str8ListPush(arena, &l, p);
    String8 out = Str8ListJoin(arena, &l, Str8Lit("/"));
    return out.size ? out : Str8Lit(".");
}

/* core.quotePath: quote if any control char, '"', '\\' or byte >= 0x80;
 * short status formats also quote spaces (they'd be ambiguous next to " -> ") */
String8 Path_QuoteEx(Arena *arena, String8 s, b32 quote_space) {
    b32 need = b_false;
    for (usize i = 0; i < s.size; i++) {
        u8 c = s.str[i];
        if (c < 0x20 || c == '"' || c == '\\' || c >= 0x80 || c == 0x7f || (quote_space && c == ' ')) { need = b_true; break; }
    }
    if (!need) return s;
    String8List l = {0};
    Str8ListPush(arena, &l, Str8Lit("\""));
    for (usize i = 0; i < s.size; i++) {
        u8 c = s.str[i];
        switch (c) {
            case '\a': Str8ListPush(arena, &l, Str8Lit("\\a")); break;
            case '\b': Str8ListPush(arena, &l, Str8Lit("\\b")); break;
            case '\t': Str8ListPush(arena, &l, Str8Lit("\\t")); break;
            case '\n': Str8ListPush(arena, &l, Str8Lit("\\n")); break;
            case '\v': Str8ListPush(arena, &l, Str8Lit("\\v")); break;
            case '\f': Str8ListPush(arena, &l, Str8Lit("\\f")); break;
            case '\r': Str8ListPush(arena, &l, Str8Lit("\\r")); break;
            case '"':  Str8ListPush(arena, &l, Str8Lit("\\\"")); break;
            case '\\': Str8ListPush(arena, &l, Str8Lit("\\\\")); break;
            default:
                if (c < 0x20 || c >= 0x7f) Str8ListPushF(arena, &l, "\\%03o", c);
                else Str8ListPush(arena, &l, Str8(&s.str[i], 1));
        }
    }
    Str8ListPush(arena, &l, Str8Lit("\""));
    return Str8ListJoin(arena, &l, Str8Lit(""));
}

String8 Path_Quote(Arena *arena, String8 s) { return Path_QuoteEx(arena, s, b_false); }

String8 Path_Show(Arena *arena, Repo *r, String8 path) { return Path_Quote(arena, Repo_ShowPath(arena, r, path)); }

/* ------------------------------------------------------------------ */
/* wildmatch: '*' '?' '[...]' '\\', and with `pathname` git's '**' rules
 * (a '*' or '?' never matches '/', "**" between slashes matches any number
 * of directories). Without `pathname`, '*' matches '/' too. */

internal b32 class_match(u8 const **pp, u8 const *pend, u8 c, b32 *ok) {
    u8 const *p = *pp + 1;               /* after '[' */
    b32 neg = b_false, hit = b_false;
    if (p < pend && (*p == '!' || *p == '^')) { neg = b_true; p++; }
    b32 first = b_true;
    while (p < pend && (*p != ']' || first)) {
        u8 lo = *p;
        if (lo == '\\' && p + 1 < pend) { p++; lo = *p; }
        else if (lo == '[' && p + 1 < pend && p[1] == ':') {        /* [:class:] */
            u8 const *e = p + 2;
            while (e + 1 < pend && !(e[0] == ':' && e[1] == ']')) e++;
            String8 name = Str8((u8*)p + 2, (usize)(e - p - 2));
            b32 m = b_false;
            if      (Str8Match(name, Str8Lit("alpha"))) m = (c|32) >= 'a' && (c|32) <= 'z';
            else if (Str8Match(name, Str8Lit("digit"))) m = c >= '0' && c <= '9';
            else if (Str8Match(name, Str8Lit("alnum"))) m = ((c|32) >= 'a' && (c|32) <= 'z') || (c >= '0' && c <= '9');
            else if (Str8Match(name, Str8Lit("space"))) m = c == ' ' || (c >= 9 && c <= 13);
            else if (Str8Match(name, Str8Lit("upper"))) m = c >= 'A' && c <= 'Z';
            else if (Str8Match(name, Str8Lit("lower"))) m = c >= 'a' && c <= 'z';
            hit |= m;
            p = e + 2;
            first = b_false;
            continue;
        }
        u8 hi = lo;
        if (p + 2 < pend && p[1] == '-' && p[2] != ']') {
            hi = p[2];
            if (hi == '\\' && p + 3 < pend) { hi = p[3]; p++; }
            p += 2;
        }
        if (c >= lo && c <= hi) hit = b_true;
        p++;
        first = b_false;
    }
    if (p >= pend) { *ok = b_false; return b_false; }   /* unterminated: no match */
    *pp = p + 1;
    *ok = b_true;
    return hit != neg;
}

/* p0: start of the whole pattern (a "**" is only special at a component start) */
internal b32 wm(u8 const *p0, u8 const *p, u8 const *pe, u8 const *t, u8 const *te, b32 pathname) {
    while (p < pe) {
        u8 c = *p;
        if (c == '*') {
            u8 const *q = p;
            while (q < pe && *q == '*') q++;
            b32 dbl = q - p >= 2 && (p == p0 || p[-1] == '/') && (q == pe || *q == '/');
            if (pathname && dbl) {
                if (q == pe) return b_true;                       /* trailing "**" matches everything */
                q++;                                              /* "**" + "/": zero or more dirs */
                if (wm(p0, q, pe, t, te, pathname)) return b_true;
                for (u8 const *s = t; s < te; s++) {
                    if (*s == '/' && wm(p0, q, pe, s + 1, te, pathname)) return b_true;
                }
                return b_false;
            }
            p = q;
            if (p == pe) {
                if (!pathname) return b_true;
                for (u8 const *s = t; s < te; s++) if (*s == '/') return b_false;
                return b_true;
            }
            for (u8 const *s = t; s <= te; s++) {
                if (wm(p0, p, pe, s, te, pathname)) return b_true;
                if (s < te && pathname && *s == '/') return b_false;
            }
            return b_false;
        }
        if (t >= te) return b_false;
        if (c == '?') {
            if (pathname && *t == '/') return b_false;
            p++; t++;
        } else if (c == '[') {
            if (pathname && *t == '/') return b_false;
            b32 ok;
            u8 const *q = p;
            b32 m = class_match(&q, pe, *t, &ok);
            if (!ok) { if (*t != '[') return b_false; p++; t++; continue; }
            if (!m) return b_false;
            p = q; t++;
        } else {
            if (c == '\\' && p + 1 < pe) { p++; c = *p; }
            if (c != *t) return b_false;
            p++; t++;
        }
    }
    return t == te;
}

b32 Glob_Match(String8 pattern, String8 text, b32 pathname) {
    return wm(pattern.str, pattern.str, pattern.str + pattern.size, text.str, text.str + text.size, pathname);
}

internal b32 has_glob(String8 s) {
    for (usize i = 0; i < s.size; i++) if (s.str[i] == '*' || s.str[i] == '?' || s.str[i] == '[' || s.str[i] == '\\') return b_true;
    return b_false;
}
b32 Glob_Has(String8 s) { return has_glob(s); }

/* ------------------------------------------------------------------ */
/* pathspecs */

Pathspec Pathspec_Make(Arena *arena, Repo *r, String8 *args, u32 n) {
    Pathspec ps = {0};
    ps.v    = PushArrayNoZero(arena, String8, n + 1);
    ps.orig = PushArrayNoZero(arena, String8, n + 1);
    ps.used = PushArray(arena, b32, n + 1);
    for (u32 i = 0; i < n; i++) { ps.orig[ps.count] = args[i]; ps.v[ps.count++] = Repo_UserPath(arena, r, args[i]); }
    return ps;
}

b32 Pathspec_Match(Pathspec *ps, String8 path) {
    if (!ps || !ps->count) return b_true;
    b32 any = b_false;
    for (u32 i = 0; i < ps->count; i++) {
        String8 s = ps->v[i];
        b32 m = !s.size || Str8Match(s, path) ||
                (Str8HasPrefix(path, s) && path.size > s.size && path.str[s.size] == '/') ||
                (has_glob(s) && Glob_Match(s, path, b_false));
        if (m) { ps->used[i] = b_true; any = b_true; }
    }
    return any;
}

b32 Pathspec_MayMatchUnder(Pathspec *ps, String8 dir) {
    if (!ps || !ps->count) return b_true;
    for (u32 i = 0; i < ps->count; i++) {
        String8 s = ps->v[i];
        if (!s.size || has_glob(s)) return b_true;
        if (Str8Match(s, dir)) return b_true;
        if (Str8HasPrefix(s, dir) && s.size > dir.size && s.str[dir.size] == '/') return b_true;   /* spec below dir */
        if (Str8HasPrefix(dir, s) && dir.size > s.size && dir.str[s.size] == '/') return b_true;   /* dir below spec */
    }
    return b_false;
}

void Pathspec_RequireUsed(Pathspec *ps, b32 fatal) {
    for (u32 i = 0; i < ps->count; i++) {
        if (ps->used[i]) continue;
        if (fatal) OS_DieF("pathspec '%.*s' did not match any files", Str8Expand(ps->orig[i]));
        OS_ErrorF("pathspec '%.*s' did not match any file(s) known to gyt", Str8Expand(ps->orig[i]));
        OS_Exit(1);
    }
}

/* ------------------------------------------------------------------ */
/* rule files: ignore and attributes, cached per directory */

enum { RULE_NEG = 1, RULE_DIRONLY = 2, RULE_ANCHORED = 4,
       RULE_LITERAL = 8,      /* no glob characters: compare */
       RULE_ENDSWITH = 16 };  /* "*" then no glob characters, unanchored: compare the end */


typedef struct { String8 pat; u32 flags; String8 attrs; } Rule;
typedef struct { Rule *v; u32 count; String8 base; } RuleFile;

/* most patterns are a plain name or "*.ext": those skip wildmatch (as git
 * does), which with a thousand rules was most of a status */
internal void rule_classify(Rule *r) {
    if (!has_glob(r->pat)) r->flags |= RULE_LITERAL;
    else if (!(r->flags & RULE_ANCHORED) && r->pat.size > 1 && r->pat.str[0] == '*' && !has_glob(Str8Skip(r->pat, 1))) r->flags |= RULE_ENDSWITH;
}

typedef struct DirRules DirRules;
struct DirRules {
    DirRules *next;
    String8   dir;
    RuleFile  ign[2];     /* .gitignore, .gytignore */
    RuleFile  attr[2];    /* .gitattributes, .gytattributes */
};

struct RuleCache {
    DirRules **slots;
    u64        nslots;
    RuleFile   excl_global, excl_info, attr_global, attr_info;
};

internal RuleFile parse_ignore(Arena *arena, String8 text, String8 base) {
    RuleFile rf = {0};
    rf.base = base;
    u64 lines = 1;
    for (usize i = 0; i < text.size; i++) lines += text.str[i] == '\n';
    rf.v = PushArrayNoZero(arena, Rule, lines);
    while (text.size) {
        String8 line = Str8Eat(&text, '\n');
        if (line.size && line.str[line.size - 1] == '\r') line = Str8Chop(line, 1);
        /* trailing spaces are dropped unless escaped */
        while (line.size && line.str[line.size - 1] == ' ' && !(line.size >= 2 && line.str[line.size - 2] == '\\')) line = Str8Chop(line, 1);
        if (!line.size || line.str[0] == '#') continue;
        Rule r = {0};
        if (line.str[0] == '!') { r.flags |= RULE_NEG; line = Str8Skip(line, 1); }
        else if (line.size >= 2 && line.str[0] == '\\' && (line.str[1] == '!' || line.str[1] == '#')) line = Str8Skip(line, 1);
        if (line.size && line.str[line.size - 1] == '/') { r.flags |= RULE_DIRONLY; line = Str8Chop(line, 1); }
        if (!line.size) continue;
        if (Str8FindByte(line, '/') != STR8_NOT_FOUND) r.flags |= RULE_ANCHORED;
        if (line.str[0] == '/') line = Str8Skip(line, 1);
        r.pat = Str8Copy(arena, line);
        rule_classify(&r);
        rf.v[rf.count++] = r;
    }
    return rf;
}

internal RuleFile parse_attrs(Arena *arena, String8 text, String8 base) {
    RuleFile rf = {0};
    rf.base = base;
    u64 lines = 1;
    for (usize i = 0; i < text.size; i++) lines += text.str[i] == '\n';
    rf.v = PushArrayNoZero(arena, Rule, lines);
    while (text.size) {
        String8 line = Str8Trim(Str8Eat(&text, '\n'));
        if (!line.size || line.str[0] == '#' || line.str[0] == '!') continue;   /* negative patterns are forbidden */
        if (Str8HasPrefix(line, Str8Lit("[attr]"))) continue;                     /* macro definitions: not supported */
        String8 pat;
        if (line.str[0] == '"') {
            usize q = Str8FindByte(Str8Skip(line, 1), '"');
            if (q == STR8_NOT_FOUND) continue;
            pat = Str8Substr(line, 1, q + 1);
            line = Str8Skip(line, q + 2);
        } else {
            usize sp = 0;
            while (sp < line.size && line.str[sp] != ' ' && line.str[sp] != '\t') sp++;
            pat = Str8Prefix(line, sp);
            line = Str8Skip(line, sp);
        }
        Rule r = {0};
        if (pat.size && pat.str[pat.size - 1] == '/') { r.flags |= RULE_DIRONLY; pat = Str8Chop(pat, 1); }
        if (Str8FindByte(pat, '/') != STR8_NOT_FOUND) r.flags |= RULE_ANCHORED;
        if (pat.size && pat.str[0] == '/') pat = Str8Skip(pat, 1);
        r.pat   = Str8Copy(arena, pat);
        r.attrs = Str8Copy(arena, Str8Trim(line));
        rule_classify(&r);
        rf.v[rf.count++] = r;
    }
    return rf;
}

internal String8 expand_home(Arena *arena, String8 p) {
    if (Str8HasPrefix(p, Str8Lit("~/"))) return Str8PathJoin(arena, OS_GetEnv(Str8Lit("HOME")), Str8Skip(p, 2));
    return p;
}

internal struct RuleCache *rules(Repo *r) {
    if (r->rules) return r->rules;
    struct RuleCache *c = PushStruct(r->arena, struct RuleCache);
    c->nslots = 4096;
    c->slots  = PushArray(r->arena, DirRules*, c->nslots);
    String8 xdg = OS_GetEnv(Str8Lit("XDG_CONFIG_HOME"));
    String8 cfgdir = xdg.size ? xdg : Str8PathJoin(r->arena, OS_GetEnv(Str8Lit("HOME")), Str8Lit(".config"));
    String8 ex = expand_home(r->arena, Config_GetOr(r->arena, r, Str8Lit("core.excludesFile"),
                                                    Str8PathJoin(r->arena, cfgdir, Str8Lit("gyt/ignore"))));
    String8 at = expand_home(r->arena, Config_GetOr(r->arena, r, Str8Lit("core.attributesFile"),
                                                    Str8PathJoin(r->arena, cfgdir, Str8Lit("gyt/attributes"))));
    c->excl_global = parse_ignore(r->arena, OS_FileRead(r->arena, ex), Str8Lit(""));
    c->excl_info   = parse_ignore(r->arena, OS_FileRead(r->arena, Str8PathJoin(r->arena, r->dir, Str8Lit("info/exclude"))), Str8Lit(""));
    c->attr_global = parse_attrs(r->arena, OS_FileRead(r->arena, at), Str8Lit(""));
    c->attr_info   = parse_attrs(r->arena, OS_FileRead(r->arena, Str8PathJoin(r->arena, r->dir, Str8Lit("info/attributes"))), Str8Lit(""));
    r->rules = c;
    return c;
}

internal u64 str_hash(String8 s) {
    u64 h = 0xcbf29ce484222325ull;
    for (usize i = 0; i < s.size; i++) { h ^= s.str[i]; h *= 0x100000001b3ull; }
    return h;
}

internal DirRules *dir_rules(Repo *r, String8 dir) {
    struct RuleCache *c = rules(r);
    DirRules **slot = &c->slots[str_hash(dir) % c->nslots];
    for (DirRules *d = *slot; d; d = d->next) if (Str8Match(d->dir, dir)) return d;
    DirRules *d = PushStruct(r->arena, DirRules);
    d->dir = Str8Copy(r->arena, dir);
    ArenaTemp t = ScratchGet(&r->arena, 1);
    String8 abs = Str8PathJoin(t.arena, r->root, dir);
    d->ign[0]  = parse_ignore(r->arena, OS_FileRead(t.arena, Str8PathJoin(t.arena, abs, Str8Lit(".gitignore"))), d->dir);
    d->ign[1]  = parse_ignore(r->arena, OS_FileRead(t.arena, Str8PathJoin(t.arena, abs, Str8Lit(".gytignore"))), d->dir);
    d->attr[0] = parse_attrs(r->arena, OS_FileRead(t.arena, Str8PathJoin(t.arena, abs, Str8Lit(".gitattributes"))), d->dir);
    d->attr[1] = parse_attrs(r->arena, OS_FileRead(t.arena, Str8PathJoin(t.arena, abs, Str8Lit(".gytattributes"))), d->dir);
    ScratchRelease(t);
    d->next = *slot;
    *slot = d;
    return d;
}

internal b32 rule_matches(Rule *ru, String8 base, String8 path, b32 is_dir) {
    if ((ru->flags & RULE_DIRONLY) && !is_dir) return b_false;
    String8 rel = path;
    if (base.size) {
        if (!Str8HasPrefix(path, base) || path.size <= base.size || path.str[base.size] != '/') return b_false;
        rel = Str8Skip(path, base.size + 1);
    }
    String8 target = rel;
    if (!(ru->flags & RULE_ANCHORED)) {
        usize slash = Str8FindByteRev(rel, '/');
        if (slash != STR8_NOT_FOUND) target = Str8Skip(rel, slash + 1);
    }
    if (ru->flags & RULE_LITERAL) return Str8Match(ru->pat, target);
    if (ru->flags & RULE_ENDSWITH) {          /* unanchored: target is a name, '*' matches any prefix of it */
        String8 tail = Str8Skip(ru->pat, 1);
        return target.size >= tail.size && MemMatch(target.str + target.size - tail.size, tail.str, tail.size);
    }
    return Glob_Match(ru->pat, target, b_true);
}

/* -1 no rule matched, 0 re-included, 1 ignored; last matching rule wins */
internal i32 apply_ignore(RuleFile *rf, String8 path, b32 is_dir, i32 state) {
    for (u32 i = 0; i < rf->count; i++) {
        if (rule_matches(&rf->v[i], rf->base, path, is_dir)) state = (rf->v[i].flags & RULE_NEG) ? 0 : 1;
    }
    return state;
}

/* the path itself, assuming its parent directories aren't ignored */
internal b32 ignored_single(Repo *r, String8 path, b32 is_dir) {
    struct RuleCache *c = rules(r);
    i32 st = -1;
    st = apply_ignore(&c->excl_global, path, is_dir, st);
    st = apply_ignore(&c->excl_info, path, is_dir, st);
    /* per-directory files from the root down to the parent; deeper wins */
    String8 dir = Str8Lit("");
    String8 rest = path;
    for (;;) {
        DirRules *d = dir_rules(r, dir);
        st = apply_ignore(&d->ign[0], path, is_dir, st);
        st = apply_ignore(&d->ign[1], path, is_dir, st);
        usize slash = Str8FindByte(rest, '/');
        if (slash == STR8_NOT_FOUND) break;
        dir = Str8Prefix(path, (usize)(rest.str - path.str) + slash);
        rest = Str8Skip(rest, slash + 1);
    }
    return st == 1;
}

/* git: a file can't be re-included if a parent directory is excluded */
b32 Ignore_Check(Repo *r, String8 path, b32 is_dir) {
    for (usize i = 0; i < path.size; i++) {
        if (path.str[i] == '/' && ignored_single(r, Str8Prefix(path, i), b_true)) return b_true;
    }
    return ignored_single(r, path, is_dir);
}

/* ------------------------------------------------------------------ */
/* attributes */

internal void apply_attrs(RuleFile *rf, String8 path, String8 name, AttrValue *v) {
    for (u32 i = 0; i < rf->count; i++) {
        Rule *ru = &rf->v[i];
        if (!rule_matches(ru, rf->base, path, b_false)) continue;
        String8 a = ru->attrs;
        while (a.size) {
            while (a.size && (a.str[0] == ' ' || a.str[0] == '\t')) a = Str8Skip(a, 1);
            usize e = 0;
            while (e < a.size && a.str[e] != ' ' && a.str[e] != '\t') e++;
            String8 tok = Str8Prefix(a, e);
            a = Str8Skip(a, e);
            if (!tok.size) continue;
            AttrState st = Attr_Set;
            String8 val = {0};
            if (tok.str[0] == '-') { st = Attr_Unset; tok = Str8Skip(tok, 1); }
            else if (tok.str[0] == '!') { st = Attr_Unspecified; tok = Str8Skip(tok, 1); }
            usize eq = Str8FindByte(tok, '=');
            if (eq != STR8_NOT_FOUND) { val = Str8Skip(tok, eq + 1); tok = Str8Prefix(tok, eq); st = Attr_Value; }
            /* built-in macro: binary = -diff -merge -text */
            if (Str8Match(tok, Str8Lit("binary")) && st == Attr_Set &&
                (Str8Match(name, Str8Lit("diff")) || Str8Match(name, Str8Lit("merge")) || Str8Match(name, Str8Lit("text")))) {
                v->state = Attr_Unset; v->value = Str8(0, 0);
                continue;
            }
            if (Str8Match(tok, name)) { v->state = st; v->value = val; }
        }
    }
}

AttrValue Attr_Get(Repo *r, String8 path, String8 name) {
    AttrValue v = {0};
    struct RuleCache *c = rules(r);
    apply_attrs(&c->attr_global, path, name, &v);
    String8 dir = Str8Lit(""), rest = path;
    for (;;) {
        DirRules *d = dir_rules(r, dir);
        apply_attrs(&d->attr[0], path, name, &v);
        apply_attrs(&d->attr[1], path, name, &v);
        usize slash = Str8FindByte(rest, '/');
        if (slash == STR8_NOT_FOUND) break;
        dir = Str8Prefix(path, (usize)(rest.str - path.str) + slash);
        rest = Str8Skip(rest, slash + 1);
    }
    apply_attrs(&c->attr_info, path, name, &v);     /* .gyt/info/attributes wins */
    return v;
}

/* gyt-chunker=<name> and gyt-chunk-size=<avg, e.g. 64k or 1m> */
Chunker Repo_ChunkerFor(Repo *r, String8 path) {
    AttrValue algo = Attr_Get(r, path, Str8Lit("gyt-chunker"));
    AttrValue size = Attr_Get(r, path, Str8Lit("gyt-chunk-size"));
    if (algo.state != Attr_Value && size.state != Attr_Value) return r->chunker;
    char const *name = algo.state == Attr_Value ? Str8CStr(r->arena, algo.value) : r->chunker.name;
    u64 avg = r->chunker.avg;
    if (size.state == Attr_Value && size.value.size) {
        u64 n = Str8ToU64(size.value, 10);
        u8 unit = size.value.str[size.value.size - 1] | 32;
        if (unit == 'k') n <<= 10; else if (unit == 'm') n <<= 20;
        avg = 256;
        while (avg < n && avg < MB(64)) avg <<= 1;             /* round up to a power of two */
    }
    u32 min = (u32)Max(64ull, avg / 4);
    Chunker c = ChunkerMake(name, min, (u32)avg, (u32)(avg * 4));
    if (!c.name) OS_DieF("%.*s: gyt-chunker=%s: unknown chunker (fastcdc, fastcdc-2p, ultracdc, ram, ae)", Str8Expand(path), name);
    return c;
}

/* ------------------------------------------------------------------ */
/* the index */

internal int fileref_cmp(void const *a, void const *b) {
    return Str8Cmp(((FileRef const*)a)->path, ((FileRef const*)b)->path);
}

/* first index position whose path is >= key */
internal u64 lower_bound(FileList l, String8 key) {
    u64 lo = 0, hi = l.count;
    while (lo < hi) {
        u64 mid = lo + (hi - lo) / 2;
        if (Str8Cmp(l.v[mid].path, key) < 0) lo = mid + 1; else hi = mid;
    }
    return lo;
}

b32 FileList_HasPrefix(FileList l, String8 dir_slash) {
    u64 i = lower_bound(l, dir_slash);
    return i < l.count && Str8HasPrefix(l.v[i].path, dir_slash);
}

internal String8 index_path(Arena *arena, Repo *r) { return Str8PathJoin(arena, r->dir, Str8Lit("index")); }

/*
 * The index file, "gytindex3" (binary, little-endian):
 *
 *   header   "gytindex3\0\0\0" | u32 flags (1: root tree valid) | u32 entries
 *            | u32 dirs | u32 path bytes | root tree (32)
 *   entries  96 bytes each, sorted by path: u64 size | u64 mtime_ns
 *            | u32 flags (1: exec) | u32 path offset | u32 path length
 *            | u32 ctime/inode fingerprint (0: unknown; indexes before had 0)
 *            | manifest (32) | content (32)
 *   dirs     40 bytes each, sorted: u32 path offset | u32 path length | tree (32)
 *   paths    the strings, back to back
 *   trailer  SHA-256 of everything before it
 *
 * Loading is a checksum and a pass over fixed-size records: no parsing.
 * "dirs" is git's cache-tree: the tree id of each directory whose entries
 * haven't changed since the index was last turned into a tree (a "dir/"
 * prefix with every path under it). Changing an entry forgets its
 * directories and the root; a commit then re-hashes only those. The old
 * text format ("gytindex2") is still read; the next write upgrades it.
 */
#define INDEX_MAGIC3   "gytindex3\0\0\0"
#define INDEX_HDR      (12 + 4 * 4 + 32)
#define INDEX_ENT      96
#define INDEX_DIR      40

internal u32 get32(u8 const *p) { return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24; }
internal u64 get64(u8 const *p) { return (u64)get32(p) | (u64)get32(p + 4) << 32; }
internal u8 *put32(u8 *p, u32 v) { p[0] = (u8)v; p[1] = (u8)(v >> 8); p[2] = (u8)(v >> 16); p[3] = (u8)(v >> 24); return p + 4; }
internal u8 *put64(u8 *p, u64 v) { return put32(put32(p, (u32)v), (u32)(v >> 32)); }

internal void index_sort_check(Repo *r) {
    for (u64 i = 1; i < r->index.count; i++) {
        if (Str8Cmp(r->index.v[i-1].path, r->index.v[i].path) >= 0) {
            qsort(r->index.v, r->index.count, sizeof(FileRef), fileref_cmp);
            r->index_dir_count = 0;              /* (never happens with files gyt wrote) */
            r->index_tree_ok = b_false;
            break;
        }
    }
}

internal void index_load_text(Repo *r, String8 s, u64 index_mtime) {
    String8 header = Str8Eat(&s, '\n');
    u64 lines = 0;
    for (usize i = 0; i < s.size; i++) lines += s.str[i] == '\n';
    r->index_cap = lines + 64;
    r->index.v = PushArray(r->arena, FileRef, r->index_cap);
    String8 magic = Str8Eat(&header, ' ');
    if (s.size && !Str8Match(magic, Str8Lit("gytindex2"))) OS_Die(Str8Lit("index file is from another version of gyt"));
    r->index_tree_ok = header.size && HashFromHex(header, &r->index_tree);
    while (s.size) {
        String8 line = Str8Eat(&s, '\n');
        FileRef *f = &r->index.v[r->index.count];
        f->size     = Str8ToU64(Str8Eat(&line, ' '), 10);
        f->mtime_ns = Str8ToU64(Str8Eat(&line, ' '), 10);
        if (f->mtime_ns >= index_mtime) f->mtime_ns = 0;
        f->exec     = Str8ToU64(Str8Eat(&line, ' '), 10) != 0;
        String8 m = Str8Eat(&line, ' '), c = Str8Eat(&line, ' ');
        if (!HashFromHex(m, &f->manifest) || !HashFromHex(c, &f->content)) OS_Die(Str8Lit("index file is corrupt"));
        f->path    = line;
        f->tracked = b_true;
        r->index.count++;
    }
    r->index_dirty = r->index.count > 0;          /* rewrite it in the new format */
}

internal void index_load_binary(Repo *r, String8 s, u64 index_mtime) {
    if (s.size < INDEX_HDR + 32) OS_Die(Str8Lit("index file is corrupt (truncated)"));
    Hash sum = HashBytes(Str8Prefix(s, s.size - 32));
    if (!MemMatch(sum.b, s.str + s.size - 32, 32)) OS_Die(Str8Lit("index file is corrupt (checksum mismatch)"));
    u8 const *h = s.str + 12;
    u32 flags = get32(h), n = get32(h + 4), nd = get32(h + 8), pbytes = get32(h + 12);
    u64 need = INDEX_HDR + (u64)n * INDEX_ENT + (u64)nd * INDEX_DIR + pbytes + 32;
    if (need != s.size) OS_Die(Str8Lit("index file is corrupt (bad size)"));
    r->index_tree_ok = (flags & 1) != 0;
    MemCopy(r->index_tree.b, h + 16, 32);
    u8 const *ent = s.str + INDEX_HDR, *dir = ent + (u64)n * INDEX_ENT, *paths = dir + (u64)nd * INDEX_DIR;
    r->index_cap = (u64)n + 64;
    r->index.v = PushArray(r->arena, FileRef, r->index_cap);
    for (u32 i = 0; i < n; i++, ent += INDEX_ENT) {
        FileRef *f = &r->index.v[i];
        u32 off = get32(ent + 20), len = get32(ent + 24);
        if ((u64)off + len > pbytes || !len) OS_Die(Str8Lit("index file is corrupt (bad path)"));
        f->size     = get64(ent);
        f->mtime_ns = get64(ent + 8);
        if (f->mtime_ns >= index_mtime) f->mtime_ns = 0;
        f->exec     = (get32(ent + 16) & 1) != 0;
        f->statfp   = get32(ent + 28);
        MemCopy(f->manifest.b, ent + 32, 32);
        MemCopy(f->content.b, ent + 64, 32);
        f->path     = Str8((u8*)paths + off, len);
        f->tracked  = b_true;
    }
    r->index.count = n;
    r->index_dirs = PushArrayNoZero(r->arena, IndexDir, (u64)nd + 1);
    r->index_dir_cap = (u64)nd + 1;
    for (u32 i = 0; i < nd; i++, dir += INDEX_DIR) {
        u32 off = get32(dir), len = get32(dir + 4);
        if ((u64)off + len > pbytes || !len) OS_Die(Str8Lit("index file is corrupt (bad path)"));
        r->index_dirs[i].prefix = Str8((u8*)paths + off, len);
        MemCopy(r->index_dirs[i].id.b, dir + 8, 32);
    }
    r->index_dir_count = nd;
}

/* the index file's identity: its trailer (a checksum of the rest), or a
 * hash of the whole file in the old text format; zero if there is none */
internal Hash index_id_of(String8 s) {
    Hash h = {0};
    if (s.size >= INDEX_HDR + 32 && MemMatch(s.str, INDEX_MAGIC3, 12)) MemCopy(h.b, s.str + s.size - 32, 32);
    else if (s.size) h = HashBytes(s);
    return h;
}

/* the same, of the file on disk now, reading only its ends when binary */
internal Hash index_disk_id(Repo *r) {
    ArenaTemp t = ScratchGet(0, 0);
    String8 path = index_path(t.arena, r);
    u64 size = OS_StatPath(path).size;
    Hash h = {0};
    u8 head[12];
    i32 fd = size >= INDEX_HDR + 32 ? OS_FileOpenRead(path) : -1;
    if (fd >= 0 && OS_FileReadAt(fd, head, 12, 0) && MemMatch(head, INDEX_MAGIC3, 12) && OS_FileReadAt(fd, h.b, 32, size - 32)) {
        /* binary: the trailer */
    } else {
        h = index_id_of(OS_FileRead(t.arena, path));
    }
    if (fd >= 0) OS_Close(fd);
    ScratchRelease(t);
    return h;
}

global b32 g_index_hold;
void Index_HoldForCommand(void) { g_index_hold = b_true; }

internal String8 index_lock_path(Arena *arena, Repo *r) { return Str8PathJoin(arena, r->dir, Str8Lit("index.lock")); }

/* .gyt/index.lock, waiting up to wait_ms for another process to finish */
internal b32 index_lock_take(Repo *r, u32 wait_ms) {
    if (r->index_locked) return b_true;
    ArenaTemp t = ScratchGet(0, 0);
    String8 path = index_lock_path(t.arena, r);
    i32 fd = -1;
    for (u32 waited = 0;; waited += 10) {
        fd = OS_FileCreateExclusive(path, 0644);
        if (fd >= 0 || waited >= wait_ms) break;
        OS_SleepMs(10);
    }
    if (fd >= 0) { OS_Close(fd); OS_RemoveOnExit(path); r->index_locked = b_true; }
    ScratchRelease(t);
    return fd >= 0;
}

void Index_Unlock(Repo *r) {
    if (!r->index_locked) return;
    ArenaTemp t = ScratchGet(0, 0);
    String8 path = index_lock_path(t.arena, r);
    OS_FileDelete(path);
    OS_KeepOnExit(path);
    r->index_locked = b_false;
    ScratchRelease(t);
}

internal void index_die_locked(Repo *r) {
    ArenaTemp t = ScratchGet(0, 0);
    OS_DieF("Unable to create '%.*s': File exists.\n\nAnother gyt process seems to be running in this repository. If it\n"
            "died, remove the file and try again.", Str8Expand(index_lock_path(t.arena, r)));
}

internal void index_die_changed(Repo *r, char const *what) {
    Index_Unlock(r);
    OS_DieF("the index was changed by another gyt process while this one ran; %s", what);
}

void Index_Lock(Repo *r) {
    if (r->index_locked) return;
    if (!index_lock_take(r, 1000)) index_die_locked(r);
    if (!r->index_loaded) Index_Load(r);
    else if (!HashMatch(index_disk_id(r), r->index_sum)) index_die_changed(r, "nothing was changed, run the command again");
}

void Index_Reread(Repo *r) {
    Index_Unlock(r);
    r->index_loaded = b_false;
    r->index_dirty = r->index_modified = b_false;
}

void Index_Load(Repo *r) {
    if (r->index_loaded) return;
    if (g_index_hold && !r->bare && !index_lock_take(r, 1000)) index_die_locked(r);
    r->index_loaded = b_true;
    String8 path = index_path(r->arena, r);
    /* racy entries, as in git: a file changed in the same timestamp tick
     * as the index was written can't be told apart by its stat info, so
     * stat info at or after the index file's own mtime isn't trusted */
    u64 index_mtime = OS_StatPath(path).mtime_ns;
    String8 s = OS_FileRead(r->arena, path);
    r->index.count = 0;
    r->index_dir_count = 0;
    r->index_tree_ok = b_false;
    r->index_sum = index_id_of(s);
    if (s.size >= 12 && MemMatch(s.str, INDEX_MAGIC3, 12)) index_load_binary(r, s, index_mtime);
    else index_load_text(r, s, index_mtime);
    if (!r->index.v) { r->index_cap = 64; r->index.v = PushArray(r->arena, FileRef, r->index_cap); }
    index_sort_check(r);
}

void Index_Save(Repo *r) {
    if (!r->index_dirty) return;
    if (!r->index_locked) {
        /* only stat info or cached trees changed: another process's
         * write wins, ours can wait for the next command */
        b32 refresh = !r->index_modified;
        if (!index_lock_take(r, refresh ? 0 : 1000)) {
            if (refresh) { r->index_dirty = b_false; return; }
            index_die_locked(r);
        }
        if (!HashMatch(index_disk_id(r), r->index_sum)) {
            if (refresh) { Index_Unlock(r); r->index_dirty = b_false; return; }
            index_die_changed(r, "nothing was saved, run the command again");
        }
    }
    Store_Durable(r);                             /* what the index names is on disk first */
    ArenaTemp scratch = ScratchGet(0, 0);
    u64 n = r->index.count, nd = 0, pbytes = 0;
    for (u64 i = 0; i < n; i++) pbytes += r->index.v[i].path.size;
    for (u64 i = 0; i < r->index_dir_count; i++) {
        if (!HashIsZero(r->index_dirs[i].id)) { nd++; pbytes += r->index_dirs[i].prefix.size; }
    }
    if (pbytes > 0xffffffffull || n > 0xffffffffull) OS_Die(Str8Lit("index too large"));
    u64 size = INDEX_HDR + n * INDEX_ENT + nd * INDEX_DIR + pbytes + 32;
    u8 *buf = (u8*)ArenaPushAligned(scratch.arena, size, 8);
    MemZero(buf, INDEX_HDR + n * INDEX_ENT + nd * INDEX_DIR);
    MemCopy(buf, INDEX_MAGIC3, 12);
    u8 *h = buf + 12;
    put32(h, r->index_tree_ok ? 1 : 0); put32(h + 4, (u32)n); put32(h + 8, (u32)nd); put32(h + 12, (u32)pbytes);
    if (r->index_tree_ok) MemCopy(h + 16, r->index_tree.b, 32);
    u8 *ent = buf + INDEX_HDR, *dir = ent + n * INDEX_ENT, *paths = dir + nd * INDEX_DIR;
    u32 off = 0;
    for (u64 i = 0; i < n; i++, ent += INDEX_ENT) {
        FileRef *f = &r->index.v[i];
        put64(ent, f->size);
        put64(ent + 8, f->mtime_ns);
        put32(ent + 16, f->exec ? 1 : 0);
        put32(ent + 20, off);
        put32(ent + 24, (u32)f->path.size);
        put32(ent + 28, f->mtime_ns ? f->statfp : 0);
        MemCopy(ent + 32, f->manifest.b, 32);
        MemCopy(ent + 64, f->content.b, 32);
        MemCopy(paths + off, f->path.str, f->path.size);
        off += (u32)f->path.size;
    }
    for (u64 i = 0; i < r->index_dir_count; i++) {
        IndexDir *d = &r->index_dirs[i];
        if (HashIsZero(d->id)) continue;
        put32(dir, off);
        put32(dir + 4, (u32)d->prefix.size);
        MemCopy(dir + 8, d->id.b, 32);
        MemCopy(paths + off, d->prefix.str, d->prefix.size);
        off += (u32)d->prefix.size;
        dir += INDEX_DIR;
    }
    Hash sum = HashBytes(Str8(buf, size - 32));
    MemCopy(buf + size - 32, sum.b, 32);
    if (!OS_FileWriteAtomic(index_path(scratch.arena, r), Str8(buf, size), 0644)) OS_Die(Str8Lit("unable to write index file"));
    ScratchRelease(scratch);
    r->index_sum = sum;
    r->index_dirty = r->index_modified = b_false;
    if (!g_index_hold) Index_Unlock(r);           /* a command that changes the index keeps it to the end */
}

/* ------------------------------------------------------------------ */
/* the cache-tree: tree ids of unchanged directories */

internal u64 dir_lower_bound(Repo *r, String8 prefix) {
    u64 lo = 0, hi = r->index_dir_count;
    while (lo < hi) {
        u64 mid = lo + (hi - lo) / 2;
        if (Str8Cmp(r->index_dirs[mid].prefix, prefix) < 0) lo = mid + 1; else hi = mid;
    }
    return lo;
}

/* an entry under `path` changed: its directories (and the root) no longer match a tree */
internal void dirs_invalidate(Repo *r, String8 path) {
    r->index_tree_ok = b_false;
    if (!r->index_dir_count) return;
    for (usize k = 0; k < path.size; k++) {
        if (path.str[k] != '/') continue;
        String8 prefix = Str8Prefix(path, k + 1);
        u64 i = dir_lower_bound(r, prefix);
        if (i < r->index_dir_count && Str8Match(r->index_dirs[i].prefix, prefix)) r->index_dirs[i].id = (Hash){0};
    }
}

void Index_ForgetTrees(Repo *r) {
    r->index_modified = b_true;
    r->index_tree_ok = b_false;
    r->index_dir_count = 0;
    r->index_dirty = b_true;
}

b32 Index_DirTree(Repo *r, String8 prefix, Hash *out) {
    u64 i = dir_lower_bound(r, prefix);
    if (i >= r->index_dir_count || !Str8Match(r->index_dirs[i].prefix, prefix) || HashIsZero(r->index_dirs[i].id)) return b_false;
    *out = r->index_dirs[i].id;
    return b_true;
}

/* the still-valid cached directories under `prefix` (itself included), in order */
u64 Index_DirsUnder(Repo *r, String8 prefix, IndexDir **first) {
    u64 i = dir_lower_bound(r, prefix), j = i;
    while (j < r->index_dir_count && Str8HasPrefix(r->index_dirs[j].prefix, prefix)) j++;
    *first = r->index_dirs + i;
    return j - i;
}

void Index_Put(Repo *r, FileRef f) {
    Index_Load(r);
    f.path    = Str8Copy(r->arena, f.path);
    f.tracked = b_true;
    f.ignored = b_false;
    u64 i = lower_bound(r->index, f.path);
    r->index_dirty = r->index_modified = b_true;
    dirs_invalidate(r, f.path);
    if (i < r->index.count && Str8Match(r->index.v[i].path, f.path)) { r->index.v[i] = f; return; }
    if (r->index.count == r->index_cap) {
        u64 cap = r->index_cap * 2 + 64;
        FileRef *v = PushArrayNoZero(r->arena, FileRef, cap);
        MemCopy(v, r->index.v, sizeof(FileRef) * r->index.count);
        r->index.v = v;
        r->index_cap = cap;
    }
    MemMove(&r->index.v[i + 1], &r->index.v[i], sizeof(FileRef) * (r->index.count - i));
    r->index.v[i] = f;
    r->index.count++;
}

void Index_Remove(Repo *r, String8 path) {
    Index_Load(r);
    u64 i = lower_bound(r->index, path);
    if (i >= r->index.count || !Str8Match(r->index.v[i].path, path)) return;
    MemMove(&r->index.v[i], &r->index.v[i + 1], sizeof(FileRef) * (r->index.count - i - 1));
    r->index.count--;
    r->index_dirty = r->index_modified = b_true;
    dirs_invalidate(r, path);
}

/* ------------------------------------------------------------------ */
/* working tree scan */

typedef struct ScanNode ScanNode;
struct ScanNode { ScanNode *next; FileRef f; FileRef *ix; };
typedef struct { ScanNode *first, *last; u64 count; b32 warned; } ScanList;

typedef struct { String8 name, key; OS_Kind kind; } ScanEntry;

internal int scanentry_cmp(void const *a, void const *b) {
    return Str8Cmp(((ScanEntry const*)a)->key, ((ScanEntry const*)b)->key);
}

/* The scan is two passes, like git's (whose "preload-index" stats on
 * several threads):
 *
 *   1. walk: read each directory, taking every entry's kind from the
 *      directory itself (no stat), and decide what to visit and keep;
 *   2. stat the files kept, on all cores.
 *
 * A single-threaded stat of each of 20,000 files was most of a `status`.
 * Entries are visited in the order their full paths sort in (a directory
 * sorts as "name/"), so the output is sorted with no global sort. */
internal void scan_dir(Repo *r, String8 rel, b32 parent_ignored, ScanOpts *o, ScanList *out) {
    ArenaTemp scratch = ScratchGet(&r->arena, 1);
    String8 abs = Str8PathJoin(scratch.arena, r->root, rel);
    OS_DirEntries de = OS_DirListKinds(scratch.arena, abs);
    ScanEntry *e = PushArrayNoZero(scratch.arena, ScanEntry, de.count + 1);
    u32 n = 0;
    for (u32 i = 0; i < de.count; i++) {
        String8 name = de.names[i];
        if (Str8Match(name, Str8Lit(".gyt")) || Str8Match(name, Str8Lit(".git"))) continue;
        if (Str8FindByte(name, '\n') != STR8_NOT_FOUND) continue;
        OS_Kind kind = (OS_Kind)de.kinds[i];
        if (kind == OS_Kind_None) kind = OS_StatPath(Str8PathJoin(scratch.arena, abs, name)).kind;   /* the filesystem didn't say */
        if (kind == OS_Kind_None) continue;
        e[n].name = name;
        e[n].kind = kind;
        e[n].key  = kind == OS_Kind_Dir ? Str8Cat2(scratch.arena, name, Str8Lit("/")) : name;
        n++;
    }
    qsort(e, n, sizeof(ScanEntry), scanentry_cmp);

    for (u32 i = 0; i < n; i++) {
        String8 child = Str8PathJoin(r->arena, rel, e[i].name);
        if (e[i].kind == OS_Kind_Dir) {
            b32 ign = parent_ignored || ignored_single(r, child, b_true);
            b32 tracked_inside = FileList_HasPrefix(r->index, Str8Cat2(scratch.arena, child, Str8Lit("/")));
            b32 wanted = !o->ps || Pathspec_MayMatchUnder(o->ps, child);
            if (!wanted) continue;
            if (tracked_inside || (o->untracked && (!ign || o->include_ignored))) scan_dir(r, child, ign, o, out);
        } else if (e[i].kind == OS_Kind_File) {
            FileRef *ix = FileList_Find(r->index, child);
            b32 ign = !ix && (parent_ignored || ignored_single(r, child, b_false));
            if (!ix && (!o->untracked || (ign && !o->include_ignored))) continue;
            if (o->ps && !Pathspec_Match(o->ps, child)) continue;
            ScanNode *sn = PushStruct(r->arena, ScanNode);
            sn->f.path    = child;
            sn->f.tracked = ix != 0;
            sn->f.ignored = ign;
            sn->ix        = ix;
            SLLQueuePush(out->first, out->last, sn);
            out->count++;
        } else if (!out->warned) {
            OS_EPrintF("warning: skipping '%.*s' (symlinks and special files are not tracked yet)\n", Str8Expand(child));
            out->warned = b_true;
        }
    }
    ScratchRelease(scratch);
}

FileList FileList_Tracked(Arena *arena, FileList work) {
    FileList l = {0};
    l.v = PushArrayNoZero(arena, FileRef, work.count + 1);
    for (u64 i = 0; i < work.count; i++) if (work.v[i].tracked) l.v[l.count++] = work.v[i];
    return l;
}

typedef struct { Repo *r; ScanNode **v; OS_Stat *st; u64 count, next; } StatJobs;

#define STAT_BATCH 64

internal void stat_worker(void *p) {
    StatJobs *j = (StatJobs*)p;
    u8 buf[4096];
    String8 root = j->r->root;
    for (;;) {
        u64 lo = __atomic_fetch_add(&j->next, STAT_BATCH, __ATOMIC_RELAXED);
        if (lo >= j->count) break;
        u64 hi = Min(lo + STAT_BATCH, j->count);
        for (u64 i = lo; i < hi; i++) {
            String8 rel = j->v[i]->f.path;
            if (root.size + 1 + rel.size <= sizeof(buf)) {
                MemCopy(buf, root.str, root.size);
                buf[root.size] = '/';
                MemCopy(buf + root.size + 1, rel.str, rel.size);
                j->st[i] = OS_StatPath(Str8(buf, root.size + 1 + rel.size));
            } else {
                ArenaTemp t = ScratchGet(0, 0);
                j->st[i] = OS_StatPath(Str8PathJoin(t.arena, root, rel));
                ScratchRelease(t);
            }
        }
    }
}

FileList Repo_ScanWorktree(Repo *r, ScanOpts opts) {
    Index_Load(r);
    ScanList sl = {0};
    scan_dir(r, Str8(0, 0), b_false, &opts, &sl);

    /* pass 2: stat what was kept */
    ArenaTemp t = ScratchGet(&r->arena, 1);
    StatJobs j = { r, PushArrayNoZero(t.arena, ScanNode*, sl.count + 1), PushArrayNoZero(t.arena, OS_Stat, sl.count + 1), 0, 0 };
    for (ScanNode *n = sl.first; n; n = n->next) j.v[j.count++] = n;
    u32 threads = (u32)Clamp(1, Min((u64)r->threads, j.count / 1024), 16);   /* threads only pay off on many files */
    if (threads > 1) OS_ParallelRun(threads, stat_worker, &j);
    else stat_worker(&j);

    FileList l = {0};
    l.v = PushArrayNoZero(r->arena, FileRef, sl.count + 1);
    for (u64 i = 0; i < j.count; i++) {
        OS_Stat st = j.st[i];
        if (st.kind != OS_Kind_File) continue;    /* gone, or changed kind, since it was listed */
        FileRef f = j.v[i]->f;
        FileRef *ix = j.v[i]->ix;
        f.size     = st.size;
        f.mtime_ns = st.mtime_ns;
        f.statfp   = st.fp;
        f.exec     = (st.mode & 0100) != 0;
        /* the index doubles as the stat cache; like git, ctime and the
         * inode count too, so a write that kept size and mtime (touch -r,
         * rsync -t) is still seen */
        if (ix && !r->no_stat_cache && ix->mtime_ns && ix->size == st.size && ix->mtime_ns == st.mtime_ns &&
            (!ix->statfp || r->check_stat_minimal || ix->statfp == st.fp)) {
            f.content  = ix->content;
            f.manifest = ix->manifest;
        }
        l.v[l.count++] = f;
    }
    ScratchRelease(t);
    for (u64 i = 1; i < l.count; i++) {
        if (Str8Cmp(l.v[i-1].path, l.v[i].path) > 0) { qsort(l.v, l.count, sizeof(FileRef), fileref_cmp); break; }
    }
    return l;
}

WorkState Repo_State(Repo *r, ScanOpts opts) {
    WorkState ws = {0};
    ws.r = r;
    Head h = Repo_Head(r);
    Index_Load(r);
    if (h.has_commit && opts.no_head) {
        ws.has_head = b_true;
    } else if (h.has_commit) {
        /* right after a commit the index is HEAD's tree: no need to read it */
        ArenaTemp t = ScratchGet(&r->arena, 1);
        Hash tree = Repo_ReadCommit(t.arena, r, h.commit).tree;
        ScratchRelease(t);
        if (r->index_tree_ok && HashMatch(tree, r->index_tree)) {
            ws.head.v = PushArrayNoZero(r->arena, FileRef, r->index.count + 1);
            for (u64 i = 0; i < r->index.count; i++) {
                FileRef f = r->index.v[i];
                f.mtime_ns = 0; f.tracked = b_false; f.ignored = b_false;
                ws.head.v[ws.head.count++] = f;
            }
        } else {
            ws.head = Repo_FlattenTree(r, tree);
        }
        ws.has_head = b_true;
    }
    ws.work = Repo_ScanWorktree(r, opts);

    /* tracked files whose stat changed: hash them, and if the content is
     * what the index has, refresh the index's stat info (git does this) */
    FileRef **todo = PushArrayNoZero(r->arena, FileRef*, ws.work.count + 1);
    u64 n = 0;
    for (u64 i = 0; i < ws.work.count; i++) {
        if (ws.work.v[i].tracked && HashIsZero(ws.work.v[i].content)) todo[n++] = &ws.work.v[i];
    }
    Repo_HashFiles(r, todo, n, b_false);
    for (u64 i = 0; i < n; i++) {
        FileRef *w = todo[i];
        FileRef *ix = FileList_Find(r->index, w->path);
        if (ix && HashMatch(ix->content, w->content)) {
            w->manifest = ix->manifest;
            if (ix->exec == w->exec) {
                ix->size = w->size;
                ix->mtime_ns = w->mtime_ns;
                ix->statfp = w->statfp;
                r->index_dirty = b_true;
            }
        }
    }
    ws.index = r->index;
    Index_Save(r);
    /* sparse checkout: tracked files outside the set aren't on disk on
     * purpose; to everything that compares, they are present and unchanged */
    if (Sparse_On(r)) {
        u64 extra = 0;
        for (u64 i = 0; i < ws.index.count; i++) extra += !Sparse_Includes(r, ws.index.v[i].path) && !FileList_Find(ws.work, ws.index.v[i].path);
        if (extra) {
            FileList all = { PushArrayNoZero(r->arena, FileRef, ws.work.count + extra + 1), 0 };
            u64 a = 0, b = 0;
            while (a < ws.work.count || b < ws.index.count) {
                FileRef *ix = b < ws.index.count ? &ws.index.v[b] : 0;
                if (ix && (Sparse_Includes(r, ix->path) || FileList_Find(ws.work, ix->path))) { b++; continue; }
                if (ix && (a == ws.work.count || Str8Cmp(ix->path, ws.work.v[a].path) < 0)) {
                    FileRef f = *ix;
                    f.tracked = b_true; f.ignored = b_false;
                    all.v[all.count++] = f;
                    b++;
                } else {
                    all.v[all.count++] = ws.work.v[a++];
                }
            }
            ws.work = all;
        }
    }
    return ws;
}
