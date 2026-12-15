# gyt

Version control that treats binary files as first-class. Plain C11, no
dependencies beyond libc. Files are split into content-defined chunks
(FastCDC-style gear hash), each chunk is stored once by SHA-256, and history
is git's DAG: commit -> tree -> manifest -> chunks. See `NOTE.md` for the why.

```sh
nix develop          # or: direnv allow
just build           # -O2, use this on real data  -> dist/gyt
just debug           # -O0 + ASan/UBSan, 10x slower -> dist/gyt
just test            # end-to-end tests on both builds (tests/run.sh)
just compdb          # compile_commands.json for clangd
nix build            # package, runs the tests too
```

```sh
gyt init
gyt commit -m "import assets"
gyt status
gyt log -n 5 [rev]
gyt branch [name]
gyt checkout [-f] [-b] <branch | rev>   # refuses on a dirty tree unless -f
gyt stats                               # dedup savings
gyt cat <hash | rev>                    # print a stored object
gyt chunk old.bin [new.bin]             # chunk speed + overlap, no repo needed
```

Revs: `HEAD`, `<branch>`, `<hash prefix>`, each with an optional `~N`.
Env: `GYT_AUTHOR`, `GYT_NO_CACHE=1`, `GYT_THREADS=N` (default: all cores),
`GYT_SHA=portable` (skip SHA-NI).

## Speed

Commit runs in three steps, over batches of up to 2048 files / 4 GB:

1. **In parallel per file:** mmap the file and cut chunk boundaries.
2. **In parallel per piece:** hash 1 MiB content blocks, and hash + store
   chunks. A single huge file spreads across all cores.
3. **Serially:** combine the content hashes and write the manifests.

SHA-256 uses the CPU's SHA extensions when it has them (picked at runtime),
otherwise the portable code. 1.6 GB folder (one 1.2 GB file + 4000 x 100 KB),
Ryzen 5900X, tmpfs:

| | commit | status (no cache) |
|---|---|---|
| 1 thread, portable SHA | 9.7 s | 4.3 s |
| 1 thread, SHA-NI | 2.8 s | 0.9 s |
| 24 threads, SHA-NI | 0.6 s | 0.15 s |

On a real disk, the first commit is limited by writing the object files.

## Layout

| Path | Role |
|---|---|
| `src/base/base_types.h` | `u8..u64`, `b32`, macros |
| `src/base/base_arena.*` | arena allocator + per-thread scratch arenas |
| `src/base/base_string.*` | `String8` (pointer + length), lists, formatting |
| `src/base/base_hash.*` | SHA-256 (portable + SHA-NI), hex, arena hash set |
| `src/base/base_cdc.*` | content-defined chunk cutter (pure function over bytes) |
| `src/os/os_linux.c` | the only file that talks to the OS (incl. `OS_ParallelRun`) |
| `src/gyt/gyt_store.c` | object store + text codecs for manifest / tree / commit |
| `src/gyt/gyt_repo.c` | refs, revisions, stat cache, worktree scan, tree build/flatten |
| `src/gyt/gyt_cmd.c` | one function per CLI command |
| `src/main.c` | arg dispatch |

## Memory

No `malloc`/`free`. `main` reserves one 16 GB virtual arena (only touched
pages are backed) and every command runs on it. Short-lived work (one file,
one chunk, one object) goes on a scratch arena inside an `ArenaTemp` scope
and is popped right after. Scratch arenas are per thread; worker threads only
write into arrays the main thread sized and allocated beforehand. Files are
`mmap`ed, never copied into memory.

## On disk (`.gyt/`)

```
HEAD                 "ref: main" or a commit hash
refs/heads/<name>    commit hash
objects/ab/cdef...   "gy1" + kind byte + payload, id = sha256(kind || payload)
statcache            path/size/mtime -> manifest + content hash
```

The content hash (used by `status`, checked on checkout) doesn't depend on
the chunker: `sha256("gyt-content-1" || u64le size || sha256(block)...)` over
1 MiB blocks, so it can be computed in parallel.

Kinds: `C` chunk (raw bytes), `M` manifest, `T` tree, `K` commit. M, T and K
are line-based text, so you can read them with `gyt cat`. Files of 64 KiB or
less are stored as one chunk (`whole`); larger files use 16/64/256 KiB CDC.
Every manifest records the chunker id, so you can change chunkers later and
old commits still read.

## Not done yet (rough order)

1. Staging / partial commits, ignore file
2. Per-path chunker policy file
3. Parallel checkout (single-threaded today)
4. Packfiles (one file per chunk costs inodes and syscalls)
5. Compression (self-made LZ-family) and the delta layer from NOTE.md
6. Merge (3-way for text, pick-a-side for binary), diff
7. GC / fsck, remote sync, CRDT mode, plugin system (NOTE.md 2026-12-05)
