#include "gyt.h"

/*
 * Output shared by every command: text is collected on an arena and written
 * once (so a pager sees it in one go), colored like git when stdout is a
 * terminal (color.ui = auto | always | never; NO_COLOR also turns it off).
 */

Out Out_Make(Arena *arena, Repo *r) {
    Out o = {0};
    o.arena = arena;
    String8 ui = Config_GetOr(arena, r, Str8Lit("color.ui"), Str8Lit("auto"));
    if (Str8Match(ui, Str8Lit("always")) || Str8Match(ui, Str8Lit("true"))) o.color = b_true;
    else if (Str8Match(ui, Str8Lit("never")) || Str8Match(ui, Str8Lit("false"))) o.color = b_false;
    else o.color = OS_IsTerminal(OS_STDOUT) && !OS_GetEnv(Str8Lit("NO_COLOR")).size;
    String8 vars[] = { Str8Lit("LC_ALL"), Str8Lit("LC_CTYPE"), Str8Lit("LANG") };
    for (u32 i = 0; i < ArrayCount(vars) && !o.utf8; i++) {
        String8 v = OS_GetEnv(vars[i]);
        if (!v.size) continue;
        for (usize k = 0; k + 3 <= v.size; k++) {
            if ((v.str[k] | 32) == 'u' && (v.str[k+1] | 32) == 't' && (v.str[k+2] | 32) == 'f') { o.utf8 = b_true; break; }
        }
        break;   /* the first one set decides */
    }
    return o;
}

void Out_Flush(Out *o) {
    OS_Print(Str8ListJoin(o->arena, &o->list, Str8Lit("")));
    MemZero(&o->list, sizeof(o->list));
}

char const *Out_Col(Out *o, char const *code) { return o->color ? code : ""; }

String8 Fmt_Bytes(Arena *arena, u64 n) {
    char const *u[] = { "B", "KiB", "MiB", "GiB", "TiB" };
    f64 v = (f64)n;
    u32 i = 0;
    while (v >= 1024.0 && i + 1 < ArrayCount(u)) { v /= 1024.0; i++; }
    return i == 0 ? Str8F(arena, "%llu B", (unsigned long long)n) : Str8F(arena, "%.1f %s", v, u[i]);
}

b32 Arg_Is(String8 arg, char const *s) { return Str8Match(arg, Str8C(s)); }

String8 Hash_Short(Arena *arena, Hash h) { return Str8Prefix(HashToHex(arena, h), 7); }

String8 Message_Subject(String8 msg) {
    usize nl = Str8FindByte(msg, '\n');
    return Str8Trim(nl == STR8_NOT_FOUND ? msg : Str8Prefix(msg, nl));
}

/* git's default date format: "Tue Dec 15 14:02:11 2026 +0100", in the
 * timezone recorded with the commit */
String8 Fmt_Date(Arena *arena, i64 t, i32 tz) {
    static char const *days[] = { "Thu", "Fri", "Sat", "Sun", "Mon", "Tue", "Wed" };   /* 1970-01-01 was a Thursday */
    static char const *months[] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
    i64 local = t + (i64)tz * 60;
    i64 days_since = local >= 0 ? local / 86400 : (local - 86399) / 86400;
    i64 secs = local - days_since * 86400;
    /* civil-from-days (Howard Hinnant) */
    i64 z = days_since + 719468;
    i64 era = (z >= 0 ? z : z - 146096) / 146097;
    i64 doe = z - era * 146097;
    i64 yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    i64 y = yoe + era * 400;
    i64 doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    i64 mp = (5 * doy + 2) / 153;
    i64 d = doy - (153 * mp + 2) / 5 + 1;
    i64 m = mp < 10 ? mp + 3 : mp - 9;
    if (m <= 2) y++;
    i32 atz = tz < 0 ? -tz : tz;
    return Str8F(arena, "%s %s %lld %02lld:%02lld:%02lld %lld %c%02d%02d",
                 days[((days_since % 7) + 7) % 7], months[m - 1], (long long)d,
                 (long long)(secs / 3600), (long long)(secs / 60 % 60), (long long)(secs % 60), (long long)y,
                 tz < 0 ? '-' : '+', atz / 60, atz % 60);
}

/* pager for long output on a terminal: GYT_PAGER, core.pager, PAGER, less */
void Out_StartPager(Arena *arena, Repo *r) {
    if (!OS_IsTerminal(OS_STDOUT)) return;
    String8 p = OS_GetEnv(Str8Lit("GYT_PAGER"));
    if (!p.size) p = Config_GetOr(arena, r, Str8Lit("core.pager"), OS_GetEnv(Str8Lit("PAGER")));
    if (!p.size) p = Str8Lit("less");
    OS_PagerStart(p);
}
