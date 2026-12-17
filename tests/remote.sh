#!/bin/sh
# Remotes end to end: clone/fetch/pull/push over a local path, over "ssh"
# (a fake ssh that runs the command locally), and over `gyt daemon`.
# usage: sh tests/remote.sh path/to/gyt
set -eu

GYT=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
T=$(mktemp -d "${TMPDIR:-/tmp}/gyt-remote.XXXXXX")
TESTS=$(cd "$(dirname "$0")" && pwd)
DAEMON_PID= HTTP_PID= LOCK_PID=
trap 'for p in $DAEMON_PID $HTTP_PID $LOCK_PID; do kill $p 2>/dev/null; done; rm -rf "$T"' EXIT
export GYT_CONFIG_GLOBAL=/dev/null GYT_PAGER=cat NO_COLOR=1
export GYT_AUTHOR_NAME=T GYT_AUTHOR_EMAIL=t@x GYT_COMMITTER_NAME=T GYT_COMMITTER_EMAIL=t@x
pass=0
ok()   { pass=$((pass + 1)); printf '  ok   %s\n' "$1"; }
fail() { printf '  FAIL %s\n' "$1"; exit 1; }
# flip one byte of a file (always a change: writing a fixed byte is a no-op
# when the file already has it there, 1 time in 256 on random data)
flip() {
    b=$(od -An -tu1 -j "$2" -N1 "$1" | tr -d ' ')
    printf "\\$(printf %03o $(( b ^ 255 )))" | dd of="$1" bs=1 seek="$2" conv=notrunc 2>/dev/null
}
gyt()  { "$GYT" "$@"; }
sum_tree() { find . -path ./.gyt -prune -o -type f -print | LC_ALL=C sort | xargs -d '\n' sha256sum; }
cd "$T"

# --- push to a bare server, clone, status tracking
gyt init -q --bare server.gyt
gyt init -q alice && cd alice
head -c 3000000 /dev/urandom > big.bin; mkdir -p art; printf 'hello\n' > art/readme.txt
gyt add -A && gyt commit -qm one
gyt remote add origin ../server.gyt
gyt remote -v | grep -q "origin	../server.gyt (fetch)" || fail "remote -v"
gyt push -u origin master 2>&1 | grep -q "\* \[new branch\] *master -> master" || fail "first push"
gyt status | grep -q "Your branch is up to date with 'origin/master'" || fail "tracking after push -u"
cd .. && gyt clone -q server.gyt bob && cd bob
[ "$(sum_tree)" = "$(cd ../alice && sum_tree)" ] || fail "clone has the same files"
gyt branch -a 2>/dev/null | grep -q master || fail "branch after clone"
[ "$(gyt rev-parse origin/master)" = "$(gyt rev-parse HEAD)" ] || fail "origin/master"
gyt ls-remote origin | grep -q "refs/heads/master" || fail "ls-remote"
ok "push / clone / tracking"

# --- fetch and pull (fast-forward), ahead/behind
cd ../alice
printf 'two\n' > art/two.txt && gyt add -A && gyt commit -qm two
gyt status | grep -q "ahead of 'origin/master' by 1 commit" || fail "ahead"
gyt push -q
cd ../bob
gyt fetch 2>&1 | grep -q "master *-> origin/master" || fail "fetch reports the update"
gyt status | grep -q "behind 'origin/master' by 1 commit, and can be fast-forwarded" || fail "behind"
gyt pull -q | grep -q "Fast-forward" || fail "pull fast-forwards"
[ -f art/two.txt ] || fail "pull brought the file"
ok "fetch / pull / ahead-behind"

# --- rejected non-fast-forward, then pull (merge) and push
printf 'bob\n' > bob.txt && gyt add bob.txt && gyt commit -qm bob
cd ../alice
printf 'alice\n' > alice.txt && gyt add alice.txt && gyt commit -qm alice && gyt push -q
cd ../bob
if gyt push 2>"$T/err"; then fail "non-fast-forward push should be rejected"; fi
grep -q "rejected.*non-fast-forward\|rejected.*fetch first" "$T/err" || fail "rejection message"
gyt pull -q >/dev/null
[ -f alice.txt ] && [ -f bob.txt ] || fail "pull merged"
gyt push -q || fail "push after merge"
ok "non-fast-forward rejected, merge, push"

# --- big file: a small edit sends a small amount of data
cd ../alice && gyt pull -q >/dev/null
head -c 50000000 /dev/urandom > huge.bin && gyt add huge.bin && gyt commit -qm huge && gyt push -q
before=$(du -sb ../server.gyt/objects | cut -f1)
flip huge.bin 25000000
gyt commit -qam "edit huge" && gyt push 2>"$T/push.out"
grew=$(( $(du -sb ../server.gyt/objects | cut -f1) - before ))
[ "$grew" -lt 2000000 ] || fail "a 1-byte edit to a 50 MB file grew the server by $grew bytes"
ok "1-byte edit to a 50 MB file: server grew $grew bytes"

# --- branches, tags, force, delete
gyt switch -q -c feature && printf 'f\n' > f.txt && gyt add f.txt && gyt commit -qm f
gyt push -q -u origin feature
gyt tag v1 && gyt push -q origin v1
gyt ls-remote --tags origin | grep -q "refs/tags/v1" || fail "tag pushed"
gyt reset -q --hard HEAD~1
if gyt push -q 2>/dev/null; then fail "rewind needs --force"; fi
gyt push -q -f || fail "force push"
gyt push -q origin --delete feature
gyt ls-remote origin | grep -q feature && fail "remote branch deleted"
gyt switch -q master
ok "branches / tags / force / delete"

# --- over "ssh": a fake ssh that runs the remote command here
cat > "$T/fakessh" <<SSH
#!/bin/sh
host=\$1; shift
exec sh -c "\$*"
SSH
chmod +x "$T/fakessh"
cd "$T"
GYT_SSH="$T/fakessh" GYT_REMOTE_GYT="$GYT" gyt clone -q "somehost:$T/server.gyt" carol
cd carol && [ "$(gyt rev-parse HEAD)" = "$(cd ../alice && gyt rev-parse master)" ] || fail "clone over ssh"
printf 'c\n' > c.txt && gyt add c.txt && gyt commit -qm c
GYT_SSH="$T/fakessh" GYT_REMOTE_GYT="$GYT" gyt push -q || fail "push over ssh"
ok "ssh transport"

# --- over the daemon (TCP)
cd "$T"
port=$((20000 + $$ % 20000))
"$GYT" daemon --port=$port --base-path="$T" --export-all &
DAEMON_PID=$!
sleep 0.5
gyt clone -q "gyt://127.0.0.1:$port/server.gyt" dave || fail "clone from daemon"
cd dave && [ -f c.txt ] || fail "daemon clone content"
printf 'd\n' > d.txt && gyt add d.txt && gyt commit -qm d
if gyt push -q 2>"$T/err"; then fail "daemon push is off by default"; fi
grep -q "not allowed" "$T/err" || fail "daemon refusal message"
kill $DAEMON_PID; wait $DAEMON_PID 2>/dev/null || true
"$GYT" daemon --port=$port --base-path="$T" --export-all --enable=receive-pack &
DAEMON_PID=$!
sleep 0.5
gyt push -q || fail "daemon push when enabled"
cd "$T" && ( cd ../ 2>/dev/null; true )
gyt clone -q "gyt://127.0.0.1:$port/../etc" evil 2>/dev/null && fail "daemon path escape"
ok "daemon transport"

# --- over HTTP: gyt daemon --http, the built-in client and curl
cd "$T"
hport=$((20000 + ($$ + 7) % 20000))
"$GYT" daemon --http --port=$hport --base-path="$T" --export-all --enable=receive-pack & HTTP_PID=$!
sleep 0.5
H="http://127.0.0.1:$hport"
gyt ls-remote "$H/server.gyt" | grep -q "refs/heads/master" || fail "http ls-remote"
rm -rf hc && gyt clone -q "$H/server.gyt" hc || fail "http clone"
[ "$(cd hc && gyt rev-parse HEAD)" = "$(cd server.gyt && gyt rev-parse master)" ] || fail "http clone is complete"
cd hc
printf 'over http\n' > http.txt && gyt add http.txt && gyt commit -qm http
gyt push -q origin master || fail "http push"
[ "$(gyt rev-parse HEAD)" = "$(cd ../server.gyt && gyt rev-parse master)" ] || fail "http push arrived"
cd "$T/bob" && gyt remote add web "$H/server.gyt" && gyt pull -q web master >/dev/null || fail "http pull"
[ -f http.txt ] || fail "http pull brought the file"
# a 1-byte edit to a big file sends little over HTTP too
cd "$T/hc" && head -c 8000000 /dev/urandom > big2.bin && gyt add big2.bin && gyt commit -qm big2 && gyt push -q origin master
flip big2.bin 4000000 && gyt commit -qam edit
before=$(du -sb ../server.gyt/objects | cut -f1)
gyt push -q origin master
grew=$(( $(du -sb ../server.gyt/objects | cut -f1) - before ))
[ "$grew" -lt 300000 ] || fail "http push of a 1-byte edit grew the server by $grew bytes"
# curl does http too
cd "$T" && rm -rf hcurl && GYT_HTTP=curl gyt clone -q "$H/server.gyt" hcurl || fail "clone with curl"
cd hcurl && printf 'curl\n' > curl.txt && gyt add curl.txt && gyt commit -qm curl && GYT_HTTP=curl gyt push -q origin master || fail "push with curl"
cd "$T"
gyt ls-remote "$H/nothere.gyt" 2>&1 | grep -q "does not appear to be a gyt repository" || fail "http: missing repository"
kill $HTTP_PID 2>/dev/null; wait $HTTP_PID 2>/dev/null || true
cd "$T" && rm -rf hc
"$GYT" daemon --http --port=$((hport + 1)) --base-path="$T" --export-all & HTTP_PID=$!
sleep 0.5
cd hcurl && printf 'ro\n' >> curl.txt && gyt commit -qam ro
gyt push "http://127.0.0.1:$((hport + 1))/server.gyt" master 2>&1 | grep -q "pushing is not allowed" || fail "http daemon is read-only without --enable=receive-pack"
kill $HTTP_PID 2>/dev/null; wait $HTTP_PID 2>/dev/null || true
HTTP_PID=
cd "$T" && rm -rf hcurl                      # big clones: keep the temp dir small
ok "http transport"

# --- http-backend as CGI behind a web server, with HTTPS and logins
if command -v python3 >/dev/null && command -v openssl >/dev/null && command -v curl >/dev/null; then
    cd "$T"
    openssl req -x509 -newkey rsa:2048 -nodes -keyout key.pem -out cert.pem -days 1 -subj /CN=localhost \
        -addext "subjectAltName=DNS:localhost,IP:127.0.0.1" 2>/dev/null
    gw=$((hport + 2))
    python3 "$TESTS/http_gateway.py" $gw "$T" "$GYT" --tls cert.pem key.pem --auth alice:s3cr%t > gw.log 2>&1 & HTTP_PID=$!
    for _ in 1 2 3 4 5 6 7 8 9 10; do grep -q ready gw.log && break; sleep 0.3; done
    export GYT_CURL="curl --cacert $T/cert.pem"
    S="https://localhost:$gw/server.gyt"
    rm -rf tls && gyt clone -q "$S" tls || fail "https clone"
    [ "$(cd tls && gyt rev-parse HEAD)" = "$(cd server.gyt && gyt rev-parse master)" ] || fail "https clone is complete"
    cd tls && printf 'tls\n' > tls.txt && gyt add tls.txt && gyt commit -qm tls
    if gyt push -q origin master 2>/dev/null; then fail "push without a login"; fi
    if gyt push -q "https://alice:wrong@localhost:$gw/server.gyt" master 2>/dev/null; then fail "push with a wrong password"; fi
    out=$(gyt push "https://alice:s3cr%25t@localhost:$gw/server.gyt" master 2>&1) || fail "https push with a login"
    echo "$out" | grep -q "s3cr" && fail "password shown in push output"
    [ "$(gyt rev-parse HEAD)" = "$(cd ../server.gyt && gyt rev-parse master)" ] || fail "https push arrived"
    unset GYT_CURL
    if gyt ls-remote "$S" 2>/dev/null; then fail "untrusted certificate accepted"; fi
    kill $HTTP_PID 2>/dev/null; wait $HTTP_PID 2>/dev/null || true
    # plain http to the same CGI setup: the built-in client, logins, chunked responses
    python3 "$TESTS/http_gateway.py" $((gw + 1)) "$T" "$GYT" --auth alice:s3cr%t > gw.log 2>&1 & HTTP_PID=$!
    for _ in 1 2 3 4 5 6 7 8 9 10; do grep -q ready gw.log && break; sleep 0.3; done
    printf 'plain\n' >> tls.txt && gyt commit -qam plain
    gyt push -q "http://localhost:$((gw + 1))/server.gyt" master 2>&1 | grep -q "authentication required" || fail "http: login required to push"
    gyt push -q "http://alice:s3cr%25t@localhost:$((gw + 1))/server.gyt" master || fail "http push with a login"
    cd "$T" && rm -rf cgi && gyt clone -q "http://localhost:$((gw + 1))/server.gyt" cgi || fail "clone through CGI"
    [ "$(cd cgi && gyt rev-parse HEAD)" = "$(cd server.gyt && gyt rev-parse master)" ] || fail "clone through CGI is complete"
    kill $HTTP_PID 2>/dev/null; wait $HTTP_PID 2>/dev/null || true
    HTTP_PID=
    rm -rf tls cgi
    ok "http-backend (CGI), https, logins"
else
    printf '  skip http-backend tests (need python3, openssl and curl)\n'
fi

# --- partial clone: history without file contents, fetched when needed; sparse checkout
cd "$T" && rm -rf pcsrc pc.gyt && gyt init -q --bare pc.gyt && gyt init -q pcsrc && cd pcsrc
echo top > README && for d in art code; do mkdir -p $d/sub && head -c 2000000 /dev/urandom > $d/big.bin && echo "$d" > $d/x.txt && echo sub > $d/sub/y.txt; done
gyt add -A && gyt commit -qm one
for v in 2 3; do head -c 2000000 /dev/urandom > art/big.bin && echo $v >> code/x.txt && gyt commit -qam v$v; done
gyt push -q ../pc.gyt master && cd "$T"
full=$(du -sb pc.gyt/objects | cut -f1)
rm -rf pc && gyt clone -q --filter=chunks pc.gyt pc || fail "partial clone"
cd pc
[ "$(du -sb .gyt/objects | cut -f1)" -lt $((full * 2 / 3)) ] || fail "partial clone leaves out old contents"
cmp art/big.bin ../pcsrc/art/big.bin || fail "partial clone checks out the right content"
[ "$(gyt log --oneline | wc -l)" = 3 ] && [ -z "$(gyt status --short)" ] || fail "partial clone: history and status"
gyt config remote.origin.partialclonefilter | grep -q chunks || fail "the filter is remembered"
gyt fsck 2>&1 | grep -q "chunks left out (partial clone); no problems" || fail "fsck in a partial clone"
old=$(gyt rev-parse HEAD~2)
gyt checkout -q "$old" && [ "$(cat code/x.txt)" = code ] || fail "checkout of an old commit fetches on demand"
gyt switch -q master && gyt gc -q && gyt fsck -q || fail "gc in a partial clone"
cd ../pcsrc && head -c 2000000 /dev/urandom > code/big.bin && gyt commit -qam v4 && gyt push -q ../pc.gyt master
cd ../pc && gyt pull -q >/dev/null && cmp code/big.bin ../pcsrc/code/big.bin || fail "pull in a partial clone"
echo local >> README && gyt commit -qam local && gyt push -q origin master || fail "push from a partial clone"
cd "$T" && rm -rf pcs && gyt clone -q --filter=blob:none --sparse pc.gyt pcs && cd pcs
[ "$(find . -path ./.gyt -prune -o -type f -print | wc -l)" = 1 ] || fail "clone --sparse: the top level only"
[ -z "$(gyt status --short)" ] && gyt status | grep -q "sparse checkout with" || fail "sparse status"
gyt sparse-checkout set code && [ -f code/big.bin ] && [ -f code/sub/y.txt ] && [ ! -e art ] || fail "sparse-checkout set"
cmp code/big.bin ../pcsrc/code/big.bin && [ -z "$(gyt status --short)" ] || fail "sparse files fetched and clean"
echo edit >> code/x.txt && gyt commit -qam sparse && [ "$(gyt ls-files | wc -l)" = 7 ] || fail "commit in a sparse checkout keeps the other files"
gyt sparse-checkout disable && [ -f art/big.bin ] && [ -z "$(gyt status --short)" ] && cmp art/big.bin ../pcsrc/art/big.bin || fail "sparse-checkout disable"
cd "$T"
hp=$((20000 + ($$ + 11) % 20000))
"$GYT" daemon --http --port=$hp --base-path="$T" --export-all & HTTP_PID=$!
sleep 0.5
rm -rf pch && gyt clone -q --filter=size:1m "http://127.0.0.1:$hp/pc.gyt" pch && cmp pch/art/big.bin pcsrc/art/big.bin || fail "partial clone over http"
(cd pch && gyt checkout -q "$old" && [ "$(cat code/x.txt)" = code ]) || fail "on-demand fetch over http"
kill $HTTP_PID 2>/dev/null; wait $HTTP_PID 2>/dev/null || true; HTTP_PID=
rm -rf pc pcs pch pcsrc
ok "partial clone and sparse checkout"

# --- file locking: lock, push refused for others, read-only lockable files
cd "$T" && rm -rf lk.gyt lkseed la lb && gyt init -q --bare lk.gyt && gyt init -q lkseed && cd lkseed
echo '*.psd lockable' > .gitattributes && head -c 100000 /dev/urandom > art.psd && echo code > main.c
gyt add -A && gyt commit -qm init && gyt push -q ../lk.gyt master && cd "$T"
asA() { GYT_AUTHOR_NAME=Alice GYT_AUTHOR_EMAIL=alice@x GYT_COMMITTER_NAME=Alice GYT_COMMITTER_EMAIL=alice@x "$GYT" "$@"; }
asB() { GYT_AUTHOR_NAME=Bob GYT_AUTHOR_EMAIL=bob@x GYT_COMMITTER_NAME=Bob GYT_COMMITTER_EMAIL=bob@x "$GYT" "$@"; }
asA clone -q lk.gyt la && asB clone -q lk.gyt lb
[ ! -w la/art.psd ] && [ -w la/main.c ] || fail "lockable files are checked out read-only"
cd la && asA lock art.psd | grep -q "Locked art.psd" && [ -w art.psd ] || fail "lock makes the file writable"
cd ../lb
asB lock art.psd 2>&1 | grep -q "locked by Alice <alice@x>" || fail "a lock held by someone else"
asB locks | grep -q "^art.psd	Alice <alice@x>	ID:" || fail "locks lists it"
[ -z "$(asB locks --mine)" ] || fail "locks --mine"
chmod u+w art.psd && echo bob >> art.psd && asB commit -qam "bob edits"
asB push origin master 2>&1 | grep -q "remote rejected.*locked: art.psd is locked by Alice" || fail "push of a file locked by someone else is refused"
asB reset -q --hard HEAD~1 && echo b >> main.c && asB commit -qam "bob main" && asB push -q origin master || fail "other files can still be pushed"
cd ../la && asA pull -q >/dev/null && echo alice >> art.psd && asA commit -qam "alice edits" && asA push -q origin master || fail "the lock holder pushes"
asA unlock art.psd | grep -q "Unlocked art.psd" && [ ! -w art.psd ] || fail "unlock makes it read-only again"
cd ../lb && asB pull -q >/dev/null && asB lock art.psd >/dev/null || fail "lock after it was released"
cd ../la
if asA unlock art.psd 2>/dev/null; then fail "unlocking someone else's lock needs --force"; fi
asA unlock --force art.psd >/dev/null && [ -z "$(asA locks)" ] || fail "unlock --force"
lp=$((20000 + ($$ + 13) % 20000))
"$GYT" daemon --port=$lp --base-path="$T" --export-all & LOCK_PID=$!
sleep 0.5
asA locks --remote "gyt://127.0.0.1:$lp/lk.gyt" >/dev/null || fail "listing locks on a read-only daemon"
asA lock --remote "gyt://127.0.0.1:$lp/lk.gyt" art.psd 2>&1 | grep -q "needs push access" || fail "a read-only daemon refuses locks"
kill $LOCK_PID 2>/dev/null; wait $LOCK_PID 2>/dev/null || true; LOCK_PID=
cd "$T" && rm -rf la lb lkseed
ok "file locking"

# --- a gc'd server still serves clones, and takes pushes
cd "$T/server.gyt" && gyt gc -q --prune=now
[ "$(find objects -type f ! -path '*/pack/*' | wc -l)" = 0 ] || fail "server gc packs everything"
cd "$T" && rm -rf gcc && gyt clone -q server.gyt gcc && cd gcc
[ "$(gyt rev-parse HEAD)" = "$(cd ../server.gyt && gyt rev-parse master)" ] || fail "clone after server gc"
printf 'after gc\n' > gc.txt && gyt add gc.txt && gyt commit -qm "after gc" && gyt push -q origin master || fail "push after server gc"
ok "gc on a server"

# --- an interrupted clone resumes with fetch
cd "$T"
# cut the connection after 2 MB (dd passes data straight through; head -c
# would hold small protocol messages in its stdio buffer and deadlock)
cat > "$T/flakyssh" <<SSH
#!/bin/sh
host=\$1; shift
sh -c "\$*" | dd bs=65536 iflag=count_bytes count=2000000 2>/dev/null
SSH
chmod +x "$T/flakyssh"
if GYT_SSH="$T/flakyssh" GYT_REMOTE_GYT="$GYT" gyt clone -q "h:$T/server.gyt" erin 2>/dev/null; then fail "flaky clone should fail"; fi
cd erin
partial=$(find .gyt/objects -type f | wc -l)
[ "$partial" -gt 0 ] || fail "partial clone kept objects"
GYT_SSH="$T/fakessh" GYT_REMOTE_GYT="$GYT" gyt fetch -q || fail "resume with fetch"
gyt checkout -q master 2>/dev/null || gyt switch -q -c master origin/master
[ "$(gyt rev-parse HEAD)" = "$(cd ../server.gyt && gyt rev-parse master)" ] || fail "resumed clone is complete"
ok "interrupted clone resumes ($partial objects kept)"

# --- a hostile repository: tree entries that would write outside the clone
cd "$T" && gyt init -q evil && cd evil && echo x > a && gyt add a && gyt commit -qm one
put() {   # kind, payload file -> id (a loose object written by hand)
    id=$({ printf '%s' "$1"; cat "$2"; } | sha256sum | cut -c1-64)
    mkdir -p ".gyt/objects/$(echo "$id" | cut -c1-2)"
    { printf 'gy1%s' "$1"; cat "$2"; } > ".gyt/objects/$(echo "$id" | cut -c1-2)/$(echo "$id" | cut -c3-)"
    echo "$id"
}
Z=0000000000000000000000000000000000000000000000000000000000000000
gyt cat-file -p HEAD > commit.txt
for bad in .. .gyt .GIT. "a/b"; do
    printf 'f %s %s 6 config\n' $Z $Z > t1; inner=$(put T t1)
    printf 'd %s %s 0 %s\n' "$inner" $Z "$bad" > t2; top=$(put T t2)
    sed "1s/.*/tree $top/" commit.txt > c1; echo "$(put K c1)" > .gyt/refs/heads/master
    gyt fsck 2>&1 | grep -q "unsafe entry name" || fail "fsck reports a tree entry named '$bad'"
    rm -rf ../victim && mkdir ../victim
    if (cd ../victim && gyt clone -q ../evil w 2>/dev/null); then fail "clone refuses a tree entry named '$bad'"; fi
    [ "$(ls -A ../victim)" = w ] && ! grep -q "$Z" ../victim/w/.gyt/config || fail "nothing written outside for '$bad'"
done
printf 'f %s %s 1 x\nf %s %s 1 x\n' $Z $Z $Z $Z > t3; dup=$(put T t3)
sed "1s/.*/tree $dup/" commit.txt > c1; echo "$(put K c1)" > .gyt/refs/heads/master
gyt fsck 2>&1 | grep -q "duplicate entry name" || fail "fsck reports duplicate names"
printf 'f %s %s 1 x' $Z $Z > t4; nonl=$(put T t4)          # no final newline: decoded, not overflowed
sed "1s/.*/tree $nonl/" commit.txt > c1; echo "$(put K c1)" > .gyt/refs/heads/master
gyt ls-tree HEAD | grep -q "	x$" || fail "a tree without its last newline"
ok "hostile trees refused"

# --- a hostile server: ref names that would write outside .gyt/refs
cd "$T" && gyt init -q prey && cd prey && echo x > a && gyt add a && gyt commit -qm one
C=$(gyt rev-parse HEAD)
cat > "$T/evilssh" <<SSH
#!/bin/sh
payload=\$(printf 'gyt-protocol 1\ncaps lz\nsymref HEAD refs/heads/../../../h\n%s refs/tags/../../../escaped\n%s refs/heads/../../x\n%s refs/heads/fine\n' $C $C $C)
n=\$(printf '%s\n' "\$payload" | wc -c)
printf "M\\\\\$(printf %03o \$((n % 256)))\\\\\$(printf %03o \$((n / 256)))\\\\000\\\\000"; printf '%s\n' "\$payload"
cat > /dev/null
SSH
chmod +x "$T/evilssh"
gyt remote add origin host:/srv
GYT_SSH="$T/evilssh" gyt fetch -q 2>err.txt </dev/null || fail "fetch from a server with bad ref names"
grep -q "ignoring a ref with a bad name" err.txt || fail "bad ref names are reported"
[ ! -e escaped ] && [ ! -e .gyt/refs/x ] && [ ! -e .gyt/refs/remotes/origin/HEAD ] || fail "bad ref names write nothing"
[ "$(gyt rev-parse origin/fine)" = "$C" ] || fail "good refs still arrive"
rm err.txt
expect_tag() { if gyt tag "$1" 2>/dev/null; then fail "tag '$1' refused"; fi; }
expect_tag "../../x"; expect_tag "a..b"
ok "hostile ref names ignored"

printf '%d passed\n' "$pass"
