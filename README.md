# gyt

Version control for big binary files, with git's model and git's commands.

Git stores every version of a file whole. Change one pixel in a 2 GB asset
and git stores another 2 GB. gyt splits files into content-defined chunks
and stores each chunk once, so that change costs one chunk: about 64 KB.
Pushes and pulls send only the chunks the other side is missing.

It is written in plain C11 with no dependencies beyond libc.

## Why

Game assets, 3D scenes, video projects, datasets and model weights are
bytes, not lines. They need version control too. gyt aims to be a drop-in
replacement for git in those repositories: same commands, same habits, but
storage and transfer that scale with the size of a change, not the size of
the file.

## Build

```sh
nix develop            # or: direnv allow
just build             # optimized build -> dist/gyt
just test              # all tests
nix build              # package
```

Other recipes: `just debug` (sanitizers), `just bench`, `just perf` (every
command next to git), `just cdc-bench`,
`just compat` (compare against real git), `just test-arm` (aarch64 under qemu).

## Use it like git

```sh
gyt init
gyt config --global user.name "Ada"
gyt config --global user.email ada@example.com

gyt add -A
gyt commit -m "import assets"
gyt status
gyt diff
gyt log --oneline
gyt switch -c feature
gyt merge feature
gyt restore --staged big.psd
```

Commands, options, messages and exit codes follow git. A test runs the same
random sequences of commands against git and gyt and checks that they agree.
`.gitignore` and `.gitattributes` work as in git; `.gytignore` and
`.gytattributes` work too.

What is different:

- `gyt diff` on a binary file describes the change: what kind of edit it
  was, how many bytes changed, where, and a small graph of the file.
- `.gitattributes` can pick how files are chunked:
  `*.sqlite gyt-chunk-size=16k`.
- Writes are crash-safe (flushed in the right order, as git's `core.fsync`),
  and `gyt fsck` checks every object, pack and reference.
- Objects are compressed (gyt's own deflate-class codec, no library);
  data that is already compressed is detected and stored as is at no cost.
- Renames are detected by similarity, like git; big files are compared by
  their chunks without being read, and merges follow renames.
- `merge` merges text files line by line like git, with conflict markers
  where both sides changed the same lines; binary files changed on both
  sides are conflicts to resolve with `checkout --ours/--theirs`.
- `rebase`, including `-i` (pick, reword, edit, squash, fixup, drop,
  exec, break, `--autosquash`), `cherry-pick`, `revert`, `stash` and
  `reflog` work like git's.

## Run a server

```sh
gyt init --bare /srv/game.gyt                  # on the server
gyt clone you@server:/srv/game.gyt             # over ssh
gyt daemon --base-path=/srv                    # or a plain TCP server
gyt clone gyt://server/game.gyt
gyt clone https://server/game.gyt              # or HTTP(S), see below
```

Over ssh, the server only needs `gyt` on its PATH. A one-byte edit to a
large file pushes one chunk. An interrupted clone keeps what it downloaded;
run `gyt fetch` to continue. The daemon has no authentication, so pushing to
it is off unless you pass `--enable=receive-pack`.

For big repositories, `gyt clone --filter=chunks <url>` (or
`--filter=size:100m`) fetches the history without file contents, which are
downloaded when checked out; `--sparse` and `gyt sparse-checkout set
<dir>...` keep only some directories in the working tree.

For files nobody can merge, mark them `lockable` in `.gitattributes`:
they are checked out read-only until you `gyt lock` them, and the server
refuses pushes that change a file someone else has locked (`gyt locks`
lists them, `gyt unlock` releases).

For HTTPS, put `gyt http-backend` behind a web server as a CGI program; the
web server does TLS and logins, and pushing needs a logged-in user. For
nginx with fcgiwrap:

```nginx
location ~ ^/gyt(/.*/gyt/.*)$ {
    auth_basic "gyt"; auth_basic_user_file /etc/gyt.htpasswd;   # or only for push
    fastcgi_pass unix:/run/fcgiwrap.socket;
    include fastcgi_params;
    fastcgi_param SCRIPT_FILENAME /usr/bin/gyt;
    fastcgi_param PATH_INFO $1;
    fastcgi_param GYT_PROJECT_ROOT /srv;
    fastcgi_param GYT_HTTP_EXPORT_ALL 1;
    fastcgi_param REMOTE_USER $remote_user;
    fastcgi_request_buffering off;
}
```

`gyt clone https://server/gyt/game.gyt` then works (https goes through
`curl`; logins come from `user:password@` in the URL or `~/.netrc`). For a
LAN or a quick test, `gyt daemon --http --port=8080` serves plain HTTP
without a web server.

## Speed

On a 12-core Ryzen 5900X with an NVMe disk, next to git 2.56 running the
same commands on the same files:

| task | gyt | git |
|---|---|---|
| add a 1 GiB file | 0.84 s | 17.6 s |
| status after a 1-byte edit to it | 36 ms | 2.0 s |
| stage that edit | 0.1 s, stores ~90 KiB | 17.7 s, stores 1 GiB |
| push it | 39 ms | 12.6 s |
| pull it | 0.97 s | 16.9 s |
| merge a 64 MiB text file, both sides edited | 3.0 s | 31 s |
| status, 20,000 files, nothing changed | 19 ms | 15 ms |
| commit, 20,000 files | 71 ms | 47 ms |
| clone a 1,000-commit history | 0.35 s | 0.14 s |
| log, 1,000 commits | 10 ms | 9 ms |

Hashing uses SHA-256 CPU instructions when present (x86 and ARM), chunking
runs on all cores, and the program adapts its thread count and batch sizes
to the machine. `gyt sysinfo` shows what it detected. Every slow command,
measured: [docs/performance.md](docs/performance.md).

## Learn more

- [docs/design.md](docs/design.md): how gyt works, in detail
- [docs/performance.md](docs/performance.md): every slow command measured next to git
- [docs/cdc-benchmark.md](docs/cdc-benchmark.md): the chunking algorithms compared

## Status

Usable for single users and small teams over ssh or HTTPS. Not yet done:
annotated tags, Windows.
