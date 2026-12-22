#!/usr/bin/env bash
# Builds and runs the router_core unit tests on the development PC.
# Uses $CXX if set, otherwise clang++ or g++ from PATH, otherwise the default
# LLVM install location on Windows.
set -euo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
root="$(cd "$here/../.." && pwd)"
core="$root/firmware/router/components/router_core"
out="${TMPDIR:-/tmp}/router_core_tests"
mkdir -p "$out"

cxx="${CXX:-}"
if [[ -z "$cxx" ]]; then
    for candidate in clang++ g++ "/c/Program Files/LLVM/bin/clang++.exe"; do
        if command -v "$candidate" >/dev/null 2>&1; then
            cxx="$candidate"
            break
        fi
    done
fi
if [[ -z "$cxx" ]]; then
    echo "no C++ compiler found; set CXX" >&2
    exit 2
fi

exe="$out/router_core_tests"
"$cxx" -std=c++20 -Wall -Wextra -Werror -O1 -g \
    -I"$core/include" -I"$here" \
    "$here"/*.cpp "$core"/src/*.cpp \
    -o "$exe"
"$exe"
