#!/bin/sh
# Per-command performance benchmark, gyt next to git.
#
#   sh tests/perf.sh path/to/gyt [path/to/perf_run]
#
# Stateless: generates its data in a temp dir and deletes it on exit. Every
# step runs the same command line in a gyt repository and in a git
# repository holding the same files, and records wall time and peak memory
# (largest single process). Each measured command runs under a memory cap
# and a timeout, so a pathological case is reported instead of taking the
# machine down.
#
# PERF_MB        size of the big binary file (default 1024)
# PERF_FILES     number of files in the many-files repo (default 20000)
# PERF_COMMITS   length of the long history (default 1000)
# PERF_TEXT_MB   size of the big text file (default 64)
# PERF_DIR       where the temp dir goes (default $TMPDIR or /tmp; use a real
#                disk: tmpfs measures CPU only and holds everything in RAM)
# PERF_GIT=0     skip git
# PERF_MEM       memory cap per command (default 4G; 0 = none; needs systemd-run --user)
# PERF_TIMEOUT   seconds per command (default 600)
# PERF_ONLY      run only these sections, e.g. "binary text"
#                (binary files history text remote)
# PERF_MD        also write the results as markdown to this file
# PERF_NOSYNC=1  don't run `sync` before each measured command
# PERF_KEEP=1    keep the temp dir (repos, log.gyt, log.git, results.tsv) for debugging
set -eu

GYT=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
PR=${2:-$(dirname "$GYT")/perf_run}
PR=$(cd "$(dirname "$PR")" && pwd)/$(basename "$PR")
[ -x "$PR" ] || { echo "perf_run not found at $PR (cc -O2 tests/perf_run.c -o dist/perf_run)" >&2; exit 2; }
MB=${PERF_MB:-1024}
NFILES=${PERF_FILES:-20000}
NCOMMITS=${PERF_COMMITS:-1000}
TEXT_MB=${PERF_TEXT_MB:-64}
TO=${PERF_TIMEOUT:-600}
NOSYNC=${PERF_NOSYNC:-0}
MEM=${PERF_MEM:-4G}
ONLY=${PERF_ONLY:-binary files history text remote}
USE_GIT=1
[ "${PERF_GIT:-1}" = 0 ] && USE_GIT=0
command -v git >/dev/null 2>&1 || USE_GIT=0

BASE=${PERF_DIR:-${TMPDIR:-/tmp}}
mkdir -p "$BASE"
W=$(mktemp -d "$BASE/gyt-perf.XXXXXX")
DPID=
cleanup() {
    [ -n "$DPID" ] && kill "$DPID" 2>/dev/null
    if [ "${PERF_KEEP:-0}" = 1 ]; then echo "kept $W" >&2; return; fi
    chmod -R u+w "$W" 2>/dev/null || true
    rm -rf "$W"
}
trap cleanup EXIT
trap 'exit 130' INT TERM

# a crashing command must not stall on a core dump piped to systemd-coredump
ulimit -c 0 2>/dev/null || true

CAP=
if [ "$MEM" != 0 ] && systemd-run --user --scope -q true >/dev/null 2>&1; then
    CAP="systemd-run --user --scope -q -p MemoryMax=$MEM -p MemorySwapMax=0"
    # systemd >= 254 expands $VAR in the command line itself, which would eat
    # the $VCS in every measured command
    systemd-run --help 2>/dev/null | grep -q -- --expand-environment && CAP="$CAP --expand-environment=no"
fi

export GYT_AUTHOR_NAME=bench GYT_AUTHOR_EMAIL=bench@example.com
export GYT_COMMITTER_NAME=bench GYT_COMMITTER_EMAIL=bench@example.com
export GYT_CONFIG_GLOBAL=/dev/null GYT_PAGER=cat GIT_PAGER=cat PAGER=cat
export GIT_CONFIG_NOSYSTEM=1 GIT_CONFIG_GLOBAL="$W/gitconfig"
cat > "$W/gitconfig" <<'EOF'
[user]
    name = bench
    email = bench@example.com
[init]
    defaultBranch = master
[advice]
    detachedHead = false
[uploadpack]
    allowFilter = true
EOF

# ---------------------------------------------------------------------------
# helpers usable inside measured commands (on PATH)
mkdir -p "$W/bin"
cat > "$W/bin/poke" <<'EOF'
#!/bin/sh
# poke FILE OFFSET [BYTE]: overwrite one byte in place
printf '%s' "${3:-X}" | dd of="$1" bs=1 seek="$2" conv=notrunc 2>/dev/null
EOF
cat > "$W/bin/insert" <<'EOF'
#!/bin/sh
# insert FILE OFFSET TEXT: insert bytes (file is rewritten)
{ head -c "$2" "$1"; printf '%s' "$3"; tail -c +$(($2 + 1)) "$1"; } > "$1.tmp" && mv "$1.tmp" "$1"
EOF
cat > "$W/bin/edit_lines" <<'EOF'
#!/bin/sh
# edit_lines FILE EVERY TAG [PHASE]: append TAG to each line n with n % EVERY == PHASE
awk -v e="$2" -v t="$3" -v p="${4:-0}" '{ if (NR % e == p) print $0 " " t; else print }' "$1" > "$1.tmp" && mv "$1.tmp" "$1"
EOF
cat > "$W/bin/edit_files" <<'EOF'
#!/bin/sh
# edit_files EVERY TAG: append a line to every EVERY-th tracked-looking file under d*/
find d* -type f | sort | awk -v e="$1" 'NR % e == 0' | while read -r f; do echo "$2" >> "$f"; done
EOF
chmod +x "$W/bin/"*
export PATH="$W/bin:$PATH"

# ---------------------------------------------------------------------------
# measurement

RES="$W/results.tsv"; : > "$RES"
SECTION=

# run1 TOOL DIR CMD: prints "ms kb code" (code 124 = timeout, "oom" when killed)
run1() {
    _tool=$1 _dir=$2 _cmd=$3
    rm -f "$W/t"
    # start from a clean page cache state: otherwise a step pays for the
    # write-back of the previous step's data (often the other tool's)
    [ "$NOSYNC" = 1 ] || sync
    if [ "$_tool" = gyt ]; then _vcs=$GYT; _src=$W/g; else _vcs=git; _src=file://$W/G; fi
    ( cd "$_dir" && VCS=$_vcs TAG=$_tool SRC=$_src W=$W \
        $CAP "$PR" time "$W/t" timeout "$TO" sh -c "$_cmd" >/dev/null 2>>"$W/log.$_tool" ) || true
    if [ -s "$W/t" ]; then
        read -r _ms _kb _code < "$W/t"
        [ "$_code" = 137 ] && _code=oom
        echo "$_ms $_kb $_code"
    else
        echo "- - none"                            # no timing: killed with perf_run, or the disk was full
    fi
}

fmt_ms() { awk -v m="$1" 'BEGIN { if (m == "-") print "-"; else if (m < 1000) printf "%d ms\n", m; else printf "%.2f s\n", m / 1000 }'; }
fmt_kb() { awk -v k="$1" 'BEGIN { if (k == "-") print "-"; else if (k < 10240) printf "%.1f MB\n", k / 1024; else printf "%d MB\n", k / 1024 }'; }
human() { awk -v b="$1" 'BEGIN { split("B KiB MiB GiB", u); i = 1; while (b >= 1024 && i < 4) { b /= 1024; i++ } printf (i == 1 ? "%d %s\n" : "%.1f %s\n"), b, u[i] }'; }
cell() {   # "ms kb code" -> "time (peak) [!code]"
    set -- $1
    case $3 in
        -)   printf '-' ;;
        0)   printf '%s' "$(fmt_ms "$1")" ;;
        oom) printf 'out of memory (%s cap)' "$MEM" ;;
        none) printf 'no result (killed, or disk full)' ;;
        124) printf 'timeout (%ss)' "$TO" ;;
        *)   printf '%s, exit %s' "$(fmt_ms "$1")" "$3" ;;
    esac
}

section() {
    SECTION=$1
    printf '\n## %s\n' "$1"
    printf '  %-46s %12s %10s %12s %10s  %s\n' "" "gyt" "peak" "git" "peak" "note"
    printf 'S\t%s\n' "$1" >> "$RES"
}

record() {   # label gyt-result git-result note
    set -- "$1" "$2" "$3" "${4:-}"
    _g=$2 _G=$3
    printf 'R\t%s\t%s\t%s\t%s\n' "$1" "$_g" "$_G" "$4" >> "$RES"
    set -- "$1" $_g $_G "$4"
    if [ $# -eq 8 ]; then
        printf '  %-46s %12s %10s %12s %10s  %s\n' "$1" "$(cell "$2 $3 $4")" "$(fmt_kb "$3")" "$(cell "$5 $6 $7")" "$(fmt_kb "$6")" "$8"
    else
        printf '  %-46s %12s %10s %12s %10s  %s\n' "$1" "$(cell "$2 $3 $4")" "$(fmt_kb "$3")" "" "" "$5"
    fi
}

# m LABEL CMD [NOTE]: measure CMD in both repos ($VCS is gyt or git)
m() {
    _g=$(run1 gyt "$W/g" "$2")
    _G="- - -"
    [ $USE_GIT = 1 ] && _G=$(run1 git "$W/G" "$2")
    record "$1" "$_g" "$_G" "${3:-}"
}
# mg LABEL CMD [NOTE]: gyt only
mg() { record "$1" "$(run1 gyt "$W/g" "$2")" "- - -" "${3:-}"; }

# both CMD: unmeasured setup in both repos; a failure is reported as a row
# (later steps of the section then measure a different state) but does not stop the run
both() {
    _rc=0
    ( cd "$W/g" && VCS=$GYT TAG=gyt SRC=$W/g W=$W $CAP timeout "$TO" sh -c "$1" ) >/dev/null 2>>"$W/log.gyt" || _rc=$?
    [ $_rc = 0 ] || setup_failed gyt $_rc "$1"
    if [ $USE_GIT = 1 ]; then
        _rc=0
        ( cd "$W/G" && VCS=git TAG=git SRC=file://$W/G W=$W $CAP timeout "$TO" sh -c "$1" ) >/dev/null 2>>"$W/log.git" || _rc=$?
        [ $_rc = 0 ] || setup_failed git $_rc "$1"
    fi
    return 0
}
setup_failed() {   # TOOL CODE CMD
    _c=$(printf '%s' "$3" | tr '\n' ' ' | cut -c1-90)
    printf '  ! %s setup failed (exit %s): %s\n' "$1" "$2" "$_c"
    printf 'setup failed (exit %s): %s\n' "$2" "$3" >> "$W/log.$1"
    printf 'W\t%s setup failed (exit %s): %s\n' "$1" "$2" "$_c" >> "$RES"
}

# fresh: empty repos, then copy DIR's contents into both
fresh() {
    rm -rf "$W/g" "$W/G" "$W"/c_* "$W"/bare_* "$W"/p_*
    mkdir -p "$W/g" "$W/G"
    (cd "$W/g" && "$GYT" init -q)
    [ $USE_GIT = 1 ] && (cd "$W/G" && git init -q)
    if [ -n "${1:-}" ]; then
        cp -r "$1"/. "$W/g/"
        [ $USE_GIT = 1 ] && cp -r "$1"/. "$W/G/"
    fi
    return 0
}

# size_row LABEL PATH-IN-GYT PATH-IN-GIT [NOTE]
size_row() {
    _a=$(du -sb "$W/g/$2" 2>/dev/null | cut -f1)
    _b=-
    [ $USE_GIT = 1 ] && _b=$(du -sb "$W/G/$3" 2>/dev/null | cut -f1)
    printf 'Z\t%s\t%s\t%s\t%s\n' "$1" "$_a" "$_b" "${4:-}" >> "$RES"
    printf '  %-46s %12s %10s %12s %10s  %s\n' "$1" "$(human "$_a")" "" "$([ "$_b" = - ] && echo - || human "$_b")" "" "${4:-}"
}

# let mtimes age past the racy window, then refresh both indexes
settle() { sleep 2; both '$VCS status >/dev/null'; }

# check_state: the two repos should hold the same tracked paths, the same
# number of commits on HEAD and the same branches; a mismatch is reported as a row
check_state() {
    [ $USE_GIT = 1 ] || return 0
    _sg=$(cd "$W/g" && { "$GYT" ls-files | sort | cksum; "$GYT" log --oneline | wc -l; "$GYT" branch | sort | cksum; } 2>/dev/null | tr '\n' ' ')
    _sG=$(cd "$W/G" && { git ls-files | sort | cksum; git log --oneline | wc -l; git branch | sort | cksum; } 2>/dev/null | tr '\n' ' ')
    [ "$_sg" = "$_sG" ] && return 0
    printf '  ! repos differ at end of section: gyt [%s] git [%s] (ls-files cksum, commits, branches cksum)\n' "$_sg" "$_sG"
    printf 'W\trepos differ: gyt [%s] git [%s]\n' "$_sg" "$_sG" >> "$RES"
}

want() { case " $ONLY " in *" $1 "*) return 0 ;; esac; return 1; }

fs=$(df -T "$W" | awk 'NR == 2 { print $2 }')
cpu=$(awk -F: '/model name/ { sub(/^ /, "", $2); print $2; exit }' /proc/cpuinfo 2>/dev/null || uname -m)
gitv=$([ $USE_GIT = 1 ] && git --version | cut -d' ' -f3 || echo none)
printf '# gyt perf: %s, %s threads, %s GiB RAM, %s; git %s; cap %s\n' "$cpu" "$(nproc)" \
    "$(awk '/MemTotal/ { printf "%d", $2 / 1048576 }' /proc/meminfo)" "$fs" "$gitv" "${CAP:+$MEM}"
printf 'M\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n' "$cpu" "$(nproc)" "$fs" "$gitv" "$MB" "$NFILES" "$NCOMMITS" "$TEXT_MB" >> "$RES"

# ===========================================================================
if want binary; then
section "One big binary file (${MB} MiB, incompressible)"
mkdir -p "$W/d_bin"
"$PR" gen random "$MB" 1 > "$W/d_bin/big.bin"
echo "readme" > "$W/d_bin/README"
fresh "$W/d_bin"
MID=$((MB * 512 * 1024))

m "add (new file)"                            '$VCS add -A'
m "commit"                                    '$VCS commit -qm import'
size_row "repository size"                    .gyt .git
settle
m "status, nothing changed"                   '$VCS status'
both 'touch big.bin'
m "status after touch (content re-read)"      '$VCS status'
both 'poke big.bin '$MID
m "status after a 1-byte edit"                '$VCS status'
m "diff --stat (worktree)"                    '$VCS diff --stat'
m "add the edit"                              '$VCS add -A'
m "commit the edit"                           '$VCS commit -qm edit'
size_row "repository size after the edit"     .gyt .git "git stores the file again"
m "diff --stat HEAD~1 HEAD"                   '$VCS diff --stat HEAD~1 HEAD'
m "diff HEAD~1 HEAD"                          '$VCS diff HEAD~1 HEAD' "gyt: binary change report"
m "log -p -1"                                 '$VCS log -p -1'
m "switch to the previous commit's branch"    '$VCS branch old HEAD~1 && $VCS switch -q old' "${MB} MiB file rewritten"
m "switch back"                               '$VCS switch -q master'
both 'rm big.bin'
m "restore a deleted file"                    '$VCS restore big.bin'
m "reset --hard HEAD~1"                       '$VCS reset -q --hard HEAD~1'
both '$VCS reset -q --hard master@{1}'
both 'poke big.bin 12345'
m "stash"                                     '$VCS stash -q'
m "stash pop"                                 '$VCS stash pop -q'
both '$VCS checkout -q -- big.bin'
both '$VCS switch -q -c side && head -c 16M big.bin > side.bin && $VCS add side.bin && $VCS commit -qm side && $VCS switch -q master && poke big.bin 99 Y && $VCS commit -qam "edit 2"'
m "merge (each side changed different files)" '$VCS merge -q --no-edit side'
both '$VCS switch -q -c pick HEAD~1 && head -c 8M big.bin > pick.bin && $VCS add pick.bin && $VCS commit -qm pick && $VCS switch -q master'
m "cherry-pick (adds an 8 MiB file)"          '$VCS cherry-pick pick'
m "revert HEAD"                               '$VCS revert --no-edit HEAD'
both '$VCS switch -q -c topic master~3 && echo a > t1 && $VCS add t1 && $VCS commit -qm t1 && echo b > t2 && $VCS add t2 && $VCS commit -qm t2 && echo c > t3 && $VCS add t3 && $VCS commit -qm t3'
m "rebase 3 small commits onto master"        '$VCS rebase -q master'
both '$VCS switch -q master'
m "gc"                                        '$VCS gc -q'
m "fsck"                                      '$VCS fsck'
size_row "repository size after gc"           .gyt .git
m "clone (local, through the transport)"      'cd .. && $VCS clone -q $SRC c_$TAG'
check_state
fi

# ===========================================================================
if want files; then
section "Many files (${NFILES} x 4 KiB text in 100 directories)"
mkdir -p "$W/d_files"
( cd "$W/d_files"
  "$PR" gen text $(( (NFILES * 4 + 1023) / 1024 )) 2 | head -c $((NFILES * 4096)) > all
  split -b 4096 -a 6 -d all f && rm all
  for i in $(seq -w 0 99); do mkdir "d$i"; done
  for f in f*; do n=${f#f}; mv "$f" "d${n#????}/"; done )
fresh "$W/d_files"

m "add -A"                                    '$VCS add -A'
m "commit"                                    '$VCS commit -qm import'
size_row "repository size"                    .gyt .git "data: $(human $((NFILES * 4096)))"
settle
m "status, nothing changed"                   '$VCS status'
m "status --porcelain"                        '$VCS status --porcelain'
both 'find . -path ./.g\* -prune -o -type f -exec touch {} +'
m "status after touching every file"          '$VCS status'
settle
both 'edit_files 100 changed'
m "status, 1% of files modified"              '$VCS status'
m "diff (1% of files)"                        '$VCS diff'
m "diff --stat"                               '$VCS diff --stat'
m "add -u"                                    '$VCS add -u'
m "commit"                                    '$VCS commit -qm "1%"'
m "ls-files"                                  '$VCS ls-files'
m "ls-tree -r HEAD"                           '$VCS ls-tree -r HEAD'
m "log --stat -1"                             '$VCS log --stat -1'
both '$VCS switch -q -c ten && edit_files 10 ten && $VCS commit -qam ten && $VCS switch -q master'
m "switch to a branch with 10% of files changed" '$VCS switch -q ten'
m "switch back"                               '$VCS switch -q master'
m "diff --stat master ten (10% of files)"     '$VCS diff --stat master ten'
m "mv a directory (1% of files)"              '$VCS mv d00 moved00'
m "status with renames"                       '$VCS status'
both '$VCS commit -qm mv'
both 'for f in d01/*; do mv "$f" "d01/r_${f#d01/}"; echo renamed >> "d01/r_${f#d01/}"; done && $VCS add -A'
m "diff --cached --stat, 1% renamed+edited"   '$VCS diff --cached --stat' "similarity detection"
both '$VCS commit -qm renames'
both 'edit_files 100 stashme'
m "stash (1% modified)"                       '$VCS stash -q'
m "stash pop"                                 '$VCS stash pop -q'
m "reset --hard"                              '$VCS reset -q --hard'
m "rm -r a directory"                         '$VCS rm -r -q d02'
both '$VCS reset -q --hard'
m "sparse-checkout set one directory"         '$VCS sparse-checkout set d03'
m "sparse-checkout disable"                   '$VCS sparse-checkout disable'
both 'for i in $(seq 1 500); do echo "*.tmp$i"; echo "build$i/"; done > .gitignore'
settle
m "status with a 1000-line .gitignore"        '$VCS status'
both 'rm .gitignore'
m "gc"                                        '$VCS gc -q'
m "fsck"                                      '$VCS fsck'
m "clone"                                     'cd .. && $VCS clone -q $SRC c_$TAG'
check_state
fi

# ===========================================================================
if want history; then
section "Long history (${NCOMMITS} commits, 1000 files)"
mkdir -p "$W/d_hist"
( cd "$W/d_hist"
  "$PR" gen text 4 3 | head -c $((1000 * 4096)) | split -b 4096 -a 4 -d - f
  for i in $(seq 0 9); do mkdir "d$i"; done
  for f in f*; do n=${f#f}; mv "$f" "d${n#???}"/; done )
fresh "$W/d_hist"
both '$VCS add -A && $VCS commit -qm 0'
# each commit edits 3 files
both 'i=1; while [ $i -lt '"$NCOMMITS"' ]; do
        for k in 0 1 2; do f=$(printf "d%d/f%04d" $(( (i + k) % 10 )) $(( (i * 7 + k * 13) % 1000 / 10 * 10 + (i + k) % 10 ))); [ -f "$f" ] || f=d0/f0000; echo "commit $i" >> "$f"; done
        $VCS commit -qam "commit $i" || exit 1; i=$((i + 1)); done'
both '$VCS gc -q'
m "log"                                       '$VCS log'
m "log --oneline"                             '$VCS log --oneline'
m "log -n 20"                                 '$VCS log -n 20'
m "log -- one file"                           '$VCS log --oneline -- d0/f0000'
m "log --stat -n 100"                         '$VCS log --stat -n 100'
m "rev-parse HEAD~$((NCOMMITS - 1))"          '$VCS rev-parse HEAD~'$((NCOMMITS - 1))
m "diff --stat first..last"                   '$VCS diff --stat HEAD~'$((NCOMMITS - 1))' HEAD'
m "show HEAD~$((NCOMMITS / 2))"               '$VCS show HEAD~'$((NCOMMITS / 2))
m "status"                                    '$VCS status'
m "reflog"                                    '$VCS reflog'
both '$VCS switch -q -c old HEAD~'$((NCOMMITS / 2))' && echo side > side.txt && $VCS add side.txt && $VCS commit -qm side && $VCS switch -q master'
m "merge a branch from $((NCOMMITS / 2)) commits back" '$VCS merge -q --no-edit old'
# replay/pick counts scale down for short histories
NREB=$((NCOMMITS / 2 < 100 ? NCOMMITS / 2 : 100))
NPICK=$((NCOMMITS / 4 < 50 ? NCOMMITS / 4 : 50))
NREV=$((NPICK < 10 ? NPICK : 10))
both '$VCS reset -q --hard HEAD~1 && $VCS switch -q -c topic HEAD~'$NREB' && echo base > base.txt && $VCS add base.txt && $VCS commit -qm base && $VCS switch -q master && $VCS branch -f replay master'
both '$VCS switch -q replay'
m "rebase $NREB commits"                        '$VCS rebase -q topic'
# picks = master~NPICK plus an unrelated commit, so the picked commits apply cleanly
both '$VCS switch -q master && $VCS switch -q -c picks master~'$NPICK' && echo pick > pick.txt && $VCS add pick.txt && $VCS commit -qm pick'
m "cherry-pick $NPICK commits"                    '$VCS cherry-pick master~'$NPICK'..master'
m "revert $NREV commits"                         '$VCS revert --no-edit HEAD~'$NREV'..HEAD'
both '$VCS switch -q master'
m "gc"                                        '$VCS gc -q'
m "fsck"                                      '$VCS fsck'
m "clone"                                     'cd .. && $VCS clone -q $SRC c_$TAG'
both 'i=0; while [ $i -lt 50 ]; do echo "new $i" >> d1/f0001; $VCS commit -qam "new $i"; i=$((i + 1)); done'
m "fetch 50 new commits"                      'cd ../c_$TAG && $VCS fetch -q'
m "pull (fast-forward)"                       'cd ../c_$TAG && $VCS pull -q'
check_state
fi

# ===========================================================================
if want text; then
section "Big text file (${TEXT_MB} MiB of source-like lines)"
mkdir -p "$W/d_text"
"$PR" gen text "$TEXT_MB" 4 > "$W/d_text/big.txt"
LINES=$(wc -l < "$W/d_text/big.txt")
fresh "$W/d_text"
m "add (compressible)"                        '$VCS add -A'
m "commit"                                    '$VCS commit -qm import'
size_row "repository size"                    .gyt .git "data: $(human $((TEXT_MB * 1048576)))"
both 'edit_lines big.txt 1000 changed'
m "status, $((LINES / 1000)) lines changed"   '$VCS status'
m "diff ($((LINES / 1000)) scattered lines)"  '$VCS diff'
m "diff --stat"                               '$VCS diff --stat'
m "commit -a"                                 '$VCS commit -qam scattered'
both '$VCS switch -q -c side HEAD~1 && edit_lines big.txt 1000 theirs 500 && $VCS commit -qam theirs && $VCS switch -q master'
m "merge, both sides edit different lines"    '$VCS merge -q --no-edit side'
both '$VCS reset -q --hard HEAD~1 && $VCS switch -q -c conflict HEAD~1 && edit_lines big.txt 1000 other && $VCS commit -qam other && $VCS switch -q master'
m "merge, both sides edit the same lines"     '$VCS merge -q --no-edit conflict' "conflicts expected (exit 1)"
both '$VCS merge --abort; $VCS reset -q --hard'
both '$VCS switch -q -c inter HEAD~1 && edit_lines big.txt 3 theirs 1 && $VCS commit -qam inter && $VCS switch -q master && edit_lines big.txt 3 ours 0 && $VCS commit -qam ours3'
m "merge, edits interleaved line by line"     '$VCS merge -q --no-edit inter' "adjacent edits conflict (exit 1)"
both '$VCS merge --abort; $VCS reset -q --hard HEAD~1'
both 'edit_lines big.txt 1 ours && $VCS commit -qam ours && $VCS switch -q -c rewrite HEAD~2 && edit_lines big.txt 1 theirs && $VCS commit -qam theirs && $VCS switch -q master'
m "diff, every line changed"                  '$VCS diff --stat HEAD~1 HEAD'
m "merge, both sides rewrote every line"      '$VCS merge -q --no-edit rewrite' "conflicts expected (exit 1)"
both '$VCS merge --abort; $VCS reset -q --hard'
both 'awk "NR % 10 == 0 { held = held \$0 \"\\n\"; next } { print } NR % 5000 == 0 { printf \"%s\", held; held = \"\" } END { printf \"%s\", held }" big.txt > t && mv t big.txt && $VCS commit -qam moved'
m "diff, 10% of lines moved"                  '$VCS diff --stat HEAD~1 HEAD'
m "gc"                                        '$VCS gc -q'
size_row "repository size after gc"           .gyt .git
check_state
fi

# ===========================================================================
if want remote; then
section "Remotes (${MB} MiB binary + ${NFILES} files, same machine)"
[ -d "$W/d_bin" ]   || { mkdir -p "$W/d_bin"; "$PR" gen random "$MB" 1 > "$W/d_bin/big.bin"; }
fresh "$W/d_bin"
both '$VCS add -A && $VCS commit -qm import && $VCS init -q --bare ../bare_$TAG && $VCS remote add origin ../bare_$TAG'
m "push to an empty bare repo"                '$VCS push -q origin master'
m "clone"                                     'cd .. && $VCS clone -q $SRC c_$TAG'
both 'poke big.bin '$((MB * 512 * 1024))' && $VCS commit -qam edit'
_b0=$(du -sb "$W/bare_gyt" | cut -f1); _B0=$( [ $USE_GIT = 1 ] && du -sb "$W/bare_git" | cut -f1 || echo 0)
m "push a 1-byte edit"                        '$VCS push -q origin master'
_b1=$(du -sb "$W/bare_gyt" | cut -f1); _B1=$( [ $USE_GIT = 1 ] && du -sb "$W/bare_git" | cut -f1 || echo 0)
printf 'Z\t%s\t%s\t%s\t%s\n' "bare repo growth from that push" $((_b1 - _b0)) $( [ $USE_GIT = 1 ] && echo $((_B1 - _B0)) || echo - ) "" >> "$RES"
printf '  %-46s %12s %10s %12s\n' "bare repo growth from that push" "$(human $((_b1 - _b0)))" "" "$(human $((_B1 - _B0)))"
m "pull it into the clone"                    'cd ../c_$TAG && $VCS pull -q'
m "fetch, nothing new"                        'cd ../c_$TAG && $VCS fetch -q'
port=$((20000 + $$ % 20000))
"$GYT" daemon --port=$port --base-path="$W" --export-all --enable=receive-pack >/dev/null 2>&1 & DPID=$!
sleep 0.5
mg "clone over gyt daemon (TCP)"              "cd .. && \$VCS clone -q gyt://127.0.0.1:$port/g p_daemon"
kill $DPID 2>/dev/null; wait $DPID 2>/dev/null || true
"$GYT" daemon --http --port=$port --base-path="$W" --export-all >/dev/null 2>&1 & DPID=$!
sleep 0.5
mg "clone over HTTP (gyt daemon --http)"      "cd .. && \$VCS clone -q http://127.0.0.1:$port/g p_http"
kill $DPID 2>/dev/null; wait $DPID 2>/dev/null || true; DPID=
mg "partial clone (--filter=chunks --no-checkout)" 'cd .. && $VCS clone -q --filter=chunks --no-checkout $SRC p_part'
mg "  then checkout (fetches contents on demand)" 'cd ../p_part && $VCS reset -q --hard'
both 'echo "*.bin lockable" > .gitattributes && $VCS add .gitattributes && $VCS commit -qm attrs && $VCS push -q origin master'
mg "lock a file on the remote"                '$VCS lock big.bin'
mg "locks"                                    '$VCS locks'
mg "unlock"                                   '$VCS unlock big.bin'
if want files && [ -d "$W/d_files" ]; then
    fresh "$W/d_files"
    both '$VCS add -A && $VCS commit -qm import && $VCS init -q --bare ../bare_$TAG && $VCS remote add origin ../bare_$TAG'
    m "push ${NFILES} files to an empty bare repo" '$VCS push -q origin master'
    m "clone ${NFILES} files"                 'cd .. && $VCS clone -q $SRC c_$TAG'
fi
fi

# ===========================================================================
printf '\n'
if [ -n "${PERF_MD:-}" ]; then
    awk -F'\t' -v mem="$MEM" -v to="$TO" '
    function ms(m) { if (m == "-") return "-"; return m < 1000 ? sprintf("%d ms", m) : sprintf("%.2f s", m / 1000) }
    function mb(k) { if (k == "-") return "-"; return k < 10240 ? sprintf("%.1f MB", k / 1024) : sprintf("%d MB", k / 1024) }
    function hb(b,   u, i) { if (b == "-") return "-"; split("B KiB MiB GiB", u, " "); i = 1; while (b >= 1024 && i < 4) { b /= 1024; i++ } return i == 1 ? sprintf("%d %s", b, u[i]) : sprintf("%.1f %s", b, u[i]) }
    function cell(r,   p) { split(r, p, " "); if (p[3] == "-") return "-"; if (p[3] == "oom") return "**out of memory** (" mem ")"; if (p[3] == "none") return "**no result**"; if (p[3] == "124") return "**timeout** (" to " s)"; return ms(p[1]) (p[3] > 0 ? " (exit " p[3] ")" : "") }
    function peak(r,   p) { split(r, p, " "); return p[3] == "-" || p[3] == "oom" || p[3] == "none" ? "-" : mb(p[2]) }
    function ratio(a, b,   p, q) { split(a, p, " "); split(b, q, " "); if (p[3] !~ /^[01]$/ || p[3] != q[3]) return ""; if (p[1] < 1) p[1] = 1; return sprintf("%.1fx", q[1] / p[1]) }
    $1 == "M" { printf "Machine: %s, %s threads, %s; git %s. Big binary %s MiB, %s files, %s commits, text %s MiB.\n", $2, $3, $4, $5, $6, $7, $8, $9; next }
    $1 == "S" { printf "\n### %s\n\n| step | gyt | peak | git | peak | git / gyt | note |\n|---|---:|---:|---:|---:|---:|---|\n", $2; next }
    $1 == "R" { printf "| %s | %s | %s | %s | %s | %s | %s |\n", $2, cell($3), peak($3), cell($4), peak($4), ratio($3, $4), $5; next }
    $1 == "W" { gsub(/\|/, "/", $2); printf "| **! %s** | | | | | | |\n", $2; next }
    $1 == "Z" { printf "| %s | %s | | %s | | | %s |\n", $2, hb($3), hb($4), $5; next }
    ' "$RES" > "$W/md"
    { printf '# Per-command benchmark results\n\n'
      printf 'Generated by `just perf-report` (`tests/perf.sh`); the analysis is in\n'
      printf '[`performance.md`](performance.md). Times are wall clock, peak is the\n'
      printf "largest single process's resident memory (mapped file pages included).\n"
      printf '"git / gyt" above 1 means gyt was faster.\n\n'
      cat "$W/md"; } > "$PERF_MD"
    echo "wrote $PERF_MD"
fi
