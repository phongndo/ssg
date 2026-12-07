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
    shfmt --diff --indent 2 --case-indent scripts/ssg-mode
    git ls-files -z -- '*.nix' | xargs -0 nixfmt --check

# Formats the C++, shell and Nix files in place.
format:
    git ls-files -z -- '*.cpp' '*.hpp' '*.h' '*.mm' ':!:third_party' | xargs -0 clang-format -i
    shfmt --write --indent 2 --case-indent scripts/ssg-mode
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
    shellcheck scripts/ssg-mode

# Lints the GitHub workflows.
actions:
    actionlint

# Runs clang-tidy (.clang-tidy) on every source, {{jobs}} at a time.
tidy preset="debug":
    cmake --preset {{ preset }} >/dev/null
    jq -r '.[].file' build/{{ preset }}/compile_commands.json | grep -v -e /third_party/ -e /build/ | sort -u \
        | xargs -P {{ jobs }} -n 1 clang-tidy -p build/{{ preset }} --quiet

# Builds the libFuzzer targets (Linux) and runs each for `seconds`.
fuzz seconds="60":
    cmake -B build/fuzz -G Ninja -DCMAKE_BUILD_TYPE=Debug -DSSG_FUZZ=ON
    cmake --build build/fuzz --target ssg_reduce_fuzz ssg_proto_fuzz
    mkdir -p build/fuzz/corpus/reduce build/fuzz/corpus/proto
    build/fuzz/ssg_reduce_fuzz -max_total_time={{ seconds }} -print_final_stats=1 build/fuzz/corpus/reduce
    build/fuzz/ssg_proto_fuzz -max_total_time={{ seconds }} -print_final_stats=1 build/fuzz/corpus/proto
