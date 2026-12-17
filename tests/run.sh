#!/bin/sh
# End-to-end tests: drive the real binary in a throwaway directory.
# usage: sh tests/run.sh path/to/gyt
set -eu

GYT=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
T=$(mktemp -d "${TMPDIR:-/tmp}/gyt-test.XXXXXX")
trap 'rm -rf "$T"' EXIT
export GYT_CONFIG_GLOBAL="$T/globalconfig" GYT_PAGER=cat NO_COLOR=1
pass=0

ok()   { pass=$((pass + 1)); printf '  ok   %s\n' "$1"; }
fail() { printf '  FAIL %s\n' "$1"; exit 1; }
gyt()  { "$GYT" "$@"; }
expect_fail() { if "$GYT" "$@" >/dev/null 2>&1; then fail "expected failure: gyt $*"; fi; }
# flip one byte of a file (always a change: writing a fixed byte is a no-op
# when the file already has it there, 1 time in 256 on random data)
flip() {
    b=$(od -An -tu1 -j "$2" -N1 "$1" | tr -d ' ')
    printf "\\$(printf %03o $(( b ^ 255 )))" | dd of="$1" bs=1 seek="$2" conv=notrunc 2>/dev/null
}
sum_tree() { find . -path ./.gyt -prune -o -type f -print | LC_ALL=C sort | xargs -d '\n' sha256sum; }

cd "$T"
mkdir repo && cd repo

# --- init, identity
gyt init -q
[ -d .gyt/objects ] || fail "init creates .gyt"
gyt init | grep -q "Reinitialized existing" || fail "init again reinitializes"
gyt status | grep -q "No commits yet" || fail "status on empty repo"
printf 'hello gyt\n' > hello.txt
gyt add hello.txt
expect_fail commit -m "no identity"
gyt commit -m x 2>&1 | grep -q "Please tell me who you are" || fail "identity message"
gyt config --global user.name Tester
gyt config --global user.email tester@example.com
[ "$(gyt config user.name)" = Tester ] || fail "config get"
gyt config user.name Local && [ "$(gyt config user.name)" = Local ] || fail "repo config overrides global"
ok "init / config / identity"

# --- object format: chunk ids are sha256("C" || bytes); both SHA paths.
# A file up to 64 KiB is its one chunk (the tree names it, as git's names a
# blob); a bigger one has a manifest listing its chunks.
head -c 50000 /dev/urandom > mid.bin && head -c 100000 /dev/urandom > over.bin
for mode in "" portable; do
    rm -rf .gyt && GYT_SHA=$mode gyt init -q && gyt add -A && GYT_SHA=$mode gyt commit -qm first
    for f in hello.txt mid.bin; do
        want=$({ printf C; cat "$f"; } | sha256sum | cut -d' ' -f1)
        [ "$(gyt ls-tree HEAD "$f" | awk '{ print $3 }')" = "$want" ] || fail "sha256 ($mode) of $f: the tree names its chunk"
    done
    man=$(gyt ls-tree HEAD over.bin | awk '{ print $3 }')
    [ "$(gyt cat-file -t "$man")" = manifest ] && gyt cat-file -p "$man" | grep -q "^size 100000$" || fail "over 64 KiB: a manifest ($mode)"
done
[ "$(gyt cat-file -p "$(gyt ls-tree HEAD hello.txt | awk '{ print $3 }')")" = "hello gyt" ] || fail "cat-file of a small file's chunk"
gyt rm -q over.bin                             # (committed with mid.bin's removal below)
: > empty && gyt add empty && rm empty && gyt restore empty && [ -f empty ] && [ ! -s empty ] || fail "an empty file round-trips"
gyt fsck --deep -q || fail "fsck --deep of small files and an empty one"
gyt rm -q --cached empty && rm empty
[ "$(gyt cat-file -t HEAD)" = commit ] || fail "cat-file -t"
gyt cat-file -p HEAD | grep -q "^author Tester <tester@example.com> " || fail "commit records the author (repo config was recreated, so global)"
gyt rm -q mid.bin && gyt commit -qm "drop mid"
ok "object format"

# --- nothing to commit
if gyt commit -m "again" >/dev/null; then fail "empty commit should be refused"; fi
gyt status | grep -q "working tree clean" || fail "clean after commit"
ok "clean detection"

# --- big binary: insert in the middle stores only a little
head -c 8000000 /dev/urandom > big.bin
mkdir -p assets/deep && head -c 300000 /dev/urandom > "assets/deep/file with spaces.dat"
printf '#!/bin/sh\necho hi\n' > run.sh && chmod +x run.sh
gyt add -A && gyt commit -qm "add binaries"
before=$(du -sb .gyt/objects | cut -f1)
{ head -c 4000000 big.bin; printf 'INSERTED BYTES'; tail -c +4000001 big.bin; } > big2.bin
mv big2.bin big.bin
gyt status | grep -q "modified:   big.bin" || fail "status sees modification"
gyt status -s | grep -q "^ M big.bin" || fail "short status"
gyt commit -qam "edit middle"
after=$(du -sb .gyt/objects | cut -f1)
growth=$((after - before))
[ "$growth" -lt 1500000 ] || fail "dedup: insert grew store by $growth bytes"
ok "dedup on insert (store grew $growth bytes for an 8 MB file)"

# --- branches and switching
gyt branch feature
gyt branch | grep -q "^  feature$" || fail "branch listed"
gyt branch | grep -q "^\* master$" || fail "current branch marked"
expect_fail branch feature
expect_fail branch "bad name"
gyt switch -q feature
rm "assets/deep/file with spaces.dat"
printf 'feature work\n' > notes.txt
gyt add -A && gyt commit -qm "feature commit"
feature_sum=$(sum_tree)
gyt switch -q master
[ -f "assets/deep/file with spaces.dat" ] || fail "switch restores deleted file"
[ ! -e notes.txt ] || fail "switch removes file not in target"
[ -x run.sh ] || fail "exec bit restored"
main_sum=$(sum_tree)
gyt checkout -q feature
[ "$(sum_tree)" = "$feature_sum" ] || fail "feature tree round-trips"
[ ! -d assets/deep ] || fail "empty dirs pruned"
gyt checkout -q master
[ "$(sum_tree)" = "$main_sum" ] || fail "master tree round-trips"
ok "branch / switch / checkout"

# --- local changes: carried when safe, refused when they'd be lost
printf 'dirty\n' >> hello.txt
gyt switch -q feature 2>/dev/null || fail "unrelated local change should carry over"
grep -q dirty hello.txt || fail "local change kept"
[ "$(gyt switch master 2>/dev/null)" = "$(printf 'M\thello.txt')" ] || fail "switch lists the local changes it carried"
printf 'x\n' > notes.txt
expect_fail switch feature                       # untracked file in the way
rm notes.txt
gyt switch -qf feature
[ "$(sum_tree)" = "$feature_sum" ] || fail "forced switch discards changes"
rm notes.txt && gyt checkout -qf feature
[ -f notes.txt ] || fail "checkout -f on the current branch restores files"
gyt switch -q master
ok "local changes"

# --- staging: add / restore / reset / rm / mv
printf 'v2\n' > hello.txt
gyt add hello.txt
gyt status --porcelain | grep -q "^M  hello.txt" || fail "staged"
gyt restore --staged hello.txt
gyt status --porcelain | grep -q "^ M hello.txt" || fail "unstaged"
gyt restore hello.txt
[ "$(cat hello.txt)" = "hello gyt" ] || fail "restore from index"
gyt mv run.sh run2.sh
gyt status --porcelain | grep -q "^R  run.sh -> run2.sh" || fail "mv shows a rename"
gyt reset -q --hard
[ -f run.sh ] && [ ! -e run2.sh ] || fail "reset --hard"
gyt rm -q --cached hello.txt
gyt status --porcelain | grep -q "^D  hello.txt" || fail "rm --cached"
gyt reset -q
gyt status --porcelain | grep -q . && fail "reset unstages"
ok "add / restore / reset / rm / mv"

# --- revisions and log
gyt switch -q -c topic
gyt branch --show-current | grep -q "^topic$" || fail "switch -c"
gyt checkout -q HEAD~2
gyt status | grep -q "HEAD detached" || fail "detached head"
[ "$(cat hello.txt)" = "hello gyt" ] || fail "HEAD~2 content"
prefix=$(gyt rev-parse --short master)
gyt checkout -q "$prefix"
[ "$(gyt rev-parse HEAD)" = "$(gyt rev-parse master)" ] || fail "checkout by hash prefix"
gyt switch -q master
[ "$(gyt log --oneline | wc -l)" = 4 ] || fail "log length"
gyt log -n 1 --decorate | grep -q "HEAD -> master" || fail "log decorations"
[ "$(gyt log --oneline feature..master | wc -l)" = 0 ] || fail "log range"
gyt tag v1 HEAD~1
[ "$(gyt rev-parse v1)" = "$(gyt rev-parse HEAD~1)" ] || fail "tag"
gyt show HEAD~1:hello.txt | grep -q "hello gyt" || fail "show rev:path"
ok "revisions / log / tag / show"

# --- ignore and attributes
printf '*.tmp\nbuild/\n!keep.tmp\n' > .gitignore
printf 'secret\n' > .gytignore
mkdir -p build && touch a.tmp keep.tmp build/out secret
gyt status --porcelain | grep -q "a.tmp\|build\|secret" && fail ".gitignore/.gytignore honored"
gyt status --porcelain | grep -q "keep.tmp" || fail "negated pattern re-includes"
gyt check-ignore a.tmp build/out secret >/dev/null || fail "check-ignore"
expect_fail add a.tmp
printf '*.dat gyt-chunker=fastcdc gyt-chunk-size=16k\nnotes.bin -diff\n' > .gitattributes
gyt add -A && gyt commit -qm "ignores and attributes"
head -c 200000 /dev/urandom > x.dat && gyt add x.dat && gyt commit -qm dat
gyt cat-file -p "$(gyt ls-tree HEAD x.dat | awk '{ print $3 }')" | grep -q "^chunker fastcdc-gear1:4096/16384/65536" || fail "attribute picks the chunker"
printf 'text\n' > notes.bin && gyt add notes.bin && gyt commit -qm n && printf 'text2\n' > notes.bin
gyt diff | grep -q "^binary:" || fail "-diff attribute forces the binary report"
gyt restore notes.bin
ok "ignore / attributes"

# --- merge: fast-forward and file-level three-way
gyt switch -q -c side
printf 'side\n' > side.txt && gyt add side.txt && gyt commit -qm side
gyt switch -q master
gyt merge side | grep -q "Fast-forward" || fail "fast-forward merge"
[ -f side.txt ] || fail "ff merge brought the file"
gyt switch -q -c side2 HEAD~1
printf 'two\n' > two.txt && gyt add two.txt && gyt commit -qm two
gyt switch -q master
printf 'three\n' > three.txt && gyt add three.txt && gyt commit -qm three
gyt merge side2 | grep -q "Merge made by" || fail "three-way merge"
[ -f two.txt ] && [ -f three.txt ] || fail "merge has both sides"
gyt cat-file -p HEAD | grep -c "^parent " | grep -q 2 || fail "merge commit has two parents"
ok "merge"

# --- content merges: lines merge, overlaps conflict with markers
cd "$T" && rm -rf cm && mkdir cm && cd cm && gyt init -q
printf '1\n2\n3\n4\n5\n6\n7\n' > a.txt && printf 'x\ny\n' > c.txt && printf 'keep\n' > d.txt && printf 'mine\n' > local.txt
head -c 1000 /dev/urandom > bin.dat && gyt add -A && gyt commit -qm base
gyt switch -q -c side
printf '1\nSIDE\n3\n4\n5\n6\n7\n' > a.txt && head -c 1000 /dev/urandom > bin.dat && gyt commit -qam side
gyt switch -q master
printf '1\n2\n3\n4\n5\n6\nMASTER\n' > a.txt && gyt commit -qam master
gyt merge side | grep -q "Auto-merging a.txt" || fail "clean content merge"
printf '1\nSIDE\n3\n4\n5\n6\nMASTER\n' | cmp -s - a.txt || fail "both line edits merged"
gyt cat-file -p HEAD | grep -c "^parent " | grep -q 2 || fail "content merge commits"
# conflicts: text (markers), binary, modify/delete
gyt switch -q -c side2 HEAD~1 2>/dev/null || { gyt branch side2 HEAD~1 && gyt switch -q side2; }
printf 'x\ntheirs\n' > c.txt && gyt rm -q d.txt && head -c 1000 /dev/urandom > bin.dat && gyt commit -qam side2
gyt switch -q master
printf 'x\nours\n' > c.txt && printf 'changed\n' > d.txt && head -c 1000 /dev/urandom > bin.dat && gyt commit -qam master2
printf 'mine, edited\n' > local.txt
pre=$(sum_tree)
if gyt merge side2 > out.txt; then fail "conflicting merge should fail"; fi
grep -q "CONFLICT (content): Merge conflict in c.txt" out.txt || fail "text conflict reported"
grep -q "Cannot merge binary files: bin.dat" out.txt || fail "binary conflict reported"
grep -q "CONFLICT (modify/delete): d.txt deleted in side2" out.txt || fail "modify/delete reported"
rm out.txt
printf 'x\n<<<<<<< HEAD\nours\n=======\ntheirs\n>>>>>>> side2\n' | cmp -s - c.txt || fail "conflict markers"
gyt status | grep -q "You have unmerged paths" || fail "status: merging"
gyt status --short | grep -q "^UU c.txt" || fail "status --short: UU"
gyt status --short | grep -q "^UD d.txt" || fail "status --short: UD"
gyt status --short | grep -q "^ M local.txt" || fail "unrelated local edit survives the merge"
expect_fail commit -qm x
expect_fail merge side2
expect_fail switch -q side
gyt merge --abort
[ "$(sum_tree)" = "$pre" ] || fail "merge --abort restores the tree"
[ ! -f .gyt/MERGE_HEAD ] || fail "abort clears merge state"
# again, and resolve: edit, --theirs, rm, then --continue
gyt merge side2 >/dev/null || true
printf 'x\nours and theirs\n' > c.txt
gyt checkout --theirs bin.dat
expect_fail checkout --theirs d.txt
gyt add c.txt bin.dat && gyt rm -q d.txt
gyt status | grep -q "All conflicts fixed but you are still merging" || fail "status after resolving"
gyt merge --continue >/dev/null
[ "$(gyt cat-file -p HEAD | grep -c '^parent ')" = 2 ] || fail "--continue makes the merge commit"
gyt log -1 | grep -q "Merge branch 'side2'" || fail "merge message"
gyt log -1 | grep -q "Conflicts" && fail "comment lines stripped from the message"
[ -z "$(gyt status --short | grep -v local.txt)" ] || fail "clean after concluding the merge"
# diff3 style and the merge attribute
gyt switch -q -c s3 && printf 'x\nS3\n' > c.txt && gyt commit -qam s3
gyt switch -q master && printf 'x\nM3\n' > c.txt && gyt commit -qam m3
gyt -c merge.conflictStyle=diff3 merge s3 >/dev/null || true
grep -q "^||||||| " c.txt || fail "diff3 conflict style"
gyt merge --abort
printf 'c.txt -merge\n' > .gitattributes && gyt add .gitattributes && gyt commit -qm attrs
gyt merge s3 | grep -q "Cannot merge binary files: c.txt" || fail "-merge attribute: no line merge"
gyt reset -q --hard HEAD
[ ! -f .gyt/MERGE_HEAD ] || fail "reset ends the merge"
ok "content merges"

# --- renames by similarity: status, diff, commit summary, merges that follow them
cd "$T" && rm -rf rn && mkdir rn && cd rn && gyt init -q
seq 1 100 > a.txt && head -c 20000000 /dev/urandom > big.bin && mkdir d && seq 200 300 > d/n.txt
gyt add -A && gyt commit -qm base
gyt mv a.txt b.txt && printf 'one more\n' >> b.txt && gyt add b.txt
mv big.bin moved.bin && flip moved.bin 100 && gyt add -A
gyt status --short | grep -q "^R  a.txt -> b.txt" || fail "status: rename with an edit"
gyt status --short | grep -q "^R  big.bin -> moved.bin" || fail "status: big file renamed and edited (by chunks)"
gyt diff --cached --name-status | grep -q "^R09[0-9]	a.txt	b.txt" || fail "name-status shows the similarity"
gyt diff --cached -- a.txt b.txt | grep -q "^similarity index 9[0-9]%" || fail "patch shows the similarity"
gyt commit -m renames | grep -q "rename a.txt => b.txt (9[0-9]%)" || fail "commit summary shows the rename"
seq 1000 1100 > d/n.txt && gyt add -A && gyt mv d/n.txt d/m.txt
gyt status --short | grep -q "^R " && fail "a rewritten file is not a rename"
gyt reset -q --hard
# merges follow renames: an edit on one side lands in the file the other side renamed
seq 1 30 > m.txt && gyt add m.txt && gyt commit -qm m
gyt switch -q -c side && gyt mv m.txt renamed.txt && sed -i 's/^5$/FIVE/' renamed.txt && gyt mv moved.bin side.bin && gyt commit -qam side
gyt switch -q master && sed -i 's/^25$/TWENTYFIVE/' m.txt && printf 'Y' | dd of=moved.bin bs=1 seek=5000 conv=notrunc 2>/dev/null && gyt commit -qam edits
gyt merge side >/dev/null || fail "merge with renames is clean"
[ ! -e m.txt ] && grep -q FIVE renamed.txt && grep -q TWENTYFIVE renamed.txt || fail "text edit followed the rename"
[ ! -e moved.bin ] && [ "$(dd if=side.bin bs=1 skip=5000 count=1 2>/dev/null)" = Y ] || fail "binary edit followed the rename"
# rename/delete and rename/rename are conflicts
seq 1 9 > r.txt && gyt add r.txt && gyt commit -qm r
gyt switch -q -c s2 && gyt mv r.txt s2.txt && gyt commit -qm s2
gyt switch -q master && gyt rm -q r.txt && gyt commit -qm del
if gyt merge s2 > out.txt; then fail "rename/delete should conflict"; fi
grep -q "CONFLICT (rename/delete): r.txt renamed to s2.txt in s2, but deleted in HEAD" out.txt || fail "rename/delete reported"
gyt status --short | grep -q "^DU s2.txt" || fail "rename/delete status"
gyt merge --abort && rm -f out.txt
seq 1 9 > q.txt && gyt add q.txt && gyt commit -qm q
gyt switch -q -c s3 && gyt mv q.txt q3.txt && gyt commit -qm s3
gyt switch -q master && gyt mv q.txt qm.txt && gyt commit -qm qm
if gyt merge s3 > out.txt; then fail "rename/rename should conflict"; fi
grep -q "CONFLICT (rename/rename): q.txt renamed to qm.txt in HEAD and to q3.txt in s3" out.txt || fail "rename/rename reported"
gyt status --short | grep -q "^AU qm.txt" && gyt status --short | grep -q "^UA q3.txt" || fail "rename/rename status"
gyt rm -q q3.txt && gyt add qm.txt && gyt commit -qm resolved >/dev/null || fail "resolve rename/rename"
rm -f out.txt
ok "renames by similarity"

# --- reflog: every move of HEAD and branches, HEAD@{n}, @{-1}
cd "$T" && rm -rf rl && mkdir rl && cd rl && gyt init -q
echo 1 > a && gyt add a && gyt commit -qm one && echo 2 > a && gyt commit -qam two
gyt switch -q -c side && echo 3 > a && gyt commit -qam three && gyt switch -q master
gyt reset -q --hard HEAD~1
gyt reflog | head -1 | grep -q "HEAD@{0}: reset: moving to HEAD~1" || fail "reflog: reset"
gyt reflog | grep -q "HEAD@{1}: checkout: moving from side to master" || fail "reflog: checkout"
gyt reflog | grep -q "commit (initial): one" || fail "reflog: initial commit"
gyt reflog show master | grep -q "master@{1}: commit: two" || fail "reflog of a branch"
[ "$(gyt rev-parse HEAD@{1})" = "$(gyt rev-parse master@{1})" ] || fail "HEAD@{n} and branch@{n}"
gyt reset -q --hard HEAD@{1} && [ "$(cat a)" = 2 ] || fail "undo a reset with the reflog"
gyt checkout -q - && [ "$(gyt branch --show-current)" = side ] || fail "checkout - (previous branch)"
gyt switch -q - && [ "$(gyt branch --show-current)" = master ] || fail "switch -"
gyt branch -q -D side 2>/dev/null || gyt branch -D side >/dev/null
gyt gc -q --prune=now
gyt cat-file -t HEAD@{3} >/dev/null 2>&1 || gyt reflog | grep -q three || fail "reflog entries keep commits through gc"
ok "reflog"

# --- stash: push, list, show, apply (onto newer commits), pop --index, drop, conflicts
cd "$T" && rm -rf st && mkdir st && cd st && gyt init -q
seq 1 10 > a && seq 20 30 > b && echo keep > c && echo z > z && gyt add -A && gyt commit -qm base
sed -i 's/^2$/TWO/' a && gyt add a && echo unstaged >> b && rm c && echo new > n && gyt add n && echo untracked > u
gyt stash -q -u
[ -z "$(gyt status --short)" ] && [ ! -e u ] && [ ! -e n ] && [ -e c ] || fail "stash push cleans the tree"
gyt stash list | grep -q "^stash@{0}: WIP on master: [0-9a-f]* base" || fail "stash list"
gyt stash show | grep -q "4 files changed" || fail "stash show"
echo z2 >> z && gyt commit -qam other
gyt stash apply -q >/dev/null
[ "$(gyt status --short | tr '\n' ' ')" = " M a  M b  D c A  n ?? u " ] || fail "stash apply: changes back, unstaged (new files staged)"
gyt reset -q --hard && rm -f n u
gyt stash pop -q --index >/dev/null
[ "$(gyt status --short | tr '\n' ' ')" = "M  a  M b  D c A  n ?? u " ] || fail "stash pop --index restores the index"
[ -z "$(gyt stash list)" ] || fail "pop drops the stash"
gyt reset -q --hard && rm -f n u
echo one >> a && gyt stash -q -m first && echo two >> b && gyt stash -q -m second
gyt stash list | head -1 | grep -q "stash@{0}: On master: second" || fail "stash -m"
gyt stash drop -q stash@{1} && [ "$(gyt stash list | wc -l)" = 1 ] && gyt stash list | grep -q second || fail "stash drop stash@{1}"
gyt stash clear && [ -z "$(gyt stash list)" ] || fail "stash clear"
sed -i 's/^5$/FIVE/' a && gyt stash -q && sed -i 's/^5$/five/' a && gyt commit -qam five
if gyt stash pop >/dev/null 2>&1; then fail "conflicting stash pop"; fi
gyt status --short | grep -q "^UU a" && [ "$(gyt stash list | wc -l)" = 1 ] || fail "stash pop conflict keeps the stash"
grep -q "<<<<<<< Updated upstream" a && grep -q ">>>>>>> Stashed changes" a || fail "stash conflict markers"
gyt checkout -q --theirs a 2>/dev/null; gyt add a && gyt stash drop -q && gyt reset -q --hard
ok "stash"

# --- rebase: replay, --onto, dropped duplicates, conflicts with --continue/--skip/--abort, pull --rebase
cd "$T" && rm -rf rb && mkdir rb && cd rb && gyt init -q
seq 1 20 > a && gyt add a && gyt commit -qm base
gyt switch -q -c feat && sed -i 's/^3$/THREE/' a && gyt commit -qam f1 && echo f2 > f && gyt add f && gyt commit -qm f2
echo up > u && gyt add u && gyt commit -qm "same as upstream"
gyt switch -q master && sed -i 's/^18$/EIGHTEEN/' a && gyt commit -qam m1 && echo up > u && gyt add u && gyt commit -qm upstream
gyt switch -q feat
gyt rebase -q master 2>/dev/null || fail "clean rebase"
[ "$(gyt log --oneline | sed 's/^[0-9a-f]* //' | tr '\n' ' ')" = "f2 f1 upstream m1 base " ] || fail "rebase replays, drops what's already upstream"
grep -q THREE a && grep -q EIGHTEEN a && [ "$(gyt branch --show-current)" = feat ] || fail "rebase result"
gyt reflog | head -1 | grep -q "rebase (finish): returning to refs/heads/feat" || fail "rebase reflog"
gyt branch f3 HEAD~1 && gyt switch -q f3 && echo x > x && gyt add x && gyt commit -qm x
gyt rebase -q --onto master HEAD~1 && [ "$(gyt log --oneline | sed 's/^[0-9a-f]* //' | head -2 | tr '\n' ' ')" = "x upstream " ] || fail "rebase --onto"
gyt switch -q master && sed -i 's/^10$/TEN-master/' a && gyt commit -qam m10
gyt switch -q feat && sed -i 's/^10$/TEN-feat/' a && gyt commit -qam f10 && echo after > after && gyt add after && gyt commit -qm after
if gyt rebase master >/dev/null 2>&1; then fail "conflicting rebase stops"; fi
gyt status | grep -q "You are currently rebasing branch 'feat'" || fail "status during a rebase"
gyt status --short | grep -q "^UU a" || fail "rebase conflict"
expect_fail rebase --continue
expect_fail rebase master
sed -i '/^<<<<<<< /d; /^=======$/d; /^>>>>>>> /d; /^TEN-master$/d' a && gyt add a
gyt rebase --continue >/dev/null 2>&1 || fail "rebase --continue"
[ "$(gyt log --oneline | sed 's/^[0-9a-f]* //' | head -3 | tr '\n' ' ')" = "after f10 f2 " ] && [ -f after ] || fail "rebase finished after --continue"
gyt switch -q master && sed -i 's/^11$/ELEVEN-m/' a && gyt commit -qam m11
gyt switch -q feat && sed -i 's/^11$/ELEVEN-f/' a && gyt commit -qam f11
pre=$(sum_tree); head_before=$(gyt rev-parse HEAD)
gyt rebase master >/dev/null 2>&1 || true; gyt rebase --abort
[ "$(sum_tree)" = "$pre" ] && [ "$(gyt rev-parse HEAD)" = "$head_before" ] && [ "$(gyt branch --show-current)" = feat ] || fail "rebase --abort"
gyt switch -q -c sk master~1 2>/dev/null || { gyt branch sk master~1 && gyt switch -q sk; }
sed -i 's/^11$/ELEVEN-sk/' a && gyt commit -qam sk11 && echo keep > keep.txt && gyt add keep.txt && gyt commit -qm keep
gyt rebase master >/dev/null 2>&1 || true; gyt rebase --skip >/dev/null 2>&1 || fail "rebase --skip"
[ "$(gyt log --oneline | sed 's/^[0-9a-f]* //' | head -2 | tr '\n' ' ')" = "keep m11 " ] && grep -q ELEVEN-m a && [ -f keep.txt ] && [ "$(gyt branch --show-current)" = sk ] || fail "rebase --skip drops the commit"
ok "rebase"

# --- interactive rebase: reword, squash, fixup, drop, reorder, edit, exec, break, --edit-todo, --autosquash
cd "$T" && rm -rf ri && mkdir ri && cd ri && gyt init -q
mkdir -p "$T/ed"
seq 1 30 > f && gyt add f && gyt commit -qm base
for c in A B C D; do echo "$c" >> f && echo "$c" > $c.txt && gyt add -A && gyt commit -qm "$c"; done
echo E > E.txt && gyt add E.txt && gyt commit -qm E
cat > "$T/ed/todo1" <<'EOS'
#!/bin/sh
grep -q "^# r, reword" "$1" || exit 1
sed -i -e 's/^pick \([0-9a-f]*\) # B$/reword \1 # B/' -e 's/^pick \([0-9a-f]*\) # C$/squash \1 # C/' -e 's/^pick \([0-9a-f]*\) # D$/drop \1 # D/' "$1"
e=$(grep ' # E$' "$1" | sed 's/^pick/fixup/'); sed -i '/ # E$/d' "$1"
awk -v e="$e" '{print} / # A$/ {print e}' "$1" > "$1.n" && mv "$1.n" "$1"
EOS
cat > "$T/ed/msg" <<'EOS'
#!/bin/sh
grep -q "combination of 2 commits" "$1" && exit 0
sed -i '1s/^B$/B (reworded)/' "$1"
EOS
chmod +x "$T/ed/todo1" "$T/ed/msg"
GYT_SEQUENCE_EDITOR="$T/ed/todo1" GYT_EDITOR="$T/ed/msg" gyt rebase -qi HEAD~5 2>/dev/null || fail "rebase -i"
[ "$(gyt log --oneline | sed 's/^[0-9a-f]* //' | tr '\n' ' ')" = "B (reworded) A base " ] || fail "rebase -i: reword, squash, drop, fixup"
[ "$(gyt cat-file -p HEAD | sed '1,/^$/d' | tr '\n' '|')" = "B (reworded)||C|" ] || fail "squash combines the messages"
[ -f E.txt ] && [ ! -f D.txt ] && [ "$(gyt branch --show-current)" = master ] || fail "rebase -i result"
gyt reflog | head -1 | grep -q "rebase (finish): returning to refs/heads/master" || fail "rebase -i reflog"
# edit: stop, amend, continue
echo X > X.txt && gyt add X.txt && gyt commit -qm X && echo Y > Y.txt && gyt add Y.txt && gyt commit -qm Y
printf '#!/bin/sh\nsed -i "s/^pick \\([0-9a-f]*\\) # X$/edit \\1 # X/" "$1"\n' > "$T/ed/edit" && chmod +x "$T/ed/edit"
GYT_SEQUENCE_EDITOR="$T/ed/edit" gyt rebase -qi HEAD~2 2>/dev/null || fail "rebase -i with edit stops cleanly"
gyt status | grep -q "You are currently editing a commit" || fail "status during an edit stop"
echo amended >> X.txt && gyt add X.txt && GYT_EDITOR=true gyt rebase --continue >/dev/null 2>&1 || fail "continue after edit"
[ "$(gyt log --oneline | sed 's/^[0-9a-f]* //' | head -2 | tr '\n' ' ')" = "Y X " ] && grep -q amended X.txt || fail "edit: staged changes go into the commit"
gyt show --stat HEAD~1 | grep -q "X.txt" || fail "edit amended the right commit"
# exec (a failing one stops), break, --edit-todo
printf '#!/bin/sh\nawk %s{print} / # X$/ {print "exec echo ran > exec.out"} / # X$/ {print "exec false"} / # X$/ {print "break"}%s "$1" > "$1.n" && mv "$1.n" "$1"\n' "'" "'" > "$T/ed/exec" && chmod +x "$T/ed/exec"
if GYT_SEQUENCE_EDITOR="$T/ed/exec" gyt rebase -qi HEAD~2 >/dev/null 2>&1; then fail "a failing exec stops the rebase"; fi
[ "$(cat exec.out)" = ran ] || fail "exec runs the command"
gyt rebase --continue >/dev/null 2>&1 || fail "continue after a failed exec"
gyt status | grep -q "1 command left" || fail "break stops with the rest of the list"
printf '#!/bin/sh\nsed -i "/ # Y$/d" "$1"\n' > "$T/ed/dropy" && chmod +x "$T/ed/dropy"
GYT_SEQUENCE_EDITOR="$T/ed/dropy" gyt rebase --edit-todo && gyt rebase --continue >/dev/null 2>&1 || fail "--edit-todo, then continue"
[ "$(gyt log --oneline | sed 's/^[0-9a-f]* //' | head -1)" = X ] && [ ! -f Y.txt ] || fail "--edit-todo dropped a commit"
rm -f exec.out
# --autosquash, and an emptied list aborts
echo fix >> X.txt && gyt commit -qam "fixup! X" && echo Z > Z.txt && gyt add Z.txt && gyt commit -qm Z
GYT_SEQUENCE_EDITOR=true gyt rebase -qi --autosquash HEAD~3 2>/dev/null || fail "rebase --autosquash"
[ "$(gyt log --oneline | sed 's/^[0-9a-f]* //' | head -2 | tr '\n' ' ')" = "Z X " ] && grep -q fix X.txt || fail "--autosquash melds fixup! commits"
head_before=$(gyt rev-parse HEAD)
printf '#!/bin/sh\nsed -i "/^pick/d" "$1"\n' > "$T/ed/none" && chmod +x "$T/ed/none"
if GYT_SEQUENCE_EDITOR="$T/ed/none" gyt rebase -qi HEAD~2 2>/dev/null; then fail "an empty todo list"; fi
[ "$(gyt rev-parse HEAD)" = "$head_before" ] && [ ! -d .gyt/rebase-merge ] || fail "an empty todo list aborts"
printf '#!/bin/sh\necho "pick deadbeef nothing" > "$1"\n' > "$T/ed/bad" && chmod +x "$T/ed/bad"
if GYT_SEQUENCE_EDITOR="$T/ed/bad" gyt rebase -qi HEAD~1 2>/dev/null; then fail "a bad todo line"; fi
[ "$(gyt rev-parse HEAD)" = "$head_before" ] && [ ! -d .gyt/rebase-merge ] || fail "a bad todo line changes nothing"
ok "interactive rebase"

# --- cherry-pick and revert
cd "$T" && rm -rf cpk && mkdir cpk && cd cpk && gyt init -q
printf '1\n2\n3\n4\n5\n' > f && gyt add f && gyt commit -qm base
gyt switch -q -c side && echo s1 > s1 && gyt add s1 && GYT_AUTHOR_NAME=Sid gyt commit -qm "side one"
echo s2 > s2 && gyt add s2 && gyt commit -qm "side two" && sed -i 's/^3$/THREE/' f && gyt commit -qam "side three"
gyt switch -q master && echo m > m && gyt add m && gyt commit -qm main
gyt cherry-pick -x side~2 | grep -q "^\[master [0-9a-f]*\] side one" || fail "cherry-pick"
gyt cat-file -p HEAD | grep -q "^author Sid " || fail "cherry-pick keeps the author"
gyt cat-file -p HEAD | grep -q "^(cherry picked from commit [0-9a-f]*)" || fail "cherry-pick -x"
gyt cherry-pick side~2..side >/dev/null && [ "$(gyt log --oneline | sed 's/^[0-9a-f]* //' | head -3 | tr '\n' ' ')" = "side three side two side one " ] || fail "cherry-pick a range, oldest first"
if gyt cherry-pick side~1 >/dev/null 2>&1; then fail "an empty cherry-pick stops"; fi
gyt status | grep -q "You are currently cherry-picking commit" || fail "status during a cherry-pick"
gyt cherry-pick --skip >/dev/null && [ ! -d .gyt/sequencer ] || fail "cherry-pick --skip"
sed -i 's/^THREE$/tres/' f && gyt commit -qam tres
gyt switch -q side && sed -i 's/^THREE$/drei/' f && gyt commit -qam drei && gyt switch -q master
if gyt cherry-pick side >/dev/null 2>&1; then fail "a conflicting cherry-pick stops"; fi
gyt status --short | grep -q "^UU f" || fail "cherry-pick conflict"
expect_fail cherry-pick --continue
printf '1\n2\ndrei\n4\n5\n' > f && gyt add f && gyt cherry-pick --continue >/dev/null || fail "cherry-pick --continue"
[ "$(gyt log --oneline | sed 's/^[0-9a-f]* //' | head -1)" = drei ] && [ ! -d .gyt/sequencer ] || fail "the resolved pick is committed"
gyt switch -q side && sed -i 's/^drei$/vier/' f && gyt commit -qam vier && gyt switch -q master && sed -i 's/^drei$/quatre/' f && gyt commit -qam quatre
before=$(gyt rev-parse HEAD)
gyt cherry-pick side >/dev/null 2>&1 || true
gyt cherry-pick --abort && [ "$(gyt rev-parse HEAD)" = "$before" ] && [ -z "$(gyt status --short)" ] || fail "cherry-pick --abort"
gyt cherry-pick side >/dev/null 2>&1 || true
printf '1\n2\nfinal\n4\n5\n' > f && gyt commit -qam resolved || fail "commit -a resolves a cherry-pick conflict"
[ -z "$(gyt status --short)" ] && [ "$(gyt log --oneline | sed 's/^[0-9a-f]* //' | head -1)" = resolved ] || fail "commit -a ends the cherry-pick"
gyt reset -q --hard HEAD~1 && gyt branch -q qb && gyt branch -q -D qb || fail "branch -q"
gyt switch -q side && echo nc > nc && gyt add nc && gyt commit -qm nc && gyt switch -q master
gyt cherry-pick -n side >/dev/null && gyt status --short | grep -q "^A  nc" && [ "$(gyt rev-parse HEAD)" = "$before" ] || fail "cherry-pick -n"
gyt reset -q --hard && rm -f nc
gyt switch -q -c mb && echo mb > mb && gyt add mb && gyt commit -qm mb && gyt switch -q -c mt master
gyt merge -q --no-ff mb -m merged >/dev/null && merge=$(gyt rev-parse HEAD) || fail "a merge to cherry-pick"
gyt switch -q master && expect_fail cherry-pick "$merge"
gyt cherry-pick "$merge" 2>&1 | grep -q "is a merge but no -m option" || fail "cherry-pick refuses merges"
gyt revert --no-edit HEAD >/dev/null || fail "revert"
gyt cat-file -p HEAD | sed '1,/^$/d' | head -1 | grep -q '^Revert "quatre"' || fail "revert message"
gyt cat-file -p HEAD | grep -q "^This reverts commit [0-9a-f]*\.$" || fail "revert says which commit"
grep -q "^drei$" f || fail "revert undid the change"
gyt revert --no-edit HEAD >/dev/null && grep -q "^quatre$" f || fail "revert of a revert"
if gyt revert --no-edit HEAD~3 >/dev/null 2>&1; then fail "a conflicting revert stops"; fi
gyt status | grep -q "You are currently reverting commit" || fail "status during a revert"
gyt revert --abort && [ -z "$(gyt status --short)" ] && grep -q "^quatre$" f || fail "revert --abort"
ok "cherry-pick and revert"

# --- compression: text is stored compressed, random data as is, both read back
cd "$T" && rm -rf cz && mkdir cz && cd cz && gyt init -q
i=0; while [ $i -lt 3000 ]; do echo "line $i of a fairly repetitive text file"; i=$((i + 1)); done > text.txt
head -c 200000 /dev/urandom > noise.bin
gyt add text.txt noise.bin && gyt commit -qm cz
obj_of() { gyt cat-file -p HEAD^{tree} 2>/dev/null | awk -v f="$1" '$5 == f { print $2 }'; }
tree=$(gyt cat-file -p HEAD | sed -n 's/^tree //p')
m=$(gyt cat-file -p "$tree" | awk '$5 == "text.txt" { print $2 }')
c=$(gyt cat-file -p "$m" | awk 'NR > 5 { print $1; exit }')
f=".gyt/objects/$(echo "$c" | cut -c1-2)/$(echo "$c" | cut -c3-)"
[ "$(head -c 3 "$f")" = gyz ] || fail "text is stored compressed"
[ "$(wc -c < "$f")" -lt 30000 ] || fail "compressed text is small"
m2=$(gyt cat-file -p "$tree" | awk '$5 == "noise.bin" { print $2 }')
c2=$(gyt cat-file -p "$m2" | awk 'NR > 5 { print $1; exit }')
[ "$(head -c 3 ".gyt/objects/$(echo "$c2" | cut -c1-2)/$(echo "$c2" | cut -c3-)")" = gy1 ] || fail "random data is stored as is"
sum=$(sum_tree); rm text.txt noise.bin && gyt restore . && [ "$(sum_tree)" = "$sum" ] || fail "compressed objects read back"
echo more >> text.txt && GYT_COMPRESS=0 gyt commit -qam raw
[ -z "$(gyt status --short)" ] && gyt show --stat HEAD | grep -q "text.txt" || fail "GYT_COMPRESS=0 mixes with compressed objects"
chmod u+w "$f" && flip "$f" 20
if gyt cat-file -p "$c" >/dev/null 2>&1; then fail "a damaged compressed object is caught"; fi
ok "compression"

# --- fsck: whole repositories pass, every kind of damage is reported
cd "$T" && rm -rf fk && mkdir fk && cd fk && gyt init -q
head -c 3000000 /dev/urandom > big.bin && seq 1 5000 > t.txt && mkdir d && echo 1 > d/1
GYT_PACK=always gyt add -A && gyt commit -qm one && echo x >> t.txt && gyt commit -qam two
gyt fsck 2>&1 | grep -q "no problems" || fail "fsck: a whole repository"
gyt fsck --deep -q || fail "fsck --deep"
copy() { rm -rf ../fkc && mkdir ../fkc && cp -a .gyt ../fkc/ && chmod -R u+w ../fkc/.gyt && cd ../fkc; }
copy; f=$(find .gyt/objects -type f ! -path '*/pack/*' | head -1); flip "$f" 10
gyt fsck -q > out.txt && fail "fsck: corrupt loose object exits 1"; grep -Eq "corrupt \(hash mismatch\)|is malformed" out.txt || fail "fsck: corrupt loose object"
cd ../fk; copy; p=$(ls .gyt/objects/pack/*.pack); flip "$p" 1500000
gyt fsck -q > out.txt && fail "fsck: corrupt pack exits 1"; grep -Eq "entry [0-9]*: object .* is (corrupt|malformed)" out.txt || fail "fsck: corrupt pack entry"
cd ../fk; copy; tree=$(gyt cat-file -p HEAD | sed -n 's/^tree //p'); rm -f ".gyt/objects/$(echo "$tree" | cut -c1-2)/$(echo "$tree" | cut -c3-)"
gyt fsck -q | grep -q "^missing tree $tree" || fail "fsck: missing object"
cd ../fk; copy; echo garbage > .gyt/refs/heads/bad
gyt fsck -q | grep -q "refs/heads/bad: invalid ref" || fail "fsck: bad ref"
cd ../fk; copy; truncate -s 500 "$(ls .gyt/objects/pack/*.idx)"
gyt fsck -q | grep -q "damaged and can't be read" || fail "fsck: damaged pack index"
cd ../fk; copy; gyt switch -q -c side && echo s > s && gyt add s && gyt commit -qm side && gyt switch -q master && gyt branch -D side >/dev/null
gyt fsck -q | grep -q dangling && fail "fsck: the reflog keeps a deleted branch's commits"
gyt reflog expire --expire=now --all && gyt fsck -q | grep -q "^dangling commit" || fail "fsck: dangling commit"
touch .gyt/objects/ab/x.tmp1 && gyt fsck -q | grep -q "notice: leftover file objects/ab/x.tmp1" || fail "fsck: leftovers"
gyt fsck -q >/dev/null || fail "fsck: dangling commits and leftovers aren't errors"
cd "$T/fk" && rm -rf ../fkc
ok "fsck"

# --- corruption is detected
obj=$(find .gyt/objects -type f ! -path '*/pack/*' | head -n 1)
chmod u+w "$obj"
printf 'x' >> "$obj"
caught=0
for f in $(find .gyt/objects -type f ! -path '*/pack/*'); do
    id=$(echo "$f" | sed 's|.*/objects/||; s|/||')
    gyt cat-file -p "$id" >/dev/null 2>&1 || caught=1
done
[ $caught = 1 ] || fail "corrupt object went unnoticed"
ok "corruption detected"

# --- diff
cd "$T" && rm -rf dr && mkdir dr && cd dr && gyt init -q
printf 'a\nb\nc\n' > t.txt && head -c 3000000 /dev/urandom > b.bin && gyt add -A && gyt commit -qm base
gyt diff | grep -q . && fail "diff of clean tree is empty"
printf 'a\nB\nc\n' > t.txt
{ head -c 1000000 b.bin; printf 'hello'; tail -c +1000001 b.bin; } > x && mv x b.bin
out=$(gyt diff)
echo "$out" | grep -q '^diff --git a/t.txt b/t.txt' || fail "git-style diff header"
echo "$out" | grep -q '^-b$' && echo "$out" | grep -q '^+B$' || fail "text diff lines"
echo "$out" | grep -q 'pattern:  insertion' || fail "binary pattern"
echo "$out" | grep -q '@ 0xf4240  insert    +5 B' || fail "exact insert offset"
gyt diff --stat | grep -q 'b.bin | Bin 3000000 -> 3000005 bytes' || fail "diff --stat"
gyt diff -- t.txt | grep -q b.bin && fail "path filter"
gyt add -A
gyt diff | grep -q . && fail "diff is worktree vs index"
gyt diff --cached --name-status | grep -q "^M	b.bin" || fail "diff --cached"
gyt commit -qm two
gyt diff HEAD~1 HEAD --stat | grep -q '2 files changed' || fail "diff between revs"
ok "diff"

# --- standalone chunk tool
gyt chunk "$T/repo/big.bin" | grep -q chunks || fail "chunk"
ok "chunk tool"

# --- the index: binary, checksummed; commits reuse the trees of unchanged directories
cd "$T" && rm -rf ix && mkdir ix && cd ix && gyt init -q
mkdir -p a/b/c a/d e && for f in a/1 a/b/2 a/b/c/3 a/d/4 e/5 top; do echo "$f" > $f; done
gyt add -A && gyt commit -qm one
head -c 9 .gyt/index | grep -q '^gytindex3' || fail "index: binary format"
treeof() { gyt cat-file -p "$1" | sed -n 's/^tree //p'; }
fulltree() {                                   # the same commit built with no cached trees
    t1=$(treeof HEAD); rm .gyt/index && gyt reset -q && gyt commit -q --allow-empty -m ref && t2=$(treeof HEAD)
    gyt reset -q --soft HEAD~1; [ "$t1" = "$t2" ]
}
echo x >> a/b/c/3 && gyt commit -qam deep && fulltree || fail "cache-tree: a deep edit"
echo new > a/d/new && gyt add a/d/new && gyt commit -qm add && fulltree || fail "cache-tree: an added file"
gyt rm -q a/b/2 && gyt commit -qm rm && fulltree || fail "cache-tree: a removed file"
gyt mv a/d f && gyt commit -qm mv && fulltree || fail "cache-tree: a moved directory"
gyt rm -q top && mkdir top && echo t > top/t && gyt add top && gyt commit -qm type && fulltree || fail "cache-tree: a file became a directory"
gyt rm -rq a/b && gyt commit -qm rmdir && fulltree || fail "cache-tree: a removed directory"
gyt checkout -q HEAD~3 -- a && gyt commit -qm restore && fulltree || fail "cache-tree: checkout of a path"
gyt switch -q -c other HEAD~2 && echo y >> e/5 && gyt commit -qam other && fulltree || fail "cache-tree: after switch"
gyt fsck -q || fail "cache-tree: fsck"
# the commit summary compares trees, reading only the subtrees that differ
gyt rm -rq top && echo back > top && gyt add top && gyt commit -m d2f > out.txt
grep -q "create mode 100644 top$" out.txt && grep -q "delete mode 100644 top/t$" out.txt || fail "summary: a directory became a file"
rm -f out.txt
mkdir -p g/h && seq 1 50 > g/h/s.txt && gyt add g && gyt commit -qm g && gyt mv g/h/s.txt e/s.txt && echo more >> e/s.txt && gyt add -A
gyt commit -m mv | grep -q "rename {g/h => e}/s.txt (9[0-9]%)" || fail "summary: a rename across directories"
flip .gyt/index 70
gyt status 2>&1 | grep -q "index file is corrupt" || fail "index: damage is detected"
rm .gyt/index && gyt reset -q && [ -z "$(gyt status --short)" ] || fail "index: rebuilt by reset"
ok "binary index and cache-tree"

# --- the working-tree scan stats on several threads past 1024 files
cd "$T" && rm -rf sc && mkdir sc && cd sc && gyt init -q
for d in 0 1 2 3 4 5 6 7 8 9; do mkdir d$d; for f in $(seq 1 300); do echo "$d $f" > d$d/f$f; done; done
gyt add -A && gyt commit -qm many && [ -z "$(gyt status --short)" ] || fail "scan: a clean tree of 3000 files"
echo changed > d3/f7 && rm d8/f200 && echo new > d5/new && mkdir -p d9/sub && echo n > d9/sub/x
[ "$(gyt status --short | tr '\n' ' ')" = " M d3/f7  D d8/f200 ?? d5/new ?? d9/sub/ " ] || fail "scan: changes among 3000 files"
ln -s d0/f1 link && gyt status 2>&1 | grep -q "skipping 'link'" || fail "scan: a symlink is reported"
ok "parallel working-tree scan"

# --- packs: an operation writing many objects puts them in one pack file
cd "$T" && rm -rf pk && mkdir pk && cd pk && gyt init -q
loose() { find .gyt/objects -type f ! -path '*/pack/*' | wc -l; }
mkdir many && i=0; while [ $i -lt 1100 ]; do printf 'file %d\n' $i > many/f$i; i=$((i + 1)); done
head -c 3000000 /dev/urandom > big.bin
gyt add -A                                            # ~1150 objects (a small file is one): packed by size
[ "$(ls .gyt/objects/pack/*.idx | wc -l)" = 1 ] || fail "big add writes one pack"
[ "$(loose)" = 0 ] || fail "big add writes no loose objects"
gyt commit -qm packed
printf 'one more\n' > small.txt && gyt add small.txt   # 1 object: loose
[ "$(ls .gyt/objects/pack/*.idx | wc -l)" = 1 ] || fail "small add stays loose"
gyt commit -qm small
[ -z "$(gyt status --short)" ] || fail "clean after packed commit"
sum=$(sum_tree)
rm -rf many big.bin && gyt checkout -q -- . 2>/dev/null || gyt restore .
[ "$(sum_tree)" = "$sum" ] || fail "restore from a pack"
m=$(gyt cat-file -p HEAD^{tree} 2>/dev/null | awk '$5 == "big.bin" { print $2 }')
[ -n "$m" ] || m=$(gyt cat-file -p "$(gyt cat-file -p HEAD | sed -n 's/^tree //p')" | awk '$5 == "big.bin" { print $2 }')
gyt cat-file -t "$(echo "$m" | cut -c1-10)" | grep -q manifest || fail "short id of a packed object"
gyt stats | grep -q "in 1[0-9][0-9][0-9] objects" || fail "stats counts packed objects"
GYT_PACK=never sh -c 'printf x > n1 && "$0" add n1' "$GYT"
[ "$(ls .gyt/objects/pack/*.idx | wc -l)" = 1 ] || fail "GYT_PACK=never"
GYT_PACK=always sh -c 'printf y > n2 && "$0" add n2' "$GYT"
[ "$(ls .gyt/objects/pack/*.idx | wc -l)" = 2 ] || fail "GYT_PACK=always"
touch .gyt/objects/pack/tmp-999999-0.pack             # left by a writer that died
GYT_PACK=always sh -c 'printf z > n3 && "$0" add n3' "$GYT"
[ ! -e .gyt/objects/pack/tmp-999999-0.pack ] || fail "stale tmp pack removed"
# flip a byte in the middle of the pack: reads notice
pack=$(ls -S .gyt/objects/pack/*.pack | head -n 1)
chmod u+w "$pack"
flip "$pack" $(( $(wc -c < "$pack") / 2 ))
rm big.bin
if gyt restore big.bin 2>/dev/null; then fail "corrupt pack went unnoticed"; fi
ok "packs"

# --- gc: one pack of what's reachable; staged files and recent objects survive
cd "$T" && rm -rf gc && mkdir gc && cd gc && gyt init -q
loose() { find .gyt/objects -type f ! -path '*/pack/*' | wc -l; }
npacks() { ls .gyt/objects/pack/*.idx 2>/dev/null | wc -l; }
head -c 2000000 /dev/urandom > big.bin && printf 'a\n' > a.txt
GYT_PACK=always gyt add -A && gyt commit -qm one
printf 'b\n' >> a.txt && gyt commit -qam two
gyt switch -q -c side && head -c 1000000 /dev/urandom > side.bin && gyt add side.bin && gyt commit -qm side
gyt switch -q master && gyt branch -D side >/dev/null
printf 'staged only\n' > staged.txt && gyt add staged.txt
sum=$(sum_tree)
gyt gc -q
[ "$(npacks)" = 1 ] && [ "$(loose)" = 0 ] || fail "gc leaves one pack and no loose objects"
size_kept=$(du -sb .gyt/objects | cut -f1)
gyt reflog expire --expire=now --all             # the reflog would keep the deleted branch's commits
gyt gc -q --prune=now
size_pruned=$(du -sb .gyt/objects | cut -f1)
[ "$size_pruned" -lt $((size_kept - 900000)) ] || fail "gc --prune=now drops the deleted branch"
rm -f big.bin a.txt staged.txt && gyt restore . && [ "$(sum_tree)" = "$sum" ] || fail "contents intact after gc"
gyt cat-file -p :staged.txt 2>/dev/null | grep -q "staged only" || gyt diff --cached --stat | grep -q staged.txt || fail "staged file survives prune"
[ "$(gyt log --oneline | wc -l)" = 2 ] || fail "history intact after gc"
gyt gc 2>&1 | grep -q "nothing to do" || fail "gc on a packed repository is a no-op"
# auto: too many packs -> the small ones are merged, the big one stays
gyt config gc.autoPackLimit 3
for i in 1 2 3; do printf '%d\n' $i > p$i && GYT_PACK=always gyt add p$i && GYT_PACK=never gyt commit -qm p$i; done
[ "$(npacks)" -le 3 ] || fail "auto gc merges packs over gc.autoPackLimit"
[ "$(loose)" = 0 ] || fail "auto gc packs loose objects"
# locking: a dead gc's lock is taken over, a live one is respected
echo 999999 > .gyt/gc.pid && gyt gc -q || fail "stale gc lock taken over"
sleep 30 & holder=$!
echo $holder > .gyt/gc.pid
if gyt gc -q 2>/dev/null; then kill $holder; fail "second gc should refuse"; fi
kill $holder 2>/dev/null; rm -f .gyt/gc.pid
gyt gc --prune=bogus 2>/dev/null && fail "bad --prune value"
# a write that finds an old object already stored freshens it, so a gc that
# walked the refs before the writer pointed at it doesn't prune it
cd "$T" && mkdir fr && cd fr && gyt init -q && echo a > a && gyt add a && gyt commit -qm one
echo orphan > o && id=$(gyt hash-object -w o)
obj=.gyt/objects/$(echo "$id" | cut -c1-2)/$(echo "$id" | cut -c3-)
touch -d '30 days ago' "$obj" && gyt hash-object -w o >/dev/null
[ "$(find "$obj" -mmin -5)" ] || fail "a loose object written again is freshened"
gyt gc -q --prune=1.hour.ago && gyt cat-file -p "$id" | grep -q orphan || fail "gc keeps a freshened object"
touch -d '30 days ago' .gyt/objects/pack/*.pack && gyt hash-object -w o >/dev/null
[ "$(find .gyt/objects/pack -name '*.pack' -mmin -5)" ] || fail "a pack holding an object written again is freshened"
gyt gc -q --prune=1.hour.ago && gyt cat-file -p "$id" | grep -q orphan || fail "gc keeps an object in a freshened pack"
ok "gc"

# --- rm with a pattern; status during a modify/delete conflict
cd "$T" && mkdir rmg && cd rmg && gyt init -q && mkdir d && echo 1 > d/f && echo s > x.sh && gyt add -A && gyt commit -qm base
gyt rm -q --cached '*.sh' && [ "$(gyt status --short | tr "\n" " ")" = "D  x.sh ?? x.sh " ] || fail "rm --cached with a glob, no -r"
expect_fail rm -q --cached d                     # a directory still needs -r
gyt commit -qm rmx && rm x.sh
gyt switch -q -c md && echo mod >> d/f && gyt commit -qam mod && gyt switch -q master && gyt rm -q d/f && gyt commit -qm del
expect_fail merge md
[ "$(gyt status --short)" = "DU d/f" ] || fail "a conflicted file's directory isn't untracked"
gyt merge --abort
ok "rm patterns, status in conflicts"

# --- a write that keeps size and mtime is still seen (ctime and inode, as git)
cd "$T" && mkdir cs && cd cs && gyt init -q && echo aaaa > f && touch -d '1 hour ago' f && gyt add f && gyt commit -qm one
cp -p f keep && echo bbbb > f && touch -r keep f && rm keep
[ "$(gyt status --short)" = " M f" ] || fail "same size and mtime, new content"
gyt add f && [ "$(gyt status --short)" = "M  f" ] && [ "$(gyt status --short)" = "M  f" ] || fail "stat info settles after add"
ok "stat info: ctime and inode"

# --- a checkout that dies on a corrupt object leaves no tmp files
cd "$T" && mkdir dc && cd dc && gyt init -q && for i in 1 2 3; do echo base$i > f$i; done && gyt add -A && gyt commit -qm base
gyt switch -q -c other && for i in 1 2 3; do echo other$i > f$i; done && gyt commit -qam other
id=$(gyt hash-object f2) && gyt switch -q master
obj=.gyt/objects/$(echo "$id" | cut -c1-2)/$(echo "$id" | cut -c3-)
chmod u+w "$obj" && printf 'gy1CXXXXXX\n' > "$obj"
expect_fail switch other
[ -z "$(find . -name '*gyt-tmp*')" ] && [ "$(cat f1)" = base1 ] || fail "nothing half-written after a failed checkout"
ok "failed checkout cleans up"

# --- several gyt processes at once: index.lock and ref compare-and-swap
cd "$T" && mkdir lk && cd lk && gyt init -q && echo a > a && gyt add a && gyt commit -qm base
: > .gyt/index.lock
echo b > b
gyt add b 2>err.txt && fail "add waits for index.lock, then refuses"
grep -q "index.lock': File exists" err.txt || fail "index.lock message"
touch a && gyt status --short >/dev/null || fail "status works while the index is locked"
rm .gyt/index.lock && gyt add b && [ ! -e .gyt/index.lock ] || fail "add after the lock is gone"
: > .gyt/refs/heads/master.lock
gyt commit -qm b 2>err.txt && fail "commit refuses a locked branch"
grep -q "cannot lock ref 'refs/heads/master'" err.txt || fail "ref lock message"
rm .gyt/refs/heads/master.lock && gyt commit -qm b || fail "commit after the ref lock is gone"
# a status that read the index before an add saved it doesn't undo the add
( end=$(( $(date +%s) + 3 )); while [ "$(date +%s)" -lt "$end" ]; do touch a; gyt status >/dev/null 2>&1; done ) &
for i in 1 2 3 4 5 6 7 8 9 10; do echo $i > r$i; gyt add r$i 2>/dev/null || true; done; wait
for i in 1 2 3 4 5 6 7 8 9 10; do [ "$(gyt ls-files r$i)" = r$i ] || fail "staged r$i survives a concurrent status"; done
# two commits at once: both land, or the loser says so; none is silently dropped
before=$(gyt log --oneline | wc -l); okc=0
for i in 1 2 3 4 5; do
    gyt commit -q --allow-empty -m x$i 2>/dev/null & p1=$!
    gyt commit -q --allow-empty -m y$i 2>/dev/null & p2=$!
    wait $p1 && okc=$((okc + 1)); wait $p2 && okc=$((okc + 1))
done
[ "$(gyt log --oneline | wc -l)" = $((before + okc)) ] || fail "every successful commit is on the branch"
# rebase exec: what the command commits stays
printf '#!/bin/sh\nsed -i "/^pick/a exec echo e > e\\$\\$ \\&\\& %s add -A \\&\\& %s commit -qm exec" "$1"\n' "$GYT" "$GYT" > "$T/seqed"; chmod +x "$T/seqed"
GYT_SEQUENCE_EDITOR="$T/seqed" gyt rebase -q -i HEAD~2 >/dev/null 2>&1 || fail "rebase with exec"
[ "$(gyt log --oneline -4 | grep -c ' exec$')" = 2 ] && [ -z "$(gyt status --short)" ] || fail "exec's commits survive the rebase"
ls .gyt/*.lock .gyt/refs/heads/*.lock 2>/dev/null && fail "no lock files left behind"
rm -f err.txt
ok "concurrent processes"

printf '%d passed\n' "$pass"
