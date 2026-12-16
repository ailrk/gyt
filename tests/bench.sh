#!/bin/sh
# Stateless benchmark: generates its own data in a temp dir, measures, and
# deletes everything on exit (including Ctrl-C).
#
#   sh tests/bench.sh path/to/gyt
#
# BENCH_MB    size of the big file (default 1024)
# BENCH_DIR   where to create the temp dir (default $TMPDIR or /tmp).
#             Point it at a real disk to include I/O; tmpfs measures CPU.
set -eu

GYT=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
MB=${BENCH_MB:-1024}
BASE=${BENCH_DIR:-${TMPDIR:-/tmp}}
W=$(mktemp -d "$BASE/gyt-bench.XXXXXX")
cleanup() { chmod -R u+w "$W" 2>/dev/null || true; rm -rf "$W"; }
trap cleanup EXIT
trap 'exit 130' INT TERM

CORES=$(nproc)
export GYT_AUTHOR_NAME=bench GYT_AUTHOR_EMAIL=bench@example.com GYT_COMMITTER_NAME=bench GYT_COMMITTER_EMAIL=bench@example.com
export GYT_CONFIG_GLOBAL=/dev/null GYT_PAGER=cat

now_ns() { date +%s%N; }
# t VAR cmd...: run cmd quietly, store elapsed ms in VAR
t() { _v=$1; shift; _a=$(now_ns); "$@" >/dev/null; _b=$(now_ns); eval "$_v=$(( (_b - _a) / 1000000 ))"; }
mbps() { [ "$2" -gt 0 ] && echo $(( $1 * 1000 / $2 )) || echo "-"; }   # MB, ms
store() { du -sb .gyt/objects | cut -f1; }
human() { awk -v b="$1" 'BEGIN { split("B KiB MiB GiB", u); i = 1; while (b >= 1024 && i < 4) { b /= 1024; i++ } printf (i == 1 ? "%d %s" : "%.1f %s"), b, u[i] }'; }
fresh() { rm -rf "$W/r" && mkdir -p "$W/r" && cd "$W/r" && "$GYT" init -q; }
# snapshot everything, the way the old one-step commit did
commit_all() { "$GYT" add -A && "$GYT" commit -q "$@"; }
row() { printf '  %-44s %10s %12s\n' "$1" "$2" "$3"; }
section() { printf '\n%s\n' "$1"; row "" "time" "$2"; }

fs=$(df -T "$W" | awk 'NR == 2 { print $2 }')
cpu=$(awk -F: '/model name/ { sub(/^ /, "", $2); print $2; exit }' /proc/cpuinfo)
printf 'gyt bench: %s, %s threads, %s MB big file, %s at %s\n' "$cpu" "$CORES" "$MB" "$fs" "$BASE"

printf 'generating data... '
head -c "${MB}M" /dev/urandom > "$W/big.bin"
mkdir -p "$W/small"
i=0; while [ $i -lt 100 ]; do head -c 400K /dev/urandom > "$W/small/seed$i"; i=$((i + 1)); done
# 10000 x 4 KiB files cut from the seeds (cheap to make, all distinct)
( cd "$W/small" && for s in seed*; do split -b 4096 -a 3 "$s" "${s}_"; rm "$s"; done )
nsmall=$(ls "$W/small" | wc -l)
printf 'done\n'

# ---------------------------------------------------------------------------
section "1. commit throughput vs threads (one ${MB} MB file)" "MB/s"
for th in 1 2 4 8 $CORES; do
    [ "$th" -le "$CORES" ] || continue
    fresh; cp "$W/big.bin" .
    t ms env GYT_THREADS=$th sh -c "\"$GYT\" add -A && \"$GYT\" commit -qm x"
    row "$th threads" "${ms} ms" "$(mbps "$MB" "$ms")"
done

# ---------------------------------------------------------------------------
section "2. hashing and chunking alone" "MB/s"
fresh; cp "$W/big.bin" .; commit_all -m x
t ms env GYT_THREADS=1 GYT_NO_CACHE=1 GYT_SHA=portable "$GYT" status
row "portable SHA-256" "${ms} ms" "$(mbps "$MB" "$ms")"
t ms env GYT_THREADS=1 GYT_NO_CACHE=1 "$GYT" status
row "SHA-NI (if the CPU has it)" "${ms} ms" "$(mbps "$MB" "$ms")"
t ms env GYT_NO_CACHE=1 "$GYT" status
row "SHA-NI, $CORES threads" "${ms} ms" "$(mbps "$MB" "$ms")"
"$GYT" chunk --all big.bin | awk '$1 == "fastcdc" || $1 == "fastcdc-2p" { print $1, $2, $3 }' | while read -r name x1 xn; do
    row "chunking only: $name, 1 thread" "" "$x1"
    [ "$xn" = "-" ] || row "chunking only: $name, $CORES threads" "" "$xn"
done

# ---------------------------------------------------------------------------
section "3. size scaling (should be linear)" "MB/s"
for frac in 4 2 1; do
    sz=$((MB / frac))
    fresh; head -c "${sz}M" "$W/big.bin" > big.bin
    t ms commit_all -m x
    row "${sz} MB" "${ms} ms" "$(mbps "$sz" "$ms")"
done

# ---------------------------------------------------------------------------
section "4. many small files ($nsmall x 4 KiB)" "files/s"
fresh; cp -r "$W/small" .
t ms commit_all -m x;                         row "commit (add -A + commit)" "${ms} ms" "$(mbps "$nsmall" "$ms")"
sleep 3; "$GYT" status >/dev/null            # let mtimes age past the racy window, fill cache
t ms "$GYT" status;                          row "status (stat cache)" "${ms} ms" "$(mbps "$nsmall" "$ms")"
t ms env GYT_NO_CACHE=1 "$GYT" status;       row "status (no cache)" "${ms} ms" "$(mbps "$nsmall" "$ms")"
echo x >> small/seed0_aaa
t ms commit_all -m y;                         row "commit after 1 file changed" "${ms} ms" "-"

# ---------------------------------------------------------------------------
section "5. incremental edits to the ${MB} MB file" "store grew"
fresh; cp "$W/big.bin" .; commit_all -m base
edit() {
    label=$1; shift
    before=$(store); "$@"
    t ms commit_all -m "$label"
    row "$label" "${ms} ms" "$(human $(( $(store) - before )))"
}
mid=$(( MB * 1024 * 1024 / 2 ))
ins()  { { head -c $mid big.bin; printf 'hello'; tail -c +$((mid + 1)) big.bin; } > b2 && mv b2 big.bin; }
over() { head -c 1M /dev/urandom | dd of=big.bin bs=1M seek=$((MB / 3)) conv=notrunc 2>/dev/null; }
app()  { head -c 10M /dev/urandom >> big.bin; }
dup()  { cp big.bin copy.bin; }
touchit() { rm -f copy.bin; commit_all -m rm; touch big.bin; }
edit "insert 5 bytes in the middle" ins
edit "overwrite 1 MB in place" over
edit "append 10 MB" app
edit "add an identical copy" dup
touchit; before=$(store)
t ms commit_all -m touch || true
row "touch only (re-read, nothing new)" "${ms} ms" "$(human $(( $(store) - before )))"

# ---------------------------------------------------------------------------
section "6. diff and checkout" "MB/s"
fresh; cp "$W/big.bin" .; commit_all -m one; "$GYT" branch other >/dev/null
over; commit_all -m two
t ms "$GYT" diff other HEAD;                 row "diff of the two commits (binary analysis)" "${ms} ms" "-"
t ms "$GYT" checkout -q other;                  row "switch (1 MB differs, file rewritten)" "${ms} ms" "$(mbps "$MB" "$ms")"
rm big.bin
t ms "$GYT" checkout -qf other;               row "restore deleted ${MB} MB file" "${ms} ms" "$(mbps "$MB" "$ms")"

# ---------------------------------------------------------------------------
section "7. remotes (same machine: measures gyt, not the network)" "MB/s"
rm -rf "$W/srv.gyt" "$W/c1" "$W/c2"
"$GYT" init -q --bare "$W/srv.gyt"
fresh; cp "$W/big.bin" .; commit_all -m x
"$GYT" remote add origin "$W/srv.gyt"
t ms "$GYT" push -q origin master;                         row "push ${MB} MB to a bare repo (new)" "${ms} ms" "$(mbps "$MB" "$ms")"
cd "$W"; t ms "$GYT" clone -q srv.gyt c1;                  row "clone over a local path" "${ms} ms" "$(mbps "$MB" "$ms")"
port=$((20000 + $$ % 20000))
"$GYT" daemon --port=$port --base-path="$W" --export-all --enable=receive-pack & dpid=$!
sleep 0.5
t ms "$GYT" clone -q "gyt://127.0.0.1:$port/srv.gyt" c2;    row "clone over the daemon (TCP)" "${ms} ms" "$(mbps "$MB" "$ms")"
cd "$W/r"; printf 'X' | dd of=big.bin bs=1 seek=$((MB * 512 * 1024)) conv=notrunc 2>/dev/null; commit_all -m y
before=$(du -sb "$W/srv.gyt/objects" | cut -f1)
t ms "$GYT" push -q origin master
row "push after a 1-byte edit" "${ms} ms" "+$(human $(( $(du -sb "$W/srv.gyt/objects" | cut -f1) - before )))"
cd "$W/c2"; t ms "$GYT" pull -q;                           row "pull that edit over the daemon" "${ms} ms" "-"
kill $dpid 2>/dev/null; wait $dpid 2>/dev/null || true

# ---------------------------------------------------------------------------
section "8. storage overhead" "bytes"
fresh; cp "$W/big.bin" .; commit_all -m x
row "logical" "" "$(human $((MB * 1024 * 1024)))"
row "objects on disk (du)" "" "$(human $(store))"
row "object files" "" "$(find .gyt/objects -type f | wc -l)"
printf '\n'
