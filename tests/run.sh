#!/bin/sh
# End-to-end tests: drive the real binary in a throwaway directory.
# usage: sh tests/run.sh path/to/gyt
set -eu

GYT=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
T=$(mktemp -d "${TMPDIR:-/tmp}/gyt-test.XXXXXX")
trap 'rm -rf "$T"' EXIT
export GYT_AUTHOR=tester
pass=0

ok()   { pass=$((pass + 1)); printf '  ok   %s\n' "$1"; }
fail() { printf '  FAIL %s\n' "$1"; exit 1; }
gyt()  { "$GYT" "$@"; }
expect_fail() { if "$GYT" "$@" >/dev/null 2>&1; then fail "expected failure: gyt $*"; fi; }

cd "$T"
mkdir repo && cd repo

# --- init / empty state
gyt init >/dev/null
[ -d .gyt/objects ] || fail "init creates .gyt"
expect_fail init
gyt status | grep -q "No commits yet" || fail "status on empty repo"
ok "init"

# --- sha256 matches coreutils (content hash recorded in the manifest)
printf 'hello gyt\n' > hello.txt
gyt commit -m "first" >/dev/null
gyt cat HEAD | grep -q '^tree ' || fail "cat commit"
# chunk ids are sha256("C" || bytes): check both the SHA-NI and portable paths,
# on a tiny file and on a multi-block one
head -c 50000 /dev/urandom > mid.bin
for mode in "" portable; do
    rm -rf .gyt && GYT_SHA=$mode gyt init >/dev/null && GYT_SHA=$mode gyt commit -m "first" >/dev/null
    for f in hello.txt mid.bin; do
        want=$({ printf C; cat "$f"; } | sha256sum | cut -d' ' -f1)
        tree=$(gyt cat HEAD | sed -n 's/^tree //p')
        man=$(gyt cat "$tree" | awk -v f="$f" '$5 == f { print $2 }')
        gyt cat "$man" | grep -q "^$want $(wc -c < "$f")$" || fail "sha256 ($mode) of $f"
    done
done
rm mid.bin && gyt commit -m "drop mid" >/dev/null
ok "sha256 / object format"

# --- nothing to commit
if gyt commit -m "again" >/dev/null; then fail "empty commit should be refused"; fi
gyt status | grep -q "working tree clean" || fail "clean after commit"
ok "clean detection"

# --- big binary: insert in the middle stores only a little
head -c 8000000 /dev/urandom > big.bin
mkdir -p assets/deep && head -c 300000 /dev/urandom > "assets/deep/file with spaces.dat"
printf '#!/bin/sh\necho hi\n' > run.sh && chmod +x run.sh
gyt commit -m "add binaries" >/dev/null
before=$(du -sb .gyt/objects | cut -f1)
{ head -c 4000000 big.bin; printf 'INSERTED BYTES'; tail -c +4000001 big.bin; } > big2.bin
mv big2.bin big.bin
gyt status | grep -q "modified: big.bin" || fail "status sees modification"
gyt commit -m "edit middle" >/dev/null
after=$(du -sb .gyt/objects | cut -f1)
growth=$((after - before))
[ "$growth" -lt 1500000 ] || fail "dedup: insert grew store by $growth bytes"
ok "dedup on insert (store grew $growth bytes for an 8 MB file)"

# --- branches and checkout round-trip
sum_tree() { find . -path ./.gyt -prune -o -type f -print | LC_ALL=C sort | xargs -d '\n' sha256sum; }
gyt branch feature >/dev/null
gyt branch | grep -q "^  feature$" || fail "branch listed"
gyt branch | grep -q "^\* main$" || fail "current branch marked"
expect_fail branch feature
expect_fail branch "bad name"

gyt checkout feature >/dev/null
rm "assets/deep/file with spaces.dat"
printf 'feature work\n' > notes.txt
gyt commit -m "feature commit" >/dev/null
feature_sum=$(sum_tree)

gyt checkout main >/dev/null
[ -f "assets/deep/file with spaces.dat" ] || fail "checkout restores deleted file"
[ ! -e notes.txt ] || fail "checkout removes file not in target"
[ -x run.sh ] || fail "exec bit restored"
main_sum=$(sum_tree)

gyt checkout feature >/dev/null
[ "$(sum_tree)" = "$feature_sum" ] || fail "feature tree round-trips"
[ ! -d assets/deep ] || fail "empty dirs pruned"
gyt checkout main >/dev/null
[ "$(sum_tree)" = "$main_sum" ] || fail "main tree round-trips"
ok "branch / checkout round-trip"

# --- dirty checkout refused, -f discards
printf 'dirty\n' >> hello.txt
expect_fail checkout feature
gyt checkout -f feature >/dev/null
[ "$(sum_tree)" = "$feature_sum" ] || fail "forced checkout discards changes"
gyt checkout main >/dev/null
ok "dirty checkout protection"

# --- checkout -b, detached HEAD, revisions
gyt checkout -b topic >/dev/null
gyt branch | grep -q "^\* topic$" || fail "checkout -b switches"
gyt checkout HEAD~2 >/dev/null
gyt status | grep -q "HEAD detached" || fail "detached head"
[ "$(cat hello.txt)" = "hello gyt" ] || fail "HEAD~2 content"
prefix=$(gyt log -n 1 main | sed -n '1s/commit \(.......\).*/\1/p')
gyt checkout "$prefix" >/dev/null
gyt log -n 1 | grep -q "^commit $prefix" || fail "checkout by hash prefix"
gyt checkout main >/dev/null
[ "$(gyt log | grep -c '^commit')" = 4 ] || fail "log length"
gyt log -n 1 | grep -q "HEAD -> main" || fail "log decorations"
ok "revisions / log"

# --- stat cache is used, and bypassable
gyt status >/dev/null
GYT_NO_CACHE=1 gyt status | grep -q "working tree clean" || fail "no-cache status"
ok "stat cache"

# --- corruption is detected
obj=$(find .gyt/objects -type f | head -n 1)
chmod u+w "$obj"
printf 'x' >> "$obj"
GYT_NO_CACHE=1 gyt checkout -f feature >/dev/null 2>&1 && gyt checkout -f main >/dev/null 2>&1 \
    && gyt stats >/dev/null 2>&1 && GYT_NO_CACHE=1 gyt log >/dev/null 2>&1 \
    && find .gyt/objects -type f | while read -r f; do gyt cat "$(echo "$f" | sed 's|.*/objects/||; s|/||')" >/dev/null 2>&1 || exit 1; done \
    && fail "corrupt object went unnoticed"
ok "corruption detected"

# --- diff
cd "$T" && rm -rf dr && mkdir dr && cd dr && gyt init >/dev/null
printf 'a\nb\nc\n' > t.txt && head -c 3000000 /dev/urandom > b.bin && gyt commit -m base >/dev/null
gyt diff | grep -q . && fail "diff of clean tree is empty"
printf 'a\nB\nc\n' > t.txt
{ head -c 1000000 b.bin; printf 'hello'; tail -c +1000001 b.bin; } > x && mv x b.bin
out=$(NO_COLOR=1 gyt diff)
echo "$out" | grep -q '^-b$' && echo "$out" | grep -q '^+B$' || fail "text diff lines"
echo "$out" | grep -q 'pattern:  insertion' || fail "binary pattern"
echo "$out" | grep -q '@ 0xf4240  insert    +5 B' || fail "exact insert offset"
gyt diff --stat | grep -q 'b.bin.*+5 B -0 B in 1 region' || fail "diff --stat"
gyt diff -- t.txt | grep -q b.bin && fail "path filter"
gyt commit -m two >/dev/null
gyt diff HEAD~1 HEAD --stat | grep -q '2 files changed' || fail "diff between revs"
cd "$T/repo"
ok "diff"

# --- standalone chunk tool
gyt chunk big.bin | grep -q chunks || fail "chunk"
ok "chunk tool"

printf '%d passed\n' "$pass"
