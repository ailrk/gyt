#define _GNU_SOURCE
#include "prop.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <ftw.h>

jmp_buf g_prop_jmp;
char    g_prop_msg[1024];

global i32  g_out_fd = 2;    /* report fd; stdout is sent to /dev/null */
global b32  g_in_case;
global i32  g_main_tid;

internal void out(char const *fmt, ...) {
    char buf[4096];
    va_list args;
    va_start(args, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    OS_WriteAll(g_out_fd, Str8(buf, Clamp(0, n, (int)sizeof(buf) - 1)));
}

void PropFailF(char const *file, int line, char const *fmt, ...) {
    int n = snprintf(g_prop_msg, sizeof(g_prop_msg), "%s:%d: ", file, line);
    va_list args;
    va_start(args, fmt);
    vsnprintf(g_prop_msg + n, sizeof(g_prop_msg) - (usize)n, fmt, args);
    va_end(args);
    longjmp(g_prop_jmp, 1);
}

/* gyt code calls OS_Die on errors; inside a case that is a failure */
internal void die_hook(String8 msg) {
    if (!g_in_case || (i32)OS_ThreadId() != g_main_tid) return;  /* workers: just exit */
    snprintf(g_prop_msg, sizeof(g_prop_msg), "OS_Die: %.*s", Str8Expand(msg));
    longjmp(g_prop_jmp, 1);
}

internal int rm_entry(char const *path, struct stat const *st, int flag, struct FTW *ftw) {
    Unused(st); Unused(flag); Unused(ftw);
    chmod(path, 0755);
    return remove(path);
}

internal void rm_rf(char const *path) { nftw(path, rm_entry, 64, FTW_DEPTH | FTW_PHYS); }

internal u64 env_u64(char const *name, u64 def) {
    char const *v = getenv(name);
    return v && *v ? strtoull(v, 0, 0) : def;
}

/* returns 1 if the case passed */
internal b32 run_case(PropDef const *p, u64 seed, u32 size, char const *root, Arena *arena) {
    static u64 counter;
    char tmp[4096];
    snprintf(tmp, sizeof(tmp), "%s/case%llu", root, (unsigned long long)counter++);
    mkdir(tmp, 0755);

    Rng rng = { seed };
    PropCtx ctx = { &rng, size, arena, Str8C(tmp) };
    ArenaClear(arena);

    b32 ok;
    g_in_case = b_true;
    if (setjmp(g_prop_jmp) == 0) {
        p->fn(&ctx);
        ok = b_true;
    } else {
        ok = b_false;
    }
    g_in_case = b_false;

    if (chdir(root) != 0) { out("cannot chdir back to %s\n", root); exit(2); }
    unsetenv("GYT_THREADS");
    unsetenv("GYT_NO_CACHE");
    rm_rf(tmp);
    return ok;
}

i32 PropRunAll(PropDef const *props, u32 count) {
    /* keep stdout for the code under test quiet; report on the real stdout */
    g_out_fd = dup(1);
    i32 devnull = open("/dev/null", O_WRONLY);
    dup2(devnull, 1);
    close(devnull);
    g_main_tid = (i32)OS_ThreadId();
    OS_SetDieHook(die_hook);

    u64 n         = env_u64("PROP_N", 100);
    u64 base_seed = env_u64("PROP_SEED", 0);
    u64 only_size = env_u64("PROP_SIZE", 0);
    char const *only = getenv("PROP_ONLY");
    b32 replay = base_seed != 0;
    if (!base_seed) base_seed = (u64)OS_TimeNs() ^ ((u64)getpid() << 32);

    char root[] = "/tmp/gyt-prop.XXXXXX";
    char const *tmpdir = getenv("TMPDIR");
    char rootbuf[4096];
    snprintf(rootbuf, sizeof(rootbuf), "%s/gyt-prop.XXXXXX", tmpdir && *tmpdir ? tmpdir : "/tmp");
    char *r = mkdtemp(rootbuf);
    if (!r) { r = mkdtemp(root); }
    if (!r) { out("cannot create temp dir\n"); return 2; }
    char rootabs[4096];
    if (!realpath(r, rootabs)) { out("realpath failed\n"); return 2; }

    Arena *arena = ArenaAlloc(GB(16));
    u32 failed = 0, ran = 0;
    for (u32 pi = 0; pi < count; pi++) {
        PropDef const *p = &props[pi];
        if (only && !strstr(p->name, only)) continue;
        ran++;
        u64 cases = p->cases ? p->cases : n;
        if (replay) cases = 1;
        u64 t0 = OS_TimeNs();
        b32 ok = b_true;
        for (u64 i = 0; i < cases && ok; i++) {
            /* case seed: derived from base seed + property + index, unless replaying */
            Rng mix = { base_seed ^ (0x51ed270b27ull * (pi + 1)) ^ (i * 0x2545f4914f6cdd1dull) };
            u64 seed = replay ? base_seed : (RngNext(&mix) | 1);
            u32 size = only_size ? (u32)only_size
                     : (u32)(cases > 1 ? 1 + i * 99 / (cases - 1) : 100);
            if (run_case(p, seed, size, rootabs, arena)) continue;

            ok = b_false;
            char first_msg[1024];
            snprintf(first_msg, sizeof(first_msg), "%s", g_prop_msg);
            u32 min_size = size;
            for (u32 s = 1; s < size; s++) {          /* shrink: smallest failing size */
                if (!run_case(p, seed, s, rootabs, arena)) { min_size = s; break; }
            }
            if (min_size != size) {
                /* rerun to get the message for the shrunk case */
                run_case(p, seed, min_size, rootabs, arena);
            } else {
                snprintf(g_prop_msg, sizeof(g_prop_msg), "%s", first_msg);
            }
            out("  FAIL %-28s case %llu/%llu, size %u (shrunk from %u)\n       %s\n"
                "       replay: PROP_SEED=%llu PROP_SIZE=%u PROP_ONLY=%s\n",
                p->name, (unsigned long long)i + 1, (unsigned long long)cases, min_size, size,
                g_prop_msg, (unsigned long long)seed, min_size, p->name);
        }
        if (ok) {
            out("  ok   %-28s %4llu cases  %7.1f ms\n", p->name, (unsigned long long)cases,
                (f64)(OS_TimeNs() - t0) / 1e6);
        } else {
            failed++;
        }
    }
    rm_rf(rootabs);
    out("%u/%u properties passed\n", ran - failed, ran);
    return failed ? 1 : 0;
}
