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
that wrote 766 MB/s (synced) at the start of the run. The machine was busy
with other work, and earlier the same day the same disk managed only 70
MB/s, so a step that writes a gigabyte can vary a lot between runs, in both
tools. `PERF_DIR` on a tmpfs gives a CPU-only view.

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
| status after a 1-byte edit | 50 ms | 2.0 s |
| stage that edit (`add`) | 137 ms | 21.2 s |
| repository growth from it | about 90 KiB | 1.0 GiB |
| push it | 170 ms | 87 s |
| pull it into a clone | 0.93 s | 37 s |
| `fsck` | 0.62 s | 16.7 s |
| `gc` | 57 s | ran out of memory at the 3 GB cap after 114 s |

Git hashes, compresses, stores and sends the whole file again for every
version. gyt finds the one changed chunk (see the design document, 3.2) and
handles about 64 KiB. Clones of a single large version are close: 17.8 s
for gyt against 24.3 s for git, with the disk as the limit for both.

**Where gyt is faster on text: big merges and diffs.**

| step (64 MiB text file) | gyt | git |
|---|---:|---:|
| merge, each side edits different lines | 4.8 s | 31.2 s |
| merge, both sides edit the same lines | 2.7 s | 27.8 s |
| merge, edits interleaved line by line | 2.9 s | over 600 s (timeout) |
| full diff, 1,775 scattered lines | 0.65 s | 0.61 s |
| `gc` | 0.43 s | 58.5 s |

**Where gyt is slower: many small operations.** On 20,000 files most
commands take 2-5x git's time. In absolute terms that is still milliseconds:
`status` takes 52 ms against 17 ms, `diff` 81 ms against 22 ms. A few gaps
are bigger and have known causes:

- **Flushing to disk.** `add -u` and `commit` take 0.6-0.75 s against git's
  30-40 ms, mostly waiting for the disk to flush every new object, which
  git doesn't do.
- **The index format.** gyt's index was text, parsed on every command. It
  is now binary, with a cache-tree (design.md 4.1).
- **Local clones.** These are 2-10x slower than git's: git copies packs
  as they are, gyt re-verifies every object.

The list at the end covers each gap.

## Problems found, and what was done

The benchmark exists to find commands that blow up. These are the ones it
found, with the numbers before and after the fix.

| problem | before | after | fix |
|---|---|---|---|
| merging a text file that both sides rewrote | out of memory at 3 GB for 200,000 lines (it needed about 17 GB) | 51 ms, 92 MB | linear-space diff with a cost limit; lines unique to one side are set aside first, as git's xdiff does |
| merging edits that alternate line by line | memory grew with the square of the file: 1.6 GB at 10,000 lines, about 600 GB estimated at 200,000 | 2.9 s for 1.5M lines | merging adjacent conflicts appended to a copy of the growing conflict; now it grows in place |
| a crash in `add` on some compressible data | read past the end of a buffer (segfault) | fixed, with a property test that catches it | the second ("lazy") match search didn't stop at the end of the input |
| text files over 8 MiB | diffed and merged as binary | text up to 512 MiB | the limit is git's `core.bigFileThreshold` |
| `rebase` of 100 commits, `cherry-pick` of 50 | 4-16 s and 2-7 s on disk | 0.5 s and 0.3 s on a quiet disk | every step flushed 8-10 files; now one flush at the end (design document, 3.1) |
| `fetch` of 50 commits | 1-4 s | 0.15-0.3 s | received objects go into one pack, which is two files to flush, from 16 objects up |
| `commit` right after copying in many files | 8.6 s | 0.29 s | `syncfs` waited for every dirty page on the filesystem; now each file gyt wrote is flushed, from several threads |
| `switch`, `reset --hard` over an existing 1 GiB file | 34-38 s | 0.55 s | renaming over the old file made ext4 write the whole new one out before the index could be flushed; gyt now removes the old file first, like git |
| any command right after another | everything the previous command wrote was hashed again for 2 s; a cherry-pick re-read a 256 MiB file it hadn't touched | 7 ms | stat info is distrusted only when newer than the index file itself, as in git |
| `log -- <path>` over 1,000 commits | 527 ms, 515 MB | 60 ms, 39 MB | compares the two trees directly, skipping identical subtrees, instead of listing every file of both commits |
| `ls-files` | 217 ms | 16 ms | reads the index only, unless `-m`, `-d` or `-o` ask about the working tree |
| `status`, 20,000 files | 80 ms | 52 ms | the index records the tree it equals, so status doesn't re-read HEAD's tree after a commit |
| `switch`, 20,000 files, 200 of them changed | 85 ms | 39 ms (git 24 ms) | reads only the subtrees that differ; the index then records the new tree, and the list of carried changes reuses the state the switch just made instead of scanning again |
| clone, 20,000 small objects | 0.91 s, a million context switches | 0.49 s | 24 transfer threads spent their time waking each other; now at most 6 |
| re-reading the same trees | a rebase step read and verified the whole tree about five times | once per process | decoded trees and file lists are cached by id |

The benchmark also found two compatibility bugs, both fixed: `commit -a`
was refused while a cherry-pick had conflicts, and `branch -q` was
rejected.

## Section by section

### One big binary file (1 GiB)

- **Hashing and status.** Re-reading the file after a `touch` takes 59 ms:
  SHA-256 in hardware on all cores, from page cache. Git needs 2 s. A
  1-byte edit costs gyt 137 ms to stage and about 90 KiB of storage.
- **Commands that write the whole file out** are `switch`, `restore` and
  `reset --hard`. They take about 0.5 s, as git's do, when the data fits
  in the page cache. Two of these steps took 14 s for gyt and not for git:
  gyt flushes the index afterwards, and on ext4 that flush can wait until
  the kernel has written the new 1 GiB file to disk. Git doesn't flush the
  index by default (item 1 at the end).
- **Peak memory** of about 2 GB on those steps is mostly mapped file pages,
  not allocations: the pack being read, plus the new file mapped again to
  check its content hash after writing (design document, 4.5). The kernel
  can reclaim these pages at any time.
- **`stash`** is fast because it only records manifests: 0.77 s against
  git's 30 s.
- **`merge`, `cherry-pick`, `revert`, `rebase`** move only what changed:
  0.02-0.1 s. One run of `merge` took 3 s, re-reading the 1 GiB file from
  disk after the page cache had been emptied.

### Many files (20,000 x 4 KiB)

Each command has a fixed cost of 30-50 ms that git doesn't pay:

- **Parsing the index.** It is text: one line per file, with two hex hashes.
- **The scan.** It stats every file, like git, but from one thread.

Writing new objects costs more because each is flushed:

- `add -u` of 200 changed files takes 0.75 s, against 41 ms for git.
- `commit` takes 0.58 s against 30 ms, since it writes about 100 trees.

`stash` and `sparse-checkout` take 2-5x git's time, `switch` about 1.5x. `gc` and
`fsck` are as fast as git's or faster.

### Long history (1,000 commits)

- **On par with git:** `log`, `log --oneline`, `rev-parse HEAD~999`,
  `status` and `reflog`.
- **`log --stat` and `diff --stat` across many commits** take 3-5x git's
  time, because each file version's size and line counts are computed from
  its manifest and content.
- **`rebase` of 100 commits** takes 1.6 s against 0.43 s for git. Each step
  still scans the working tree and builds every tree. Peak memory is 206 MB
  because per-step allocations aren't freed until the command ends.
- **`clone`** takes 2.7 s against 0.26 s. Git hands over its pack as it is;
  gyt walks the history and verifies and sends each object.

### Big text file (64 MiB)

- **Storage.** The file stores in 19.7 MiB, against 28.1 MiB for git,
  thanks to gyt's codec (design document, 3.1.0).
- **Diff** is as fast as git's.
- **Merge** is 6-10x faster than git's. The interleaved case, where git
  gives up after 600 s, takes 2.9 s.
- **Two diffs are about 2x git's time.** When both sides rewrite every line,
  the merge takes 6.2 s against 2.7 s. When 10% of lines move, the diff
  takes 4.3 s against 2.0 s. Both hit the diff's cost limit, which cuts
  the search off, and the recursion repeats the work.
- **Memory** for a text merge is 10-25x the file size: line tables for
  three versions, plus the pieces of the result.
- **After `gc` the repository is bigger than git's:** 200 MiB against 121
  MiB. Every version of this file changes most of its 64 KiB chunks, and gyt
  has no delta compression between versions; git does. For binary assets
  this doesn't matter, because chunks already deduplicate. For large text
  files edited all over, it does.

### Remotes

- **First push and clone** run at disk speed, as git's do: 17-19 s for a
  1 GiB file. Over the daemon's TCP and HTTP transports it takes 31-33 s.
- **Incremental work** is the point:
  - a 1-byte edit to the 1 GiB file pushes about 90 KiB in 170 ms;
  - git pushes 1.1 GiB in 87 s;
  - pulling the edit takes 0.93 s against 37 s.
- **A partial clone** (`--filter=chunks`) fetches the whole history in
  0.5 s, without file contents. A checkout then downloads the contents of
  the files it needs.
- **Locks** take 60-160 ms per command, which is one round trip.

## What is still slow, and what would fix it

1. **Flushing.** Flushing every new object costs 0.3-0.7 s per small
   commit on a slow disk. Flushing the index after writing a big file
   can wait for that file to reach the disk (14 s for 1 GiB). `core.fsync=false` (or `GYT_FSYNC=0`) matches git's default
   behaviour. Writing small commits' objects into a pack would keep the
   durability for one flush.
2. **The index.** Done: binary, with raw hashes and git's cache-tree
   (`ls-files` 17 -> 11 ms, a one-file commit 93 -> 56 ms on 20,000 files).
   The rest of `status`'s gap was the working-tree scan: one `stat` per
   file, all on one thread (40 ms on 20,000 files, three quarters of it in
   the kernel). The scan now takes each entry's kind from the directory
   listing and stats only the files, on several threads, as git's
   preload-index does: `status` 40 -> 15 ms, `add -u` -> 28 ms.
   `commit` then spent three quarters of its time decompressing and
   decoding every tree of HEAD to list what changed. It now compares the
   old and new trees as git's diff-tree does, skipping subtrees with the
   same id, and reads HEAD's whole file list only when it prints a status:
   a one-file commit 50 -> 26 ms (15 ms with `-q`), against git's 35.
   Small files are now one object each instead of two (design.md 3.2):
   `add -A` of 20,000 files 407 -> 314 ms, a clone 870 -> 724 ms.
3. **No deltas for text.** Delta-compressing similar chunks when packing
   would close the storage gap on large text files.
4. **Rebase, cherry-pick and revert scan the working tree on every step.**
   They could scan once and then trust the index and the paths they wrote
   themselves.
5. **Local clone re-verifies every object.** A local clone could copy
   packs and verify them in parallel.
6. **Checkout reads the written file back to check it.** That doubles the
   I/O and the mapped memory for big files. The content hash could be
   computed from the chunks as they are written.
7. **Text merge memory** could drop by sharing line tables between the two
   diffs against the base.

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
