cc     := env_var_or_default("CC", "clang")
warn   := "-pthread -std=c11 -Wall -Wextra -Wshadow -Wno-unused-function -Isrc"
srcs   := "src/base/base_arena.c \
           src/base/base_string.c \
           src/base/base_hash.c \
           src/base/base_cdc.c \
           src/base/base_diff.c \
           src/os/os_linux.c \
           src/gyt/gyt_store.c \
           src/gyt/gyt_repo.c \
           src/gyt/gyt_cmd.c \
           src/gyt/gyt_diff.c \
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

# everything: property tests, then CLI tests on the sanitizer and optimized builds
test: prop debug
    sh tests/run.sh dist/gyt
    just build
    sh tests/run.sh dist/gyt

# benchmark: makes its own data, cleans up after (BENCH_MB=1024, BENCH_DIR=/tmp)
bench: build
    sh tests/bench.sh dist/gyt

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
