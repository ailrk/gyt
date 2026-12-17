# gyt performance: every slow command, measured next to git

This report covers how fast gyt runs each command that can be slow, on
repositories shaped like the ones gyt is for. Every step runs the same
command line in a gyt repository and in a git repository holding the same
files. The raw tables are in [`perf-results.md`](perf-results.md), generated
by `just perf-report`. This file explains them, lists the problems the
benchmark found (most are fixed), and says what is still slow and why.

## How it is measured

`tests/perf.sh` (run with `just perf`) is stateless: it generates its data
from fixed seeds in a temporary directory and deletes everything when done.
For each step it records wall time and peak memory, meaning the largest
single process (`tests/perf_run.c`, `wait4`). It also:

- runs `sync` before each step, so a step doesn't pay for the previous
  step's data still being written out;
- runs each command under a memory cap (systemd `MemoryMax`) and a timeout,
  so a pathological case shows up as "out of memory" or "timeout" in the
  table instead of taking the machine down;
- checks at the end of each section that the two repositories agree:
  same files, same number of commits, same branches.

Five setups, each modelled on a kind of repository:

| section | data | what it stresses |
|---|---|---|
| big binary | one 1 GiB incompressible file | game assets, video, model weights |
| many files | 20,000 text files of 4 KiB in 100 directories | source trees, asset folders |
| long history | 1,000 commits over 1,000 files | log, rebase, merge-base, fetch |
| big text | one 64 MiB file of source-like lines (1.5M lines) | generated files, scene files, logs |
| remotes | the binary and the many-files data | push, clone, pull, daemon, HTTP, partial clone, locks |

The reference machine is an AMD Ryzen 9 5900X (12 cores, 24 threads, 32
GiB) running git 2.56.1. The repositories sit on ext4 on a Samsung 980 NVMe
used only for data, which wrote about 600-770 MB/s (synced) during the
runs; every step runs at idle CPU and I/O priority while the machine is
used for other work. A run in memory (`PERF_DIR` on a tmpfs) shows CPU cost
alone.

Git runs with its defaults. That matters in two ways:

- **Flushing.** Git does not flush loose objects, refs or the index to disk;
  gyt does, unless `core.fsync=false` (see the design document, 3.1).
- **Big files.** For binary files git has no large-file extension here, so
  it stores and transfers whole files. That is the comparison gyt exists
  for.

## Summary

**Where gyt is far ahead: big binary files that change.**

| step (1 GiB file) | gyt | git |
|---|---:|---:|
| add it (new) | 0.84 s | 17.6 s |
| status after a 1-byte edit | 36 ms | 2.0 s |
| stage that edit (`add`) | 97 ms | 17.7 s |
| repository growth from it | about 90 KiB | 1.0 GiB |
| push it | 39 ms | 12.6 s |
| pull it into a clone | 0.97 s | 16.9 s |
| `stash` | 0.81 s | 28.3 s |
| `fsck` | 55 ms | 15.9 s |
| clone (same machine) | 2.1 s | 5.9 s |
| `gc` | 0.91 s | failed after 8.5 s (exit 128) |

Git hashes, compresses, stores and sends the whole file again for every
version. gyt finds the one changed chunk (design document, 3.2) and handles
about 64 KiB of it.

**Where gyt is faster on text: big merges.**

| step (64 MiB text file) | gyt | git |
|---|---:|---:|
| merge, each side edits different lines | 3.0 s | 31.1 s |
| merge, both sides edit the same lines | 1.6 s | 35.4 s |
| merge, edits interleaved line by line | 3.4 s | over 600 s (timeout) |
| full diff, 1,775 scattered lines | 0.62 s | 0.59 s |
| `gc` | 0.29 s | 63 s |

**Close to git: everyday commands on many files and a long history.**

| step | gyt | git |
|---|---:|---:|
| status, 20,000 files | 19 ms | 15 ms |
| `add -u`, 200 of 20,000 files changed | 35 ms | 29 ms |
| commit, 20,000 files | 71 ms | 47 ms |
| switch, 10% of 20,000 files changed | 215 ms | 187 ms |
| clone, 20,000 files | 1.03 s | 1.03 s |
| push, 20,000 files | 0.23 s | 2.05 s |
| log, 1,000 commits | 10 ms | 9 ms |
| rebase of 100 commits | 0.39 s | 0.43 s |
| fetch of 50 commits | 40 ms | 35 ms |
| clone, 1,000 commits | 0.35 s | 0.14 s |
| gc, 1,000 commits | 0.14 s | 0.10 s |

**Still slower:** commands that walk a long history and look into trees
(`log -- <path>` 63 ms against 7, `fsck` 0.57 s against 0.13, `log --stat`
76 ms against 13) and `ls-tree -r` (39 ms against 10). The list at the end
says why and what would fix each.

## Problems found, and what was done

The benchmark exists to find commands that blow up. These are the ones it
found, with the numbers before and after the fix.

| problem | before | after | fix |
|---|---|---|---|
| merging a text file that both sides rewrote | out of memory at 3 GB for 200,000 lines (it needed about 17 GB) | 51 ms, 92 MB | linear-space diff with a cost limit; lines unique to one side are set aside first, as git's xdiff does |
| merging edits that alternate line by line | memory grew with the square of the file: 1.6 GB at 10,000 lines, about 600 GB estimated at 200,000 | 3.4 s for 1.5M lines | merging adjacent conflicts appended to a copy of the growing conflict; now it grows in place |
| a crash in `add` on some compressible data | read past the end of a buffer (segfault) | fixed, with a property test that catches it | the second ("lazy") match search didn't stop at the end of the input |
| text files over 8 MiB | diffed and merged as binary | text up to 512 MiB | the limit is git's `core.bigFileThreshold` |
| `rebase` of 100 commits, `cherry-pick` of 50 | 4-16 s and 2-7 s on disk | 0.39 s and 0.22 s | every step flushed 8-10 files; now one flush at the end (design document, 3.1) |
| `fetch` of 50 commits | 1-4 s | 40 ms | received objects go into one pack, which is two files to flush, from 16 objects up |
| `commit` right after copying in many files | 8.6 s | 0.29 s | `syncfs` waited for every dirty page on the filesystem; now each file gyt wrote is flushed, from several threads |
| `add -u` and `commit` of a few hundred files | 0.75 s and 0.58 s | 35 ms and 71 ms | new objects go into a pack from 16 on while objects are flushed: two flushes instead of one per object |
| `switch`, `reset --hard` over an existing 1 GiB file | 34-38 s | about 1 s | renaming over the old file made ext4 write the whole new one out before the index could be flushed; gyt now removes the old file first, like git |
| writing big files out (checkout, clone) | each file was mapped back and hashed again after writing | half the I/O and mapped memory | the content hash is computed from the 4 MiB windows as they are written, one `pwrite` each |
| any command right after another | everything the previous command wrote was hashed again for 2 s; a cherry-pick re-read a 256 MiB file it hadn't touched | 7 ms | stat info is distrusted only when newer than the index file itself, as in git |
| `status`, 20,000 files | 80 ms | 19 ms | a binary index with a cache-tree, and the working tree is stat'ed on several threads, as git's preload-index does |
| `log -- <path>` over 1,000 commits | 527 ms, 515 MB | 63 ms, 38 MB | compares the two trees directly, skipping identical subtrees, instead of listing every file of both commits |
| `log --stat`, `diff --stat` across commits | 89 ms, 104 ms | 76 ms, 68 ms | the same tree comparison; small files are read once instead of twice (once to see if they are text) |
| `ls-files` | 217 ms | 11 ms | reads the index only, unless `-m`, `-d` or `-o` ask about the working tree |
| `switch`, 20,000 files, 2,000 of them changed | 678 ms | 215 ms | reads only the subtrees that differ, and doesn't scan again afterwards |
| clone of a 1,000-commit history | 2.7 s | 0.35 s | the sender's object walk and the receiver's connectivity check read every tree on one thread; they now run on several (and a latent bug in the thread helper, which could free memory a worker had just allocated, was found and fixed on the way) |
| `gc` of the same history | 1.48 s | 0.14 s | its reachability walk runs on several threads too |
| clone, 20,000 small objects | 0.91 s, a million context switches | 0.49 s | transfer threads woke each other for every object; now at most 6, woken only when someone waits |
| status with a 1,000-line `.gitignore` | +30 ms | +0 ms | plain names and `*.ext` patterns are compared directly instead of going through wildmatch, as git does |
| re-reading the same trees | a rebase step read and verified the whole tree about five times | once per process | decoded trees and file lists are cached by id |

The benchmark also found two compatibility bugs, both fixed: `commit -a`
was refused while a cherry-pick had conflicts, and `branch -q` was
rejected.

## Section by section

### One big binary file (1 GiB)

- **Hashing and status.** Re-reading the file after a `touch` takes 39 ms:
  SHA-256 in hardware on all cores, from page cache. Git needs 2 s. A
  1-byte edit costs gyt 97 ms to stage and about 90 KiB of storage.
- **Commands that write the whole file out** (`switch`, `restore`,
  `reset --hard`) take 0.6-1.3 s, about what git takes: the 1 GiB has to be
  written either way.
- **Peak memory** of about 1 GB on those steps is mapped file pages (the
  pack being read), not allocations; the kernel can reclaim them at any
  time.
- **`stash`** only records manifests: 0.81 s against git's 28 s.
- **`merge`, `cherry-pick`, `revert`, `rebase`** move only what changed:
  15-50 ms.

### Many files (20,000 x 4 KiB)

Most commands are within 1-2x of git and a few milliseconds of it. The
largest relative gaps left are `log --stat -1` (78 ms against 18: tree
reading, see below), `ls-tree -r` (39 ms against 10) and `stash pop`
(119 ms against 54). `add -A`, `push`, `gc` and `fsck` are 3-9x faster
than git's.

### Long history (1,000 commits)

- **On par with git:** `log`, `log --oneline`, `rev-parse HEAD~999`,
  `status`, `reflog`, `merge`, `rebase`, `fetch`, `pull`.
- **Clone and `gc`** now walk the history on several threads: 0.35 s and
  0.14 s, against git's 0.14 s and 0.10 s.
- **Commands that read many trees one after another** remain 3-9x slower:
  `log -- <path>`, `log --stat`, `diff --stat` across the whole history,
  `fsck` (its connectivity walk is still serial). gyt's trees are text,
  with two 64-character hashes per entry, compressed; reading one costs a
  decompression, a hash check and a parse, several times what git pays
  for its binary trees.
- **Peak memory of `rebase`** (208 MB for 100 commits) is per-step
  allocations kept until the command ends.

### Big text file (64 MiB)

- **Storage.** The file stores in 19.7 MiB, against 28.1 MiB for git,
  thanks to gyt's codec (design document, 3.1.0).
- **Diff** is as fast as git's.
- **Merge** is 10-20x faster than git's. The interleaved case, where git
  gives up after 600 s, takes 3.4 s.
- **A diff where 10% of lines move** takes 4.7 s against 2.2 s: it hits
  the diff's cost limit, which cuts the search off, and the recursion
  repeats the work.
- **Memory** for a text merge is 10-25x the file size: line tables for
  three versions, plus the pieces of the result.
- **After `gc` the repository is bigger than git's:** 200 MiB against 121
  MiB. Every version of this file changes most of its 64 KiB chunks, and gyt
  has no delta compression between versions; git does. For binary assets
  this doesn't matter, because chunks already deduplicate. For large text
  files edited all over, it does.

### Remotes

- **First push and clone** of the 1 GiB file: 1.0 s and 2.1 s, against
  12.9 s and 5.9 s for git. Over the daemon's TCP and HTTP transports a
  clone takes about 2 s.
- **Incremental work** is the point: a 1-byte edit to the 1 GiB file
  pushes about 90 KiB in 39 ms (git: 1.1 GiB in 12.6 s), and pulling it
  takes 0.97 s against 16.9 s.
- **A partial clone** (`--filter=chunks`) fetches the whole history
  without file contents; a checkout then downloads what it needs.
- **Locks** take about 10 ms per command, one round trip.

## What is still slow, and what would fix it

1. **Text trees.** Commands that read many trees (`log -- <path>`,
   `log --stat`, `fsck`, a first clone of a long history) pay for
   decompressing, hashing and parsing text trees with two hex hashes per
   entry. A binary tree encoding, or caching decoded trees between
   commands, would close most of the gap.
2. **`fsck`'s connectivity walk** is serial (its error handling uses one
   global jump buffer); it could use the same parallel walk as `gc` and
   clone, with errors collected per thread.
3. **Flushing.** gyt flushes what it writes, which git does not by
   default. With packs for anything over 16 objects this costs a few
   milliseconds per command on this disk; `core.fsync=false` (or
   `GYT_FSYNC=0`) matches git.
4. **No deltas for text.** Delta-compressing similar chunks when packing
   would close the storage gap on large text files.
5. **Rebase, cherry-pick and revert scan the working tree on every step.**
   They could scan once and then trust the index and the paths they wrote
   themselves.
6. **Text merge memory** could drop by sharing line tables between the two
   diffs against the base.
7. **`ls-tree -r`** formats each line separately; most of its 39 ms is
   building 20,000 small strings and hex ids.

## Reproducing

```sh
just perf                                   # everything, sizes below
PERF_MB=256 PERF_DIR=/dev/shm just perf     # smaller, in memory (CPU only)
PERF_ONLY="text remote" just perf           # some sections
PERF_GIT=0 just perf                        # gyt alone
just perf-report                            # regenerate docs/perf-results.md
```

Other variables: `PERF_FILES` (20000), `PERF_COMMITS` (1000), `PERF_TEXT_MB`
(64), `PERF_MEM` (the memory cap per command, 4G), `PERF_TIMEOUT` (600 s),
`PERF_KEEP=1` (keep the temporary directory), `PERF_NOSYNC=1`.
