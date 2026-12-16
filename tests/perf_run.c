/* Helper for tests/perf.sh, libc only.
 *
 *   perf_run time OUT cmd [args...]   run cmd, append "ms peak_kb status" to OUT
 *   perf_run gen KIND MB SEED         write MB MiB of generated data to stdout
 *
 * KIND is one of:
 *   random   incompressible bytes (media, already-compressed assets)
 *   text     source-like lines from a small vocabulary (compresses ~3-4x)
 *   records  fixed 128-byte records with counters and small fields
 *
 * Output depends only on KIND, MB and SEED, so runs are comparable. */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static uint64_t rng_state;
static uint64_t rng(void) {            /* splitmix64 */
    uint64_t z = (rng_state += 0x9e3779b97f4a7c15ull);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
    return z ^ (z >> 31);
}

static int cmd_time(int argc, char **argv) {
    if (argc < 4) { fprintf(stderr, "usage: perf_run time OUT cmd...\n"); return 2; }
    struct timespec a, b;
    clock_gettime(CLOCK_MONOTONIC, &a);
    pid_t pid = fork();
    if (pid < 0) { perror("fork"); return 2; }
    if (pid == 0) { execvp(argv[3], argv + 3); perror(argv[3]); _exit(127); }
    int status = 0;
    struct rusage ru;
    if (wait4(pid, &status, 0, &ru) < 0) { perror("wait4"); return 2; }
    clock_gettime(CLOCK_MONOTONIC, &b);
    /* ru covers the child and every descendant it waited for; maxrss is the
     * largest single process among them */
    long ms = (long)((b.tv_sec - a.tv_sec) * 1000 + (b.tv_nsec - a.tv_nsec) / 1000000);
    int code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    FILE *f = fopen(argv[2], "a");
    if (!f) { perror(argv[2]); return 2; }
    fprintf(f, "%ld %ld %d\n", ms, ru.ru_maxrss, code);
    fclose(f);
    return code;
}

static const char *words[] = {
    "int", "return", "if", "else", "for", "while", "struct", "static", "const", "void",
    "u64", "count", "size", "buffer", "index", "result", "value", "node", "list", "next",
    "arena", "push", "string", "data", "offset", "length", "hash", "chunk", "file", "path",
    "=", "==", "+", "-", "*", "(", ")", "{", "}", ";", "0", "1", "->", "&&", "||", "<",
};

static void gen_text(FILE *out, uint64_t bytes) {
    char line[256];
    uint64_t n = 0, nw = sizeof(words) / sizeof(*words);
    while (n < bytes) {
        int len = 0, indent = (int)(rng() % 4) * 4;
        memset(line, ' ', (size_t)indent); len = indent;
        int k = 3 + (int)(rng() % 9);
        for (int i = 0; i < k && len < 200; i++) {
            const char *w = words[rng() % nw];
            len += snprintf(line + len, sizeof line - (size_t)len, i ? " %s" : "%s", w);
        }
        if (rng() % 8 == 0) len += snprintf(line + len, sizeof line - (size_t)len, " %llu", (unsigned long long)(rng() % 100000));
        line[len++] = '\n';
        fwrite(line, 1, (size_t)len, out);
        n += (uint64_t)len;
    }
}

static void gen_records(FILE *out, uint64_t bytes) {
    unsigned char r[128];
    for (uint64_t i = 0; i * sizeof r < bytes; i++) {
        memset(r, 0, sizeof r);
        memcpy(r, &i, 8);
        uint64_t kind = rng() % 16, stamp = 1700000000ull + i * 7;
        memcpy(r + 8, &kind, 8);
        memcpy(r + 16, &stamp, 8);
        for (int j = 24; j < 64; j++) r[j] = (unsigned char)('a' + rng() % 26);
        uint64_t v = rng() % 1000; memcpy(r + 64, &v, 8);
        fwrite(r, 1, sizeof r, out);
    }
}

static void gen_random(FILE *out, uint64_t bytes) {
    uint64_t buf[8192];
    while (bytes) {
        for (size_t i = 0; i < 8192; i++) buf[i] = rng();
        size_t n = bytes < sizeof buf ? (size_t)bytes : sizeof buf;
        fwrite(buf, 1, n, out);
        bytes -= n;
    }
}

int main(int argc, char **argv) {
    if (argc >= 2 && !strcmp(argv[1], "time")) return cmd_time(argc, argv);
    if (argc == 5 && !strcmp(argv[1], "gen")) {
        uint64_t bytes = strtoull(argv[3], 0, 10) << 20;
        rng_state = strtoull(argv[4], 0, 10) * 0x2545f4914f6cdd1dull + 1;
        static char obuf[1 << 20];
        setvbuf(stdout, obuf, _IOFBF, sizeof obuf);
        if      (!strcmp(argv[2], "random"))  gen_random(stdout, bytes);
        else if (!strcmp(argv[2], "text"))    gen_text(stdout, bytes);
        else if (!strcmp(argv[2], "records")) gen_records(stdout, bytes);
        else { fprintf(stderr, "unknown kind %s\n", argv[2]); return 2; }
        return fflush(stdout) ? 1 : 0;
    }
    fprintf(stderr, "usage: perf_run time OUT cmd... | perf_run gen random|text|records MB SEED\n");
    return 2;
}
