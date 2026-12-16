#include "gyt.h"

/*
 * git-style config files:
 *
 *   [user]
 *   	name = Ada
 *   [branch "main"]
 *   	remote = origin
 *
 * Keys are "section.name" or "section.subsection.name"; section and name
 * are case-insensitive, the subsection is not. Lookup order (last wins):
 * global (~/.gytconfig, or $GYT_CONFIG_GLOBAL), repo (.gyt/config), then
 * `-c key=value` from the command line.
 */

global String8List g_cli_config;   /* "key=value" from -c */

void Config_AddOverride(Arena *arena, String8 kv) { Str8ListPush(arena, &g_cli_config, kv); }

internal u8 lower(u8 c) { return (c >= 'A' && c <= 'Z') ? (u8)(c + 32) : c; }

/* canonical key: lowercase section and name, keep subsection */
internal String8 canon_key(Arena *arena, String8 key) {
    String8 k = Str8Copy(arena, key);
    usize first = Str8FindByte(k, '.'), last = Str8FindByteRev(k, '.');
    for (usize i = 0; i < k.size; i++) {
        if (i <= first || i > last || first == last) k.str[i] = lower(k.str[i]);
    }
    return k;
}

typedef struct { String8 key, value; } ConfigEntry;
typedef struct { ConfigEntry *v; u64 count; } ConfigList;

internal ConfigList config_parse(Arena *arena, String8 text) {
    ConfigList l = {0};
    u64 lines = 1;
    for (usize i = 0; i < text.size; i++) lines += text.str[i] == '\n';
    l.v = PushArrayNoZero(arena, ConfigEntry, lines);
    String8 section = Str8Lit("");
    while (text.size) {
        String8 line = Str8Trim(Str8Eat(&text, '\n'));
        if (!line.size || line.str[0] == '#' || line.str[0] == ';') continue;
        if (line.str[0] == '[') {
            usize close = Str8FindByte(line, ']');
            if (close == STR8_NOT_FOUND) continue;
            String8 inner = Str8Trim(Str8Substr(line, 1, close));
            usize q = Str8FindByte(inner, '"');
            if (q != STR8_NOT_FOUND) {     /* [section "sub"] */
                String8 sec = Str8Trim(Str8Prefix(inner, q));
                String8 sub = Str8Skip(inner, q + 1);
                usize q2 = Str8FindByteRev(sub, '"');
                if (q2 != STR8_NOT_FOUND) sub = Str8Prefix(sub, q2);
                section = Str8F(arena, "%.*s.%.*s", Str8Expand(sec), Str8Expand(sub));
            } else {
                section = Str8Copy(arena, inner);
            }
            continue;
        }
        usize eq = Str8FindByte(line, '=');
        String8 name  = Str8Trim(eq == STR8_NOT_FOUND ? line : Str8Prefix(line, eq));
        String8 value = eq == STR8_NOT_FOUND ? Str8Lit("true") : Str8Trim(Str8Skip(line, eq + 1));
        if (value.size >= 2 && value.str[0] == '"' && value.str[value.size - 1] == '"') value = Str8Substr(value, 1, value.size - 1);
        l.v[l.count].key   = canon_key(arena, Str8F(arena, "%.*s.%.*s", Str8Expand(section), Str8Expand(name)));
        l.v[l.count].value = Str8Copy(arena, value);
        l.count++;
    }
    return l;
}

String8 Config_GlobalPath(Arena *arena) {
    String8 p = OS_GetEnv(Str8Lit("GYT_CONFIG_GLOBAL"));
    if (p.size) return Str8Copy(arena, p);
    return Str8PathJoin(arena, OS_GetEnv(Str8Lit("HOME")), Str8Lit(".gytconfig"));
}

internal b32 lookup_in(Arena *arena, String8 path, String8 key, String8 *out) {
    if (!path.size) return b_false;
    ConfigList l = config_parse(arena, OS_FileRead(arena, path));
    b32 found = b_false;
    for (u64 i = 0; i < l.count; i++) if (Str8Match(l.v[i].key, key)) { *out = l.v[i].value; found = b_true; }
    return found;
}

/* repo may be null (outside a repository) */
b32 Config_Get(Arena *arena, Repo *r, String8 key, String8 *out) {
    key = canon_key(arena, key);
    b32 found = lookup_in(arena, Config_GlobalPath(arena), key, out);
    if (r) found |= lookup_in(arena, Str8PathJoin(arena, r->dir, Str8Lit("config")), key, out);
    for (String8Node *n = g_cli_config.first; n; n = n->next) {
        usize eq = Str8FindByte(n->string, '=');
        String8 k = canon_key(arena, eq == STR8_NOT_FOUND ? n->string : Str8Prefix(n->string, eq));
        if (Str8Match(k, key)) { *out = eq == STR8_NOT_FOUND ? Str8Lit("true") : Str8Skip(n->string, eq + 1); found = b_true; }
    }
    return found;
}

String8 Config_GetOr(Arena *arena, Repo *r, String8 key, String8 def) {
    String8 v;
    return Config_Get(arena, r, key, &v) ? v : def;
}

b32 Config_Bool(Arena *arena, Repo *r, String8 key, b32 def) {
    String8 v;
    if (!Config_Get(arena, r, key, &v)) return def;
    u8 c = v.size ? lower(v.str[0]) : 'f';
    return c == 't' || c == 'y' || c == '1' || (c == 'o' && v.size > 1 && lower(v.str[1]) == 'n');
}

/* canonical "section" or "section.sub" of a "[section]" / "[section "sub"]" line */
internal String8 header_section(Arena *arena, String8 line) {
    ConfigList l = config_parse(arena, Str8Cat2(arena, line, Str8Lit("\nx = 1")));
    return l.count ? Str8Chop(l.v[0].key, 2) : Str8Lit("");     /* drop ".x" */
}

/* Set (or with value.str == 0, remove) one key in a config file, keeping
 * everything else as written: the last occurrence is replaced in place, a
 * new key goes after its section's last line, a new section at the end. */
b32 Config_Set(Arena *arena, String8 path, String8 key, String8 value) {
    key = canon_key(arena, key);
    usize first = Str8FindByte(key, '.'), last = Str8FindByteRev(key, '.');
    if (first == STR8_NOT_FOUND || last == key.size - 1) return b_false;
    String8 section = Str8Prefix(key, last), name = Str8Skip(key, last + 1);
    String8 sub = first == last ? Str8Lit("") : Str8Substr(key, first + 1, last);
    String8 header = sub.size ? Str8F(arena, "[%.*s \"%.*s\"]", (int)first, (char*)key.str, Str8Expand(sub))
                              : Str8F(arena, "[%.*s]", Str8Expand(section));
    String8 entry = Str8F(arena, "\t%.*s = %.*s", Str8Expand(name), Str8Expand(value));

    String8 text = OS_FileRead(arena, path);
    u64 nlines = 2;
    for (usize i = 0; i < text.size; i++) nlines += text.str[i] == '\n';
    String8 *out = PushArrayNoZero(arena, String8, nlines + 2);
    u64 n = 0;
    i64 section_end = -1;          /* index in out of the section's last line */
    b32 in_section = b_false, done = b_false;
    for (String8 rest = text; rest.size;) {
        String8 line = Str8Eat(&rest, '\n'), t = Str8Trim(line);
        if (t.size && t.str[0] == '[') {
            in_section = Str8Match(header_section(arena, t), section);
        } else if (in_section && t.size && t.str[0] != '#' && t.str[0] != ';') {
            usize eq = Str8FindByte(t, '=');
            if (Str8Match(canon_key(arena, Str8Trim(eq == STR8_NOT_FOUND ? t : Str8Prefix(t, eq))), name)) {
                if (value.str && !done) { out[n++] = entry; section_end = (i64)n - 1; done = b_true; }
                continue;          /* drop the old line (and any duplicates) */
            }
        }
        out[n++] = line;
        if (in_section) section_end = (i64)n - 1;
    }
    if (value.str && !done) {
        if (section_end < 0) { out[n++] = header; out[n++] = entry; }
        else {
            MemMove(&out[section_end + 2], &out[section_end + 1], sizeof(String8) * (n - (u64)section_end - 1));
            out[section_end + 1] = entry;
            n++;
        }
    }
    String8List l = {0};
    for (u64 i = 0; i < n; i++) { Str8ListPush(arena, &l, out[i]); Str8ListPush(arena, &l, Str8Lit("\n")); }
    String8 dir = Str8PathDir(path);
    if (dir.size) OS_MkDirP(dir);
    return OS_FileWriteAtomic(path, Str8ListJoin(arena, &l, Str8Lit("")), 0644);
}

/* every entry, in file order, "key=value" (global then repo then -c) */
String8List Config_List(Arena *arena, Repo *r, b32 global_only, b32 local_only) {
    String8List out = {0};
    String8 paths[2] = { local_only ? Str8Lit("") : Config_GlobalPath(arena),
                         (r && !global_only) ? Str8PathJoin(arena, r->dir, Str8Lit("config")) : Str8Lit("") };
    for (u32 p = 0; p < 2; p++) {
        if (!paths[p].size) continue;
        ConfigList l = config_parse(arena, OS_FileRead(arena, paths[p]));
        for (u64 i = 0; i < l.count; i++) Str8ListPushF(arena, &out, "%.*s=%.*s", Str8Expand(l.v[i].key), Str8Expand(l.v[i].value));
    }
    if (!global_only && !local_only) for (String8Node *n = g_cli_config.first; n; n = n->next) Str8ListPush(arena, &out, n->string);
    return out;
}

/* "Name <email>" for author or committer; dies like git if unknown */
/* for reflogs: never dies, like git falls back on the system's idea of the user */
Ident Config_IdentSoft(Arena *arena, Repo *r) {
    String8 name  = OS_GetEnv(Str8Lit("GYT_COMMITTER_NAME"));
    String8 email = OS_GetEnv(Str8Lit("GYT_COMMITTER_EMAIL"));
    if (!name.size)  name  = Config_GetOr(arena, r, Str8Lit("user.name"), Str8Lit(""));
    if (!email.size) email = Config_GetOr(arena, r, Str8Lit("user.email"), Str8Lit(""));
    if (!name.size || !email.size) {
        String8 user = OS_GetEnv(Str8Lit("USER"));
        if (!user.size) user = Str8Lit("unknown");
        if (!name.size)  name  = user;
        if (!email.size) email = Str8F(arena, "%.*s@localhost", Str8Expand(user));
    }
    Ident id = { name, email, OS_TimeUnix(), 0 };
    id.tz = OS_TzOffsetMinutes(id.time);
    return id;
}

Ident Config_Ident(Arena *arena, Repo *r, b32 committer) {
    Ident id = {0};
    String8 env_name  = OS_GetEnv(committer ? Str8Lit("GYT_COMMITTER_NAME")  : Str8Lit("GYT_AUTHOR_NAME"));
    String8 env_email = OS_GetEnv(committer ? Str8Lit("GYT_COMMITTER_EMAIL") : Str8Lit("GYT_AUTHOR_EMAIL"));
    String8 env_date  = OS_GetEnv(committer ? Str8Lit("GYT_COMMITTER_DATE")  : Str8Lit("GYT_AUTHOR_DATE"));
    String8 name  = env_name.size  ? env_name  : Config_GetOr(arena, r, Str8Lit("user.name"), Str8Lit(""));
    String8 email = env_email.size ? env_email : Config_GetOr(arena, r, Str8Lit("user.email"), Str8Lit(""));
    if (!name.size || !email.size) {
        OS_EPrintF("Author identity unknown\n\n*** Please tell me who you are.\n\nRun\n\n"
                   "  gyt config --global user.email \"you@example.com\"\n"
                   "  gyt config --global user.name \"Your Name\"\n\n"
                   "to set your account's default identity.\n"
                   "Omit --global to set the identity only in this repository.\n\n");
        OS_Die(name.size ? Str8Lit("unable to auto-detect email address") : Str8Lit("empty ident name not allowed"));
    }
    id.name  = name;
    id.email = email;
    id.time  = OS_TimeUnix();
    if (env_date.size) {                       /* "<unix>" or "@<unix> <tz>" or "<unix> <tz>" */
        String8 d = env_date;
        if (d.str[0] == '@') d = Str8Skip(d, 1);
        id.time = Str8ToI64(Str8Eat(&d, ' '));
        if (d.size) {
            i32 sign = d.str[0] == '-' ? -1 : 1;
            u64 hhmm = Str8ToU64(Str8Skip(d, 1), 10);
            id.tz = sign * (i32)((hhmm / 100) * 60 + hhmm % 100);
            return id;
        }
    }
    id.tz = OS_TzOffsetMinutes(id.time);
    return id;
}
