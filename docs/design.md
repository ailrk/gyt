# gyt design

This document explains how gyt works and why it is built the way it is. It
follows the data: how files are stored, how the working tree is tracked,
how changes are shown, how repositories talk to each other, and how the
code is organized.

Contents

1. [Goals](#1-goals)
2. [The big picture](#2-the-big-picture)
3. [Storing data](#3-storing-data)
4. [The working tree](#4-the-working-tree)
5. [Diff](#5-diff)
6. [Merge](#6-merge)
7. [Remotes](#7-remotes)
8. [Performance and hardware](#8-performance-and-hardware)
9. [Code structure](#9-code-structure)
10. [Testing](#10-testing)
11. [Limits and next steps](#11-limits-and-next-steps)

---

## 1. Goals

gyt is version control for repositories dominated by large binary files:
game assets, textures, 3D scenes, video, datasets, model weights.

**What it must do**

- **Store changes, not copies.** Editing a few bytes of a large file should
  cost roughly the size of the edit, not the size of the file.
- **Transfer changes, not copies.** Push and pull should send only what the
  other side lacks.
- **Feel like git.** People already know git. Same commands, same options,
  same messages, same model of commits, branches and the index.
- **Be fast on big data.** Use all cores and the CPU's hash instructions;
  never read a file that hasn't changed.
- **Last.** Plain C11, no third-party libraries, all platform code in one
  place, so the program can be built and ported for a long time.

**What it is not**

- Not a git storage backend. Object ids are gyt's own (SHA-256 over gyt's
  object format). gyt cannot read or write git repositories.
- Not a large-file proxy like git-lfs. There is no pointer file and no
  separate server: big files are first-class objects in history.

---

## 2. The big picture

gyt keeps git's data model and adds one level below files: chunks.

```
 ref ──> commit ──> tree ──> tree ...
                     │
                     └──> manifest ──> [chunk-tree nodes] ──> chunks
```

- A **commit** points to a **tree** and to its parent commits.
- A **tree** is a directory listing. Each entry points to another tree or to
  a file: a small file's one **chunk** (as git's points to a blob), or a
  bigger file's **manifest**.
- A **manifest** describes one version of one file: its size, a hash of its
  whole content, and the ordered list of **chunks** that make it up. For
  big files, that list is stored as a small tree of **nodes**.
- A **chunk** is a piece of a file, typically 16-256 KiB, cut at
  content-defined boundaries.

Every one of these is an **object**, stored once under the SHA-256 of its
contents. Two files that share bytes share chunks. Two versions of a file
share every chunk that the edit did not touch. Two commits that share a
directory share its tree object.

On top of that sit the familiar pieces:

```
working tree  <──>  index (staging area)  <──>  HEAD commit  <──>  refs
                                                     │
                                          other repositories (fetch/push)
```

---

## 3. Storing data

### 3.1 Objects and the store

Objects live in `.gyt/objects/ab/cdef...`, one file each, named by their id
("loose" objects), or in packs when one operation writes many of them
(section 3.1.1).

```
file contents:  "gy1" | kind | payload
id:             SHA-256(kind || payload)
```

There are five kinds:

| kind | byte | payload |
|---|---|---|
| chunk | `C` | raw file bytes |
| node | `N` | part of a manifest's chunk list (binary) |
| manifest | `M` | one file version (text) |
| tree | `T` | a directory listing (text) |
| commit | `K` | git-style commit (text) |

Manifests, trees and commits are text so they can be inspected with
`gyt cat-file -p`. Chunks are raw. Nodes are binary because they hold
long lists of ids and are read only by gyt.

Rules the store follows:

- **Write once.** If an object file exists, writing it again is a no-op.
- **Atomic writes.** An object is written to a temporary file and renamed
  into place. A crash never leaves a half-written object under a real id.
  Several threads (or processes) may write the same object at the same time;
  they all produce identical bytes and the last rename wins harmlessly.
- **Durable before referenced.** A rename survives a crash only if the data
  reached the disk first, or the filesystem may keep the new name with an
  empty file. So, unless `core.fsync` is off (or `GYT_FSYNC=0`): refs, the
  index, `HEAD`, config and pack indexes (all written as temporary file +
  rename) are flushed before the rename and their directory after it; a
  pack's data is flushed before its index is written; and loose objects,
  which an `add` may write by the hundred, are not flushed one by one but
  remembered and flushed together (with their fan-out directories) right
  before a ref or the index is written, the moment something starts
  pointing at them. Many of them are flushed from several threads at
  once, which the filesystem's journal turns into a few disk flushes.
  (`syncfs`, one call for the whole filesystem, looks cheaper but waits
  for every dirty page on it, whoever wrote it: a commit right after
  copying 80 MB of files took 8 s on a slow disk.) On an NVMe disk this
  costs about 1 ms per command.
- **One flush per multi-step command.** `rebase`, `cherry-pick` and
  `revert` write a commit, the index, a ref and the todo file for every
  step: 8-10 flushes each, which made a 100-commit rebase take 4-16 s on
  a disk instead of 1 s. The steps run as a *sync batch*: nothing is flushed
  per step; the files written are remembered (each once) and flushed
  together at the end, objects first, also when the command stops on a
  conflict or dies. The batch starts only once the state files (where the
  command started, its todo list) and anything finished before (a resolved
  step committed by `--continue`) have been flushed the normal way.

  What a crash during the steps can do: the steps since the batch began
  may be lost, and since refs are written per step without their objects
  being flushed first, the branch (or HEAD, in a rebase) can be left
  naming a commit that never reached the disk. `fsck` then reports it
  missing. What it can't do is lose the starting point: `--abort` reads it
  from the state files, which were flushed before the first step, and
  moves the branch back to a commit that was already on disk (the reflog
  also has it). A crash-proof variant would update the branch only at the end, or
  flush each step's objects before its ref (one flush per step instead of
  one per command).
  Reflog appends and working-tree files are not flushed, as in git.
- **Verified reads.** Every read recomputes the hash and compares it with the
  id. Corruption is detected the moment the object is used, and
  `gyt fsck` checks everything at once (9.3).
- **Fan-out directories.** The 256 directories `00`..`ff` are created at
  `init`, so storing an object never needs a `mkdir`.

#### 3.1.0 Records and compression

What is stored for an object (a loose file, or an entry in a pack) is a
record:

```
"gy1" kind payload                    stored as is
"gyz" kind u32le(size) lz-stream      compressed
```

The id is always the hash of the uncompressed `kind || payload`, so
compression changes nothing about identity or deduplication, and both kinds
of record can sit side by side in one repository. New objects are
compressed unless that doesn't pay: an object whose byte entropy (sampled,
order 0) is above 7.5 bits is stored as is without trying (compressed
media, random data: the common case for big files, at no cost), and a
compressed record is kept only if it is at least 5% smaller.
`core.compression` (or `GYT_COMPRESS`) sets the level, 1 to 3, 0 for off;
1 is the default, since 2 and 3 gain about 1%.

The codec is gyt's own (`src/base/base_lz.c`, no library), in the deflate
family: LZ77 matches from hash chains with one step of lazy matching
(window 16 MiB, matches from 4 bytes), then two canonical Huffman codes
(literals and lengths; distances) of at most 15 bits, per block of 256 KiB;
a block that doesn't shrink is stored. Large values are a code plus extra
bits, two codes per power of two. The decoder checks everything and simply
fails on a malformed stream, since compressed records also arrive from the
network; the property tests feed it random bytes, flipped bits and
truncated streams under AddressSanitizer.

Measured on one aarch64 core: on source code and documentation in
64 KiB chunks it compresses 3.3-3.5x, against 3.5x for gzip -6 on the same
chunks, at about 110 MB/s, and decompresses at about 400 MB/s. A mixed
389 MB sample (129 MB of Python source, 61 MB of documentation, 200 MB of
random data) stores in 247 MB instead of 380 MB; `add` takes 0.56 s
instead of 0.42 s.

An older gyt can't read compressed records; with `core.compression=0` new
objects stay readable by it. Over the network nothing changes for older
peers (7.2).

#### 3.1.1 Packs

Creating a file per object is the slow part of storing a lot of data: a
1.3 GB directory is about 37,000 objects, and the filesystem spends more
time creating inodes and directory entries than gyt spends hashing. So an
operation that will write many objects appends them to one pack file
instead:

```
objects/pack/pack-<hex>.pack   "gypack1\n", then objects back to back,
                               each exactly the bytes of a loose object
objects/pack/pack-<hex>.idx    "gyidx1\n\0", u64 count, u32 fanout[256],
                               then { id[32], u64 offset, u64 length } sorted by id
```

`<hex>` is the hash of the sorted ids. Two places pack: the hashing
pipeline (`add`, `commit -a`) when its estimate of new objects is over the
threshold, and receiving objects (`clone`, `fetch`, `push` to a server).
The threshold is 16 objects while objects are flushed (`core.fsync`, the
default): a pack is two files to flush, where loose objects need a flush
each, and on a slow disk staging 200 changed files spent most of its 0.75 s
flushing. With flushing off it is 1024 (`PACK_MIN_OBJECTS`), where the cost
is creating files. Smaller operations write loose objects, and automatic gc
merges small packs (3.1.2). `GYT_PACK=always` / `never` overrides the
choice.

- **Writing.** `Pack_Begin` opens `objects/pack/tmp-<pid>-<n>.pack`;
  while it is open `Store_Put` reserves an offset under a spinlock and
  `pwrite`s the object there, so all threads append to one file. An
  in-memory table of what the open pack holds keeps the write-once rule
  and lets a read find an object written moments ago.
- **Sealing.** `Pack_End` sorts the entries, renames the pack to its final
  name and then writes the `.idx` (tmp + rename). Readers only look at
  `.idx` files, so a pack becomes visible complete or not at all. A process
  that dies leaves its tmp file, and the next writer deletes tmp files whose
  process is gone. Receiving seals every 128 MB, so an interrupted clone
  keeps most of what arrived.
- **Reading.** Packs are mapped when first needed; a lookup is a binary
  search within the fanout bucket. `Store_Get` and `Store_Exists` look in
  packs, then loose files; a miss in `Store_Get` rescans the pack
  directory once, for packs other processes sealed. Reads are verified
  by hash exactly as for loose objects.

Packs are never rewritten in place; `gc` replaces them.

#### 3.1.2 gc

- **`gyt gc`** walks everything reachable from refs, HEAD and the index
  (commits, trees, manifests and nodes are read, on several threads as in
  7.3; chunks are leaves), and
  copies it into one new pack, verifying every object's hash on the way.
  Then the packs and loose objects that existed when it started are
  deleted. Unreachable objects younger than `gc.pruneExpire` (default
  `2.weeks.ago`; `--prune=now|never|<n>.<unit>.ago`) are packed too rather
  than deleted: an `add` running at the same time has written objects that
  no ref or index names yet.
- **`gyt gc --auto`** runs after `commit`, after a fetch that brought
  objects, and on a server after a push. It does nothing until there are
  more than `gc.auto` (6700, estimated from one fan-out directory like git)
  loose objects or `gc.autoPackLimit` (50) packs. Then it merges the loose
  objects and the small packs, geometrically: going from the smallest pack
  up, a pack joins the merge while it holds fewer than twice the objects
  merged so far. A big pack stays as it is, so a large repository isn't
  rewritten for every few commits. It copies and never prunes, so it
  needs no reachability walk and cannot lose anything. `gc.auto=0` turns it
  off.
- **Safety.** The new pack is sealed before anything is deleted, so an
  interrupted gc leaves at worst some objects stored twice. Only what was
  listed at the start is deleted; packs and loose objects that other
  processes write meanwhile are left alone. `.gyt/gc.pid` keeps two
  gcs from running at once (a lock left by a dead process is taken over).
- **Freshening.** A write that finds its object already stored (an `add`
  of content that was there before, unreachable and old) touches the loose
  file, or the pack holding it, if it is more than an hour old. gc reads
  the mtimes again right before deleting, and keeps anything that is now
  inside the grace period. Without this, a gc whose walk ran before the
  `add` updated the index would delete an object the index now names. As
  in git, a window of microseconds remains between that last check and the
  deletion. Automatic gc never prunes.

### 3.2 Chunking

**Why chunks.** If files were stored whole, any edit would store a new copy.
Cutting a file into fixed-size blocks helps with in-place edits but fails on
insertions: inserting one byte shifts every later block, and none of them
match the old ones anymore.

**Content-defined chunking (CDC)** fixes that. Instead of cutting every N
bytes, it cuts where the content says so. A rolling hash slides over the
bytes; wherever the hash matches a pattern, a chunk ends. An insertion only
changes the chunks around it, because the cut points further along depend
only on the bytes near them, and those bytes didn't change.

**FastCDC** is the classic fast CDC. It uses a "gear" hash, which is very
cheap per byte:

```
hash = (hash << 1) + gear[byte]
```

and cuts when the top bits of the hash are zero. Two masks are used: a
stricter one before the average size and a looser one after, which keeps
chunk sizes close to the average ("normalized chunking"). No cut happens
before the minimum size; one is forced at the maximum.

**Two-phase FastCDC (gyt's default, `fastcdc-2p`).** Normal FastCDC is
sequential: where a chunk ends decides where the next one starts. gyt
removes that dependency with one observation. Because the hash shifts left
by one bit per byte, after 64 bytes all older bytes have shifted out. So
the hash at any position depends only on the 64 bytes before it. And since
no cut is tested within the minimum size (16 KiB) of a chunk's start, the
hash at a tested position never reaches back past the chunk's start.

That splits chunking into two phases:

1. **Find candidates, in parallel.** Split the file into 4 MiB segments.
   Each thread scans its segment (with 63 bytes of warm-up) and records
   every position where the hash passes the loose mask, and whether it also
   passes the strict one.
2. **Pick cuts, serially.** Walk the sorted candidate list and apply
   FastCDC's rules (minimum, strict before average, loose after, forced
   maximum). This touches only the candidates, about one per 16 KiB, so it
   is nearly free.

The result is byte-for-byte identical to chunking the same file
sequentially; a property test checks this on random data and random
segmentations. On 24 threads it chunks at 20-35 GB/s, against 4-5 GB/s for
one thread.

**Small files** (64 KiB or less) are stored as a single chunk: chunking them
would only add overhead. The tree entry and the index name that chunk
directly, with no manifest, so a small file is one object, as in git (its
id is SHA-256 of "C" and the bytes, much like a git blob id). A manifest
would add nothing the entry doesn't already hold: the size and content
hash are in the entry, and the chunk list would have one item. For 20,000
small files this halves the objects an `add` writes and a clone sends
(`add -A` 407 -> 314 ms, `commit` 72 -> 53 ms, a clone 870 -> 724 ms, the
store 39 -> 31 MB).

The size decides which kind an entry names, so nothing records it, and the
64 KiB limit is part of the format: if it could change, the same file could
be stored two ways and identical trees would get different ids.
Repositories written before this rule have manifests for small files too.
Readers tell the two apart by the object's kind, from its header alone,
and files keep their manifest until they change, so old and new entries mix
freely. (In a partial clone a missing small object is a chunk left out by
the filter: manifests are always fetched.) Older gyt binaries can't read
the new entries: they stop with "object ... is a 'C', expected 'M'" and
change nothing.

**Other chunkers** are available behind the same interface and can be
chosen per path: plain `fastcdc`, `ultracdc`, `ram` (the algorithm
VectorCDC accelerates with SIMD), and `ae`.
[cdc-benchmark.md](cdc-benchmark.md) compares them; in short, `fastcdc-2p`
is the only one that never loses all deduplication after a shift.

**Chunk boundaries are part of the format.** Changing the gear table or the
masks would change every chunk, and new versions would stop deduplicating
against old ones. Golden-value tests pin the boundaries of every chunker.
Each manifest records which chunker cut it (for example
`fastcdc-2p:16384/65536/262144`), so mixing chunkers in one repository is
always safe.

### 3.3 Manifests and the chunk tree

A manifest is text:

```
chunker fastcdc-2p:16384/65536/262144
size 1073741824
content 9f86d0...
chunks 14224
depth 2
<node-id> <bytes> <chunks>
<node-id> <bytes> <chunks>
...
```

For a small file (64 chunks or fewer), `depth` is 0 and the lines are the
chunks themselves (`<chunk-id> <length>`).

**Why a tree.** A 1 GB file has about 15,000 chunks. If the manifest listed
them all, every one-byte edit would store a new 1 MB manifest, which
dwarfs the 64 KB chunk that actually changed. So the list is stored as a
tree of nodes:

- Chunk entries are grouped into level-1 nodes. A node ends after any entry
  whose id is 0 modulo 64, or at 256 entries. The grouping is decided by the
  content (the ids), not by position, so an insertion only changes the node
  it lands in. This is the same trick CDC uses on bytes, applied to the
  chunk list ("prolly tree").
- Nodes are grouped the same way into level-2 nodes, and so on, until at
  most 64 entries remain. Those go into the manifest.

An edit now rewrites one node per level plus the manifest: a few KB for a
1 GB file. A property test checks that changing, inserting or deleting one
chunk in a long list writes at most two nodes per level.

Node format (binary, little endian): one byte for the level, then entries.
Level-1 entries are a 32-byte chunk id and a 4-byte length; higher levels
are a 32-byte node id, an 8-byte byte count and an 8-byte chunk count.

### 3.4 The content hash

Each manifest also records a hash of the file's whole content. It doesn't
depend on how the file was chunked, so status can compare files across
chunkers, and checkout can verify what it wrote.

To compute it in parallel, it is defined over 1 MiB blocks:

```
content = SHA-256("gyt-content-1" || size as u64 || SHA-256(block 0) || SHA-256(block 1) || ...)
```

Each block hash is an independent job, so a single huge file hashes on all
cores.

### 3.5 Trees and commits

A tree has one line per entry, with the name last so it can contain spaces:

```
<kind> <id> <content-hash> <size> <name>
```

`kind` is `f` (file), `x` (executable) or `d` (directory). Storing the
content hash and size in the tree lets status and diff compare files without
opening their manifests.

Entries are written in the order their full paths sort, with a directory
sorting as `name/`. That makes "flatten a tree into a path list" produce a
sorted list for free.

Every tree is checked when it is decoded, wherever it came from. An entry
name must be one path component: not empty, `.` or `..`, with no `/` or
NUL, and never `.git` or `.gyt` in any letter case (also with the trailing
dots and spaces Windows ignores, and the 8.3 forms `git~1`/`gyt~1`). Names
must be unique. A tree that breaks a rule is refused, so a clone or checkout
of a hostile repository stops before it writes anything; `fsck` reports such
trees. This follows git's `verify_path`.

Commits use git's format, with SHA-256 ids:

```
tree <id>
parent <id>
author Ada <ada@example.com> 1797368555 +0100
committer Ada <ada@example.com> 1797368555 +0100

message
```

### 3.6 Refs, HEAD and revisions

Refs are files holding an id, like git's loose refs: `refs/heads/<branch>`,
`refs/tags/<tag>`, `refs/remotes/<remote>/<branch>`. `HEAD` holds either
`ref: refs/heads/<branch>` or a commit id (detached). A ref may itself hold
`ref: <other>`; `refs/remotes/origin/HEAD` uses this.

Every ref write is a compare-and-swap, as in git's ref transactions. The
writer takes `<ref>.lock` (waiting up to a second for another writer) and
checks the ref still holds what this process read from it earlier; if
another process moved it in between, the write is refused and nothing
changes. Two commits racing on one branch can't drop each other: one of them
fails with a message. Each process remembers the refs it read, so callers
don't pass old values around.

Revision syntax follows git: `HEAD`, `@`, branch, tag, remote branch, a
unique hex prefix of at least four digits, then any chain of `~N`, `^`, and
`^N`. Names are looked up in git's order (`refs/<name>`, then tags, heads,
remotes). Ranges `A..B`, `A...B` and `^A` are supported where git supports
them (log, diff).

---

## 4. The working tree

### 4.1 The index

The index (`.gyt/index`) is the staging area: the list of files the next
commit will contain, sorted by path. For each file it records the manifest,
the content hash, the size, the executable bit, and the file's modification
time.

**Format.** The file is binary ("gytindex3", little-endian): a header, one
fixed 96-byte record per file (size, modification time, flags, the path's
place in a string table, the manifest and content hashes as raw bytes),
the cache-tree records, the paths, and a SHA-256 of everything before it.
Loading it is a checksum and a pass over the records, with no parsing:
`ls-files` on 20,000 files went from 17 ms to 11 ms, and the file from
3.4 MB to 2.1 MB. A damaged index is reported as corrupt rather than
misread. The earlier text format ("gytindex2") is still read, and the next
write upgrades it.

**Cache-tree.** As in git, the index remembers the tree id of every
directory whose entries haven't changed since the index was last turned
into a tree, and the root's. Adding or removing a path forgets the
directories above it; `reset`, which replaces the whole index, forgets
them all. A commit then takes the remembered trees as they are and hashes
only the directories on the way to what changed: a one-file commit in a
20,000-file tree went from 93 ms to 56 ms. A remembered tree is used only
if its object exists, and `gc` keeps them, as git keeps the cache-tree's.
`status` uses the root: when HEAD's tree is the one the index remembers,
it compares against the index instead of reading HEAD's tree.

The size and modification time make it a **stat cache** too: if a file on
disk has the same size and modification time as its index entry, gyt
assumes it is unchanged and doesn't read it. That is why `status` on 10,000
unchanged files takes 32 ms.

**Racy timestamps.** A file modified twice within the clock's granularity
could keep the same modification time and look unchanged. gyt avoids this
the way git does: when it reads the index, an entry whose modification time
is at or after the index file's own is not trusted, and the file is hashed
again. Both times come from the same filesystem clock, so this holds
whatever its granularity. (gyt used to distrust anything younger than two
seconds instead, which made every command in a quick sequence re-hash what
the previous one had just written: a cherry-pick re-read a 256 MiB file
it hadn't touched.)

**Refresh.** Whenever gyt hashes a tracked file because its timestamp
changed and finds the content unchanged (a `touch`, a copy that preserved
bytes), it writes the new timestamp into the index. Git does the same.

Several gyt processes may run in one repository at once (an editor polls
`status`, the user runs `add`). The index is protected like git's, by
`.gyt/index.lock`:

- **Commands that change the index** (add, rm, mv, commit, restore, reset,
  checkout, switch, merge, stash, rebase, cherry-pick, revert,
  sparse-checkout, clone, pull) take the lock when they first read the
  index and hold it to the end. Another such command waits up to a second,
  then gives up with git's "index.lock: File exists" message.
- **Other commands** (status, diff, ...) only refresh stat info. They save
  it if they can take the lock and the index is still the one they read;
  otherwise they skip the save. It is only a cache, and the next command
  redoes it.
- **A save of real changes** that finds the index changed under it is
  refused, rather than overwriting the other process's work.
- **Changing the working tree** takes the lock first. If the index changed
  since it was read, the command stops before touching a file.
- **Lock files are removed** when the process exits, dies or is
  interrupted. A rebase `exec` step releases the lock while its command
  runs, and reads the index and refs again afterwards.

### 4.2 Scanning and ignore rules

A scan walks the working tree and lists every file that is tracked, or
untracked and not ignored. It never reads file contents; it uses `lstat`
and the index. Entries in each directory are visited in the order their
full paths sort (directories as `name/`), so the result is sorted without
a global sort.

A tracked file counts as unchanged when its size, mtime and a 32-bit
fingerprint of its ctime and inode all match the index, as in git. The
fingerprint catches a write that keeps size and mtime (`touch -r`,
`rsync -t`). It sits in a field that indexes written before it had as 0,
and 0 means "not recorded". `core.checkStat=minimal` compares size and
mtime only, for filesystems whose inode numbers aren't stable.

Ignore rules follow git exactly:

- Sources, from lowest to highest priority: the global excludes file
  (`core.excludesFile`), `.gyt/info/exclude`, then `.gitignore` and
  `.gytignore` in each directory from the root down to the file's
  directory. Deeper files win; within a directory `.gytignore` comes last.
  The last matching pattern decides.
- Patterns use git's wildmatch: `*` and `?` don't cross `/`, `**` between
  slashes matches any number of directories, `[...]` classes, `\` escapes.
  A pattern without a slash matches the name at any depth; a leading or
  inner slash anchors it to its file's directory; a trailing slash matches
  directories only; `!` re-includes.
- A file inside an excluded directory can't be re-included. The scan doesn't
  even enter excluded directories unless something inside is tracked,
  which keeps scans fast in repositories with large ignored build folders.
- Tracked files are never ignored.

Rule files are parsed once per directory and cached for the command.

### 4.3 Attributes

`.gitattributes` and `.gytattributes` use the same matching and precedence
(plus `.gyt/info/attributes`, which wins over everything, and
`core.attributesFile`). gyt understands:

- `diff`, `-diff`, `binary` (= `-diff -merge -text`), `text`, `-text`:
  whether `diff` shows lines or the binary report.
- `gyt-chunker=<name>` and `gyt-chunk-size=<avg>`: how a file is chunked.
  The minimum becomes avg/4 and the maximum avg*4.

So chunking can be tuned per path, for example smaller chunks for database
files that are edited in many small places.

### 4.4 Committing: the hashing pipeline

`add` and `commit -a` must chunk, hash and store every changed file. This is
the hot path for big repositories, so it runs as a pipeline over batches of
files (at most 2048 files, and at most a quarter of RAM in total):

```
A  in parallel, per file:   mmap the file, cut chunk boundaries
A' in parallel, per piece:  big files with fastcdc-2p: two-phase chunking on all threads
B  in parallel, per piece:  hash 1 MiB content blocks; hash and store each chunk
C  serially:                combine the content hash, build and store the manifest
```

Phase B is where the work is, and its jobs are pieces of at most 1 MiB, so
the load spreads evenly no matter how file sizes are distributed: one 10 GB
file and ten thousand 1 MB files run equally well.

Files are memory-mapped, never copied into memory. Batches are bounded so
that the data mapped in phase A is still in the page cache in phase B.

`commit` itself is cheap: it builds tree objects from the index (which
already has every manifest), compares the root with the parent's, and
writes the commit.

### 4.5 Checkout: moving the working tree

`checkout`, `switch`, `reset --hard` and `merge` all move the working tree
and index from the current commit (HEAD) to another tree. One engine,
`Worktree_MoveTo`, does it, following git's **two-way merge rule**. For each
path, compare HEAD (H), the target (T), the index (I) and the working tree
(W):

- If H and T agree, the path is left alone. Local changes are carried over.
- If they differ:
  - If I differs from H (a staged change), refuse unless I already equals T.
  - Else if the file exists in W and differs from I (an unstaged change),
    refuse.
  - Else update the path to T (write it, or delete it).
- An untracked, non-ignored file where the target needs to write or delete
  a file also refuses ("would be overwritten" or "would be removed"). Ignored
  files are overwritten, as in git.

Nothing is touched unless every path passes. `--force` skips the checks and
resets every tracked path to the target.

Writing files is parallel too (`Worktree_Write`):

1. For each file in a batch: read the manifest, create a temporary file
   next to the target, and set its final size.
2. In parallel: jobs of about 4 MiB of chunks read each chunk (hash-checked)
   and `pwrite` it at its offset. One huge file uses all threads.
3. In parallel: hash what landed on disk in 1 MiB blocks and compare with
   the manifest's content hash.
4. Rename each temporary file into place.

A file is therefore either the old version or the complete, verified new
version, never something in between.

**Restoring paths** (`restore`, `checkout -- <paths>`, `reset <paths>`) is a
second, simpler engine: copy selected paths from the index or a commit into
the index, the working tree, or both.

### 4.6 Status

Status is three comparisons:

- **staged:** HEAD tree against the index, with rename detection (5.4);
- **unstaged:** the index against the working tree (tracked files only);
- **untracked:** working-tree files not in the index, collapsed to the
  topmost directory that contains nothing tracked (`dir/`), as git does.

Tracked files whose timestamps changed are hashed (in parallel) before
comparing. Output follows git's long, short (`-s`) and porcelain formats
exactly, including the hints, path quoting (non-ASCII bytes as octal
escapes, spaces quoted in short formats), and the "ahead/behind" line when
the branch has an upstream.

---

## 5. Diff

### 5.1 One diff algorithm

All diffs use Myers' O(ND) algorithm over abstract sequences, compared
through a callback. The same code diffs lines of text, chunk ids, and small
pieces of bytes. It strips the common prefix and suffix first, and if the
edit distance passes a limit it stops and reports the middle as one change
(still correct, just not minimal). Property tests check that the edit
script is valid and minimal against a brute-force LCS.

### 5.2 Text files

A file is text if attributes say so, or if neither side has a NUL byte in
its first 8 KB and both are at most 8 MB. Text files get a standard unified
diff with git's headers (`diff --git`, `index`, mode lines), so tools that
parse git diffs keep working.

### 5.3 Binary files

Lines mean nothing in a binary file, so gyt describes the change instead:

```
binary: 19.1 MiB -> 19.1 MiB (+5 B)
  pattern:  insertion
  changed:  +5 B added, -0 B removed in 1 region
  shared:   100.00% of the new file is unchanged
  storage:  73.8 KiB in 1 new chunk
  entropy:  1.92 bits/byte in added bytes
  old    ································▁·······························
  new    ································▁·······························
  shift  ································>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>  +5 B at end
  @ 0x989680  insert    +5 B
```

Finding exact changes in a 1 GB file quickly takes two levels:

1. **Coarse:** diff the two chunk-id lists (about 15,000 ids for 1 GB). This
   finds the changed regions in milliseconds. If the sides were cut by
   different chunkers, they are re-cut with the same one first.
2. **Fine:** for each changed region (up to 32 MB), cut both sides into
   ~128-byte pieces with a tiny CDC, diff those, and trim every resulting
   hunk to the exact differing bytes.

The report then says:

- **pattern:** append, truncate, prepend, insertion, deletion, in-place
  overwrite, scattered edits, mixed edits, or rewritten;
- **changed / shared / storage:** bytes added and removed, how much of the
  file is untouched, and how many bytes of new chunks a commit stores;
- **entropy** of the added bytes, which hints at what they are (close to 8
  bits/byte means compressed or encrypted; close to 0 means zeros or
  padding);
- **a graph:** 64 cells across the file. Bar height is the logarithm of the
  bytes changed in each cell, so a 5-byte edit in a 1 GB file is still
  visible and a rewritten region is solid. The shift row shows where bytes
  moved: `>` later (something was inserted before them), `<` earlier;
- the list of regions, with `--hex` showing their first bytes.

---

### 5.4 Renames

A deletion and an addition are a rename when the files are similar enough,
as in git (`diffcore-rename`):

1. **Exact:** same content hash (non-empty files).
2. **Similar:** a score from 0 to 100% = bytes the two files share / the
   bigger size. Pairs whose sizes alone rule out 50% are skipped before
   anything is read.
   - Files up to 8 MB use git's measure, so scores match git's: each file
     is cut after every newline or 64 bytes, the pieces are hashed, and
     for each hash the smaller byte count of the two files counts as
     shared (a CR before a LF is ignored in text).
   - Bigger files are compared by their content-defined chunks, straight
     from the manifests: shared chunk bytes / bigger size. Nothing is read,
     and since an edit only changes the chunks around it, a renamed and
     edited 20 GB file is still found. The score is close to git's but not
     always equal (chunks are coarser than git's 64-byte pieces).
3. **Matching:** first, files whose basename is unique among the remaining
   deletions and additions are paired if at least 75% similar; then all
   remaining pairs at 50% or more, best first (same basename breaks a tie),
   each file used once. With more than 1000 x 1000 candidates only exact
   renames are found (git's `diff.renameLimit`).

Renames show in `status` (staged), `diff`, `show`/`log --stat`, commit
summaries (`rename a.txt => b.txt (85%)`) and merge output, with git's
similarity index (`R085`, `similarity index 85%`). The differential test
against git now makes appends and near-copies, and compares the staged
`--name-status` output, scores included, after every step.

## 6. Merge

- **Fast-forward:** if HEAD is an ancestor of the other commit, the branch
  just moves forward (using the checkout engine).
- **Three-way:** find the merge base, then per path: if one side changed
  it, take that side; if both made the same change, take it. If both
  changed a text file differently, merge its lines. If both changed a
  binary file, or one side changed what the other deleted, it is a
  conflict.

### 6.1 Line merge

`Merge3` (`src/base/base_merge.c`) diffs base to ours and base to theirs
with the same Myers diff `gyt diff` uses. Walking the base, a change from
one side only is taken as is. Changes from both sides that overlap, or
touch with no unchanged line between them, form one region: if both
turned it into the same lines it is taken once, otherwise it is a
conflict. Then, as git's xdiff does at its default level:

- **refine:** inside a conflict, our lines are diffed against theirs, and
  lines both share move out of the markers, splitting the conflict;
- **simplify:** two conflicts separated only by up to 3 unchanged lines,
  or by lines with no letter or digit (a lone `}`), become one.

With `merge.conflictStyle=diff3` the base is shown between the sides, and
neither step applies (also as in git). On random inputs with realistic
lines the output is byte-identical to `git merge-file` about 95% of the
time; the rest are equally valid results where the diff aligned a repeated
line differently.

Whether a file is text: the `merge` attribute first (`-merge` or
`merge=binary`: never merge lines; `merge` or `merge=text`: always), then
the same detection as `diff` (the `diff`/`text` attributes, then a NUL
sniff, files up to 8 MB).

### 6.2 Renames in merges

Before the per-path merge, renames on each side are found against the base
(5.4), and the base and the other side are moved to the new names. So an
edit on one side lands in the file the other side renamed, for text (line
merge) and binary files alike (a renamed 1 GB file and a one-byte edit to
it merge cleanly). As in git, two cases are conflicts: renamed on one side
and deleted on the other (`rename/delete`), and renamed to two different
names (`rename/rename`, shown as "added by us" / "added by them"; unlike
git there is no "both deleted" entry for the old path, since gyt's index
has no stages to hold it).

### 6.3 Conflicts

A merge with conflicts commits nothing. The clean part is staged; each
conflicted file is left in the working tree: text with conflict markers,
binary as our version, and for modify/delete the side that still has the
file. The index keeps our version of conflicted paths (gyt's index has no
stages), and the state goes into `.gyt`:

- `MERGE_HEAD`: their commit, the merge commit's second parent;
- `MERGE_MSG`: the message, with the conflicts listed as comments;
- `MERGE_CONFLICTS`: per unresolved path, the base, ours and theirs
  versions (manifest, content hash, size, mode).

`gyt add` or `gyt rm` of a path marks it resolved. `status` lists
unresolved paths as "Unmerged paths" (`UU`, `AA`, `UD`, `DU` in short
format). `commit` refuses while any are left and otherwise makes the merge
commit (`merge --continue` is `commit --no-edit`). `checkout --ours` /
`--theirs <path>` puts one side's version into the working tree.
`merge --abort` returns the index and working tree to HEAD, keeping
unrelated local changes. `reset` also ends a merge, and `switch` refuses
while one is in progress.

### 6.4 Rebase, stash and the reflog

These three share the tree merge above (`Merge_Trees`, then
`Merge_ApplyToWorktree`, which also records conflicts).

**Reflog.** Every move of HEAD, a branch, a remote-tracking ref or
`refs/stash` appends a line to `.gyt/logs/<ref>` in git's format
(`<old> <new> <ident> <time> <tz>\t<why>`), with git's wording for the
reason (`commit: ...`, `checkout: moving from a to b`, `reset: moving to
HEAD~1`, `rebase (pick): ...`). The ref writers do the appending; a command
only states its reason first. `HEAD@{n}`, `<branch>@{n}`, `@{n}` and
`@{-n}` (the n-th previous branch; `checkout -` and `switch -`) resolve
through it. Deleting a branch deletes its log, renaming moves it. `gc`
treats every logged commit as reachable, and drops entries older than
`gc.reflogExpire` (90 days; `gyt reflog expire --expire=now --all`
empties them, so a following `gc --prune=now` can drop the commits).

**Stash** stores what git does: a commit W of the working tree's tracked
files whose parents are HEAD and a commit I of the index (and, with `-u`,
a third parent U with the untracked files). `refs/stash` points at the
newest W and its reflog is the stack (`stash@{n}`), so `drop` rewrites the
log. `apply` is a three-way merge of W^1 -> W into the current index and
working tree (the two-way rule taken from the index, so staged changes
stay and local edits in the way stop it); afterwards the changes are
unstaged again, except new files, or with `--index` the stashed index is
merged in too. Conflicts are reported like a merge's (markers labelled
"Updated upstream" / "Stashed changes"), and `pop` then keeps the stash.

**Rebase** replays `<upstream>..HEAD` (merge commits left out, parents
first) onto the new base with HEAD detached: each pick is the tree merge of
(the commit's parent, HEAD, the commit), committed with the original
author and message. A pick that changes nothing is dropped, which also
drops commits that are already upstream. A conflict stops the rebase:
status shows it, `gyt add` resolves, `--continue` commits what is staged
with the original message, `--skip` drops the commit, `--abort` returns to
the original branch and commit. When all picks are done the branch is
moved to the result and checked out again. The state is in
`.gyt/rebase-merge/` (head-name, onto, orig-head, todo, stopped).
`pull --rebase` (or `pull.rebase=true`) fetches and rebases onto the
upstream.

**Interactive rebase.** Underneath, a rebase runs a todo list of commands
(`.gyt/rebase-merge/todo`); without `-i` it is all `pick`s. `gyt rebase -i`
hands the list to the sequence editor first (`GYT_SEQUENCE_EDITOR`,
`sequence.editor`, then the usual editor), in git's current format
(`pick 1a2b3c4 # subject`, with git's help text below), and runs what
comes back:

- `pick`, `reword` (then the message editor), `edit` (stop after it;
  what is staged at `--continue` is amended into it, as is anything done
  with `commit --amend`), `drop`;
- `squash` and `fixup` meld a commit into the one before: the tree is
  applied, the commit replaced; a run of them opens the editor once at its
  end with git's "This is a combination of N commits" template (fixup
  messages commented out), or not at all if they were all fixups;
- `exec <command>` runs it with `/bin/sh`, stopping if it fails; `break`
  stops; `--edit-todo` edits what is left, `--autosquash` places
  `fixup! x` / `squash! x` commits after x.

A conflict stops any of them; `--continue` then finishes the command that
stopped (a resolved squash is still melded). A command whose changes are
already there is dropped, as git does. A bad line in the edited list
changes nothing: the rebase doesn't start. Run side by side with git on
the same histories and scripted editors (reword, squash, fixup, drop,
reordering, edit and amend, exec with a failure, break with --edit-todo,
--autosquash, a squash that conflicts, an emptied list), gyt leaves the
same history, messages, files and status.

Run side by side with git on the same scenarios (rebase with a dropped
duplicate, `--onto`, conflicts with `--continue`/`--skip`/`--abort`; stash
push/apply/pop/`--index` and a conflicting pop; reflog after commits,
checkouts, a reset and a rename), gyt leaves the same files, statuses,
histories and reflog messages, differing only in commit ids.

### 6.5 Cherry-pick and revert

`gyt cherry-pick <commit>...` and `gyt revert <commit>...` are the tree
merge applied to the current branch (HEAD stays attached). Cherry-picking C
merges (C's parent, HEAD, C) and commits with C's author and message;
`-x` appends `(cherry picked from commit <id>)` after a blank line (or
straight after a trailer block such as `Signed-off-by:`), as git does.
Reverting C merges (C, HEAD, C's parent) and commits as you with git's
message, `Revert "<subject>"` and `This reverts commit <id>.`, opening the
editor when run from a terminal (`-e`, `--no-edit` to choose). Ranges
`A..B` are cherry-picked oldest first and reverted newest first; merge
commits are refused (`-m` isn't implemented). `-n` leaves the result in the
index and working tree without committing.

Several commits run as a sequence in `.gyt/sequencer` (todo, the starting
HEAD, the options, the stopped command). A conflict stops it: `gyt add`,
then `--continue` commits the resolution as the stopped command would have
(or commit it yourself and `--continue` moves on); `--skip` drops the
commit, `--abort` returns the branch to where it started, `--quit` forgets
the sequence. A pick that ends up changing nothing stops with git's "is now
empty" message unless `--allow-empty`. Status says what is going on, and a
`reset` ends a sequence. Side by side with git (single picks with `-x`,
ranges, empty picks, conflicts with continue and abort, `-n`, reverts and
their messages), the results are the same; one difference: `git reset
--hard` keeps the rest of a stopped multi-commit sequence, gyt's ends it.

---

## 7. Remotes

### 7.1 Transports

One protocol runs over any byte stream:

| URL | how |
|---|---|
| `/path`, `./path`, `file:///path` | runs `gyt serve <path>` as a child process |
| `user@host:path`, `ssh://host/path` | runs `ssh host 'gyt serve <path>'` |
| `gyt://host[:9419]/path` | connects to `gyt daemon` over TCP |
| `http[s]://[user:pw@]host/path` | requests to `gyt http-backend` (7.7) |

Using the system's ssh, like git does, means gyt has no crypto or
authentication code of its own. `GYT_SSH` replaces the ssh command, and
`GYT_REMOTE_GYT` the gyt binary on the server. HTTPS follows the same idea:
curl and the web server do TLS and logins.

### 7.2 Frames

Messages are frames:

```
u8 type | u32 length (little endian) | payload
```

| type | meaning |
|---|---|
| `M` | text message |
| `I` | object ids (32 bytes each) |
| `B` | bitmap |
| `O` | object: kind byte, 32-byte id, payload |
| `D` | end of a sequence |
| `E` | fatal error; the peer prints `remote: ...` and stops |
| `Z` | object as stored: 32-byte id, then its compressed record |

`Z` frames carry a compressed record exactly as it is stored, so neither
side decompresses and recompresses it (the receiver decodes it once, to
check the hash) and fewer bytes travel. They go only to a peer that said it
takes them: the server's advertisement has a `caps lz` line, and a client's
fetch request does too. Peers that don't know `caps lz` ignore the line
and get plain `O` frames, so old and new versions work together.

The server first sends its refs (and where HEAD points). The client then
sends `fetch` or `push`.

### 7.3 Transfer: only missing objects

Both fetch and push use the same three steps. Call the side with the
objects the sender:

```
sender:    ids of every object the receiver might lack     I ... D
receiver:  which of those it actually lacks                B ... D
sender:    exactly those objects                           O ... D
```

The sender builds the candidate list by walking the commits being sent:

- commits reachable from what the receiver has are skipped;
- trees and manifests that appear in the receiver's tips are skipped;
- for everything else, every tree, manifest, node and chunk id is listed.

The commits are walked on one thread (they are small); the trees,
manifests and nodes under them, thousands in a long history, are read by
several threads sharing a work stack, a seen set and the result lists under
one lock (`WorkStack`, gyt.h). Reading an object (decompress, hash check,
decode) happens outside the lock. The receiver's connectivity check (7.5)
is the same walk. With one thread each side spent half a second per 1,000
commits; a clone of that history went from 1.15 s to 0.29 s.

The receiver answers by checking its own store. This step is what makes
transfers chunk-level: a chunk the receiver already has, from any branch,
any file, or an earlier interrupted transfer, is never sent. A one-byte edit
to a 50 MB file sends one chunk and a few KB of metadata.

The receiver reads the whole offer before it answers. Both sides write
large amounts here, and answering early could fill both pipes and deadlock
on very large repositories.

Both ends work on all cores. Reading an object to send verifies its hash,
so loader threads read ahead into a window of slots while one thread sends
them in order; the receiver has one thread reading frames into a ring of
buffers and the others verifying and storing them (into the pack being
written, which is thread-safe; sealing a pack every 128 MB waits for the
workers to drain). Cloning 600 MB on one machine went from 610-870 MB/s to
about 1.2 GB/s, and pushing it to an empty server from 1.6 s to 0.6 s.

### 7.4 Ordering and resuming

Objects are sent bottom-up: chunks, then nodes, manifests, trees, and
commits last (oldest first). If a transfer is cut off, the receiver keeps
what arrived (when it was packing, what was sealed: everything but the last
128 MB at most), and nothing it has points at something it doesn't have. A
later `fetch` asks again, the bitmap step skips everything already stored,
and the transfer continues where it stopped.

`clone` builds on this. If it fails, it keeps the directory and says how to
resume (git deletes the directory, which is painful for a 20 GB
repository).

### 7.5 Safety

- **Every received object is hash-checked** before it is stored. A corrupt
  or forged object stops the transfer.
- **Trees are checked for unsafe names** (3.5) during the connectivity
  check, before any ref moves or any file is written.
- **Ref names from a server are checked** like git's `check-ref-format`
  before they become files under `.gyt/refs`; bad ones are ignored with a
  warning. Every ref write also refuses a name that isn't `refs/<valid>`.
- **Connectivity check.** Refs move only after gyt verifies that everything
  reachable from the new commits is present. The walk stops at commits that
  existing refs already point to, so it only checks what is new.
- **Atomic ref updates on the server.** Each push updates refs with a lock
  file and compare-and-swap: the update succeeds only if the ref still has
  the value the client saw. Two people pushing at once can't overwrite each
  other; the second gets a rejection and pulls.
- **Fast-forward only, unless forced**, like git. Tags can't be moved
  without force.
- **No pushing to a checked-out branch** of a repository with a working
  tree (git's `receive.denyCurrentBranch`). Servers normally use bare
  repositories (`gyt init --bare`).

### 7.6 The daemon

`gyt daemon` listens on TCP and, for each connection, starts a separate
`gyt serve` process with the socket as its stdin and stdout. A crash or
error in one session can't affect others, and the design maps directly to
Windows, where the same thing can be done with `CreateProcess`.

Like `git daemon` it has no authentication, so it is careful:

- requested paths are resolved inside `--base-path` and may not contain
  `..`;
- a repository must contain a `gyt-daemon-export-ok` file unless
  `--export-all` is given;
- pushing is disabled unless `--enable=receive-pack` is given.

For anything exposed to a network you don't control, use ssh or HTTPS.

### 7.7 HTTP

HTTP has no two-way stream, so each step of a transfer is one request,
with protocol frames as the bodies (`application/x-gyt`):

| request | body | response |
|---|---|---|
| `GET <url>/gyt/refs` | | the ref advertisement |
| `POST <url>/gyt/fetch-offer` | wants, haves | candidate ids |
| `POST <url>/gyt/fetch` | wants, haves, bitmap | those objects |
| `POST <url>/gyt/push-check` | candidate ids | bitmap of the missing |
| `POST <url>/gyt/push` | ref updates, objects | per-ref status |

So the transfer is the same three steps as on a stream (7.3), and only
missing chunks travel. The server keeps no state between requests: for
`fetch` it recomputes the candidate list from the wants and haves, which
gives the same list as for `fetch-offer`, and it never sends an object
those wants don't reach. Protocol errors are `E` frames in a 200 response,
as on the other transports; HTTP status codes are for routing (404),
methods (405) and permissions (401, 403).

**Server.** `gyt http-backend` is a CGI program, like `git http-backend`:
the web server does TLS and authentication, `GYT_PROJECT_ROOT` +
`PATH_INFO` name the repository, which needs `gyt-daemon-export-ok`
unless `GYT_HTTP_EXPORT_ALL` is set. Pushing needs an authenticated user
(`REMOTE_USER`), unless the repository sets `http.receivepack` (true or
false). With `--stdio` it reads one raw HTTP request on stdin instead,
which is what `gyt daemon --http` runs for each connection (plain HTTP,
default port 8080, push off unless `--enable=receive-pack`).

**Client.** `http://` uses a small built-in HTTP/1.1 client: request
bodies are sent chunked as they are produced, responses can be chunked,
sized or closed-delimited, and `user:password@` in the URL becomes Basic
auth (percent-escapes decoded). `https://` runs `curl`, which brings TLS,
proxies and `~/.netrc`; `GYT_HTTP=curl` uses it for http too and
`GYT_CURL` replaces the command (`curl --cacert ca.pem`). Credentials are
removed from every URL gyt prints.

Over HTTP a clone runs as fast as over the `gyt://` daemon (200 MB in
0.3 s on the same machine, both ways).

### 7.8 Partial clone and sparse checkout

For repositories bigger than anyone wants on disk.

**Partial clone.** `gyt clone --filter=chunks` (or git's spelling
`blob:none`) fetches the whole history but no chunks; `--filter=size:100m`
(or `blob:limit=100m`) leaves out only the chunks of file versions bigger
than that. Commits, trees, manifests and chunk-tree nodes all come along:
they are small (about 36 bytes per 64 KiB chunk), and tree entries already
hold each file's size and content hash, so `log`, `status`, `diff --stat`
and rename detection of big files work without any file data. The server
leaves chunks out in the same walk that lists what to send (7.3); the
request carries `filter <spec>`, which servers announce with `caps filter`.

The clone records `remote.origin.promisor`, `remote.origin.partialclonefilter`
(reused by every later fetch) and `extensions.partialclone = origin`.
Missing chunks are then fetched from that remote when needed, by id, with
the `objects` request (`caps objects`; `POST .../gyt/objects` over HTTP),
in batches: writing files out (checkout, switch, restore, reset, a clone's
first checkout) fetches the missing chunks of the whole batch first, and
reading a range of a file (diff, merge) fetches that range's chunks in one
request. Any other read that finds a chunk missing fetches just that one.
The connectivity check after a fetch accepts missing chunks, `gc` keeps
what is there without fetching the rest, and `fsck` counts them as "left
out" rather than missing. Pushing from a partial clone needs only the new
chunks, which are local.

**Sparse checkout** keeps only some directories in the working tree, like
git's cone mode: `gyt sparse-checkout set <dir>...` (or `add`, `list`,
`disable`), and `gyt clone --sparse` to start with the top level only. The
set is `.gyt/info/sparse-checkout`, used while `core.sparsecheckout` is
true. Included are the top-level files, everything under a listed
directory, and the files directly in the parents of listed directories.
Files outside stay in the index and in commits; `Repo_State` fills them in
as present and unchanged, so status, `add -A` and `commit -a` don't see
them as deleted, and checkouts update their index entries without writing
them. Changing the set writes what became included and removes what was
excluded, unless it has local changes. Together with a partial clone, only
the contents of the directories you work in are ever downloaded.

### 7.9 File locking

Files nobody can merge (images, scenes, binaries) are edited by one person
at a time; locks say who. Like git-lfs locks, but part of the server:

    gyt lock <path>...                 take the lock, or hear who has it
    gyt unlock [--force] <path>...     give it back (--force: someone else's)
    gyt locks [--mine] [--remote <r>]  list them

The server keeps a repository's locks in its `locks` file (id, path, owner
key, owner, time per line) and changes it only while holding `locks.lock`.
The requests are one message each way (`locks` on the stream transports,
`POST .../gyt/locks` over HTTP): `op lock|unlock|list`, the client's
identity, paths. Taking or giving back a lock needs push access; listing
needs read access.

Who owns a lock: the authenticated user when the server has one
(`REMOTE_USER` behind an HTTPS server), otherwise the email from the
client's `user.email`. Without authentication (ssh with a shared account, a
plain daemon, a local path) locks are cooperative: they keep honest people
from stepping on each other, not determined ones.

**Pushes are checked.** For each branch it updates, the server walks the
commits the push brings (those not reachable from what it had) and refuses
the update if one of them changes a file someone else has locked:
`! [remote rejected] master -> master (locked: art.psd is locked by Alice)`.
Other files, and the lock holder's own pushes, go through.

**Lockable files are read-only.** Files with the `lockable` attribute
(`*.psd lockable` in `.gitattributes`) are checked out without write
permission unless this clone holds their lock (`.gyt/info/locks`, kept in
step by lock, unlock and `locks`), so nobody starts editing an asset
without noticing that it needs a lock. `gyt lock` makes the file writable,
`gyt unlock` read-only again. In a checkout, attribute files are put in
place first so the modes of the other files follow the new rules.

---

## 8. Performance and hardware

### 8.1 Hardware backends

Hardware-specific code sits behind small tables, chosen once at startup:

- **SHA-256:** x86 SHA extensions (`sha-ni`), ARMv8 SHA2 (`armv8`),
  portable C. The hardware versions are about 5-6x faster than the portable
  one.
- **SIMD for hashless chunkers:** AVX2, SSE2, NEON, scalar.

A backend is used only if the CPU reports the feature **and** it agrees with
the portable code on a self-test over lengths around block and padding
boundaries. A broken fast path falls back silently instead of writing wrong
hashes into a repository. `just test-arm` cross-compiles and runs the
property tests on aarch64 under qemu.

### 8.2 Machine profile

At startup gyt looks at the machine:

- **usable cores** (the affinity mask, so `taskset` and container limits are
  respected): CPU work uses all of them;
- **the disk** under the repository: on a spinning disk, writing uses two
  threads, because more just makes the head seek;
- **RAM:** batches stay within a quarter of it.

`gyt sysinfo` prints what it found and how fast each backend runs.
Environment variables override everything (`GYT_THREADS`,
`GYT_IO_THREADS`, `GYT_SHA`, `GYT_CDC_SIMD`, `GYT_CHUNKER`).

### 8.3 Where the time goes

[`performance.md`](performance.md) measures every potentially slow command
next to git, on disk, and lists what was slow and why. The numbers here
are from `just bench` on a 12-core Ryzen 5900X, data in memory (tmpfs):

| task | time |
|---|---|
| commit a 1 GB file, 1 / 24 threads | 1.71 s / 0.19 s |
| hash only, portable / SHA-NI / SHA-NI on 24 threads | 350 MB/s / 1.9 GB/s / 16 GB/s |
| chunk only, `fastcdc-2p`, 1 / 24 threads | 4.8 / 35 GB/s |
| status, 10,000 files, unchanged / without the stat cache | 32 ms / 107 ms |
| commit after a 5-byte edit in a 1 GB file | 116 ms, stores 90 KB |
| diff two versions of a 1 GB file | 56 ms |
| checkout: restore a 1 GB file | 0.46 s |
| push / clone, same machine | about 500 MB/s |

On a real disk, writing a file per chunk used to limit the first commit and
clone; operations that write many objects now put them in a pack (3.1.1).
Staging 300 MB in 10,000 files from page cache went from 1.09 s to 0.46 s
on btrfs, and restoring them from 1.1 s to about 0.6 s.

---

## 9. Code structure

### 9.1 Layers

```
src/base/   types, arenas, strings, SHA-256 backends, chunkers, Myers diff, 3-way merge, LZ codec
src/os/     everything that touches the operating system
src/gyt/    the version control system
src/main.c  global options, option bundling, dispatch
```

`src/gyt/gyt.h` starts with a map of the modules and holds all shared
types; it is the place to start reading. The modules, lowest first:

| module | role |
|---|---|
| `gyt_store` | objects on disk, formats, chunk-tree manifests |
| `gyt_pack` | packs: many objects in one file, for operations that write a lot |
| `gyt_gc` | gc: repacking, pruning unreachable objects, automatic gc |
| `gyt_fsck` | fsck: every object, pack and ref checked |
| `gyt_chunk` | chunking a buffer (two-phase on all threads when possible) |
| `gyt_repo` | init and open, refs, revisions, ancestry, the hashing pipeline, trees |
| `gyt_config` | git-style config files, identities |
| `gyt_index` | paths, pathspecs, ignore and attribute rules, the index, scanning |
| `gyt_worktree` | writing files, moving to another tree, restoring paths |
| `gyt_diff` | changes between file lists, text diff, binary report |
| `gyt_status` | status computation and output |
| `gyt_proto` | the wire protocol |
| `gyt_http` | the protocol over HTTP, client side (the server is in `gyt_serve`) |
| `gyt_out` | buffered colored output, formatting, pager |
| `gyt_merge` | merge: three-way per path, line merges, conflict state, abort/continue |
| `gyt_stash`, `gyt_rebase`, `gyt_pick` | stash, rebase, cherry-pick and revert, on top of the tree merge |
| `gyt_sparse` | sparse checkout |
| `gyt_lock` | file locking: the server's lock list, push checks, read-only lockable files |
| `gyt_stage`, `gyt_branch`, `gyt_inspect`, `gyt_remote`, `gyt_serve`, `gyt_extras` | the commands |

### 9.2 Memory

There is no `malloc` and no `free`. Memory comes from arenas: large virtual
reservations that the OS backs only as they are touched, used like a stack.

- Each command runs on one arena. Data that lives as long as the command
  goes there.
- Short-lived work (one file, one chunk, one batch) uses a per-thread
  **scratch arena** inside a temporary scope, and is released when the
  scope ends:

  ```c
  ArenaTemp t = ScratchGet(&out_arena, 1);   // a scratch arena that isn't out_arena
  ... allocate freely on t.arena ...
  ScratchRelease(t);                        // all of it is gone
  ```

- Worker threads only write into arrays the main thread sized beforehand.
- When the process exits, everything goes at once.

One rule matters: **never open a temporary scope on the command's own
arena.** Lazily built caches (parsed ignore and attribute files, a growing
index) live there and must survive. An early version broke this rule and
freed the rule cache in the middle of a commit; batch-scoped work now always
uses scratch.

### 9.3 Errors

Like git, gyt stops at the first fatal error: `OS_Die` prints
`fatal: <message>` and exits with code 128. There is no error propagation
through return values. Because objects and refs are always written to a
temporary file and renamed (and flushed in the right order, 3.1), stopping
at any point, even by a power cut, leaves the repository consistent.

`gyt fsck` checks that it is:

1. every stored copy of every object, each loose file and each pack entry,
   in parallel: the record decodes and hashes to its id; each pack index is
   sorted, has a consistent fanout and only points inside its pack; a pack
   whose index can't be read is reported by name;
2. from every root (refs, HEAD, the index, the reflogs, a merge or rebase
   in progress), every referenced object exists and has the right kind,
   tree entries agree with their manifests (size and content hash),
   manifests and chunk-tree nodes add up (sizes, chunk counts, levels) and
   chunks have the sizes their manifests say; `--deep` also recomputes
   each file version's content hash from its chunks;
3. refs that don't parse or point nowhere are errors; leftovers of
   interrupted writes (temporary objects and packs, ref lock files, a dead
   gc's lock) are notices.

Unreachable commits that no other unreachable commit has as parent are
listed as `dangling commit` (`--unreachable` lists every unreachable
object). The exit status is 1 only for real problems. Decoding errors
inside the walk are caught (a die hook jumps back) and reported like any
other. It checks 300 MB in 0.05 s from the page cache on 4 cores.

### 9.4 Portability

All operating-system calls live in `src/os/`: files, memory mapping,
threads, child processes, the pager, sockets, CPU feature detection,
machine information. The rest of the code uses only that interface and the
C standard library. Porting to Windows means writing `os_win32.c`; the
daemon's process-per-connection model and the pager were designed with that
in mind.

---

## 10. Testing

| suite | what it checks |
|---|---|
| `tests/prop_test.c` | 30 properties over random inputs, with a small home-grown framework: each property runs many cases with a growing size; failures shrink to the smallest failing size and print a replay command |
| `tests/run.sh` | the real binary through the whole git workflow |
| `tests/remote.sh` | push, clone, fetch, pull over a local path, a fake ssh, and the daemon; rejections; a 1-byte edit to a 50 MB file; an interrupted clone that resumes |
| `tests/git_compat.sh` | **differential test against real git**: the same random edits and commands applied to a git repository and a gyt repository, comparing status, file lists, branches, commit counts and the working tree after every step |
| `just test-arm` | the property tests on aarch64 under qemu |
| `just bench`, `just cdc-bench` | performance, and the chunker comparison |

Properties cover, among others: SHA-256 against known vectors and across
backends; the content hash in any split; every chunker's bounds, locality
and golden boundaries; two-phase chunking equal to serial chunking; codec
round-trips; the chunk tree's locality; Myers' validity and minimality;
binary diff reconstructing the new file exactly; and a model-based test that
makes random edits and commits, then checks out every commit in random order
and compares the files byte for byte.

The test suites were themselves tested by deliberately breaking the code
(mutation testing) and checking that each break is caught. The differential
test against git found about ten behaviour differences while the git
interface was built; all are fixed.

`just test` runs the property tests, the CLI and remote tests on both the
optimized build and a build with AddressSanitizer and UBSan, and the git
comparison.

---

## 11. Limits and next steps

What is missing, roughly in order:

1. **A delta layer** (store XOR deltas against a similar chunk), for data
   that deduplicates poorly, and compression across objects (today each
   object is compressed on its own).
2. **Chunking:** a rule for long zero runs (FastCDC's weak spot, see the
   benchmark), and format-aware chunkers as plugins (tensor boundaries in
   model files, entries in archives).
3. **Annotated tags**, and `cherry-pick -m` (picking merge commits).
4. **Windows** (`os_win32.c`) and the CRDT
   mode (syncing application state between peers, local-first style).
