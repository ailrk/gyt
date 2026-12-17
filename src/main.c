#include "base/base_types.h"
#include "base/base_arena.h"
#include "base/base_string.h"
#include "os/os.h"
#include "gyt/gyt.h"

#define GYT_VERSION "0.2.0"

typedef struct {
    char const *name;
    CmdFn      *fn;
    char const *group;
    char const *help;
    char const *bundle;   /* short options taking a value ("-qm msg" splits like git); 0 = don't split */
} CmdEntry;

global CmdEntry const g_cmds[] = {
    { "init",         Cmd_Init,        "start a working area",              "Create an empty Gyt repository or reinitialize an existing one", "b" },
    { "add",          Cmd_Add,         "work on the current change",        "Add file contents to the index", "" },
    { "mv",           Cmd_Mv,          "work on the current change",        "Move or rename a file, a directory, or a symlink", "" },
    { "restore",      Cmd_Restore,     "work on the current change",        "Restore working tree files", "s" },
    { "rm",           Cmd_Rm,          "work on the current change",        "Remove files from the working tree and from the index", "" },
    { "sparse-checkout", Cmd_SparseCheckout, "work on the current change",  "Reduce your working tree to a subset of tracked files", 0 },
    { "stash",        Cmd_Stash,       "work on the current change",        "Stash the changes in a dirty working directory away", "m" },
    { "diff",         Cmd_Diff,        "examine the history and state",     "Show changes between commits, commit and working tree, etc", "" },
    { "log",          Cmd_Log,         "examine the history and state",     "Show commit logs", 0 },
    { "show",         Cmd_Show,        "examine the history and state",     "Show various types of objects", "" },
    { "status",       Cmd_Status,      "examine the history and state",     "Show the working tree status", 0 },
    { "branch",       Cmd_Branch,      "grow, mark and tweak your common history", "List, create, or delete branches", "" },
    { "commit",       Cmd_Commit,      "grow, mark and tweak your common history", "Record changes to the repository", "mFC" },
    { "merge",        Cmd_Merge,       "grow, mark and tweak your common history", "Join two development histories together", "m" },
    { "cherry-pick",  Cmd_CherryPick,  "grow, mark and tweak your common history", "Apply the changes introduced by some existing commits", "" },
    { "revert",       Cmd_Revert,      "grow, mark and tweak your common history", "Revert some existing commits", "" },
    { "rebase",       Cmd_Rebase,      "grow, mark and tweak your common history", "Reapply commits on top of another base tip", "" },
    { "reset",        Cmd_Reset,       "grow, mark and tweak your common history", "Reset current HEAD to the specified state", "" },
    { "switch",       Cmd_Switch,      "grow, mark and tweak your common history", "Switch branches", "cC" },
    { "checkout",     Cmd_Checkout,    "grow, mark and tweak your common history", "Switch branches or restore working tree files", "bB" },
    { "tag",          Cmd_Tag,         "grow, mark and tweak your common history", "Create, list, delete tags", "" },
    { "clone",        Cmd_Clone,       "collaborate",                       "Clone a repository into a new directory", "b" },
    { "fetch",        Cmd_Fetch,       "collaborate",                       "Download objects and refs from another repository", "" },
    { "pull",         Cmd_Pull,        "collaborate",                       "Fetch from and integrate with another repository", "" },
    { "push",         Cmd_Push,        "collaborate",                       "Update remote refs along with associated objects", "" },
    { "remote",       Cmd_Remote,      "collaborate",                       "Manage set of tracked repositories", 0 },
    { "ls-remote",    Cmd_LsRemote,    "collaborate",                       "List references in a remote repository", "" },
    { "lock",         Cmd_Lock,        "collaborate",                       "Lock files on the remote so others can't change them", 0 },
    { "unlock",       Cmd_Unlock,      "collaborate",                       "Release file locks", 0 },
    { "locks",        Cmd_Locks,       "collaborate",                       "List file locks", 0 },
    { "serve",        Cmd_Serve,       "collaborate",                       "Serve a repository on stdin/stdout (for ssh)", 0 },
    { "http-backend", Cmd_HttpBackend, "collaborate",                       "Serve repositories over HTTP (CGI, or raw HTTP with --stdio)", 0 },
    { "daemon",       Cmd_Daemon,      "collaborate",                       "A really simple server for gyt repositories", 0 },
    { "config",       Cmd_Config,      "low-level commands",                "Get and set repository or global options", "" },
    { "rev-parse",    Cmd_RevParse,    "low-level commands",                "Pick out and massage parameters", 0 },
    { "reflog",       Cmd_Reflog,      "low-level commands",                "Show where HEAD and branches have been", 0 },
    { "cat-file",     Cmd_CatFile,     "low-level commands",                "Provide contents or details of repository objects", "" },
    { "ls-files",     Cmd_LsFiles,     "low-level commands",                "Show information about files in the index and the working tree", "" },
    { "ls-tree",      Cmd_LsTree,      "low-level commands",                "List the contents of a tree object", "" },
    { "hash-object",  Cmd_HashObject,  "low-level commands",                "Compute object ID and optionally store it", "" },
    { "check-ignore", Cmd_CheckIgnore, "low-level commands",                "Debug gitignore / exclude files", "" },
    { "check-attr",   Cmd_CheckAttr,   "low-level commands",                "Display gitattributes information", 0 },
    { "fsck",         Cmd_Fsck,        "gyt extras",                        "Verify the connectivity and validity of the objects", 0 },
    { "gc",           Cmd_Gc,          "gyt extras",                        "Pack objects and remove unreachable ones", 0 },
    { "stats",        Cmd_Stats,       "gyt extras",                        "Storage and dedup numbers", 0 },
    { "sysinfo",      Cmd_Sysinfo,     "gyt extras",                        "Detected hardware, chosen backends and their speed", 0 },
    { "chunk",        Cmd_Chunk,       "gyt extras",                        "Compare chunkers on your own files, no repository needed", 0 },
};

internal void usage(void) {
    OS_Print(Str8Lit("usage: gyt [-v | --version] [-h | --help] [-C <path>] [-c <name>=<value>]\n"
                     "           [-p | --paginate | -P | --no-pager] <command> [<args>]\n\n"
                     "These are common Gyt commands used in various situations:\n"));
    char const *group = 0;
    for (u32 i = 0; i < ArrayCount(g_cmds); i++) {
        if (!group || !Str8Match(Str8C(group), Str8C(g_cmds[i].group))) {
            group = g_cmds[i].group;
            OS_PrintF("\n%s\n", group);
        }
        OS_PrintF("   %-12s %s\n", g_cmds[i].name, g_cmds[i].help);
    }
    OS_Print(Str8Lit("\nEnvironment: GYT_AUTHOR_NAME/EMAIL/DATE, GYT_COMMITTER_*, GYT_EDITOR, GYT_PAGER,\n"
                     "GYT_CONFIG_GLOBAL, GYT_THREADS, GYT_IO_THREADS, GYT_SHA, GYT_CDC_SIMD, GYT_CHUNKER,\n"
                     "GYT_PACK, GYT_HTTP, GYT_CURL\n"));
}

internal CmdEntry const *find_cmd(String8 name) {
    for (u32 i = 0; i < ArrayCount(g_cmds); i++) if (Str8Match(name, Str8C(g_cmds[i].name))) return &g_cmds[i];
    return 0;
}

int main(int argc, char **argv) {
    Arena *arena = ArenaAlloc(GB(16));  /* virtual; the whole run lives here */
    OS_IgnoreSigpipe();
    String8 sha = OS_GetEnv(Str8Lit("GYT_SHA"));
    if (!HashUse(sha)) OS_DieF("GYT_SHA=%.*s: no such SHA-256 backend on this CPU (see gyt sysinfo)", Str8Expand(sha));
    String8 simd = OS_GetEnv(Str8Lit("GYT_CDC_SIMD"));
    if (!CDC_UseBackend(Str8CStr(arena, simd))) OS_DieF("GYT_CDC_SIMD=%.*s: not available on this CPU", Str8Expand(simd));

    /* global options, like git's */
    i32 i = 1;
    for (; i < argc; i++) {
        String8 a = Str8C(argv[i]);
        if (Str8Match(a, Str8Lit("-C")) && i + 1 < argc) {
            if (!OS_ChDir(Str8C(argv[++i]))) OS_DieF("cannot change to '%s': No such file or directory", argv[i]);
        } else if (Str8Match(a, Str8Lit("-c")) && i + 1 < argc) {
            Config_AddOverride(arena, Str8C(argv[++i]));
        } else if (Str8Match(a, Str8Lit("--no-pager")) || Str8Match(a, Str8Lit("-P"))) {
            OS_SetEnv(Str8Lit("GYT_PAGER"), Str8Lit("cat"));
        } else if (Str8Match(a, Str8Lit("-p")) || Str8Match(a, Str8Lit("--paginate"))) {
            /* paging is automatic on a terminal */
        } else if (Str8Match(a, Str8Lit("-v")) || Str8Match(a, Str8Lit("--version"))) {
            OS_Print(Str8Lit("gyt version " GYT_VERSION "\n"));
            return 0;
        } else if (Str8Match(a, Str8Lit("-h")) || Str8Match(a, Str8Lit("--help"))) {
            usage();
            return 0;
        } else {
            break;
        }
    }
    if (i >= argc) { usage(); return 1; }

    String8 name = Str8C(argv[i]);
    if (Str8Match(name, Str8Lit("help"))) {
        CmdEntry const *c = i + 1 < argc ? find_cmd(Str8C(argv[i + 1])) : 0;
        if (c) OS_PrintF("gyt %s: %s\n", c->name, c->help); else usage();
        return 0;
    }
    if (Str8Match(name, Str8Lit("version"))) { OS_Print(Str8Lit("gyt version " GYT_VERSION "\n")); return 0; }
    CmdEntry const *cmd = find_cmd(name);
    if (!cmd) {
        OS_EPrintF("gyt: '%.*s' is not a gyt command. See 'gyt --help'.\n", Str8Expand(name));
        return 1;
    }
    /* split bundled short options like git's parse-options: "-qm msg" -> -q -m msg */
    u32 cap = 0;
    for (i32 k = i + 1; k < argc; k++) cap += (u32)Str8C(argv[k]).size + 1;
    String8 *args = PushArray(arena, String8, cap + 1);
    u32 count = 0;
    b32 dashes = b_false;
    for (i32 k = i + 1; k < argc; k++) {
        String8 a = Str8C(argv[k]);
        if (Str8Match(a, Str8Lit("--"))) dashes = b_true;
        b32 bundle = cmd->bundle && !dashes && a.size > 2 && a.str[0] == '-' && a.str[1] != '-' &&
                     ((a.str[1] | 32) >= 'a' && (a.str[1] | 32) <= 'z');
        if (!bundle) { args[count++] = a; continue; }
        for (usize c = 1; c < a.size; c++) {
            args[count++] = Str8F(arena, "-%c", a.str[c]);
            if (Str8FindByte(Str8C(cmd->bundle), a.str[c]) != STR8_NOT_FOUND) {
                if (c + 1 < a.size) args[count++] = Str8Skip(a, c + 1);
                break;
            }
        }
    }
    Repo_SetReflogDefault(Str8C(cmd->name));
    /* commands that change the index hold .gyt/index.lock from their first
     * read of it to the end, as git's do: a status running meanwhile then
     * skips its own (optional) write instead of racing them */
    static char const *writers[] = { "add", "rm", "mv", "commit", "restore", "reset", "checkout", "switch", "merge",
                                     "stash", "rebase", "cherry-pick", "revert", "sparse-checkout", "clone", "pull" };
    for (u32 w = 0; w < ArrayCount(writers); w++) if (Str8Match(name, Str8C(writers[w]))) Index_HoldForCommand();
    i32 rc = cmd->fn(arena, args, count);
    OS_ExitCleanup();
    OS_SyncBatchEnd();
    OS_PagerFinish();
    return rc;
}
