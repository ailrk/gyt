#include "base/base_types.h"
#include "base/base_arena.h"
#include "base/base_string.h"
#include "os/os.h"
#include "gyt/gyt.h"

typedef i32 (*CmdFn)(Arena *arena, String8 *args, u32 count);

typedef struct {
    char const *name;
    CmdFn       fn;
    char const *help;
} CmdEntry;

global CmdEntry const g_cmds[] = {
    { "init",     Cmd_Init,     "[path]                    create a repository" },
    { "commit",   Cmd_Commit,   "-m <msg>                  snapshot the working tree" },
    { "status",   Cmd_Status,   "                          added / modified / deleted files" },
    { "diff",     Cmd_Diff,     "[rev [rev]] [--stat] [--hex] [--summary] [-- path...]  show changes" },
    { "log",      Cmd_Log,      "[-n N] [rev]              first-parent history" },
    { "branch",   Cmd_Branch,   "[name]                    list branches, or create one at HEAD" },
    { "checkout", Cmd_Checkout, "[-f] [-b] <branch|rev>    switch the working tree" },
    { "stats",    Cmd_Stats,    "                          storage and dedup numbers" },
    { "sysinfo",  Cmd_Sysinfo,  "                          detected hardware, chosen backends, speeds" },
    { "cat",      Cmd_Cat,      "<hash|rev>                print a stored object" },
    { "chunk",    Cmd_Chunk,    "[--all|--algo X] <f> [<f2>] compare chunkers on your files" },
};

internal void usage(void) {
    OS_Print(Str8Lit("gyt - version control for binary content\n\nusage: gyt <command> [args]\n\n"));
    for (u32 i = 0; i < ArrayCount(g_cmds); i++) {
        OS_PrintF("  %-9s %s\n", g_cmds[i].name, g_cmds[i].help);
    }
    OS_Print(Str8Lit("\nrevs: HEAD, <branch>, <hash prefix>, each with optional ~N\n"
                     "env:  GYT_AUTHOR (commit author), GYT_NO_CACHE=1 (ignore stat cache),\n"
                     "      GYT_THREADS=N, GYT_IO_THREADS=N (default: from the machine), GYT_SHA=<backend>\n"));
}

int main(int argc, char **argv) {
    Arena *arena = ArenaAlloc(GB(16));  /* virtual; the whole run lives here */
    String8 sha = OS_GetEnv(Str8Lit("GYT_SHA"));
    if (!HashUse(sha)) OS_DieF("GYT_SHA=%.*s: no such SHA-256 backend on this CPU (see gyt sysinfo)", Str8Expand(sha));
    String8 simd = OS_GetEnv(Str8Lit("GYT_CDC_SIMD"));
    if (!CDC_UseBackend((char*)Str8CStr(arena, simd))) OS_DieF("GYT_CDC_SIMD=%.*s: not available on this CPU", Str8Expand(simd));

    if (argc < 2 || Str8Match(Str8C(argv[1]), Str8Lit("-h")) || Str8Match(Str8C(argv[1]), Str8Lit("--help"))) {
        usage();
        return argc < 2 ? 1 : 0;
    }

    u32 count = (u32)(argc - 2);
    String8 *args = PushArray(arena, String8, count + 1);
    for (u32 i = 0; i < count; i++) args[i] = Str8C(argv[i + 2]);

    String8 name = Str8C(argv[1]);
    for (u32 i = 0; i < ArrayCount(g_cmds); i++) {
        if (Str8Match(name, Str8C(g_cmds[i].name))) return g_cmds[i].fn(arena, args, count);
    }
    OS_PrintF("gyt: unknown command '%.*s'\n\n", Str8Expand(name));
    usage();
    return 1;
}
