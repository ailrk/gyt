cc     := env_var_or_default("CC", "clang")
warn   := "-pthread -std=c11 -Wall -Wextra -Wshadow -Wno-unused-function -Isrc"
srcs   := "src/base/base_arena.c \
           src/base/base_string.c \
           src/base/base_hash.c \
           src/base/base_cdc.c \
           src/base/base_diff.c \
           src/base/base_merge.c \
           src/base/base_lz.c \
           src/os/os_linux.c \
           src/gyt/gyt_store.c \
           src/gyt/gyt_pack.c \
           src/gyt/gyt_gc.c \
           src/gyt/gyt_fsck.c \
           src/gyt/gyt_repo.c \
           src/gyt/gyt_worktree.c \
           src/gyt/gyt_extras.c \
           src/gyt/gyt_diff.c \
           src/gyt/gyt_chunk.c \
           src/gyt/gyt_config.c \
           src/gyt/gyt_index.c \
           src/gyt/gyt_out.c \
           src/gyt/gyt_status.c \
           src/gyt/gyt_stage.c \
           src/gyt/gyt_branch.c \
           src/gyt/gyt_merge.c \
           src/gyt/gyt_stash.c \
           src/gyt/gyt_sparse.c \
           src/gyt/gyt_lock.c \
           src/gyt/gyt_rebase.c \
           src/gyt/gyt_pick.c \
           src/gyt/gyt_inspect.c \
           src/gyt/gyt_proto.c \
           src/gyt/gyt_http.c \
           src/gyt/gyt_remote.c \
           src/gyt/gyt_serve.c \
           src/main.c"
lib    := replace(srcs, "src/main.c", "")
libs   := "-lm"

# list recipes
default:
    @just --list

# optimized build for this machine (use this on real data)
build:
    mkdir -p dist
    {{cc}} {{warn}} -O2 -g {{srcs}} {{libs}} -o dist/gyt

alias release := build

# -O0 + AddressSanitizer/UBSan: slow (10x+), for chasing bugs
debug:
    mkdir -p dist
    {{cc}} {{warn}} -g -O0 -Wno-cpp -fsanitize=address,undefined -fno-omit-frame-pointer {{srcs}} {{libs}} -o dist/gyt

# portable optimized build (what `nix build` uses)
dist out="dist/gyt":
    mkdir -p "$(dirname {{out}})"
    {{cc}} {{warn}} -O2 {{srcs}} {{libs}} -o {{out}}

# property tests (PROP_N=1000 for a longer run; failures print a replay line)
prop:
    mkdir -p dist
    {{cc}} {{warn}} -O1 -g -Wno-cpp -fsanitize=address,undefined -fno-omit-frame-pointer {{lib}} tests/prop.c tests/prop_test.c {{libs}} -o dist/prop
    ./dist/prop

# behaviour against real git: random operation sequences, compared step by step
compat steps="300" seeds="1 2 3 4 5": build
    #!/bin/sh
    set -e
    for s in {{seeds}}; do bash tests/git_compat.sh dist/gyt {{steps}} $s; done
    sh tests/log_compat.sh dist/gyt

# everything: property tests, CLI tests on the sanitizer and optimized builds, git compatibility
test: prop debug
    sh tests/run.sh dist/gyt
    sh tests/remote.sh dist/gyt
    just build
    sh tests/run.sh dist/gyt
    sh tests/remote.sh dist/gyt
    just compat 200 "1 2 3"

# property tests on aarch64 under qemu (exercises the ARMv8 SHA backend);
# cross compiler and qemu come from the flake's pinned nixpkgs
test-arm:
    #!/bin/sh
    set -eu
    out=$(nix build --no-link --print-out-paths --inputs-from . nixpkgs#qemu-user nixpkgs#pkgsCross.aarch64-multiplatform.stdenv.cc)
    qemu=$(echo "$out" | grep qemu-user)/bin/qemu-aarch64
    cc=$(echo "$out" | grep -v -- -man | grep gcc-wrapper)/bin/aarch64-unknown-linux-gnu-gcc
    mkdir -p dist
    $cc {{warn}} -Wno-unused-function -O2 {{lib}} tests/prop.c tests/prop_test.c {{libs}} -o dist/prop-arm
    $cc {{warn}} -O2 {{srcs}} {{libs}} -o dist/gyt-arm
    $qemu -cpu max dist/gyt-arm sysinfo | sed -n '/sha256/,/override/p'
    PROP_N=${PROP_N:-30} $qemu -cpu max dist/prop-arm

# benchmark: makes its own data, cleans up after (BENCH_MB=1024, BENCH_DIR=/tmp)
bench: build
    sh tests/bench.sh dist/gyt

# per-command benchmark next to git, stateless (env PERF_*: see tests/perf.sh)
perf: build
    {{cc}} -O2 -Wall -Wextra -std=c11 tests/perf_run.c -o dist/perf_run
    sh tests/perf.sh dist/gyt dist/perf_run

# regenerate docs/perf-results.md (the analysis is docs/performance.md)
perf-report: build
    {{cc}} -O2 -Wall -Wextra -std=c11 tests/perf_run.c -o dist/perf_run
    PERF_MD=docs/perf-results.md sh tests/perf.sh dist/gyt dist/perf_run

# chunker comparison on generated data (CDC_MB=64, CDC_THREADS=N); nothing on disk
cdc-bench:
    mkdir -p dist
    {{cc}} {{warn}} -O2 {{lib}} tests/cdc_bench.c {{libs}} -o dist/cdc_bench
    ./dist/cdc_bench

# regenerate docs/cdc-results.md (the analysis is docs/cdc-benchmark.md)
cdc-report:
    mkdir -p dist docs
    {{cc}} {{warn}} -O2 {{lib}} tests/cdc_bench.c {{libs}} -o dist/cdc_bench
    ./dist/cdc_bench --markdown > docs/cdc-results.md

# compile_commands.json for clangd
compdb:
    #!/bin/sh
    printf '[\n' > compile_commands.json
    first=1
    for f in {{srcs}}; do
        [ $first = 1 ] || printf ',\n' >> compile_commands.json
        first=0
        printf '  {"directory": "%s", "file": "%s", "command": "%s %s -c %s"}' \
            "$PWD" "$f" "{{cc}}" "{{warn}}" "$f" >> compile_commands.json
    done
    printf '\n]\n' >> compile_commands.json

clean:
    rm -rf dist compile_commands.json
