#ifndef OS_H
#define OS_H

#include "../base/base_types.h"
#include "../base/base_arena.h"
#include "../base/base_string.h"

#define OS_STDIN  0
#define OS_STDOUT 1
#define OS_STDERR 2

typedef enum {
    OS_Kind_None = 0,   /* does not exist */
    OS_Kind_File,
    OS_Kind_Dir,
    OS_Kind_Other,      /* symlink, fifo, device... */
} OS_Kind;

typedef struct {
    OS_Kind kind;
    u64     size;
    u64     mtime_ns;
    u32     mode;       /* permission bits */
    u32     fp;         /* ctime and inode, mixed (never 0): changes when a write keeps size and mtime */
} OS_Stat;

/* read-only view of a whole file; size 0 files have data.str == 0 */
typedef struct {
    String8 data;
    b32     ok;
} OS_Map;

/* raw I/O */
void    OS_WriteAll(i32 fd, String8 s);
void    OS_Print(String8 s);                       /* stdout */
void    OS_Die(String8 msg) __attribute__((noreturn));
void    OS_DieF(char const *fmt, ...) __attribute__((noreturn, format(printf, 1, 2)));
void    OS_ErrorF(char const *fmt, ...) __attribute__((format(printf, 1, 2)));   /* "error: ..." */
void    OS_EPrintF(char const *fmt, ...) __attribute__((format(printf, 1, 2)));  /* plain stderr */
/* called with the message before OS_Die exits; tests use it to turn a die
 * into a failed case instead of killing the run */
typedef void OS_DieHook(String8 msg);
void    OS_SetDieHook(OS_DieHook *hook);
void    OS_RemoveOnExit(String8 path);   /* lock files: removed on exit, die or a fatal signal */
void    OS_KeepOnExit(String8 path);     /* forget it (it was removed or renamed normally) */
void    OS_ExitCleanup(void);            /* main, before returning */
typedef void OS_ExitFn(void *ctx);
void    OS_OnExit(OS_ExitFn *fn, void *ctx);        /* run on exit or die (not on signals); at most 8 */
void    OS_OnExitCancel(OS_ExitFn *fn, void *ctx);
void    OS_PrintF(char const *fmt, ...) __attribute__((format(printf, 1, 2)));

/* files */
OS_Stat OS_StatPath(String8 path);                 /* does not follow symlinks */
String8 OS_FileRead(Arena *arena, String8 path);   /* empty on error */
String8 OS_FileReadPrefix(Arena *arena, String8 path, usize n);  /* first n bytes (fewer at EOF) */
OS_Map  OS_FileMap(String8 path);
void    OS_FileUnmap(OS_Map m);
b32     OS_FileWriteAtomic(String8 path, String8 data, u32 mode); /* tmp + rename (+ fsync, see below) */
/* durability: with OS_SetFsync(on), OS_FileWriteAtomic flushes the file
 * before the rename and the directory after it, so a crash leaves the old
 * file or the complete new one, never an empty one */
void    OS_SetFsync(b32 on);
b32     OS_FsyncOn(void);
b32     OS_FileSync(i32 fd);                       /* data (and size) to disk */
b32     OS_PathSync(String8 path);                 /* a file or directory, by name */
b32     OS_SyncFS(String8 path);                   /* everything on that filesystem (syncfs) */
/* a batch (an operation that writes many small files in steps, like a
 * rebase): until End, OS_FileWriteAtomic doesn't flush, it remembers the
 * file; End (also called by OS_Die) calls hook(ctx) for the caller's own
 * files, then flushes the remembered files and their directories */
typedef void OS_SyncHook(void *ctx);
void    OS_SyncBatchBegin(OS_SyncHook *hook, void *ctx);
b32     OS_SyncBatchActive(void);
void    OS_SyncBatchEnd(void);
void    OS_SyncPaths(String8 *paths, u64 count, u32 threads);   /* flush each, several at once */
b32     OS_FileAppend(String8 path, String8 data);                /* creates it; one write (O_APPEND) */
i32     OS_FileCreate(String8 path, u32 mode);     /* O_TRUNC; -1 on error */
i32     OS_FileCreateExclusive(String8 path, u32 mode); /* fails if it exists (lock files); -1 on error */
void    OS_Touch(String8 path);                 /* mtime := now */
i32     OS_FileOpenRead(String8 path);          /* -1 on error */
void    OS_Close(i32 fd);
b32     OS_FileWriteAt(i32 fd, String8 data, u64 offset);   /* pwrite, safe across threads */
b32     OS_FileReadAt(i32 fd, void *buf, u64 size, u64 offset);   /* pread, all or nothing */
b32     OS_FileResize(i32 fd, u64 size);
b32     OS_Rename(String8 from, String8 to);
void    OS_FileDelete(String8 path);
void    OS_Chmod(String8 path, u32 mode);

/* directories */
void    OS_MkDir(String8 path);                    /* ignores EEXIST */
void    OS_MkDirP(String8 path);                   /* with parents */
b32     OS_RmDir(String8 path);                    /* only if empty */
/* direct children names (not paths), excluding . and .. */
typedef struct { String8 *names; u32 count; } OS_NameList;
OS_NameList OS_DirList(Arena *arena, String8 dir);
/* names with their kind as the directory reports it (d_type; no stat per
 * entry). OS_Kind_None where the filesystem doesn't say: stat those. */
typedef struct { String8 *names; u8 *kinds; u32 count; } OS_DirEntries;
OS_DirEntries OS_DirListKinds(Arena *arena, String8 dir);

/* memory */
void   *OS_MemReserve(usize size);
void    OS_MemRelease(void *ptr, usize size);

/* threads: run fn(ctx) on `count` threads (the caller is one of them) and
 * wait for all. Workers pull work themselves, e.g. with AtomicFetchAdd on
 * an index in ctx. */
typedef void OS_ThreadFn(void *ctx);
void    OS_ParallelRun(u32 count, OS_ThreadFn *fn, void *ctx);
u32     OS_CoreCount(void);

/* a mutex with a condition variable, for producer/consumer queues between
 * the threads of OS_ParallelRun */
typedef struct OS_Sync OS_Sync;
OS_Sync *OS_SyncAlloc(void);
void    OS_SyncFree(OS_Sync *s);
void    OS_SyncLock(OS_Sync *s);
void    OS_SyncUnlock(OS_Sync *s);
void    OS_SyncWait(OS_Sync *s);       /* with the lock held: release, sleep until woken, relock */
void    OS_SyncWakeAll(OS_Sync *s);
/* several conditions on one lock, so a hand-off wakes only who waits for it */
#define OS_SYNC_CONDS 2
void    OS_SyncWaitOn(OS_Sync *s, u32 cond);
void    OS_SyncWakeOne(OS_Sync *s, u32 cond);
void    OS_SyncWakeAllOn(OS_Sync *s, u32 cond);

/* CPU features for picking hardware backends (detection is OS-specific on ARM) */
typedef enum {
    OS_Cpu_X86_SSE41,
    OS_Cpu_X86_SHA,       /* SHA-NI */
    OS_Cpu_X86_AVX2,      /* includes the OS saving YMM state */
    OS_Cpu_ARM_SHA2,
} OS_CpuFeature;
b32 OS_CpuHas(OS_CpuFeature f);

/* what the machine looks like, for choosing threads and batch sizes */
typedef struct {
    u32         cores;          /* usable (affinity), not just installed */
    u64         ram_total;
    u64         ram_available;
    u32         page_size;
    char const *arch;
} OS_SysInfo;
OS_SysInfo OS_GetSysInfo(void);

typedef enum { OS_Storage_Unknown, OS_Storage_Solid, OS_Storage_Rotational, OS_Storage_Memory } OS_StorageKind;
OS_StorageKind OS_StorageOf(String8 path);   /* the device holding path */
u32     OS_ThreadId(void);

/* processes */
i32     OS_RunShell(String8 cmd, String8 arg);    /* sh -c 'cmd "$@"' arg; waits; exit code */
typedef struct { i64 pid; i32 to_child; i32 from_child; } OS_Child;   /* fds; pid 0 = failed */
OS_Child OS_SpawnPiped(String8 *argv, u32 argc);  /* argv[0] looked up in PATH; stderr inherited */
i64     OS_SpawnWithStdio(String8 *argv, u32 argc, i32 stdin_fd, i32 stdout_fd); /* returns pid, 0 = failed */
i32     OS_ChildWait(i64 pid);                    /* exit code */
void    OS_ReapChildren(void);                    /* don't keep zombies of children nobody waits for */
String8 OS_SelfExe(Arena *arena);                 /* path of the running binary */
void    OS_IgnoreSigpipe(void);                   /* a closed peer should be an error, not death */

/* streams (pipes and sockets) */
isize   OS_ReadSome(i32 fd, void *buf, usize size);   /* <= 0 on EOF / error */
b32     OS_WriteFull(i32 fd, String8 s);

/* tcp */
i32     OS_TcpListen(String8 host, u16 port);     /* listening fd or -1 */
i32     OS_TcpAccept(i32 listen_fd, String8 *peer_out, Arena *arena);
i32     OS_TcpConnect(String8 host, u16 port);    /* fd or -1 */
void    OS_PagerStart(String8 cmd);               /* stdout -> pager until OS_PagerFinish */
void    OS_PagerFinish(void);

/* misc */
i32     OS_TzOffsetMinutes(i64 unix_time);
b32     OS_ChDir(String8 path);
String8 OS_GetEnv(String8 name);                   /* empty if unset */
void    OS_SetEnv(String8 name, String8 value);
String8 OS_GetCwd(Arena *arena);
i64     OS_TimeUnix(void);
u64     OS_TimeUnixNs(void);                       /* wall clock, ns */
u64     OS_TimeNs(void);                           /* monotonic */
void    OS_SleepMs(u32 ms);
i32     OS_GetPid(void);
b32     OS_ProcessAlive(i32 pid);                  /* a process with this id exists */
b32     OS_IsTerminal(i32 fd);
void    OS_Exit(i32 code) __attribute__((noreturn));

#endif /* OS_H */
