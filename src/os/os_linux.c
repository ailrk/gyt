#define _GNU_SOURCE
#include "os.h"

#include <unistd.h>
#include <fcntl.h>
#include <dirent.h>
#include <errno.h>
#include <stdlib.h>
#include <time.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <signal.h>
#include <string.h>
#include <sys/socket.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <pthread.h>
#include <sched.h>
#include <sys/sysinfo.h>
#if defined(__x86_64__)
#include <cpuid.h>
#endif
#if defined(__aarch64__)
#include <sys/auxv.h>
#ifndef HWCAP_SHA2
#define HWCAP_SHA2 (1 << 6)
#endif
#endif
#include <sys/sysmacros.h>
#include <sys/vfs.h>
#include <stdarg.h>
#include <stdio.h>   /* vsnprintf only */

/* the OS wants NUL-terminated paths; build them on scratch */
#define WithCPath(var, path, body) do {                         \
        ArenaTemp scratch_ = ScratchGet(0, 0);                  \
        char *var = Str8CStr(scratch_.arena, (path));           \
        body;                                                   \
        ScratchRelease(scratch_);                               \
    } while (0)

void OS_WriteAll(i32 fd, String8 s) {
    usize written = 0;
    while (written < s.size) {
        isize n = write(fd, s.str + written, s.size - written);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        written += (usize)n;
    }
}

void OS_Print(String8 s) { OS_WriteAll(OS_STDOUT, s); }

global OS_DieHook *g_die_hook;
void OS_SetDieHook(OS_DieHook *hook) { g_die_hook = hook; }

/* lock files to remove however the process ends: exit, die or a signal.
 * Fixed C strings, so the signal handler only calls unlink(). */
#define CLEANUP_MAX 16
global char g_cleanup[CLEANUP_MAX][4096];
global volatile sig_atomic_t g_cleanup_used[CLEANUP_MAX];

/* and callbacks, for exit and die only (not signals: they allocate) */
typedef struct { OS_ExitFn *fn; void *ctx; } ExitCall;
global ExitCall g_exit_calls[8];
global u32 g_exit_lock;

internal void cleanup_run(void) {
    for (u32 i = 0; i < CLEANUP_MAX; i++) if (g_cleanup_used[i]) { unlink(g_cleanup[i]); g_cleanup_used[i] = 0; }
    SpinLock(&g_exit_lock);                       /* one thread runs them, once */
    for (u32 i = 0; i < ArrayCount(g_exit_calls); i++) {
        ExitCall c = g_exit_calls[i];
        g_exit_calls[i].fn = 0;
        if (c.fn) c.fn(c.ctx);
    }
    SpinUnlock(&g_exit_lock);
}

void OS_OnExit(OS_ExitFn *fn, void *ctx) {
    for (u32 i = 0; i < ArrayCount(g_exit_calls); i++) if (!g_exit_calls[i].fn) { g_exit_calls[i] = (ExitCall){ fn, ctx }; return; }
}

void OS_OnExitCancel(OS_ExitFn *fn, void *ctx) {
    for (u32 i = 0; i < ArrayCount(g_exit_calls); i++) if (g_exit_calls[i].fn == fn && g_exit_calls[i].ctx == ctx) g_exit_calls[i].fn = 0;
}

internal void cleanup_signal(int sig) {
    cleanup_run();
    signal(sig, SIG_DFL);
    raise(sig);
}

void OS_RemoveOnExit(String8 path) {
    static b32 handlers;
    if (!handlers) {
        handlers = b_true;
        int sigs[] = { SIGINT, SIGTERM, SIGHUP, SIGQUIT };
        for (u32 k = 0; k < ArrayCount(sigs); k++) {
            struct sigaction sa = {0}, old = {0};
            sigaction(sigs[k], 0, &old);
            if (old.sa_handler == SIG_IGN) continue;      /* stay ignored (nohup) */
            sa.sa_handler = cleanup_signal;
            sigemptyset(&sa.sa_mask);
            sigaction(sigs[k], &sa, 0);
        }
    }
    if (path.size >= sizeof(g_cleanup[0])) return;
    for (u32 i = 0; i < CLEANUP_MAX; i++) {
        if (g_cleanup_used[i]) continue;
        MemCopy(g_cleanup[i], path.str, path.size);
        g_cleanup[i][path.size] = 0;
        g_cleanup_used[i] = 1;
        return;
    }
}

void OS_KeepOnExit(String8 path) {
    for (u32 i = 0; i < CLEANUP_MAX; i++) {
        if (g_cleanup_used[i] && strlen(g_cleanup[i]) == path.size && MemMatch(g_cleanup[i], path.str, path.size)) g_cleanup_used[i] = 0;
    }
}

void OS_ExitCleanup(void) { cleanup_run(); }

/* like git: "fatal: ..." on stderr, exit 128 */
void OS_Die(String8 msg) {
    if (g_die_hook) g_die_hook(msg);
    cleanup_run();
    OS_SyncBatchEnd();
    OS_WriteAll(OS_STDERR, Str8Lit("fatal: "));
    OS_WriteAll(OS_STDERR, msg);
    OS_WriteAll(OS_STDERR, Str8Lit("\n"));
    OS_PagerFinish();
    _exit(128);
}

void OS_ErrorF(char const *fmt, ...) {
    char buf[4096];
    va_list args;
    va_start(args, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    OS_WriteAll(OS_STDERR, Str8Lit("error: "));
    OS_WriteAll(OS_STDERR, Str8(buf, Clamp(0, n, (int)sizeof(buf) - 1)));
    OS_WriteAll(OS_STDERR, Str8Lit("\n"));
}

void OS_EPrintF(char const *fmt, ...) {
    char buf[8192];
    va_list args;
    va_start(args, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    OS_WriteAll(OS_STDERR, Str8(buf, Clamp(0, n, (int)sizeof(buf) - 1)));
}

void OS_DieF(char const *fmt, ...) {
    char buf[4096];
    va_list args;
    va_start(args, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    OS_Die(Str8(buf, Clamp(0, n, (int)sizeof(buf) - 1)));
}

void OS_PrintF(char const *fmt, ...) {
    if (!fmt) return;
    ArenaTemp scratch = ScratchGet(0, 0);
    va_list args;
    va_start(args, fmt);
    va_list copy;
    va_copy(copy, args);
    char probe[1];
    int need = vsnprintf(probe, sizeof(probe), fmt, copy);
    va_end(copy);
    char *buf = (char*)ArenaPushAligned(scratch.arena, (usize)need + 1, 1);
    vsnprintf(buf, (usize)need + 1, fmt, args);
    va_end(args);
    OS_WriteAll(OS_STDOUT, Str8(buf, need));
    ScratchRelease(scratch);
}

OS_Stat OS_StatPath(String8 path) {
    OS_Stat result = {0};
    struct stat st;
    int rc;
    WithCPath(p, path, rc = lstat(p, &st));
    if (rc != 0) return result;
    if      (S_ISREG(st.st_mode)) result.kind = OS_Kind_File;
    else if (S_ISDIR(st.st_mode)) result.kind = OS_Kind_Dir;
    else                          result.kind = OS_Kind_Other;
    result.size     = (u64)st.st_size;
    result.mtime_ns = (u64)st.st_mtim.tv_sec * 1000000000ull + (u64)st.st_mtim.tv_nsec;
    result.mode     = (u32)st.st_mode & 07777;
    u64 x = ((u64)st.st_ctim.tv_sec * 1000000000ull + (u64)st.st_ctim.tv_nsec) ^ ((u64)st.st_ino * 0x9e3779b97f4a7c15ull);
    x ^= x >> 29; x *= 0xbf58476d1ce4e5b9ull; x ^= x >> 32;
    result.fp       = (u32)x ? (u32)x : 1;
    return result;
}

String8 OS_FileRead(Arena *arena, String8 path) {
    String8 result = Str8(0, 0);
    i32 fd;
    WithCPath(p, path, fd = open(p, O_RDONLY | O_CLOEXEC));
    if (fd < 0) return result;
    struct stat st;
    if (fstat(fd, &st) == 0) {
        usize size = (usize)st.st_size;
        u8   *buf  = (u8*)ArenaPushAligned(arena, size + 1, 1);
        usize got  = 0;
        while (got < size) {
            isize n = read(fd, buf + got, size - got);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) break;
            got += (usize)n;
        }
        buf[got] = 0;
        result = Str8(buf, got);
    }
    close(fd);
    return result;
}

String8 OS_FileReadPrefix(Arena *arena, String8 path, usize n) {
    i32 fd;
    WithCPath(p, path, fd = open(p, O_RDONLY | O_CLOEXEC));
    if (fd < 0) return Str8(0, 0);
    u8 *buf = (u8*)ArenaPushAligned(arena, n + 1, 1);
    usize got = 0;
    while (got < n) {
        isize k = read(fd, buf + got, n - got);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) break;
        got += (usize)k;
    }
    close(fd);
    return Str8(buf, got);
}

OS_Map OS_FileMap(String8 path) {
    OS_Map m = {0};
    i32 fd;
    WithCPath(p, path, fd = open(p, O_RDONLY | O_CLOEXEC));
    if (fd < 0) return m;
    struct stat st;
    if (fstat(fd, &st) == 0) {
        usize size = (usize)st.st_size;
        if (size == 0) {
            m.ok = b_true;
        } else {
            void *mem = mmap(0, size, PROT_READ, MAP_PRIVATE, fd, 0);
            if (mem != MAP_FAILED) {
                madvise(mem, size, MADV_SEQUENTIAL);
                m.data = Str8(mem, size);
                m.ok   = b_true;
            }
        }
    }
    close(fd);
    return m;
}

void OS_FileUnmap(OS_Map m) {
    if (m.data.size) munmap(m.data.str, m.data.size);
}

i32 OS_FileCreate(String8 path, u32 mode) {
    i32 fd;
    WithCPath(p, path, fd = open(p, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode));
    return fd;
}

i32 OS_FileCreateExclusive(String8 path, u32 mode) {
    i32 fd;
    WithCPath(p, path, fd = open(p, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, mode));
    return fd;
}

i32 OS_FileOpenRead(String8 path) {
    i32 fd;
    WithCPath(p, path, fd = open(p, O_RDONLY | O_CLOEXEC));
    return fd;
}

void OS_Close(i32 fd) { close(fd); }

b32 OS_FileWriteAt(i32 fd, String8 data, u64 offset) {
    usize done = 0;
    while (done < data.size) {
        isize n = pwrite(fd, data.str + done, data.size - done, (off_t)(offset + done));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return b_false;
        done += (usize)n;
    }
    return b_true;
}

b32 OS_FileReadAt(i32 fd, void *buf, u64 size, u64 offset) {
    u64 done = 0;
    while (done < size) {
        isize n = pread(fd, (u8*)buf + done, size - done, (off_t)(offset + done));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return b_false;
        done += (u64)n;
    }
    return b_true;
}

b32 OS_FileResize(i32 fd, u64 size) { return ftruncate(fd, (off_t)size) == 0; }

b32 OS_Rename(String8 from, String8 to) {
    ArenaTemp scratch = ScratchGet(0, 0);
    int rc = rename(Str8CStr(scratch.arena, from), Str8CStr(scratch.arena, to));
    ScratchRelease(scratch);
    return rc == 0;
}

b32 OS_FileAppend(String8 path, String8 data) {
    i32 fd;
    WithCPath(p, path, fd = open(p, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644));
    if (fd < 0) return b_false;
    b32 ok = OS_WriteFull(fd, data);
    close(fd);
    return ok;
}

global b32 g_fsync;

void OS_SetFsync(b32 on) { g_fsync = on; }
b32  OS_FsyncOn(void)    { return g_fsync; }

b32 OS_FileSync(i32 fd) {
    while (fdatasync(fd) != 0) { if (errno != EINTR) return b_false; }
    return b_true;
}

b32 OS_PathSync(String8 path) {
    i32 fd;
    WithCPath(p, path, fd = open(p, O_RDONLY | O_CLOEXEC));
    if (fd < 0) return b_false;
    b32 ok = fsync(fd) == 0;
    close(fd);
    return ok;
}

b32 OS_SyncFS(String8 path) {
    i32 fd;
    WithCPath(p, path, fd = open(p, O_RDONLY | O_CLOEXEC));
    if (fd < 0) return b_false;
    b32 ok = syncfs(fd) == 0;
    close(fd);
    return ok;
}


/* a sync batch: atomic writes skip their own flushes and remember the
 * file (once); End flushes the files, then their directories, from several
 * threads, after the caller's hook has flushed its own (the object store's)
 * files. Also run when the process dies meanwhile. */
global b32             g_sync_batch;
global OS_SyncHook    *g_sync_hook;
global void           *g_sync_hook_ctx;
global char          **g_sync_files;
global u64             g_sync_count, g_sync_cap;

void OS_SyncBatchBegin(OS_SyncHook *hook, void *ctx) {
    if (!g_fsync || g_sync_batch) return;
    g_sync_batch = b_true;
    g_sync_hook = hook;
    g_sync_hook_ctx = ctx;
}
b32 OS_SyncBatchActive(void) { return g_sync_batch; }

internal void sync_batch_remember(String8 path) {
    for (u64 i = 0; i < g_sync_count; i++) {
        if (Str8Match(Str8C(g_sync_files[i]), path)) return;
    }
    if (g_sync_count == g_sync_cap) {
        g_sync_cap = g_sync_cap ? g_sync_cap * 2 : 16;
        g_sync_files = (char**)realloc(g_sync_files, sizeof(char*) * g_sync_cap);
        if (!g_sync_files) OS_Die(Str8Lit("out of memory"));
    }
    char *c = (char*)malloc(path.size + 1);
    if (!c) OS_Die(Str8Lit("out of memory"));
    MemCopy(c, path.str, path.size);
    c[path.size] = 0;
    g_sync_files[g_sync_count++] = c;
}

typedef struct { String8 *paths; u64 count, next; } OS_SyncJobs;
internal void os_sync_worker(void *p) {
    OS_SyncJobs *j = (OS_SyncJobs*)p;
    for (;;) {
        u64 i = __atomic_fetch_add(&j->next, 1, __ATOMIC_RELAXED);
        if (i >= j->count) break;
        OS_PathSync(j->paths[i]);
    }
}

void OS_SyncPaths(String8 *paths, u64 count, u32 threads) {
    if (count <= 8 || threads <= 1) { for (u64 i = 0; i < count; i++) OS_PathSync(paths[i]); return; }
    OS_SyncJobs j = { paths, count, 0 };
    OS_ParallelRun((u32)Min((u64)Min(threads, 32u), count), os_sync_worker, &j);
}

void OS_SyncBatchEnd(void) {
    if (!g_sync_batch) return;
    g_sync_batch = b_false;
    if (g_sync_hook) g_sync_hook(g_sync_hook_ctx);
    g_sync_hook = 0;
    if (!g_sync_count) return;
    ArenaTemp t = ScratchGet(0, 0);
    String8 *paths = PushArrayNoZero(t.arena, String8, g_sync_count + 1);
    for (u64 i = 0; i < g_sync_count; i++) paths[i] = Str8C(g_sync_files[i]);
    OS_SyncPaths(paths, g_sync_count, 16);
    u64 nd = 0;                                    /* then each directory once */
    for (u64 i = 0; i < g_sync_count; i++) {
        String8 dir = Str8PathDir(Str8C(g_sync_files[i]));
        if (!dir.size) dir = Str8Lit(".");
        b32 seen = b_false;
        for (u64 k = 0; k < nd && !seen; k++) seen = Str8Match(paths[k], dir);
        if (!seen) paths[nd++] = dir;
    }
    OS_SyncPaths(paths, nd, 16);
    for (u64 i = 0; i < g_sync_count; i++) free(g_sync_files[i]);
    g_sync_count = 0;
    ScratchRelease(t);
}

b32 OS_FileWriteAtomic(String8 path, String8 data, u32 mode) {
    ArenaTemp scratch = ScratchGet(0, 0);
    String8 tmp = Str8F(scratch.arena, "%.*s.tmp%d", Str8Expand(path), OS_GetPid());
    b32 ok = b_false;
    i32 fd = OS_FileCreate(tmp, mode);
    if (fd >= 0) {
        ok = OS_WriteFull(fd, data);
        b32 sync = g_fsync && !g_sync_batch;
        if (ok && sync) ok = OS_FileSync(fd);
        close(fd);
        ok = ok && OS_Rename(tmp, path);
        if (ok && g_sync_batch) sync_batch_remember(path);
        if (!ok) OS_FileDelete(tmp);
        else if (sync) {
            String8 dir = Str8PathDir(path);
            OS_PathSync(dir.size ? dir : Str8Lit("."));
        }
    }
    ScratchRelease(scratch);
    return ok;
}

void OS_FileDelete(String8 path) { WithCPath(p, path, unlink(p)); }
void OS_Touch(String8 path) { WithCPath(p, path, utimensat(AT_FDCWD, p, 0, 0)); }
void OS_Chmod(String8 path, u32 mode) { WithCPath(p, path, chmod(p, mode)); }
void OS_MkDir(String8 path) { WithCPath(p, path, mkdir(p, 0755)); }

void OS_MkDirP(String8 path) {
    for (usize i = 1; i < path.size; i++) {
        if (path.str[i] == '/') OS_MkDir(Str8Prefix(path, i));
    }
    OS_MkDir(path);
}

b32 OS_RmDir(String8 path) {
    int rc;
    WithCPath(p, path, rc = rmdir(p));
    return rc == 0;
}

OS_NameList OS_DirList(Arena *arena, String8 dir) {
    OS_NameList result = {0};
    DIR *d;
    WithCPath(p, dir, d = opendir(p));
    if (!d) return result;

    String8List list = {0};
    ArenaTemp scratch = ScratchGet(&arena, 1);
    struct dirent *e;
    while ((e = readdir(d)) != 0) {
        String8 name = Str8C(e->d_name);
        if (Str8Match(name, Str8Lit(".")) || Str8Match(name, Str8Lit(".."))) continue;
        Str8ListPush(scratch.arena, &list, Str8Copy(arena, name));
    }
    closedir(d);

    result.names = PushArrayNoZero(arena, String8, list.node_count);
    for (String8Node *n = list.first; n; n = n->next) result.names[result.count++] = n->string;
    ScratchRelease(scratch);
    return result;
}

OS_DirEntries OS_DirListKinds(Arena *arena, String8 dir) {
    OS_DirEntries result = {0};
    DIR *d;
    WithCPath(p, dir, d = opendir(p));
    if (!d) return result;
    u32 cap = 64;
    result.names = PushArrayNoZero(arena, String8, cap);
    result.kinds = PushArrayNoZero(arena, u8, cap);
    struct dirent *e;
    while ((e = readdir(d)) != 0) {
        String8 name = Str8C(e->d_name);
        if (Str8Match(name, Str8Lit(".")) || Str8Match(name, Str8Lit(".."))) continue;
        if (result.count == cap) {
            String8 *nn = PushArrayNoZero(arena, String8, cap * 2);
            u8 *nk = PushArrayNoZero(arena, u8, cap * 2);
            MemCopy(nn, result.names, sizeof(String8) * cap);
            MemCopy(nk, result.kinds, cap);
            result.names = nn; result.kinds = nk; cap *= 2;
        }
        u8 k = e->d_type == DT_REG ? OS_Kind_File : e->d_type == DT_DIR ? OS_Kind_Dir
             : e->d_type == DT_UNKNOWN ? OS_Kind_None : OS_Kind_Other;
        result.names[result.count] = Str8Copy(arena, name);
        result.kinds[result.count++] = k;
    }
    closedir(d);
    return result;
}

void *OS_MemReserve(usize size) {
    void *mem = mmap(0, size, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (mem == MAP_FAILED) OS_Die(Str8Lit("mmap reserve failed"));
    return mem;
}

void OS_MemRelease(void *ptr, usize size) { munmap(ptr, size); }

String8 OS_GetEnv(String8 name) {
    char *v;
    WithCPath(p, name, v = getenv(p));
    return v ? Str8C(v) : Str8(0, 0);
}

void OS_SetEnv(String8 name, String8 value) {
    ArenaTemp scratch = ScratchGet(0, 0);
    setenv(Str8CStr(scratch.arena, name), Str8CStr(scratch.arena, value), 1);
    ScratchRelease(scratch);
}

String8 OS_GetCwd(Arena *arena) {
    char buf[4096];
    if (!getcwd(buf, sizeof(buf))) OS_Die(Str8Lit("getcwd failed"));
    return Str8Copy(arena, Str8C(buf));
}

i64 OS_TimeUnix(void) { return (i64)time(0); }

u64 OS_TimeUnixNs(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (u64)ts.tv_sec * 1000000000ull + (u64)ts.tv_nsec;
}

u64 OS_TimeNs(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (u64)ts.tv_sec * 1000000000ull + (u64)ts.tv_nsec;
}

void OS_SleepMs(u32 ms) {
    struct timespec ts = { (time_t)(ms / 1000), (long)(ms % 1000) * 1000000L };
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {}
}

i32  OS_GetPid(void)     { return (i32)getpid(); }
b32  OS_ProcessAlive(i32 pid) { return pid > 0 && (kill(pid, 0) == 0 || errno == EPERM); }
b32  OS_IsTerminal(i32 fd) { return isatty(fd) == 1; }
void OS_Exit(i32 code)   { cleanup_run(); _exit(code); }

typedef struct { OS_ThreadFn *fn; void *ctx; } os_thread_start;

internal void *os_thread_main(void *p) {
    os_thread_start *st = (os_thread_start*)p;
    st->fn(st->ctx);
    ScratchThreadFree();   /* thread-local scratch reservations die with the thread */
    return 0;
}

/* fn runs on count threads, this one included. The thread handles are not
 * kept on a scratch arena: fn may allocate on the caller's scratch (shared
 * results under a lock), and releasing a temp scope here afterwards would
 * free those allocations from under the caller. */
void OS_ParallelRun(u32 count, OS_ThreadFn *fn, void *ctx) {
    if (count <= 1) { fn(ctx); return; }
    pthread_t local[64];
    pthread_t *threads = count <= 64 ? local : (pthread_t*)malloc(sizeof(pthread_t) * count);
    if (!threads) OS_Die(Str8Lit("out of memory"));
    os_thread_start st = { fn, ctx };
    u32 started = 0;
    for (u32 i = 1; i < count; i++) {
        if (pthread_create(&threads[started], 0, os_thread_main, &st) == 0) started++;
    }
    fn(ctx);
    for (u32 i = 0; i < started; i++) pthread_join(threads[i], 0);
    if (threads != local) free(threads);
}

struct OS_Sync { pthread_mutex_t m; pthread_cond_t c[OS_SYNC_CONDS]; };

OS_Sync *OS_SyncAlloc(void) {
    OS_Sync *s = (OS_Sync*)malloc(sizeof(OS_Sync));
    if (!s) OS_Die(Str8Lit("out of memory"));
    pthread_mutex_init(&s->m, 0);
    for (u32 i = 0; i < OS_SYNC_CONDS; i++) pthread_cond_init(&s->c[i], 0);
    return s;
}
void OS_SyncFree(OS_Sync *s) {
    for (u32 i = 0; i < OS_SYNC_CONDS; i++) pthread_cond_destroy(&s->c[i]);
    pthread_mutex_destroy(&s->m);
    free(s);
}
void OS_SyncLock(OS_Sync *s)    { pthread_mutex_lock(&s->m); }
void OS_SyncUnlock(OS_Sync *s)  { pthread_mutex_unlock(&s->m); }
void OS_SyncWait(OS_Sync *s)    { pthread_cond_wait(&s->c[0], &s->m); }
void OS_SyncWakeAll(OS_Sync *s) { pthread_cond_broadcast(&s->c[0]); }
void OS_SyncWaitOn(OS_Sync *s, u32 cond)    { pthread_cond_wait(&s->c[cond], &s->m); }
void OS_SyncWakeOne(OS_Sync *s, u32 cond)   { pthread_cond_signal(&s->c[cond]); }
void OS_SyncWakeAllOn(OS_Sync *s, u32 cond) { pthread_cond_broadcast(&s->c[cond]); }

u32 OS_CoreCount(void) {
    cpu_set_t set;
    if (sched_getaffinity(0, sizeof(set), &set) == 0) {
        int n = CPU_COUNT(&set);
        if (n > 0) return (u32)n;
    }
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? (u32)n : 1;
}

u32 OS_ThreadId(void) { return (u32)gettid(); }

OS_SysInfo OS_GetSysInfo(void) {
    OS_SysInfo si = {0};
    si.cores     = OS_CoreCount();
    si.page_size = (u32)sysconf(_SC_PAGESIZE);
    struct sysinfo s;
    if (sysinfo(&s) == 0) {
        si.ram_total     = (u64)s.totalram * s.mem_unit;
        si.ram_available = ((u64)s.freeram + (u64)s.bufferram) * s.mem_unit;
    }
    /* MemAvailable counts reclaimable page cache too; prefer it */
    ArenaTemp scratch = ScratchGet(0, 0);
    String8 mi = OS_FileRead(scratch.arena, Str8Lit("/proc/meminfo"));
    usize at = Str8FindSubstr(mi, Str8Lit("MemAvailable:"));
    if (at != STR8_NOT_FOUND) {
        String8 v = Str8Trim(Str8Skip(mi, at + 13));
        si.ram_available = Str8ToU64(v, 10) * 1024;
    }
    ScratchRelease(scratch);
#if defined(__x86_64__)
    si.arch = "x86_64";
#elif defined(__aarch64__)
    si.arch = "aarch64";
#else
    si.arch = "other";
#endif
    return si;
}

OS_StorageKind OS_StorageOf(String8 path) {
    ArenaTemp scratch = ScratchGet(0, 0);
    char *p = Str8CStr(scratch.arena, path);
    OS_StorageKind kind = OS_Storage_Unknown;
    struct statfs fs;
    struct stat st;
    if (statfs(p, &fs) == 0 && (fs.f_type == 0x01021994 /* tmpfs */ || fs.f_type == 0x858458f6 /* ramfs */)) {
        kind = OS_Storage_Memory;
    } else if (stat(p, &st) == 0) {
        /* a partition has no queue/ of its own; its parent disk does */
        u32 maj = major(st.st_dev), min = minor(st.st_dev);
        String8 tries[2] = {
            Str8F(scratch.arena, "/sys/dev/block/%u:%u/queue/rotational", maj, min),
            Str8F(scratch.arena, "/sys/dev/block/%u:%u/../queue/rotational", maj, min),
        };
        for (u32 i = 0; i < 2 && kind == OS_Storage_Unknown; i++) {
            String8 v = Str8Trim(OS_FileRead(scratch.arena, tries[i]));
            if (v.size) kind = v.str[0] == '1' ? OS_Storage_Rotational : OS_Storage_Solid;
        }
    }
    ScratchRelease(scratch);
    return kind;
}

/* ------------------------------------------------------------------ */
/* processes: editor and pager, both through /bin/sh like git */

i32 OS_RunShell(String8 cmd, String8 arg) {
    ArenaTemp scratch = ScratchGet(0, 0);
    char *script = Str8CStr(scratch.arena, Str8Cat2(scratch.arena, cmd, Str8Lit(" \"$@\"")));
    char *c = Str8CStr(scratch.arena, cmd), *a = Str8CStr(scratch.arena, arg);
    pid_t pid = fork();
    if (pid == 0) {
        execl("/bin/sh", "sh", "-c", script, c, a, (char*)0);
        _exit(127);
    }
    i32 code = -1;
    if (pid > 0) {
        int st = 0;
        while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
        code = WIFEXITED(st) ? WEXITSTATUS(st) : 128;
    }
    ScratchRelease(scratch);
    return code;
}

global pid_t g_pager_pid;

void OS_PagerStart(String8 cmd) {
    if (g_pager_pid || !cmd.size || Str8Match(cmd, Str8Lit("cat"))) return;
    int fds[2];
    if (pipe(fds) != 0) return;
    ArenaTemp scratch = ScratchGet(0, 0);
    char *c = Str8CStr(scratch.arena, cmd);
    pid_t pid = fork();
    if (pid == 0) {
        dup2(fds[0], 0);
        close(fds[0]); close(fds[1]);
        setenv("LESS", getenv("LESS") ? getenv("LESS") : "FRX", 0);
        execl("/bin/sh", "sh", "-c", c, (char*)0);
        _exit(127);
    }
    ScratchRelease(scratch);
    if (pid < 0) { close(fds[0]); close(fds[1]); return; }
    dup2(fds[1], 1);
    close(fds[0]); close(fds[1]);
    g_pager_pid = pid;
}

void OS_PagerFinish(void) {
    if (!g_pager_pid) return;
    close(1);
    int st;
    while (waitpid(g_pager_pid, &st, 0) < 0 && errno == EINTR) {}
    g_pager_pid = 0;
}

/* local timezone offset in minutes east of UTC at time t */
i32 OS_TzOffsetMinutes(i64 t) {
    time_t tt = (time_t)t;
    struct tm tm;
    localtime_r(&tt, &tm);
    return (i32)(tm.tm_gmtoff / 60);
}

b32 OS_ChDir(String8 path) {
    int rc;
    WithCPath(p, path, rc = chdir(p));
    return rc == 0;
}

b32 OS_CpuHas(OS_CpuFeature f) {
#if defined(__x86_64__)
    u32 a, b, c, d;
    switch (f) {
        case OS_Cpu_X86_SSE41: return __get_cpuid(1, &a, &b, &c, &d) && (c & bit_SSE4_1);
        case OS_Cpu_X86_SHA:   return __get_cpuid_count(7, 0, &a, &b, &c, &d) && (b & (1u << 29));
        case OS_Cpu_X86_AVX2: {
            if (!__get_cpuid(1, &a, &b, &c, &d) || !(c & bit_OSXSAVE)) return b_false;
            u32 lo, hi;
            __asm__ volatile ("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
            if ((lo & 6) != 6) return b_false;
            return __get_cpuid_count(7, 0, &a, &b, &c, &d) && (b & bit_AVX2);
        }
        default: return b_false;
    }
#elif defined(__aarch64__)
    return f == OS_Cpu_ARM_SHA2 && (getauxval(AT_HWCAP) & HWCAP_SHA2) != 0;
#else
    Unused(f);
    return b_false;
#endif
}

/* ------------------------------------------------------------------ */
/* child processes with pipes, and the daemon's per-connection children */

internal char **argv_cstr(Arena *arena, String8 *argv, u32 argc) {
    char **v = PushArray(arena, char*, argc + 1);
    for (u32 i = 0; i < argc; i++) v[i] = Str8CStr(arena, argv[i]);
    return v;
}

OS_Child OS_SpawnPiped(String8 *argv, u32 argc) {
    OS_Child c = {0};
    int in[2], out[2];
    if (pipe(in) != 0) return c;
    if (pipe(out) != 0) { close(in[0]); close(in[1]); return c; }
    ArenaTemp scratch = ScratchGet(0, 0);
    char **v = argv_cstr(scratch.arena, argv, argc);
    pid_t pid = fork();
    if (pid == 0) {
        dup2(in[0], 0); dup2(out[1], 1);
        close(in[0]); close(in[1]); close(out[0]); close(out[1]);
        execvp(v[0], v);
        _exit(127);
    }
    ScratchRelease(scratch);
    close(in[0]); close(out[1]);
    if (pid < 0) { close(in[1]); close(out[0]); return c; }
    c.pid = pid; c.to_child = in[1]; c.from_child = out[0];
    return c;
}

i64 OS_SpawnWithStdio(String8 *argv, u32 argc, i32 stdin_fd, i32 stdout_fd) {
    ArenaTemp scratch = ScratchGet(0, 0);
    char **v = argv_cstr(scratch.arena, argv, argc);
    pid_t pid = fork();
    if (pid == 0) {
        dup2(stdin_fd, 0); dup2(stdout_fd, 1);
        execv(v[0], v);
        _exit(127);
    }
    ScratchRelease(scratch);
    return pid > 0 ? pid : 0;
}

i32 OS_ChildWait(i64 pid) {
    int st = 0;
    while (waitpid((pid_t)pid, &st, 0) < 0 && errno == EINTR) {}
    return WIFEXITED(st) ? WEXITSTATUS(st) : 128;
}

void OS_ReapChildren(void) { signal(SIGCHLD, SIG_IGN); }
void OS_IgnoreSigpipe(void) { signal(SIGPIPE, SIG_IGN); }

String8 OS_SelfExe(Arena *arena) {
    char buf[4096];
    isize n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n <= 0) OS_Die(Str8Lit("cannot find the gyt executable"));
    return Str8Copy(arena, Str8(buf, (usize)n));
}

isize OS_ReadSome(i32 fd, void *buf, usize size) {
    for (;;) {
        isize n = read(fd, buf, size);
        if (n < 0 && errno == EINTR) continue;
        return n;
    }
}

b32 OS_WriteFull(i32 fd, String8 s) {
    usize done = 0;
    while (done < s.size) {
        isize n = write(fd, s.str + done, s.size - done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return b_false;
        done += (usize)n;
    }
    return b_true;
}

/* ------------------------------------------------------------------ */
/* tcp */

i32 OS_TcpListen(String8 host, u16 port) {
    ArenaTemp scratch = ScratchGet(0, 0);
    struct addrinfo hints = {0}, *res = 0;
    hints.ai_family = AF_UNSPEC; hints.ai_socktype = SOCK_STREAM; hints.ai_flags = AI_PASSIVE;
    char portstr[16];
    snprintf(portstr, sizeof(portstr), "%u", port);
    i32 fd = -1;
    if (getaddrinfo(host.size ? Str8CStr(scratch.arena, host) : 0, portstr, &hints, &res) == 0) {
        for (struct addrinfo *a = res; a && fd < 0; a = a->ai_next) {
            fd = socket(a->ai_family, a->ai_socktype | SOCK_CLOEXEC, a->ai_protocol);
            if (fd < 0) continue;
            int one = 1;
            setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
            if (bind(fd, a->ai_addr, a->ai_addrlen) != 0 || listen(fd, 64) != 0) { close(fd); fd = -1; }
        }
        freeaddrinfo(res);
    }
    ScratchRelease(scratch);
    return fd;
}

i32 OS_TcpAccept(i32 listen_fd, String8 *peer_out, Arena *arena) {
    struct sockaddr_storage sa;
    socklen_t len = sizeof(sa);
    i32 fd;
    do { fd = accept(listen_fd, (struct sockaddr*)&sa, &len); } while (fd < 0 && errno == EINTR);
    if (fd >= 0 && peer_out) {
        char host[256] = "?";
        getnameinfo((struct sockaddr*)&sa, len, host, sizeof(host), 0, 0, NI_NUMERICHOST);
        *peer_out = Str8Copy(arena, Str8C(host));
    }
    if (fd >= 0) { int one = 1; setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one)); }
    return fd;
}

i32 OS_TcpConnect(String8 host, u16 port) {
    ArenaTemp scratch = ScratchGet(0, 0);
    struct addrinfo hints = {0}, *res = 0;
    hints.ai_family = AF_UNSPEC; hints.ai_socktype = SOCK_STREAM;
    char portstr[16];
    snprintf(portstr, sizeof(portstr), "%u", port);
    i32 fd = -1;
    if (getaddrinfo(Str8CStr(scratch.arena, host), portstr, &hints, &res) == 0) {
        for (struct addrinfo *a = res; a && fd < 0; a = a->ai_next) {
            fd = socket(a->ai_family, a->ai_socktype | SOCK_CLOEXEC, a->ai_protocol);
            if (fd < 0) continue;
            if (connect(fd, a->ai_addr, a->ai_addrlen) != 0) { close(fd); fd = -1; }
        }
        freeaddrinfo(res);
    }
    ScratchRelease(scratch);
    if (fd >= 0) { int one = 1; setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one)); }
    return fd;
}
