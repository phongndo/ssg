# Tasks for working on ssg; CI runs the same ones. Run them inside the dev
# shell (nix develop, or direnv).

set shell := ["bash", "-euo", "pipefail", "-c"]

jobs := num_cpus()

# Lists the tasks.
default:
    @just --list

# Builds a preset (debug, release, asan or tsan) and runs its tests.
test preset="debug":
    cmake --preset {{ preset }}
    cmake --build --preset {{ preset }}
    ctest --preset {{ preset }}

# Every check that needs no build: formatting, Lua, shell and workflows.
lint: format-check lua shell actions

# Fails if any C++, shell or Nix file is not formatted.
format-check:
    git ls-files -z -- '*.cpp' '*.hpp' '*.h' '*.mm' ':!:third_party' | xargs -0 clang-format --dry-run --Werror
    shfmt --diff --indent 2 --case-indent scripts/*
    git ls-files -z -- '*.nix' | xargs -0 nixfmt --check

# Formats the C++, shell and Nix files in place.
format:
    git ls-files -z -- '*.cpp' '*.hpp' '*.h' '*.mm' ':!:third_party' | xargs -0 clang-format -i
    shfmt --write --indent 2 --case-indent scripts/*
    git ls-files -z -- '*.nix' | xargs -0 nixfmt

# Checks the Lua (ssg.tile and the example config) with lua-language-server,
# against the types of the ssg API in src/config/lua/meta.
lua:
    #!/usr/bin/env bash
    set -euo pipefail
    log=$(mktemp -d)
    trap 'rm -rf "$log"' EXIT
    if ! lua-language-server --check . --checklevel=Information --logpath="$log" >"$log/out" 2>&1; then
        cat "$log/out"
        exit 1
    fi

# Lints the shell scripts.
shell:
    shellcheck scripts/*

# Lints the GitHub workflows.
actions:
    actionlint

# Runs clang-tidy (.clang-tidy) on every source, or with `mac` only on those
# Linux does not compile in full. A source that passed is skipped until it, a
# header it includes or the checks change.
tidy scope="all" preset="debug":
    cmake --preset {{ preset }} >/dev/null
    jq -r '.[].file' build/{{ preset }}/compile_commands.json | grep -v -e /third_party/ -e /build/ | sort -u \
        | { if [ {{ scope }} = mac ]; then xargs grep -l -e __APPLE__ -e '#include <[A-Z].*/.*\.h>' -e '#import'; else cat; fi; } \
        | xargs ls -S | xargs -P {{ jobs }} -n 1 scripts/tidy {{ preset }}

# Builds the libFuzzer targets (Linux) and runs both for `seconds`, at once.
# What they find interesting stays in .cache/corpus and seeds the next run.
fuzz seconds="60":
    #!/usr/bin/env bash
    set -euo pipefail
    cmake -B build/fuzz -G Ninja -DCMAKE_BUILD_TYPE=Debug -DSSG_FUZZ=ON
    cmake --build build/fuzz --target ssg_reduce_fuzz ssg_proto_fuzz
    fuzz() {
        mkdir -p ".cache/corpus/$1" build/fuzz/artifacts
        "build/fuzz/ssg_$1_fuzz" -max_total_time={{ seconds }} -print_final_stats=1 \
            -artifact_prefix="build/fuzz/artifacts/$1-" ".cache/corpus/$1" >"build/fuzz/$1.log" 2>&1
    }
    fuzz reduce & reduce=$!
    fuzz proto & proto=$!
    failed=0
    wait "$reduce" || failed=1
    wait "$proto" || failed=1
    tail -n 12 build/fuzz/reduce.log build/fuzz/proto.log
    exit "$failed"
