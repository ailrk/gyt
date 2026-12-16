#!/usr/bin/env bash
# Differential test: run the same random sequence of edits and commands
# against real git and against gyt, and compare what can be compared after
# every step: success/failure, `status --porcelain`, long `status` (with
# "git" -> "gyt"), `ls-files`, current branch, commit count, and the exact
# working tree contents.
#
#   bash tests/git_compat.sh path/to/gyt [steps] [seed]
#
# Edits include small appends and near-copies, so renames by similarity
# (and their scores, in `diff --cached --name-status`) are compared too.
set -u

GYT=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
STEPS=${2:-300}
SEED=${3:-$RANDOM}
RANDOM=$SEED
T=$(mktemp -d "${TMPDIR:-/tmp}/gyt-compat.XXXXXX")
trap '[ -n "${KEEP:-}" ] && echo "kept $T" || rm -rf "$T"' EXIT
export GIT_CONFIG_GLOBAL=/dev/null GIT_CONFIG_NOSYSTEM=1 GYT_CONFIG_GLOBAL=/dev/null
export GIT_AUTHOR_NAME=T GIT_AUTHOR_EMAIL=t@x GIT_COMMITTER_NAME=T GIT_COMMITTER_EMAIL=t@x
export GYT_AUTHOR_NAME=T GYT_AUTHOR_EMAIL=t@x GYT_COMMITTER_NAME=T GYT_COMMITTER_EMAIL=t@x
export GYT_PAGER=cat GIT_PAGER=cat LC_ALL=C.UTF-8

G=$T/git; Y=$T/gyt
mkdir -p "$G" "$Y"
git -C "$G" init -q -b master
"$GYT" -C "$Y" init -q -b master
git -C "$G" config advice.detachedHead false; git -C "$G" config core.quotePath true
"$GYT" -C "$Y" config advice.detachedHead false

names=(a b "c d" e.bin "ü" f)
dirs=("" "" "x/" "x/y/" "z w/")
log=()

# helpers set variables instead of printing: bash reseeds RANDOM in $(...)
# subshells, which would make runs with the same seed differ
rand_path() { RP="${dirs[RANDOM % ${#dirs[@]}]}${names[RANDOM % ${#names[@]}]}"; }
# an existing tracked-or-untracked file (from the git side; trees are kept identical)
pick_file() {
    local files
    mapfile -t files < <(cd "$G" && find . -path ./.git -prune -o -type f -print | sed 's|^\./||' | LC_ALL=C sort)
    [ ${#files[@]} -eq 0 ] && return 1
    PF="${files[RANDOM % ${#files[@]}]}"
}
both() { (cd "$G" && "$@"); (cd "$Y" && "$@"); }
fresh_content() { head -c $((1 + RANDOM % 3000)) /dev/urandom > "$T/blob"; }   # content needn't repeat; sizes do

snapshot() {   # $1 = dir, $2 = tool
    local d=$1 tool=$2
    {
        echo "== porcelain"; (cd "$d" && $tool status --porcelain 2>&1)
        echo "== long"; (cd "$d" && $tool status 2>&1 | sed 's/\bgit\b/gyt/g; s/HEAD detached at [0-9a-f]*/HEAD detached at X/')
        echo "== ls-files"; (cd "$d" && $tool ls-files 2>&1)
        echo "== staged"; (cd "$d" && $tool diff --cached --name-status 2>&1)
        echo "== branch"; (cd "$d" && $tool branch --show-current 2>&1)
        echo "== commits"; (cd "$d" && $tool log --oneline 2>/dev/null | wc -l)
        echo "== tree"; (cd "$d" && find . -path ./.git -prune -o -path ./.gyt -prune -o -type f -print0 | LC_ALL=C sort -z | xargs -0 -r sha256sum)
        echo "== dirs"; (cd "$d" && find . -path ./.git -prune -o -path ./.gyt -prune -o -type d -print | LC_ALL=C sort)
    }
}

run_both() {   # run a command line in both repos, compare exit status
    local cmd="$*"
    log+=("$cmd")
    (cd "$G" && eval "git $cmd") > "$T/g.out" 2>&1; local rg=$?
    (cd "$Y" && eval "\"$GYT\" $cmd") > "$T/y.out" 2>&1; local ry=$?
    if [ $((rg == 0)) != $((ry == 0)) ]; then
        echo "FAIL (seed $SEED): exit status differs for: $cmd (git $rg, gyt $ry)"
        echo "--- git:"; cat "$T/g.out"; echo "--- gyt:"; cat "$T/y.out"
        printf '  %s\n' "${log[@]}" | tail -25
        exit 1
    fi
}

q() { printf '%q' "$1"; }

for step in $(seq 1 "$STEPS"); do
    case $((RANDOM % 25)) in
        0|1|2) rand_path; p=$RP; fresh_content
               ok=1;  # no parent may be a file, the path may not be a directory
               pre=""; IFS='/' read -ra parts <<< "$p"
               for ((k=0; k<${#parts[@]}-1; k++)); do pre="$pre${parts[k]}"; [ -f "$G/$pre" ] && ok=0; pre="$pre/"; done
               [ -d "$G/$p" ] && ok=0
               if [ $ok = 1 ]; then log+=("write $p"); both mkdir -p "$(dirname "$p")"; cp "$T/blob" "$G/$p"; cp "$T/blob" "$Y/$p"; fi ;;
        3)     pick_file && p=$PF && { log+=("rewrite $p"); fresh_content; cp "$T/blob" "$G/$p"; cp "$T/blob" "$Y/$p"; } ;;
        4)     pick_file && p=$PF && { log+=("delete $p"); both rm -f "$p"; } ;;
        5)     pick_file && p=$PF && { log+=("chmod $p"); both chmod +x "$p"; } ;;
        6|7)   run_both "add -A" ;;
        8)     pick_file && p=$PF && run_both "add $(q "$p")" ;;
        9)     run_both "add ." ;;
        10)    run_both "add -u" ;;
        11|12) run_both "commit -qm step$step" ;;
        13)    run_both "commit -qam step$step" ;;
        14)    pick_file && p=$PF && run_both "rm -q --cached $(q "$p")" ;;
        15)    pick_file && p=$PF && run_both "restore --staged $(q "$p")" ;;
        16)    pick_file && p=$PF && run_both "restore $(q "$p")" ;;
        17)    pick_file && p=$PF && rand_path && n=$RP && run_both "mv $(q "$p") $(q "$n")" ;;
        18)    b="br$((RANDOM % 3))"; run_both "switch -q -c $b" ;;
        19)    if ((RANDOM % 2)); then b=master; else b="br$((RANDOM % 3))"; fi; run_both "switch -q $b" ;;
        20)    case $((RANDOM % 3)) in 0) run_both "reset -q" ;; 1) run_both "reset -q --hard" ;; 2) run_both "reset -q --soft HEAD~1" ;; esac ;;
        21)    pats=('*.bin' 'x/' '!x/y/' 'c d'); pat=${pats[RANDOM % 4]}
               log+=("ignore $pat"); echo "$pat" >> "$G/.gitignore"; echo "$pat" >> "$Y/.gitignore" ;;
        22|23) pick_file && p=$PF && { log+=("append $p"); head -c $((1 + RANDOM % 400)) /dev/urandom > "$T/tail"
               cat "$T/tail" >> "$G/$p"; cat "$T/tail" >> "$Y/$p"; } ;;
        24)    pick_file && p=$PF && rand_path && n=$RP && [ ! -e "$G/$n" ] && [ ! -d "$G/$(dirname "$n")" -o -d "$G/$(dirname "$n")" ] && {
               ok=1; pre=""; IFS='/' read -ra parts <<< "$n"
               for ((k=0; k<${#parts[@]}-1; k++)); do pre="$pre${parts[k]}"; [ -f "$G/$pre" ] && ok=0; pre="$pre/"; done
               if [ $ok = 1 ]; then log+=("near-copy $p -> $n"); head -c $((1 + RANDOM % 300)) /dev/urandom > "$T/tail"
                   for d in "$G" "$Y"; do mkdir -p "$d/$(dirname "$n")"; cat "$d/$p" "$T/tail" > "$d/$n"; done; fi; } ;;
    esac
    snapshot "$G" git > "$T/g.snap"
    snapshot "$Y" "$GYT" > "$T/y.snap"
    if ! cmp -s "$T/g.snap" "$T/y.snap"; then
        echo "FAIL (seed $SEED) after step $step:"
        printf '  %s\n' "${log[@]}" | tail -25
        diff -u "$T/g.snap" "$T/y.snap" | head -60
        exit 1
    fi
done
echo "ok: $STEPS random steps, git and gyt agree (seed $SEED)"
