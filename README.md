# gyt

Version control that treats binary files as first-class. Plain C11, no
dependencies beyond libc. Files are split into content-defined chunks
(FastCDC-style gear hash), each chunk is stored once by SHA-256, and history
is git's DAG: commit -> tree -> manifest -> chunks. See `NOTE.md` for the why.

```sh
nix develop          # or: direnv allow
just build           # -O2, use this on real data  -> dist/gyt
just debug           # -O0 + ASan/UBSan, 10x slower -> dist/gyt
just test            # property tests + CLI tests on both builds
just prop            # property tests only (PROP_N=1000 for a longer run)
just bench           # benchmark; makes its own data, cleans up after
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
otherwise the portable code. `status` and `commit` skip unchanged files using
the stat cache. A file is only cached once its mtime is more than 2 s old, so
an edit within the clock's granularity can't be missed.

### Benchmark

`just bench` (`tests/bench.sh`) creates its data in a temp dir, runs every
scenario, and deletes the dir on exit. `BENCH_MB` sets the big file's size;
`BENCH_DIR` picks the filesystem (tmpfs measures CPU, a real disk adds I/O).
Ryzen 5900X, 24 threads, tmpfs, 1 GB:

| scenario | result |
|---|---|
| commit 1 GB, 1 / 4 / 24 threads | 1.68 s / 0.65 s / 0.40 s (2.5 GB/s) |
| hash only (status, no cache): portable / SHA-NI / SHA-NI x24 | 361 MB/s / 1.9 GB/s / 18 GB/s |
| CDC cutting, one thread | 4.3 GB/s |
| size scaling 256 MB -> 1 GB | linear (~2.5 GB/s) |
| 10k x 4 KiB: commit / status cached / status no cache | 273 ms / 31 ms / 108 ms |
| commit after 1 of 10k files changed | 25 ms |
| 1 GB file: insert 5 bytes, re-commit | 357 ms, store +1.1 MiB |
| 1 GB file: add an identical copy | store +504 B |
| checkout of a 1 GB file | 1.4 s (single-threaded) |

What the numbers say:
- Committing one big file levels off at ~2.5 GB/s because CDC cutting of a
  single file is serial (4.3 GB/s) and the objects still have to be written.
  Hashing has plenty of headroom (18 GB/s).
- A small edit to a big file re-reads the whole file (~330 ms per GB), but
  only stores the chunk around the edit plus a new manifest. For 1 GB the
  flat text manifest is ~1 MiB, so it dominates: a binary or chunk-tree
  manifest would cut that.
- Checkout is now the slowest path (single-threaded, ~700 MB/s).

## Testing

- `tests/run.sh`: drives the real binary through init, commit, branch,
  checkout, corruption detection, etc.
- `tests/prop.h`, `tests/prop.c`: a small property-testing framework. Each
  property runs N cases with a seeded RNG and a `size` that grows from 1 to
  100. A failure is shrunk to the smallest size that still fails and printed
  with a replay line (`PROP_SEED=... PROP_SIZE=... PROP_ONLY=...`). A die
  inside gyt code counts as a failed case.
- `tests/prop_test.c`: the invariants checked:
  - SHA-256: known vectors; streaming == one-shot; SHA-NI == portable
  - content hash: any streaming split == the block-parallel definition
  - CDC: chunks cover the input, respect min/max, are deterministic, depend
    only on local content; an insert changes at most ~3 chunks; boundaries
    pinned by a golden value (they are part of the on-disk format)
  - codecs: decode(encode(x)) == x for manifests, trees, commits
  - String8, hash set (against a model), arena scopes
  - repo against a model: random edits, paths flipping between file and dir,
    exec bits, same-size overwrites, aged mtimes, `status` between commits,
    1 or N threads, cache on/off; checking out every commit in random order
    must reproduce its files byte for byte (compared with plain SHA-256 of
    the bytes, not gyt's code) and leave a clean tree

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
3. Parallel checkout (single-threaded today, slowest path in the bench)
4. Packfiles (one file per chunk costs inodes and syscalls)
5. Compression (self-made LZ-family) and the delta layer from NOTE.md
6. Merge (3-way for text, pick-a-side for binary), diff
7. GC / fsck, remote sync, CRDT mode, plugin system (NOTE.md 2026-12-05)
