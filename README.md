# gyt

Version control with git's model and interface, built for repositories full
of big binary files. Plain C11, no dependencies beyond libc. Files are split
into content-defined chunks (two-phase parallel FastCDC by default), each
chunk is stored once by SHA-256, and history is git's DAG:
commit -> tree -> manifest -> chunks. See `NOTE.md` for the why.

```sh
nix develop          # or: direnv allow
just build           # -O2, use this on real data  -> dist/gyt
just debug           # -O0 + ASan/UBSan, 10x slower -> dist/gyt
just test            # property tests, CLI tests on both builds, git comparison
just compat          # behaviour vs real git on random operation sequences
just prop            # property tests only (PROP_N=1000 for a longer run)
just test-arm        # property tests on aarch64 under qemu (ARMv8 SHA backend)
just bench           # benchmark; makes its own data, cleans up after
just cdc-bench       # compare chunkers on generated datasets (in memory)
just cdc-report      # regenerate docs/cdc-results.md
just compdb          # compile_commands.json for clangd
nix build            # package, runs the tests too
```

## Using it like git

```sh
gyt init
gyt config --global user.name "Ada"; gyt config --global user.email ada@example.com
gyt add -A                         # or paths, ".", -u
gyt commit -m "import assets"      # -a, --amend, -F, editor if no -m
gyt status                         # -s, --porcelain, -b, -uall
gyt diff                           # --cached, <rev>, A B, A..B, A...B, --stat, --name-status
gyt log --oneline -n 5             # ranges, ^rev, --all, --first-parent, -p, --stat, -- paths
gyt switch -c feature              # checkout -b, switch --detach, checkout -- paths
gyt restore --staged big.psd       # restore, reset --soft/--mixed/--hard, rm, mv
gyt merge feature                  # fast-forward or file-level three-way
gyt tag v1; gyt branch -d old; gyt show HEAD~1:asset.bin > old.bin
```

Commands, options, messages and exit codes follow git's. `tests/git_compat.sh`
runs the same random sequences of edits, `add`/`rm`/`mv`/`commit`/`restore`/
`reset`/`switch` and `.gitignore` changes against real git and gyt and
compares status (long and porcelain), `ls-files`, branches, commit counts and
the working tree after every step.

Also: `rev-parse`, `cat-file`, `ls-files`, `ls-tree`, `hash-object`,
`check-ignore`, `check-attr`, global `-C <dir>`, `-c key=value`, bundled
short options (`-qam msg`), the pager for `log`/`diff`/`show` on a terminal,
and colors (`color.ui`). gyt-only: `stats`, `sysinfo`, `chunk`.

Differences from git, on purpose or not yet:
- object ids are SHA-256 of gyt's own object format, not git's
- renames are detected only when the content is identical (git also pairs
  files that are >= 50% similar)
- `merge` refuses files changed on both sides instead of writing conflict
  markers (it changes nothing in that case); no rebase, stash, cherry-pick
- tags are lightweight only; no reflog (`switch -` and `@{-1}` don't work)
- no http transport yet (ssh, a local path, or `gyt daemon`)

## Remotes and running a server

```sh
gyt init --bare /srv/repos/game.gyt                 # on the server
gyt clone you@server:/srv/repos/game.gyt            # over ssh (runs `gyt serve` there)
gyt clone gyt://server/game.gyt                     # from `gyt daemon`
gyt clone /mnt/share/game.gyt                       # a local or mounted path
gyt push -u origin main; gyt pull; gyt fetch --all; gyt remote -v; gyt ls-remote
```

- **ssh** needs only `gyt` on the server's PATH (or `GYT_REMOTE_GYT=/path/gyt`;
  `GYT_SSH` replaces the ssh command, e.g. `GYT_SSH="ssh -i key"`). Access is
  whatever ssh allows, like git over ssh. `gyt serve --read-only <path>`
  is available for forced commands in `authorized_keys`.
- **`gyt daemon --base-path=/srv/repos [--export-all] [--enable=receive-pack]`**
  serves `gyt://host[:9419]/<path>` over plain TCP, like `git daemon`: no
  authentication, so pushing is off unless enabled, paths can't leave
  `--base-path`, and a repo needs a `gyt-daemon-export-ok` file unless
  `--export-all`. Each connection runs in its own `gyt serve` process.
- **Only missing chunks travel.** The sender offers the ids of everything
  the receiver might lack (skipping history and trees it already has); the
  receiver answers with the ones it doesn't store; then just those stream.
  A 1-byte edit to a 50 MB file pushes one ~75 KiB chunk plus a few KB of
  metadata.
- **Interrupted transfers resume.** Objects arrive bottom-up (chunks, then
  manifests and trees, commits last) and are kept, so running `fetch` again
  only fetches the rest. A failed `clone` keeps its directory and says so
  (git deletes it; for a 20 GB repo that would be painful).
- **Safety:** every received object is hash-checked; refs move only after a
  connectivity check shows everything they point to is present; server-side
  ref updates take a lock and compare-and-swap, so concurrent pushes can't
  lose each other's work; pushing to the checked-out branch of a non-bare
  repository is refused (git's `receive.denyCurrentBranch`).
- Remote-tracking branches (`origin/main`) work in revisions, `log`
  decorations and `branch -r`; `status` shows ahead/behind like git.

## Ignore and attribute files

`.gitignore` and `.gytignore` are read in every directory, plus
`.gyt/info/exclude` and `core.excludesFile`, with git's pattern rules and
precedence (`*`, `**`, `?`, `[...]`, `!`, leading and trailing `/`; a file
under an excluded directory can't be re-included). Where both exist in one
directory, `.gytignore` comes last and wins.

`.gitattributes` and `.gytattributes` work the same way (plus
`.gyt/info/attributes` and `core.attributesFile`). gyt acts on:

| attribute | effect |
|---|---|
| `diff`, `-diff`, `binary` | force the text diff, or gyt's binary report |
| `text`, `-text` | override the text/binary sniffing |
| `gyt-chunker=<name>` | chunker for these files (`fastcdc-2p`, `fastcdc`, `ultracdc`, `ram`, `ae`) |
| `gyt-chunk-size=<avg>` | average chunk size, e.g. `16k`, `1m` (min = avg/4, max = avg*4) |

```gitattributes
*.psd     gyt-chunk-size=256k
*.sqlite  gyt-chunker=fastcdc gyt-chunk-size=16k
*.uasset  binary
```

The chunker used is recorded in each file's manifest, so changing attributes
never breaks old commits.

## Chunkers

All behind one `Chunker` interface (`src/base/base_cdc.h`); the manifest
records which one cut each file, so they can be mixed in one repo.

| name | idea | parallel |
|---|---|---|
| `fastcdc-2p` (default) | FastCDC, but the gear hash at a position is the hash of the 64-byte window ending there, and candidates are only tested >= min (>= 64) bytes into a chunk. So candidates don't depend on where a chunk started: phase 1 finds them in any byte range on any thread, phase 2 picks cuts serially from the sorted list. Same cuts as the serial version, byte for byte. | yes, threads |
| `fastcdc` | FastCDC with normalized chunking; the original format | no |
| `ultracdc` | Hamming distance of an 8-byte window to a fixed pattern, plus a jump over low-entropy runs | no |
| `ram` | RAM, the algorithm VectorCDC vectorizes: max byte of a window at the chunk start, cut at the next byte >= it. SIMD backends: AVX2, SSE2, NEON, scalar (self-tested like the SHA ones) | SIMD |
| `ae` | asymmetric extremum: cut a window past the running maximum (scalar baseline) | no |

The full benchmark, with eight datasets modelled on game and media
repositories, SIMD backend speeds and a chunk-size sweep, is in
[`docs/cdc-benchmark.md`](docs/cdc-benchmark.md) (analysis) and
[`docs/cdc-results.md`](docs/cdc-results.md) (`just cdc-report` regenerates it).
A summary from an earlier run:

`just cdc-bench`, 64 MiB per dataset, 16/64/256 KiB, Ryzen 5900X. "New
bytes" is how much of the edited file isn't covered by the original's chunks
(less is better; 50 scattered edits cost at least ~50 chunks):

| dataset | chunker | MB/s (1 / 24 threads) | 100 B insert | 50 scattered edits | 1 MiB block insert |
|---|---|---|---|---|---|
| random | fastcdc / fastcdc-2p | 4850 / 22300 | 112 KiB | 3.6 MiB | 1.2 MiB |
| random | ultracdc | 2070 | 49 KiB | 3.1 MiB | 1.6 MiB |
| random | ram (avx2) | 30000 | 64 KiB | 18.6 MiB | 43.7 MiB |
| random | ae | 2220 | 128 KiB | 19.8 MiB | 43.7 MiB |
| text | fastcdc / fastcdc-2p | 4960 / 23800 | 83 KiB | 3.9 MiB | 1.2 MiB |
| text | ultracdc | 1440 | 32 MiB | 61 MiB | 43.8 MiB |
| text | ram | 31500 | 4.3 MiB | 62 MiB | 1.4 MiB |
| records | fastcdc / fastcdc-2p | 5100 / 21400 | 66 KiB | 3.9 MiB | 1.1 MiB |
| records | ultracdc | 2010 | 32 MiB | 63 MiB | 43.7 MiB |
| records | ram | 24500 | 64 KiB | 3.3 MiB | 1.1 MiB |
| sparse | fastcdc / fastcdc-2p | 4660 / 22500 | 1.2 MiB | 16.9 MiB | 1.1 MiB |
| sparse | ultracdc | 63500 | 243 KiB | 14.3 MiB | 3.9 MiB |
| sparse | ram | 33000 | 135 KiB | 5.5 MiB | 1.7 MiB |

What came out of it:
- **fastcdc-2p** keeps FastCDC's dedup exactly (same numbers everywhere) and
  scales with cores: 22 GB/s on 64 MiB, 35 GB/s on a 1 GB file. It is the
  default. Its cuts equal FastCDC's except when a cut falls within 64 bytes
  past `min`, which is rare.
- **RAM (VectorCDC)** is the fastest single-threaded by far (25-33 GB/s with
  AVX2), but on high-entropy data it behaves like fixed-size chunking: with a
  64 KiB window the window max is almost always 255 and the next 255 is ~256 B
  away, so after an edit the two chunkings only re-align if their starts land
  within one ~256 B gap. A large insert loses everything after it. It does
  well on structured records. Speed doesn't make up for losing dedup.
- **UltraCDC** collapses to max-size chunks on text and records. That's the
  algorithm, not the calibration: the paper's own masks at the paper's own
  sizes (2/8/64 KiB) also give 100% max-size chunks on those datasets,
  because a Hamming distance to a fixed bit pattern depends on the data's
  bit statistics. On random data it is fine.
- **Sparse data hurts FastCDC**: the gear hash over long zero runs is
  constant, so 49% of chunks are max size and edits there resync late. RAM
  does better here. A zero-run rule is a candidate improvement.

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
| commit 1 GB, 1 / 4 / 24 threads | 1.71 s / 0.49 s / 0.19 s (5.3 GB/s) |
| hash only: portable / SHA-NI / SHA-NI x24 | 350 MB/s / 1.9 GB/s / 16 GB/s |
| chunk only (fastcdc-2p): 1 / 24 threads | 4.8 GB/s / 35 GB/s |
| size scaling 256 MB -> 1 GB | linear (~5 GB/s) |
| 10k x 4 KiB: commit / status cached / status no cache | 280 ms / 32 ms / 107 ms |
| commit after 1 of 10k files changed | 27 ms |
| 1 GB file: insert 5 bytes, re-commit | 116 ms, store +90 KiB |
| 1 GB file: add an identical copy | store +504 B |
| diff of two versions of a 1 GB file | 56 ms |
| checkout: restore a 1 GB file / switch versions | 0.46 s / 0.63 s |
| push / clone (local path) / clone (daemon), 256 MB, same machine | 490 / 400 / 580 MB/s |
| push after a 1-byte edit to a 256 MB file | 13 ms, server +115 KiB |

What the numbers say:
- With two-phase chunking, a single big file commits at ~5 GB/s on tmpfs; the
  rest is writing ~15k object files. On a real disk, I/O decides.
- A small edit to a big file still re-reads it (~120 ms per GB) but stores
  only the changed chunk plus a few KB of chunk-tree nodes.
- Checkout (~2 GB/s) is now the slower direction; it writes and then
  re-reads every byte to verify.

## Testing

- `tests/run.sh`: drives the real binary through the git workflow: init,
  identity, add/commit, staging, switching with local changes, revisions,
  ignore and attribute files, merge, corruption detection, diff.
- `tests/git_compat.sh`: differential test against real git, see above.
- `tests/remote.sh`: push/clone/fetch/pull over a local path, over ssh (a
  fake ssh that runs the command locally) and over `gyt daemon`;
  non-fast-forward rejection, force and delete, tags, a 1-byte edit to a
  50 MB file, and an interrupted clone that resumes.
- `tests/prop.h`, `tests/prop.c`: a small property-testing framework. Each
  property runs N cases with a seeded RNG and a `size` that grows from 1 to
  100. A failure is shrunk to the smallest size that still fails and printed
  with a replay line (`PROP_SEED=... PROP_SIZE=... PROP_ONLY=...`). A die
  inside gyt code counts as a failed case.
- `tests/prop_test.c`: the invariants checked:
  - SHA-256: known vectors; streaming == one-shot; every backend the CPU
    reports passes its self-test and agrees with portable
  - content hash: any streaming split == the block-parallel definition
  - CDC, for every chunker: chunks cover the input, respect the bounds, are
    deterministic, depend only on local content; boundaries pinned by golden
    values (they are part of the on-disk format)
  - fastcdc-2p: candidates over random segments + selection == serial cuts
    (also on periodic data); the multi-threaded path == serial
  - every usable CDC SIMD backend == scalar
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
| `src/base/` | types, arenas, `String8`, SHA-256 backends, chunkers + SIMD backends, Myers diff |
| `src/os/os.h`, `os_linux.c` | everything OS-specific: files, mmap, threads, processes, pager, CPU features. A Windows port is one more file. |
| `src/gyt/gyt.h` | the module map and all shared types; read this first |
| `gyt_store.c` | objects on disk, codecs, chunk-tree manifests |
| `gyt_chunk.c` | chunking a buffer, two-phase on all threads when possible |
| `gyt_repo.c` | init/open, refs, revisions, ancestry, the parallel hashing pipeline, trees |
| `gyt_config.c` | git-style config files, identities |
| `gyt_index.c` | paths, pathspecs, ignore and attribute rules, the index, worktree scan |
| `gyt_worktree.c` | writing files in parallel, moving to another tree (git's two-way rule), restoring paths |
| `gyt_diff.c` | changes between file lists, text diff, binary change report, `gyt diff` |
| `gyt_status.c` | status computation and git's long/short/porcelain formats |
| `gyt_out.c` | buffered colored output, formatting, pager |
| `gyt_proto.c` | wire protocol: frames, what a peer needs, sending and receiving objects |
| `gyt_remote.c` | remotes, URLs and transports; clone, fetch, pull, push, remote, ls-remote |
| `gyt_serve.c` | the server: `serve` (stdin/stdout, for ssh) and `daemon` (TCP) |
| `gyt_stage.c` | add, rm, mv, commit, restore, reset |
| `gyt_branch.c` | checkout, switch, branch, tag, merge |
| `gyt_inspect.c` | init, config, log, show, plumbing |
| `gyt_extras.c` | stats, chunk, sysinfo |
| `src/main.c` | global options, option bundling, dispatch, help |

## Memory

No `malloc`/`free`. `main` reserves one 16 GB virtual arena (only touched
pages are backed) and every command runs on it. Short-lived work (one file,
one chunk, one batch) goes on a per-thread scratch arena inside an
`ArenaTemp` scope and is popped right after. Lazily built caches (ignore and
attribute rules, a growing index) live on the repo's arena, so code never
opens a temporary scope on it. Worker threads only write into arrays the
main thread sized beforehand. Files are `mmap`ed, never copied into memory.

## On disk (`.gyt/`)

```
HEAD                 "ref: refs/heads/master" or a commit hash
refs/heads/<name>    commit hash (refs/tags/<name> too)
objects/ab/cdef...   "gy1" + kind byte + payload, id = sha256(kind || payload)
index                the staging area: path, mode, manifest, content hash, and
                     size + mtime as a stat cache (too-fresh mtimes stored as 0)
config               git-style config; info/exclude, info/attributes
```

Commits are git's format with SHA-256 ids: `tree`, `parent`*, `author` and
`committer` (name, email, time, timezone), blank line, message.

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

1. http(s) transport; parallel object receive (clone runs ~500 MB/s today)
2. Similarity-based rename detection; content merges with conflict markers
3. Packfiles (one file per chunk costs inodes and syscalls)
4. Compression (self-made LZ-family) and the delta layer from NOTE.md
5. Chunking: a zero-run rule for sparse data; format-aware chunkers as plugins
6. Reflog, stash, rebase, annotated tags
7. Windows (`os_win32.c`), GC / fsck, CRDT mode (NOTE.md 2026-12-05)
