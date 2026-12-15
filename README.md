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
just test-arm        # property tests on aarch64 under qemu (ARMv8 SHA backend)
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
gyt diff [rev [rev]] [--stat] [--hex] [--summary] [-- path...]
gyt stats                               # dedup savings
gyt sysinfo                             # detected hardware, chosen backends
gyt cat <hash | rev>                    # print a stored object
gyt chunk old.bin [new.bin]             # chunk speed + overlap, no repo needed
```

Revs: `HEAD`, `<branch>`, `<hash prefix>`, each with an optional `~N`.
Env: `GYT_AUTHOR`, `GYT_NO_CACHE=1`, `GYT_THREADS=N`, `GYT_IO_THREADS=N`,
`GYT_SHA=<backend>` (defaults come from the machine, see `gyt sysinfo`).

## Diff

Text files (no NUL in the first 8 KB, both sides at most 8 MB) get a unified
diff over lines. A binary file gets a description of the change instead:

```
binary big.bin  19.1 MiB -> 19.1 MiB (+5 B)
  pattern:  insertion
  changed:  +5 B added, -0 B removed in 1 region
  shared:   100.00% of the new file is unchanged
  storage:  73.8 KiB in 1 new chunk
  entropy:  1.92 bits/byte in added bytes
  old    ································▁·······························
  new    ································▁·······························
  shift  ································>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>  +5 B at end
         0                                                               19.1 MiB
  @ 0x989680  insert    +5 B
```

- **How it's found:** first a Myers diff over the two chunk-id lists (cheap:
  a 1 GB file is ~15k ids), then each changed region is re-cut with a tiny
  CDC (~128 B pieces), diffed again, and trimmed to the exact bytes. Regions
  over 32 MB stay chunk-precise.
- **pattern:** append, truncate, prepend, insertion(s), deletion(s),
  in-place overwrite(s), scattered edits, mixed edits, or rewritten.
- **graph:** bar height is the log of bytes changed per cell, so a 5-byte
  edit in a GB file still shows and a rewritten region is solid. The shift
  row shows where bytes moved: `>` later (insert before them), `<` earlier.
- **entropy** of the added bytes hints at what they are: ~8 bits/byte means
  compressed or encrypted, near 0 means zeros or padding.
- `--hex` dumps the first bytes of each region, `--stat` gives one line per
  file, `--summary` forces the binary report for text files too.

## Hardware

Nothing is tied to one CPU. Hardware-specific code sits behind small tables
and is chosen at startup:

- **SHA-256 backends:** `sha-ni` (x86 SHA extensions), `armv8` (ARMv8 SHA2),
  `portable`. A backend is used only if the CPU reports the feature *and* it
  matches the portable code on a self-test, so a broken fast path falls back
  instead of writing bad hashes. `just test-arm` cross-compiles and runs the
  property tests on aarch64 under qemu.
- **Machine profile:** usable cores (affinity mask, so `taskset` and cgroups
  are respected), RAM, and the disk under the repo. CPU work uses every
  core; writes use 2 threads on a rotational disk (more just seeks); batches
  stay within a quarter of RAM so data read in one phase is still cached in
  the next.
- `gyt sysinfo` prints all of this, plus measured speed per backend.

## Speed

Commit runs in three steps, over batches of up to 2048 files (and at most a
quarter of RAM):

1. **In parallel per file:** mmap the file and cut chunk boundaries.
2. **In parallel per piece:** hash 1 MiB content blocks, and hash + store
   chunks. A single huge file spreads across all cores.
3. **Serially:** combine the content hashes and write the manifests.

Checkout mirrors it: create each output file at full size, write ~4 MiB
chunk ranges in parallel with `pwrite`, hash what landed in parallel to check
the content hash, then rename into place.

`status` and `commit` skip unchanged files using the stat cache. A file is
only cached once its mtime is more than 2 s old, so an edit within the
clock's granularity can't be missed.

### Benchmark

`just bench` (`tests/bench.sh`) creates its data in a temp dir, runs every
scenario, and deletes the dir on exit. `BENCH_MB` sets the big file's size;
`BENCH_DIR` picks the filesystem (tmpfs measures CPU, a real disk adds I/O).
Ryzen 5900X, 24 threads, tmpfs, 1 GB:

| scenario | result |
|---|---|
| commit 1 GB, 1 / 4 / 24 threads | 1.73 s / 0.65 s / 0.40 s (2.6 GB/s) |
| hash only (status, no cache): portable / SHA-NI / SHA-NI x24 | 364 MB/s / 1.9 GB/s / 18 GB/s |
| CDC cutting, one thread | 4.3 GB/s |
| size scaling 256 MB -> 1 GB | linear (~2.5 GB/s) |
| 10k x 4 KiB: commit / status cached / status no cache | 274 ms / 32 ms / 104 ms |
| commit after 1 of 10k files changed | 26 ms |
| 1 GB file: insert 5 bytes, re-commit | 324 ms, store +81 KiB |
| 1 GB file: add an identical copy | store +504 B |
| diff of two versions of a 1 GB file | 53 ms |
| checkout: restore a 1 GB file / switch versions | 0.47 s / 0.64 s |

What the numbers say:
- Committing one big file levels off at ~2.5 GB/s because CDC cutting of a
  single file is serial (4.3 GB/s). Hashing has plenty of headroom (18 GB/s).
  That makes the chunker the next thing to speed up.
- A small edit to a big file re-reads the whole file (~330 ms per GB, mostly
  the serial CDC) but stores only the changed chunk plus a few KB of
  chunk-tree nodes.

## Testing

- `tests/run.sh`: drives the real binary through init, commit, branch,
  checkout, diff, corruption detection, etc.
- `tests/prop.h`, `tests/prop.c`: a small property-testing framework. Each
  property runs N cases with a seeded RNG and a `size` that grows from 1 to
  100. A failure is shrunk to the smallest size that still fails and printed
  with a replay line (`PROP_SEED=... PROP_SIZE=... PROP_ONLY=...`). A die
  inside gyt code counts as a failed case.
- `tests/prop_test.c`: the invariants checked:
  - SHA-256: known vectors; streaming == one-shot; every backend the CPU
    reports passes its self-test and agrees with portable
  - content hash: any streaming split == the block-parallel definition
  - CDC: chunks cover the input, respect min/max, are deterministic, depend
    only on local content; an insert changes at most ~3 chunks; boundaries
    pinned by a golden value (they are part of the on-disk format)
  - codecs: decode(encode(x)) == x for manifests, trees, commits
  - chunk-tree manifests: any chunk list round-trips; one changed, inserted
    or deleted chunk rewrites at most ~2 nodes per level
  - diff: the edit script is valid and minimal (checked against a brute-force
    LCS); a binary diff's hunks rebuild the new file exactly from the old; a
    single insertion is reported as exactly that many bytes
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
| `src/base/base_hash.*` | SHA-256 backends (portable, SHA-NI, ARMv8), hex, hash set |
| `src/base/base_cdc.*` | content-defined chunk cutter (pure function over bytes) |
| `src/base/base_diff.*` | Myers O(ND) diff over any sequence, via a callback |
| `src/os/os_linux.c` | the only file that talks to the OS (incl. `OS_ParallelRun`) |
| `src/gyt/gyt_store.c` | object store + text codecs for manifest / tree / commit |
| `src/gyt/gyt_repo.c` | refs, revisions, stat cache, worktree scan, tree build/flatten |
| `src/gyt/gyt_cmd.c` | one function per CLI command |
| `src/gyt/gyt_diff.c` | `gyt diff`: unified text diff, binary change analysis |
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

Kinds: `C` chunk (raw bytes), `M` manifest, `T` tree, `K` commit, `N`
chunk-tree node. M, T and K are line-based text; `gyt cat` prints N as text
too. Files of 64 KiB or less are stored as one chunk (`whole`); larger files
use 16/64/256 KiB CDC. Every manifest records the chunker id, so you can
change chunkers later and old commits still read.

A manifest with at most 64 chunks lists them inline. Bigger ones are a
content-defined tree: chunk refs are grouped into binary `N` nodes, a group
ending after any entry whose id is 0 mod 64 (at most 256 per node), and
nodes are grouped the same way until at most 64 remain for the manifest. An
edit rewrites one node per level: for a 1 GB file that's a few KB instead of
a 1 MB chunk list.

## Not done yet (rough order)

1. Staging / partial commits, ignore file
2. Per-path chunker policy file
3. Faster chunking (parallel / SIMD CDC); it caps single-file commit speed
4. Packfiles (one file per chunk costs inodes and syscalls)
5. Compression (self-made LZ-family) and the delta layer from NOTE.md
6. Merge (3-way for text, pick-a-side for binary)
7. GC / fsck, remote sync, CRDT mode, plugin system (NOTE.md 2026-12-05)
